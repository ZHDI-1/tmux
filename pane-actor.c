/* $OpenBSD$ */

/*
 * M:N PaneActor Thread Orchestrator & Physical Dual-Pool Scheduler
 * (pane-actor-v2).
 *
 * Concurrency & Lock Ordering Proof (strict acyclic partial order):
 *   Level 1: actor->ctrl_mutex        (per-actor sync/config/se_ring)
 *   Level 2: pool.vis_mutex / pool.reflow_mutex
 *   Level 3: pool.bg[i].local_mutex   (never hold two local_mutexes at once)
 *   Level 4: pool.main_ready_mutex    (intrusive main_ready queue link only)
 *   Level 5: leaf locks (utf8_items_mutex / hyperlinks_mutex / xpool_chunk)
 *
 * Invariant: A PaneActor runs on at most ONE worker at any instant (enforced
 * by atomic CAS on actor->state). Workers NEVER dereference actor->wp.
 * When actor->se_ring is full, the worker yields immediately instead of
 * waiting on Main, eliminating circular wait with acquire_main().
 */

#include <sys/types.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tmux.h"
#include "platform/platform.h"
#include "pane-actor.h"
#include "platform/poller.h"
#include "pane-runtime.h"
#ifdef ENABLE_IMAGES
#include "tmux-image.h"
#endif

/* Global exported TLS & runtime state (shared with grid/xpool/log/hyperlinks). */
int			 grid_memory_enabled;
__thread int		 pane_worker_thread;
__thread int		 pane_worker_is_vis;
__thread time_t		 pane_worker_time;

static void
pane_actors_init_grid_memory(void)
{
	const char *val = getenv("TMUX_GRID_MEMORY");

	grid_memory_enabled = (val != NULL && strcmp(val, "1") == 0);
}

#define PANE_VIS_MAX		16U
#define PANE_BG_MAX		32U
#define PANE_SE_RING_CAP	256U
#define PANE_SE_HIGH_ITEMS	512U
#define PANE_SE_LOW_ITEMS	256U
#define PANE_SE_HIGH_BYTES	(2U * 1024U * 1024U)
#define PANE_SE_LOW_BYTES	(1U * 1024U * 1024U)
#define PANE_READ_CHUNK		65536U
#define PANE_VIS_QUANTUM_BYTES	(128U * 1024U)
#define PANE_VIS_QUANTUM_NS	(350ULL * 1000ULL)
#define PANE_BG_QUANTUM_BYTES	(256U * 1024U)
#define PANE_BG_QUANTUM_NS	(500ULL * 1000ULL)
#define PANE_MAIN_BUDGET_NS	(350ULL * 1000ULL)
#define PANE_ACTIVITY_THROTTLE_NS (200ULL * 1000ULL * 1000ULL)
#define PANE_RESIZE_DEBOUNCE_US	48000
#define PANE_RETIRED_SOFT	4096ULL
#define PANE_RETIRED_HARD	16384ULL

/* Atomic pause_req bits on struct pane_actor. */
#define PAUSE_ACQUIRE_MAIN	(1U << 0)
#define PAUSE_SYNC_SNAP		(1U << 1)
#define PAUSE_SYNC_VIEWPORT	(1U << 2)
#define PAUSE_CMD		(1U << 3)
#define PAUSE_MAIN_URGENT	(PAUSE_ACQUIRE_MAIN | PAUSE_SYNC_SNAP | \
				 PAUSE_SYNC_VIEWPORT | PAUSE_CMD)

/* In-place exclusive actor commands (no PA_MAIN_OWNED screen transfer!). */
enum pane_cmd_type {
	PANE_CMD_CLEAR_HISTORY = 1,
	PANE_CMD_RESET,
	PANE_CMD_TRIM_HISTORY,
	PANE_CMD_SET_HLIMIT,
	PANE_CMD_SET_DEFAULT_CURSOR,
	PANE_CMD_RESIZE,
	PANE_CMD_COPY_PENDING,
	PANE_CMD_SNAP_ALT,
	PANE_CMD_FLUSH_RESIZE_SNAP,
};

struct pane_actor_cmd {
	enum pane_cmd_type	 type;
	u_int			 sx, sy, osx;
	u_int			 hlimit;
	int			 flag;
	int			 is_private;
	int			 cancel_resize;
	int			 ccolour;
	int			 cstyle;
	int			 mode;
	/* Outputs */
	struct screen		*snap;
	struct screen		*shell_snap;
	u_char			*pending_buf;
	size_t			 pending_len;
	u_int			 old_hsize, new_hsize;
	int			 had_alt;
	int			 done;
};

/* Viewport-only immutable render frame (never retains gd->rows!). */
struct pane_render_frame {
	u_int			 sx, sy, hlimit;
	int			 grid_flags;
	u_int			 cx, cy;
	u_int			 rupper, rlower;
	int			 mode;
	int			 cstyle, ccolour;
	u_int			 hsize_hint;
	int			 incremental;
	int			 from_sync;
	int			 scrolled;
	u_int			 scroll_rupper, scroll_rlower;
	u_int			 scroll_bg;
	u_int			 ndirty;
	struct pane_dirty_row	*dirty_rows;
	struct grid_line	*viewport;
	struct sized_text_store	*sized_text;
#ifdef ENABLE_IMAGES
	struct image_store	*images;
#endif
};

/* Standalone copy-mode async reflow job executed on Background Pool P4. */
struct pane_copy_job {
	struct pane_actor	*actor;
	struct screen		 screen;
	u_int			 sx, sy;
	u_int			 anchor_x, anchor_y;
	u_int			 mapped_x, mapped_y;
	u_int			 anchor_mx, anchor_my;
	u_int			 mapped_mx, mapped_my;
	int			 has_mark;
	uint64_t		 token;
	int			 cancel_req;
	int			 cancelled;
	struct pane_copy_job	*next;
	struct pane_copy_job	*actor_next;
};

struct pane_retired_grid {
	struct grid			*grid;
	struct pane_retired_grid	*next;
};

#ifdef ENABLE_IMAGES
struct pane_sixel_job {
	struct image			*im;
	struct pane_sixel_job		*next;
};
#endif

struct pane_actor_pub_meta {
	u_int		hsize;
	u_int		cx, cy;
	u_int		saved_cx, saved_cy;
	u_int		rupper, rlower;
	u_int		scroll_added, scroll_collected;
	int		mode;
	int		cstyle, ccolour;
	int		is_alt;
	uint64_t	bytes_received;
	uint64_t	scroll_generation;
	uint64_t	hist_seq;
	u_int		hist_lines;
	uint64_t	hist_cells;
	uint64_t	hist_extd;
};

struct pane_actor {
	/* Immutable / Main-setup fields. */
	struct window_pane		*wp;       /* Main ONLY; never deref on worker */
	int				 pty_fd;
	uint32_t			 preferred_worker;

	/* Atomic control & QoS flags. */
	uint32_t			 state;         /* enum pane_actor_state */
	uint32_t			 qos_tier;      /* enum pane_qos_tier */
	uint32_t			 pause_req;
	uint32_t			 pipe_out_gen;  /* 0=off, >0=active pipe-pane -O gen */
	uint32_t			 main_notified;
	int				 cancel_resize;
	int				 has_unread;    /* atomic */
	uint64_t			 deadline_ms;   /* Earliest ground/sync deadline */

	/* Worker-exclusive authoritative data plane (valid when state != PA_MAIN_OWNED). */
	struct screen			 live_screen;
	struct input_ctx		*ictx;
	uint64_t			 sync_deadline_ns;
	uint64_t			 last_activity_notify_ns;
	uint64_t			 last_frame_ns;
	u_char				*unread_buf;
	size_t				 unread_off, unread_len, unread_cap;
	uint32_t			 unread_pipe_gen;
	int				 eof_seen;      /* atomic */
	int				 io_errno;
	int				 sync_flushed;
	int				 from_sync_publish;
	int				 viewport_dirty;
	int				 force_full_frame; /* atomic */
	int				 last_pub_had_sized_text;
	u_int				 last_pub_sx, last_pub_sy;
	u_int				 last_pub_cx, last_pub_cy;
	u_int				 last_pub_rupper, last_pub_rlower;
	u_int				 last_pub_hsize;
	int				 last_pub_mode;
	int				 last_pub_cstyle, last_pub_ccolour;
	int				 last_pub_gflags;
#ifdef ENABLE_IMAGES
	int				 has_images;    /* atomic */
	uint64_t			 evict_epoch;   /* worker-side last pruned */
#endif

	/* Resize coordination. */
	struct event			 resize_timer;      /* Main only */
	int				 resize_timer_armed;/* Main only */
	int				 resize_requested;  /* Main only */
	int				 live_resize_pending; /* atomic */
	int				 resize_read_held;  /* atomic */
	int				 pty_resize_waiting; /* atomic + ctrl_mutex */
	int				 resize_completed;  /* atomic */
	uint64_t			 resize_gen;        /* ctrl_mutex */
	uint64_t			 completed_gen;     /* ctrl_mutex */
	u_int				 live_sx, live_sy;  /* Main cached size */
	u_int				 resize_target_sx, resize_target_sy;
	u_int				 completed_sx, completed_sy; /* ctrl_mutex */
	u_int				 copy_jobs_inflight; /* ctrl_mutex */
	uint64_t			 copy_latest_token; /* ctrl_mutex */
	int				 copy_rollback_needed; /* Main only */
	struct pane_copy_job		*copy_active;       /* ctrl_mutex */
	struct pane_copy_job		*copy_complete;     /* ctrl_mutex */
	u_int				 search_jobs_inflight; /* ctrl_mutex */
	uint64_t			 search_latest_token[2]; /* ctrl_mutex */
	struct pane_search_job		*search_active;     /* ctrl_mutex */
	struct pane_search_job		*search_complete[2]; /* ctrl_mutex */

	/* Main-side bookkeeping. */
	uint32_t			 last_qos_tier;
	uint64_t			 vis_epoch;
	uint64_t			 main_accounted_bytes;
	u_int				 shell_hsize;       /* Main only */
	int				 eof_delivered;
	int				 eof_notified;
	int				 epoll_registered;
	int				 has_active_deadline;
	int				 in_drain_se;       /* Main only */
	int				 bp_deferred;       /* epoll thread only */

	/* Cross-plane mailboxes. */
	struct pane_actor_config	 cfg;               /* ctrl_mutex */
	struct pane_actor_pub_meta	 pub_meta;          /* atomic loads/stores */
	struct pane_render_frame	*pending_frame;     /* atomic exchange */
	struct screen			*sync_snapshot;     /* ctrl_mutex */
	int				 sync_want_history; /* ctrl_mutex */
	int				 sync_private;      /* ctrl_mutex */
	int				 sync_ready;        /* ctrl_mutex */
	int				 sync_had_pending;  /* ctrl_mutex */
	struct pane_actor_cmd		*pending_cmd;       /* ctrl_mutex */

	pthread_mutex_t			 ctrl_mutex;
	pthread_cond_t			 ctrl_cond;

	struct pane_side_effect		*se_ring;
	u_int				 se_head, se_tail, se_cap;
	size_t				 se_payload_bytes;  /* ctrl_mutex */
	int				 se_parked;         /* atomic + ctrl_mutex */
	int				 alt_layout_waiting;/* atomic + ctrl_mutex */
	int				 activity_pending;  /* atomic */

	/* Intrusive queue links. */
	struct pane_actor		*rq_next;
	struct pane_actor		*reflow_next;
	struct pane_actor		*main_next;
	struct pane_actor		*epoll_next;        /* epoll thread only */
	struct pane_actor		*all_next;          /* Main only */
};

/* Epoll thread command channel (for race-free EPOLL_CTL_DEL before free). */
enum epoll_cmd_type {
	EPOLL_CMD_ADD = 1,
	EPOLL_CMD_DEL = 2,
};

struct epoll_cmd {
	enum epoll_cmd_type	 type;
	struct pane_actor	*actor;
	int			 done;
	int			 ret;
	int			 err;
	struct epoll_cmd	*next;
};

struct pane_vis_worker {
	u_int		 id;
	int		 started;
	pthread_t	 thread;
};

struct pane_bg_worker {
	u_int				 id;
	int				 started;
	int				 busy; /* atomic */
	pthread_t			 thread;
	pthread_mutex_t			 local_mutex;
	pthread_cond_t			 local_cond;
	struct pane_actor		*local_head, *local_tail;
	u_int				 local_count;
};

struct pane_actor_pool {
	int			 initialized;
	int			 started;
	int			 stopping;

	/* Configured limits. */
	u_int			 vis_max;
	u_int			 bg_max;
	u_int			 vis_live;     /* atomic */
	u_int			 bg_live;      /* atomic */
	u_int			 epoll_live;   /* atomic */
	int			 epoll_started; /* Main only */
	int			 epoll_failed; /* atomic */
	int			 poller_errno; /* atomic */
	u_int			 acquire_waiters; /* atomic */
	uint64_t		 urgent_epoch; /* atomic */
	u_int			 active_panes; /* Main only */
	u_int			 rr_assign;    /* Main only */

	/* Poller dispatcher thread (epoll / kqueue / poll). */
	struct os_poller	 poller;
	pthread_t		 epoll_thread;
	pthread_mutex_t		 epoll_cmd_mutex;
	pthread_cond_t		 epoll_cmd_cond;
	struct epoll_cmd	*epoll_cmd_head, *epoll_cmd_tail;
	struct pane_actor	*epoll_actors; /* poller thread private list */
	u_int			 active_deadlines; /* atomic */

	/* Visible fast-lane pool (P1 / P2 ONLY). */
	pthread_mutex_t		 vis_mutex;
	pthread_cond_t		 vis_cond;
	struct pane_actor	*vis_head[2], *vis_tail[2];
	u_int			 vis_p2_skip;  /* vis_mutex: P2 starvation guard */
	u_int			 vis_q_len;    /* atomic */
	struct pane_vis_worker	 vis[PANE_VIS_MAX];

	/* Background pool (P3 local RR + work-stealing + P4 reflow). */
	struct pane_bg_worker	 bg[PANE_BG_MAX];
	uint64_t		 steal_epoch;  /* atomic */
	pthread_mutex_t		 reflow_mutex;
	struct pane_actor	*reflow_head, *reflow_tail;
	struct pane_copy_job	*copy_head, *copy_tail;
	u_int			 copy_skip;    /* reflow_mutex: copy fairness guard */
	struct pane_search_job	*search_head, *search_tail;
	u_int			 search_streak; /* reflow_mutex: search fairness guard */
	struct pane_capture_job	*capture_head, *capture_tail; /* reflow_mutex */
#ifdef ENABLE_IMAGES
	struct pane_sixel_job	*sixel_head, *sixel_tail; /* reflow_mutex */
#endif
	struct pane_retired_grid *global_retired_grids;
	u_int			 reflow_running;
	u_int			 reflow_pending; /* atomic */

	/* Main notification channel (1 shared notify fd + 3 QoS drain buckets). */
	struct os_notify	 main_notify;
	struct event		 main_event;
	int			 main_event_added;
	pthread_mutex_t		 main_ready_mutex;
	struct pane_actor	*main_ready_head, *main_ready_tail;
	struct pane_capture_job	*capture_complete_head, *capture_complete_tail;
	u_int			 capture_active; /* Main only */
	struct pane_actor	*main_q_head[3], *main_q_tail[3];
	u_int			 main_skip[3]; /* Main only: P2/P3 starvation guard */
	int			 main_notified_efd; /* atomic */
#ifdef ENABLE_IMAGES
	int			 image_evict_pending; /* atomic */
#endif

	/* Main-only actor registry & visibility epoch. */
	struct pane_actor	*all_actors;
	uint64_t		 vis_epoch;
};

static struct pane_actor_pool pool;

static void	 pane_actor_main_drain_cb(int, short, void *);
static void	 pane_actor_resize_timer_cb(int, short, void *);
static void	 pane_actor_apply_frame(struct window_pane *,
		     struct pane_render_frame *);
static void	 pane_actor_frame_free(struct pane_render_frame *);
static void	 pane_actor_screen_free_partial(struct screen *);
static void	 pane_actor_enqueue(struct pane_actor *, int);
static void	 pane_actor_notify_main(struct pane_actor *);
static void	 pane_actor_publish_frame(struct pane_actor *);
static void	 pane_actor_wake_epoll(void);
static int	 pane_actor_handover_to_pool(struct window_pane *);
static int	 pane_actor_eligible_for_pool(struct window_pane *);
static void	 pane_actor_sync_screen(struct window_pane *, int);
static void	 pane_actor_stop_to_main(struct window_pane *, int, int);

static inline uint64_t
mono_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return (0);
	return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
}

static inline uint64_t
mono_ms(void)
{
	return (mono_ns() / 1000000ULL);
}

static int
pane_actor_spawn_thread(pthread_t *tid, void *(*fn)(void *), void *arg)
{
	sigset_t	sset, oldsset;
	int		rc;

	sigfillset(&sset);
	pthread_sigmask(SIG_BLOCK, &sset, &oldsset);
	rc = pthread_create(tid, NULL, fn, arg);
	pthread_sigmask(SIG_SETMASK, &oldsset, NULL);
	return (rc);
}

static void
pane_actor_wake_epoll(void)
{
	os_poller_wake(&pool.poller);
}

static void
pane_actor_wake_bg(u_int idx)
{
	struct pane_bg_worker *bw = &pool.bg[idx];

	pthread_mutex_lock(&bw->local_mutex);
	pthread_cond_signal(&bw->local_cond);
	pthread_mutex_unlock(&bw->local_mutex);
}

static void
pane_actor_wake_any_bg(void)
{
	u_int i, live = __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE);

	for (i = 0; i < live; i++)
		pane_actor_wake_bg(i);
}

static void
pane_actor_rearm_epoll(struct pane_actor *actor)
{
	if (actor->pty_fd < 0 ||
	    __atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&actor->alt_layout_waiting, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&actor->pty_resize_waiting, __ATOMIC_ACQUIRE))
		return;
	(void)os_poller_rearm_oneshot(&pool.poller, actor->pty_fd, actor);
}

/*
 * Push a side effect into actor->se_ring (never drops; bounded by high/low
 * watermarks that park the actor until Main drains). Returns 1 when high
 * watermark is reached so input_parse yields cleanly to Main, 0 otherwise.
 */
int
pane_actor_push_se(struct pane_actor *actor, enum pane_side_effect_type type,
    uint32_t flags, int status, time_t ts, const void *data, size_t len)
{
	struct pane_side_effect	*se;
	u_int			 next_head, used;
	size_t			 pbytes;

	pthread_mutex_lock(&actor->ctrl_mutex);
	next_head = (actor->se_head + 1) & (actor->se_cap - 1);
	if (next_head == actor->se_tail) {
		u_int new_cap = actor->se_cap * 2;
		struct pane_side_effect *nring = xcalloc(new_cap, sizeof *nring);
		u_int i = 0, idx = actor->se_tail;

		while (idx != actor->se_head) {
			nring[i++] = actor->se_ring[idx];
			idx = (idx + 1) & (actor->se_cap - 1);
		}
		free(actor->se_ring);
		actor->se_ring = nring;
		actor->se_tail = 0;
		actor->se_head = i;
		actor->se_cap = new_cap;
		next_head = (actor->se_head + 1) & (actor->se_cap - 1);
	}
	se = &actor->se_ring[actor->se_head];
	se->type = type;
	se->flags = flags;
	se->status = status;
	se->ts = ts;
	se->len = len;
	se->payload = NULL;
	if (len != 0 && data != NULL) {
		if (len < sizeof se->inline_buf) {
			memcpy(se->inline_buf, data, len);
			se->inline_buf[len] = '\0';
		} else {
			se->payload = xmalloc(len + 1);
			memcpy(se->payload, data, len);
			se->payload[len] = '\0';
			actor->se_payload_bytes += len + 1;
		}
	} else
		se->inline_buf[0] = '\0';
	actor->se_head = next_head;
	used = (actor->se_head - actor->se_tail) & (actor->se_cap - 1);
	pbytes = actor->se_payload_bytes;
	pthread_mutex_unlock(&actor->ctrl_mutex);
	return ((used >= PANE_SE_HIGH_ITEMS || pbytes >= PANE_SE_HIGH_BYTES) ?
	    1 : 0);
}

static void
pane_actor_se_free_fields(struct pane_side_effect *se)
{
	free(se->payload);
	se->payload = NULL;
	se->len = 0;
}

static int
pane_actor_pop_se(struct pane_actor *actor, struct pane_side_effect *out)
{
	pthread_mutex_lock(&actor->ctrl_mutex);
	if (actor->se_head == actor->se_tail) {
		pthread_mutex_unlock(&actor->ctrl_mutex);
		return (0);
	}
	*out = actor->se_ring[actor->se_tail];
	if (out->payload != NULL) {
		size_t alloc_bytes = out->len + 1;
		if (actor->se_payload_bytes >= alloc_bytes)
			actor->se_payload_bytes -= alloc_bytes;
		else
			actor->se_payload_bytes = 0;
	}
	actor->se_ring[actor->se_tail].payload = NULL;
	actor->se_tail = (actor->se_tail + 1) & (actor->se_cap - 1);
	pthread_mutex_unlock(&actor->ctrl_mutex);
	return (1);
}

static int
pane_actor_has_se(struct pane_actor *actor)
{
	int has;

	pthread_mutex_lock(&actor->ctrl_mutex);
	has = (actor->se_head != actor->se_tail);
	pthread_mutex_unlock(&actor->ctrl_mutex);
	return (has);
}

void
pane_actor_get_config(struct pane_actor *actor, struct pane_actor_config *out)
{
	pthread_mutex_lock(&actor->ctrl_mutex);
	*out = actor->cfg;
	pthread_mutex_unlock(&actor->ctrl_mutex);
}

void
pane_actor_note_sync_mode(struct pane_actor *actor, int on)
{
	if (on) {
		actor->sync_deadline_ns = mono_ns() + 1000000000ULL;
		actor->sync_flushed = 0;
	} else {
		actor->sync_deadline_ns = 0;
		if (__atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE) <=
		    PANE_QOS_VISIBLE) {
			/*
			 * Publish the completed synchronized viewport right now
			 * so a subsequent BSU in the same read cannot suppress
			 * or overwrite this completed frame.
			 */
			actor->viewport_dirty = 0;
			actor->sync_flushed = 0;
			actor->last_frame_ns = mono_ns();
			actor->from_sync_publish = 1;
			pane_actor_publish_frame(actor);
			actor->from_sync_publish = 0;
		} else {
			actor->sync_flushed = 1;
		}
	}
}

void
pane_actor_mark_full_redraw(struct pane_actor *actor)
{
	__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
	actor->viewport_dirty = 1;
}

void
pane_actor_note_alt_transition(struct pane_actor *actor, int enter,
    int wait_layout)
{
	__atomic_store_n(&actor->pub_meta.is_alt, enter ? 1 : 0,
	    __ATOMIC_RELEASE);
	__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
	actor->viewport_dirty = 1;
	if (wait_layout)
		__atomic_store_n(&actor->alt_layout_waiting, 1,
		    __ATOMIC_RELEASE);
}

/*
 * Defer a heavy (>= 4096-row) alt-screen exit width reflow from a Visible-pool
 * worker to the Background-pool P4 live-reflow path so sibling visible panes
 * are never stalled behind a multi-ten-millisecond grid_reflow().
 */
int
pane_actor_defer_alt_reflow(struct pane_actor *actor, u_int sx, u_int sy)
{
	if (actor == NULL || !pool.started ||
	    __atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0)
		return (0);

	pthread_mutex_lock(&actor->ctrl_mutex);
	if (!__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		actor->resize_target_sx = sx;
		actor->resize_target_sy = sy;
		actor->resize_gen++;
		__atomic_store_n(&actor->cancel_resize, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&actor->live_resize_pending, 1,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->resize_read_held, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);
	return (1);
}

#ifdef ENABLE_IMAGES
/*
 * Offload large Sixel wire pre-encoding from a Visible-pool worker onto the
 * Background-pool P4 queue (lowest P4 priority) to protect V-pool QoS.
 */
int
pane_actor_submit_sixel_preencode(struct image *im)
{
	struct pane_sixel_job	*job;

	if (im == NULL || !pool.started ||
	    __atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0)
		return (0);

	image_ref(im);
	job = xcalloc(1, sizeof *job);
	job->im = im;

	pthread_mutex_lock(&pool.reflow_mutex);
	if (pool.sixel_tail != NULL)
		pool.sixel_tail->next = job;
	else
		pool.sixel_head = job;
	pool.sixel_tail = job;
	__atomic_add_fetch(&pool.reflow_pending, 1, __ATOMIC_RELEASE);
	__atomic_add_fetch(&pool.urgent_epoch, 1, __ATOMIC_ACQ_REL);
	pthread_mutex_unlock(&pool.reflow_mutex);
	pane_actor_wake_any_bg();
	return (1);
}
#endif

static void
pane_actor_update_deadline(struct pane_actor *actor)
{
	uint64_t	g_ms = 0, s_ms = 0, best = 0;
	int		had, has;

	if (actor->ictx != NULL && input_actor_ground_deadline(actor->ictx) != 0)
		g_ms = input_actor_ground_deadline(actor->ictx);
	if (actor->sync_deadline_ns != 0)
		s_ms = (actor->sync_deadline_ns + 999999ULL) / 1000000ULL;
	if (g_ms != 0 && (best == 0 || g_ms < best))
		best = g_ms;
	if (s_ms != 0 && (best == 0 || s_ms < best))
		best = s_ms;

	__atomic_store_n(&actor->deadline_ms, best, __ATOMIC_RELEASE);
	had = actor->has_active_deadline;
	has = (best != 0);
	if (had != has) {
		actor->has_active_deadline = has;
		if (has) {
			if (__atomic_fetch_add(&pool.active_deadlines, 1,
			    __ATOMIC_ACQ_REL) == 0)
				pane_actor_wake_epoll();
		} else {
			__atomic_sub_fetch(&pool.active_deadlines, 1,
			    __ATOMIC_ACQ_REL);
		}
	}
}

/* Queue actor onto Main drain list and poke shared main_efd once. */
static void
pane_actor_notify_main(struct pane_actor *actor)
{
	if (__atomic_exchange_n(&actor->main_notified, 1,
	    __ATOMIC_ACQ_REL) != 0)
		return;

	pthread_mutex_lock(&pool.main_ready_mutex);
	actor->main_next = NULL;
	if (pool.main_ready_tail != NULL)
		pool.main_ready_tail->main_next = actor;
	else
		pool.main_ready_head = actor;
	pool.main_ready_tail = actor;
	pthread_mutex_unlock(&pool.main_ready_mutex);

	if (__atomic_exchange_n(&pool.main_notified_efd, 1,
	    __ATOMIC_ACQ_REL) == 0)
		os_notify_poke(&pool.main_notify);
}

/* Free a viewport-only render frame (callable from either Main or Worker). */
static void
pane_actor_frame_free(struct pane_render_frame *f)
{
	u_int y, n;

	if (f == NULL)
		return;
	if (f->viewport != NULL) {
		n = f->incremental ? f->ndirty : f->sy;
		for (y = 0; y < n; y++) {
			xpool_release(f->viewport[y].celldata);
			xpool_release(f->viewport[y].extddata);
		}
		free(f->viewport);
	}
	free(f->dirty_rows);
	if (f->sized_text != NULL) {
		struct grid tmp;

		memset(&tmp, 0, sizeof tmp);
		tmp.sized_text = f->sized_text;
		text_sizing_free(&tmp);
	}
#ifdef ENABLE_IMAGES
	if (f->images != NULL) {
		struct grid tmp;

		memset(&tmp, 0, sizeof tmp);
		tmp.images = f->images;
		image_grid_free(&tmp);
	}
#endif
	free(f);
}

static void
pane_actor_record_last_pub(struct pane_actor *actor, int has_sized_text)
{
	struct screen	*s = &actor->live_screen;
	struct grid	*gd = s->grid;

	actor->last_pub_sx = gd->sx;
	actor->last_pub_sy = gd->sy;
	actor->last_pub_cx = s->cx;
	actor->last_pub_cy = s->cy;
	actor->last_pub_rupper = s->rupper;
	actor->last_pub_rlower = s->rlower;
	actor->last_pub_hsize = gd->hsize;
	actor->last_pub_mode = s->mode;
	actor->last_pub_cstyle = s->cstyle;
	actor->last_pub_ccolour = s->ccolour;
	actor->last_pub_gflags = gd->flags;
	actor->last_pub_had_sized_text = has_sized_text;
}

static int
pane_actor_has_visual_change(const struct pane_actor *actor)
{
	const struct screen	*s = &actor->live_screen;
	const struct grid	*gd = s->grid;
	const struct grid_dirty	*dirty = gd->dirty;
	int			 has_sized;

	if (dirty == NULL || dirty->full || dirty->images_dirty ||
	    dirty->dirty_count != 0 || dirty->scrolled != 0)
		return (1);
	has_sized = (gd->sized_text != NULL &&
	    text_sizing_visible((struct grid *)gd));
	if (s->cx != actor->last_pub_cx || s->cy != actor->last_pub_cy ||
	    s->rupper != actor->last_pub_rupper ||
	    s->rlower != actor->last_pub_rlower ||
	    gd->hsize != actor->last_pub_hsize ||
	    s->mode != actor->last_pub_mode ||
	    (int)s->cstyle != actor->last_pub_cstyle ||
	    s->ccolour != actor->last_pub_ccolour ||
	    gd->flags != actor->last_pub_gflags ||
	    gd->sx != actor->last_pub_sx || gd->sy != actor->last_pub_sy ||
	    has_sized != actor->last_pub_had_sized_text)
		return (1);
	return (0);
}

/* Build a Viewport-Only immutable render frame (incremental when eligible). */
static struct pane_render_frame *
pane_actor_build_frame(struct pane_actor *actor, int had_old, int from_sync)
{
	struct screen			*s = &actor->live_screen;
	struct grid			*gd = s->grid;
	struct grid_dirty		*dirty = gd->dirty;
	struct pane_render_frame	*f;
	u_int				 y, idx, ndirty = 0;
	int				 scrolled = 0;
	int				 force_full, has_sized, can_inc;

	force_full = __atomic_exchange_n(&actor->force_full_frame, 0,
	    __ATOMIC_ACQ_REL);
	has_sized = (gd->sized_text != NULL && text_sizing_visible(gd));

	/*
	 * Skip publishing a completely empty no-op frame (e.g. OSC 2 title
	 * alone, even when SIXEL/Kitty images are present on screen!).
	 */
	if (!had_old && !force_full && !pane_actor_has_visual_change(actor))
		return (NULL);

	can_inc = (!force_full && dirty != NULL && !dirty->full &&
	    !dirty->images_dirty &&
	    dirty->dirty_count <= GRID_DIRTY_ROW_LIMIT(gd->sy) &&
	    dirty->sx == gd->sx && dirty->sy == gd->sy &&
	    gd->sx == actor->last_pub_sx && gd->sy == actor->last_pub_sy &&
	    !has_sized && !actor->last_pub_had_sized_text);

	if (can_inc) {
		scrolled = dirty->scrolled;
		for (y = 0; y < gd->sy; y++) {
			if (dirty->rows[y].x0 < dirty->rows[y].x1)
				ndirty++;
		}
		if (ndirty > GRID_DIRTY_ROW_LIMIT(gd->sy))
			can_inc = 0;
	}

	f = xcalloc(1, sizeof *f);
	f->sx = gd->sx;
	f->sy = gd->sy;
	f->hlimit = gd->hlimit;
	f->grid_flags = gd->flags;
	f->cx = s->cx;
	f->cy = s->cy;
	f->rupper = s->rupper;
	f->rlower = s->rlower;
	f->mode = s->mode;
	f->cstyle = s->cstyle;
	f->ccolour = s->ccolour;
	f->hsize_hint = gd->hsize;
	f->from_sync = from_sync;

	if (can_inc) {
		f->incremental = 1;
		f->scrolled = scrolled;
		f->scroll_rupper = dirty->scroll_rupper;
		f->scroll_rlower = dirty->scroll_rlower;
		f->scroll_bg = dirty->scroll_bg;
		f->ndirty = ndirty;
		if (ndirty != 0) {
			f->dirty_rows = xcalloc(ndirty, sizeof *f->dirty_rows);
			f->viewport = xcalloc(ndirty, sizeof *f->viewport);
			idx = 0;
			for (y = 0; y < gd->sy && idx < ndirty; y++) {
				struct grid_dirty_span *sp = &dirty->rows[y];

				if (sp->x0 >= sp->x1)
					continue;
				f->dirty_rows[idx].y = y;
				f->dirty_rows[idx].x0 = sp->x0;
				f->dirty_rows[idx].x1 = sp->x1;
				grid_share_line(&f->viewport[idx],
				    &gd->viewport[y]);
				idx++;
			}
		}
		grid_dirty_reset(gd);
		pane_actor_record_last_pub(actor, 0);
		return (f);
	}

	f->viewport = xcalloc(gd->sy, sizeof *f->viewport);
	grid_share_viewport(f->viewport, gd->viewport, gd->sy);

	/* Only copy OSC 66 spans if actually present in the visible viewport. */
	if (gd->sized_text != NULL && text_sizing_visible(gd)) {
		struct grid tmp;

		memset(&tmp, 0, sizeof tmp);
		tmp.sx = gd->sx;
		tmp.sy = gd->sy;
		tmp.viewport = f->viewport;
		text_sizing_copy(&tmp, 0, gd, gd->hsize, gd->sy);
		f->sized_text = tmp.sized_text;
	}
#ifdef ENABLE_IMAGES
	/* Only copy image placements if actually present in the visible viewport. */
	if (gd->images != NULL && image_grid_visible(gd)) {
		struct grid tmp;

		memset(&tmp, 0, sizeof tmp);
		tmp.sx = gd->sx;
		tmp.sy = gd->sy;
		image_grid_duplicate_lines(&tmp, 0, gd, gd->hsize, gd->sy);
		f->images = tmp.images;
	}
#endif
	if (__atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE) <=
	    PANE_QOS_VISIBLE) {
		grid_dirty_enable(gd);
		grid_dirty_reset(gd);
	}
	pane_actor_record_last_pub(actor, has_sized);
	return (f);
}

static void
pane_actor_publish_frame(struct pane_actor *actor)
{
	struct pane_render_frame	*f, *old;
	struct grid			*gd = actor->live_screen.grid;
	int				 had_old = 0;
	int				 from_sync = actor->from_sync_publish;

	/*
	 * Pull any unconsumed prior frame FIRST and merge its scroll + dirty
	 * spans into gd->dirty so frame coalescing never drops a dirty cell!
	 */
	old = __atomic_exchange_n(&actor->pending_frame, NULL, __ATOMIC_ACQ_REL);
	if (old != NULL) {
		had_old = 1;
		from_sync |= old->from_sync;
		if (gd->dirty != NULL) {
			if (!old->incremental || old->sx != gd->sx ||
			    old->sy != gd->sy || gd->dirty->full ||
			    gd->dirty->images_dirty) {
				grid_dirty_mark_full(gd);
			} else {
				int s1 = old->scrolled;
				int s2 = gd->dirty->scrolled;
				int incompat = 0;
				u_int rupper = 0, rlower = 0;

				if (s1 != 0 && s2 != 0) {
					if (old->scroll_rupper !=
					    gd->dirty->scroll_rupper ||
					    old->scroll_rlower !=
					    gd->dirty->scroll_rlower ||
					    old->scroll_bg !=
					    gd->dirty->scroll_bg ||
					    (s1 > 0) != (s2 > 0))
						incompat = 1;
					else {
						u_int ry = old->scroll_rlower -
						    old->scroll_rupper + 1;
						u_int tot = (u_int)((s1 > 0 ?
						    s1 : -s1) +
						    (s2 > 0 ? s2 : -s2));
						if (tot >= ry)
							incompat = 1;
						rupper = old->scroll_rupper;
						rlower = old->scroll_rlower;
					}
				} else if (s1 != 0) {
					rupper = old->scroll_rupper;
					rlower = old->scroll_rlower;
					gd->dirty->scroll_rupper = rupper;
					gd->dirty->scroll_rlower = rlower;
					gd->dirty->scroll_bg = old->scroll_bg;
				} else if (s2 != 0) {
					rupper = gd->dirty->scroll_rupper;
					rlower = gd->dirty->scroll_rlower;
				}

				if (incompat) {
					grid_dirty_mark_full(gd);
				} else {
					u_int i;

					gd->dirty->scrolled = s1 + s2;
					for (i = 0; i < old->ndirty; i++) {
						u_int ry = old->dirty_rows[i].y;

						if (s2 != 0 && ry >= rupper &&
						    ry <= rlower) {
							if (s2 > 0) {
								if (ry < rupper +
								    (u_int)s2)
									continue;
								ry -= (u_int)s2;
							} else {
								u_int dn =
								    (u_int)(-s2);
								if (ry + dn >
								    rlower)
									continue;
								ry += dn;
							}
						}
						grid_dirty_mark_vp(gd, ry,
						    old->dirty_rows[i].x0,
						    old->dirty_rows[i].x1);
					}
				}
			}
		}
		pane_actor_frame_free(old);
	}

	f = pane_actor_build_frame(actor, had_old, from_sync);
	if (f == NULL)
		return;
	old = __atomic_exchange_n(&actor->pending_frame, f, __ATOMIC_ACQ_REL);
	if (old != NULL)
		pane_actor_frame_free(old);
	pane_actor_notify_main(actor);
}

/* Build a full COW screen snapshot (retaining gd->rows, KEEPING row_tail!). */
static struct screen *
pane_actor_build_screen_snapshot(struct screen *src, int want_history)
{
	struct screen	*dst;
	size_t		 tabs_size;

	dst = xcalloc(1, sizeof *dst);
	dst->cx = src->cx;
	dst->cy = src->cy;
	dst->cstyle = src->cstyle;
	dst->default_cstyle = src->default_cstyle;
	dst->ccolour = src->ccolour;
	dst->default_ccolour = src->default_ccolour;
	dst->rupper = src->rupper;
	dst->rlower = src->rlower;
	dst->mode = src->mode;
	dst->default_mode = src->default_mode;

	if (want_history) {
		dst->grid = grid_create(0, 0, src->grid->hlimit);
		grid_share_lines(dst->grid, src->grid);
		dst->grid->flags = src->grid->flags;
		dst->grid->scroll_generation = src->grid->scroll_generation;
		dst->grid->scroll_added = src->grid->scroll_added;
		dst->grid->scroll_collected = src->grid->scroll_collected;
	} else {
		dst->grid = grid_create(src->grid->sx, src->grid->sy,
		    src->grid->hlimit);
		dst->grid->flags = src->grid->flags;
		grid_share_viewport(dst->grid->viewport, src->grid->viewport,
		    src->grid->sy);
		if (src->grid->sized_text != NULL &&
		    text_sizing_visible(src->grid))
			text_sizing_copy(dst->grid, 0, src->grid,
			    src->grid->hsize, src->grid->sy);
#ifdef ENABLE_IMAGES
		if (src->grid->images != NULL && image_grid_visible(src->grid))
			image_grid_duplicate_lines(dst->grid, 0, src->grid,
			    src->grid->hsize, src->grid->sy);
#endif
	}
	dst->hyperlinks = hyperlinks_copy(src->hyperlinks);
	if (src->tabs != NULL) {
		tabs_size = bitstr_size(screen_size_x(src)) * sizeof *src->tabs;
		dst->tabs = xmalloc(tabs_size);
		memcpy(dst->tabs, src->tabs, tabs_size);
	}
	return (dst);
}

static struct screen *
pane_actor_build_full_snapshot(struct pane_actor *actor, int want_history)
{
	return (pane_actor_build_screen_snapshot(&actor->live_screen,
	    want_history));
}

static void
pane_actor_screen_free_partial(struct screen *s)
{
	if (s == NULL)
		return;
	if (s->grid != NULL)
		grid_destroy(s->grid);
	if (s->saved_grid != NULL)
		grid_destroy(s->saved_grid);
	if (s->hyperlinks != NULL)
		hyperlinks_free(s->hyperlinks);
	free(s->tabs);
	free(s);
}

static void
pane_actor_update_pub_meta(struct pane_actor *actor, uint64_t bytes_delta)
{
	struct screen	*s = &actor->live_screen;
	uint64_t	 cells, extd, seq;
	u_int		 lines;

	grid_byte_stats(s->grid, &lines, &cells, &extd);
	seq = __atomic_load_n(&actor->pub_meta.hist_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.hist_seq, seq + 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&actor->pub_meta.hist_lines, lines, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pub_meta.hist_cells, cells, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pub_meta.hist_extd, extd, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pub_meta.hist_seq, seq + 2, __ATOMIC_RELEASE);

	__atomic_store_n(&actor->pub_meta.hsize, s->grid->hsize,
	    __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pub_meta.cx, s->cx, __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.cy, s->cy, __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.saved_cx, s->saved_cx,
	    __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.saved_cy, s->saved_cy,
	    __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.rupper, s->rupper, __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.rlower, s->rlower, __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.scroll_added, s->grid->scroll_added,
	    __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.scroll_collected,
	    s->grid->scroll_collected, __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.mode, s->mode, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pub_meta.cstyle, s->cstyle, __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.ccolour, s->ccolour, __ATOMIC_RELAXED);
	__atomic_store_n(&actor->pub_meta.is_alt, s->saved_grid != NULL ? 1 : 0,
	    __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pub_meta.scroll_generation,
	    s->grid->scroll_generation, __ATOMIC_RELAXED);
	if (bytes_delta != 0)
		__atomic_add_fetch(&actor->pub_meta.bytes_received, bytes_delta,
		    __ATOMIC_RELEASE);
}

static void
pane_actor_save_unread(struct pane_actor *actor, const u_char *buf, size_t len)
{
	if (len == 0)
		return;
	if (actor->unread_cap < len) {
		free(actor->unread_buf);
		actor->unread_buf = xmalloc(len);
		actor->unread_cap = len;
	}
	memcpy(actor->unread_buf, buf, len);
	actor->unread_off = 0;
	actor->unread_len = len;
	actor->unread_pipe_gen = __atomic_load_n(&actor->pipe_out_gen,
	    __ATOMIC_ACQUIRE);
	__atomic_store_n(&actor->has_unread, 1, __ATOMIC_RELEASE);
}

void
pane_actor_retire_grid(struct grid *gd)
{
	struct pane_retired_grid *node;

	if (gd == NULL)
		return;
	if (gd->hsize < 4096 || !pool.started ||
	    __atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0) {
		grid_destroy(gd);
		return;
	}
	node = xmalloc(sizeof *node);
	node->grid = gd;
	pthread_mutex_lock(&pool.reflow_mutex);
	node->next = pool.global_retired_grids;
	pool.global_retired_grids = node;
	__atomic_add_fetch(&pool.reflow_pending, 1, __ATOMIC_RELEASE);
	__atomic_add_fetch(&pool.urgent_epoch, 1, __ATOMIC_ACQ_REL);
	pthread_mutex_unlock(&pool.reflow_mutex);
	pane_actor_wake_any_bg();
}

static void
pane_actor_drain_retired_list(struct pane_retired_grid **head,
    int check_preempt)
{
	struct pane_retired_grid *node;

	while ((node = *head) != NULL) {
		*head = node->next;
		grid_destroy(node->grid);
		free(node);
		while (grid_rows_reclaim(64)) {
			if (check_preempt &&
			    __atomic_load_n(&pool.vis_q_len,
			    __ATOMIC_RELAXED) != 0)
				return;
		}
	}
}

/*
 * Build a snapshot while holding exclusive ownership of actor.
 * When is_private is set (read-only capture-pane), leave pending_frame,
 * viewport_dirty, and gd->dirty untouched so display state and in-flight
 * synchronized updates are completely unaffected.
 */
static struct screen *
pane_actor_take_sync_snapshot(struct pane_actor *actor, int want_hist,
    int is_private, int *had_pending_out)
{
	struct pane_render_frame	*old;
	struct grid			*gd = actor->live_screen.grid;
	struct screen			*snap;

	if (is_private) {
		if (had_pending_out != NULL)
			*had_pending_out = 0;
		return (pane_actor_build_full_snapshot(actor, want_hist));
	}

	if (actor->live_screen.mode & MODE_SYNC) {
		if (had_pending_out != NULL)
			*had_pending_out = 0;
		__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
		grid_dirty_mark_full(gd);
		return (pane_actor_build_full_snapshot(actor, want_hist));
	}

	old = __atomic_exchange_n(&actor->pending_frame, NULL, __ATOMIC_ACQ_REL);
	if (had_pending_out != NULL)
		*had_pending_out = (old != NULL || actor->viewport_dirty ||
		    actor->sync_flushed);
	pane_actor_frame_free(old);
	actor->viewport_dirty = 0;

	snap = pane_actor_build_full_snapshot(actor, want_hist);

	if (want_hist) {
		/*
		 * Full-history snapshot installs gd->rows != NULL on wp->base;
		 * force the next rendered frame to be full so Main cleanly
		 * releases the temporary COW history snapshot.
		 */
		__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
		grid_dirty_mark_full(gd);
	} else if (__atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE) <=
	    PANE_QOS_VISIBLE) {
		int has_sized = (gd->sized_text != NULL &&
		    text_sizing_visible(gd));

		__atomic_store_n(&actor->force_full_frame, 0, __ATOMIC_RELEASE);
		grid_dirty_enable(gd);
		grid_dirty_reset(gd);
		pane_actor_record_last_pub(actor, has_sized);
	}
	return (snap);
}

/* Execute an in-place exclusive command on actor->live_screen (never deref wp!). */
static void
pane_actor_run_cmd_body(struct pane_actor *actor, struct pane_actor_cmd *cmd)
{
	struct screen	*s = &actor->live_screen;
	struct grid	*gd = s->grid;
	int		 did_resize = 0;

	switch (cmd->type) {
	case PANE_CMD_CLEAR_HISTORY:
		grid_clear_history(gd);
		if (cmd->sx != 0 && cmd->sy != 0 &&
		    (gd->sx != cmd->sx || gd->sy != cmd->sy)) {
			if (s->mode & MODE_SYNC) {
				s->mode &= ~MODE_SYNC;
				actor->sync_deadline_ns = 0;
			}
			screen_resize(s, cmd->sx, cmd->sy,
			    s->saved_grid == NULL);
#ifdef ENABLE_IMAGES
			image_grid_resize_width(s->grid, cmd->sx);
#endif
		}
		if (cmd->flag)
			screen_reset_hyperlinks(s);
		grid_dirty_mark_full(s->grid);
		__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
		pane_actor_update_pub_meta(actor, 0);
		pane_actor_update_deadline(actor);
		cmd->snap = pane_actor_take_sync_snapshot(actor, 0, 0, NULL);
		break;
	case PANE_CMD_RESET:
		if (cmd->sx != 0 && cmd->sy != 0 &&
		    (gd->sx != cmd->sx || gd->sy != cmd->sy)) {
			if (s->mode & MODE_SYNC) {
				s->mode &= ~MODE_SYNC;
				actor->sync_deadline_ns = 0;
			}
			screen_resize(s, cmd->sx, cmd->sy,
			    s->saved_grid == NULL);
#ifdef ENABLE_IMAGES
			image_grid_resize_width(s->grid, cmd->sx);
#endif
		}
		if (s->mode & MODE_SYNC) {
			s->mode &= ~MODE_SYNC;
			actor->sync_deadline_ns = 0;
		}
		input_actor_reset(actor->ictx, s, cmd->flag);
		grid_dirty_mark_full(s->grid);
		__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
		pane_actor_update_pub_meta(actor, 0);
		pane_actor_update_deadline(actor);
		cmd->snap = pane_actor_take_sync_snapshot(actor, 0, 0, NULL);
		break;
	case PANE_CMD_TRIM_HISTORY: {
		int adjust;

		if (cmd->sx != 0 && cmd->sy != 0 &&
		    (gd->sx != cmd->sx || gd->sy != cmd->sy)) {
			if (s->mode & MODE_SYNC) {
				s->mode &= ~MODE_SYNC;
				actor->sync_deadline_ns = 0;
			}
			screen_resize(s, cmd->sx, cmd->sy,
			    s->saved_grid == NULL);
#ifdef ENABLE_IMAGES
			image_grid_resize_width(s->grid, cmd->sx);
#endif
		}
		gd = s->grid;
		adjust = (int)screen_size_y(s) - 1 - (int)s->cy;
		if (adjust > (int)gd->hsize)
			adjust = gd->hsize;
		if (adjust > 0) {
			grid_remove_history(gd, adjust);
			s->cy += adjust;
		}
		grid_dirty_mark_full(s->grid);
		__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
		pane_actor_update_pub_meta(actor, 0);
		pane_actor_update_deadline(actor);
		cmd->snap = pane_actor_take_sync_snapshot(actor, 0, 0, NULL);
		break;
	}
	case PANE_CMD_SET_HLIMIT:
		cmd->old_hsize = gd->hsize;
		gd->hlimit = cmd->hlimit;
		grid_collect_history(gd, 1);
		cmd->new_hsize = gd->hsize;
		pane_actor_update_pub_meta(actor, 0);
		break;
	case PANE_CMD_SET_DEFAULT_CURSOR:
		s->default_ccolour = cmd->ccolour;
		s->default_cstyle = (enum screen_cursor_style)cmd->cstyle;
		s->default_mode = cmd->mode;
		break;
	case PANE_CMD_RESIZE:
		if (s->mode & MODE_SYNC) {
			s->mode &= ~MODE_SYNC;
			actor->sync_deadline_ns = 0;
		}
		screen_resize(s, cmd->sx, cmd->sy, s->saved_grid == NULL);
#ifdef ENABLE_IMAGES
		if (cmd->sx > cmd->osx)
			image_grid_resize_width(s->grid, cmd->sx);
#endif
		grid_dirty_mark_full(s->grid);
		__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
		pane_actor_update_pub_meta(actor, 0);
		pane_actor_update_deadline(actor);
		cmd->snap = pane_actor_take_sync_snapshot(actor, 0, 0, NULL);
		break;
	case PANE_CMD_COPY_PENDING: {
		struct evbuffer *evb = input_pending(actor->ictx);
		if (evb != NULL && EVBUFFER_LENGTH(evb) != 0) {
			cmd->pending_len = EVBUFFER_LENGTH(evb);
			cmd->pending_buf = xmalloc(cmd->pending_len);
			memcpy(cmd->pending_buf, EVBUFFER_DATA(evb),
			    cmd->pending_len);
		}
		break;
	}
	case PANE_CMD_SNAP_ALT:
		if (s->saved_grid != NULL) {
			struct screen *snap = xcalloc(1, sizeof *snap);

			snap->grid = grid_create(0, 0, s->saved_grid->hlimit);
			grid_share_lines(snap->grid, s->saved_grid);
			snap->grid->flags = s->saved_grid->flags;
			snap->hyperlinks = hyperlinks_copy(s->hyperlinks);
			cmd->snap = snap;
			cmd->had_alt = 1;
		} else {
			cmd->snap = NULL;
			cmd->had_alt = 0;
		}
		break;
	case PANE_CMD_FLUSH_RESIZE_SNAP:
		if (cmd->sx != 0 && cmd->sy != 0 &&
		    (gd->sx != cmd->sx || gd->sy != cmd->sy)) {
			if (s->mode & MODE_SYNC) {
				s->mode &= ~MODE_SYNC;
				actor->sync_deadline_ns = 0;
			}
			screen_resize(s, cmd->sx, cmd->sy,
			    s->saved_grid == NULL);
#ifdef ENABLE_IMAGES
			image_grid_resize_width(s->grid, cmd->sx);
#endif
			did_resize = 1;
			grid_dirty_mark_full(s->grid);
			__atomic_store_n(&actor->force_full_frame, 1,
			    __ATOMIC_RELEASE);
			pane_actor_update_pub_meta(actor, 0);
			pane_actor_update_deadline(actor);
		}
		cmd->snap = pane_actor_take_sync_snapshot(actor, cmd->flag,
		    cmd->is_private, NULL);
		if (did_resize && cmd->is_private)
			cmd->shell_snap = pane_actor_take_sync_snapshot(actor,
			    0, 0, NULL);
		break;
	}
}

/* Complete any pending PAUSE_CMD request on the worker holding PA_RUNNING. */
static void
pane_actor_service_cmd_req(struct pane_actor *actor)
{
	struct pane_actor_cmd *cmd;

	if (!(__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) & PAUSE_CMD))
		return;

	pthread_mutex_lock(&actor->ctrl_mutex);
	cmd = actor->pending_cmd;
	if (cmd == NULL || cmd->done) {
		__atomic_fetch_and(&actor->pause_req, ~PAUSE_CMD,
		    __ATOMIC_RELEASE);
		pthread_mutex_unlock(&actor->ctrl_mutex);
		return;
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);

	pane_actor_run_cmd_body(actor, cmd);

	pthread_mutex_lock(&actor->ctrl_mutex);
	if (cmd->cancel_resize) {
		__atomic_store_n(&actor->live_resize_pending, 0,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->resize_read_held, 0,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->pty_resize_waiting, 0,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->cancel_resize, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&actor->resize_completed, 0, __ATOMIC_RELEASE);
	}
	actor->pending_cmd = NULL;
	__atomic_fetch_and(&actor->pause_req, ~PAUSE_CMD, __ATOMIC_RELEASE);
	cmd->done = 1;
	pthread_cond_broadcast(&actor->ctrl_cond);
	pthread_mutex_unlock(&actor->ctrl_mutex);
}

/* Complete any pending SYNC_SNAP / SYNC_VIEWPORT barrier on the worker. */
static void
pane_actor_service_sync_req(struct pane_actor *actor)
{
	uint32_t	preq;
	struct screen	*snap;
	int		want_hist, is_private, had_pending = 0;

	preq = __atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE);
	if (!(preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT)))
		return;

	pthread_mutex_lock(&actor->ctrl_mutex);
	preq = __atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE);
	if (preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT)) {
		want_hist = actor->sync_want_history ||
		    (preq & PAUSE_SYNC_SNAP) != 0;
		is_private = actor->sync_private;
		if (want_hist &&
		    __atomic_load_n(&actor->live_resize_pending,
		    __ATOMIC_ACQUIRE)) {
			/* Defer full-history sync until P4 completes new width. */
			pthread_mutex_unlock(&actor->ctrl_mutex);
			return;
		}
		__atomic_fetch_and(&actor->pause_req,
		    ~(PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT), __ATOMIC_ACQ_REL);
		pthread_mutex_unlock(&actor->ctrl_mutex);

		snap = pane_actor_take_sync_snapshot(actor, want_hist,
		    is_private, &had_pending);

		pthread_mutex_lock(&actor->ctrl_mutex);
		pane_actor_screen_free_partial(actor->sync_snapshot);
		actor->sync_snapshot = snap;
		actor->sync_had_pending = had_pending;
		actor->sync_ready = 1;
		pthread_cond_broadcast(&actor->ctrl_cond);
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);
}

/*
 * Enqueue an actor that is ALREADY in state PA_QUEUED (caller performed CAS
 * PA_IDLE/PA_RUNNING -> PA_QUEUED).
 */
static void
pane_actor_enqueue(struct pane_actor *actor, int to_reflow)
{
	uint32_t tier;

	if (to_reflow) {
		pthread_mutex_lock(&pool.reflow_mutex);
		actor->reflow_next = NULL;
		if (pool.reflow_tail != NULL)
			pool.reflow_tail->reflow_next = actor;
		else
			pool.reflow_head = actor;
		pool.reflow_tail = actor;
		__atomic_add_fetch(&pool.reflow_pending, 1, __ATOMIC_RELEASE);
		if (__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) &
		    PAUSE_MAIN_URGENT)
			__atomic_add_fetch(&pool.urgent_epoch, 1,
			    __ATOMIC_SEQ_CST);
		pthread_mutex_unlock(&pool.reflow_mutex);
		pane_actor_wake_any_bg();
		return;
	}

	tier = __atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE);
	if (tier <= PANE_QOS_VISIBLE &&
	    __atomic_load_n(&pool.vis_live, __ATOMIC_ACQUIRE) != 0) {
		pthread_mutex_lock(&pool.vis_mutex);
		actor->rq_next = NULL;
		if (pool.vis_tail[tier] != NULL)
			pool.vis_tail[tier]->rq_next = actor;
		else
			pool.vis_head[tier] = actor;
		pool.vis_tail[tier] = actor;
		__atomic_add_fetch(&pool.vis_q_len, 1, __ATOMIC_RELEASE);
		pthread_cond_signal(&pool.vis_cond);
		pthread_mutex_unlock(&pool.vis_mutex);
		/* If visible queue exceeds dedicated V threads, wake a bg helper. */
		if (__atomic_load_n(&pool.vis_q_len, __ATOMIC_RELAXED) >
		    __atomic_load_n(&pool.vis_live, __ATOMIC_RELAXED)) {
			u_int bg_live = __atomic_load_n(&pool.bg_live,
			    __ATOMIC_ACQUIRE);
			if (bg_live != 0)
				pane_actor_wake_bg(actor->preferred_worker %
				    bg_live);
		}
		return;
	}

	/* Route to preferred background worker's local FIFO RR queue. */
	{
		u_int live = __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE);
		u_int slot;
		struct pane_bg_worker *bw;
		u_int qlen;

		if (live == 0)
			return;
		slot = actor->preferred_worker % live;
		bw = &pool.bg[slot];

		pthread_mutex_lock(&bw->local_mutex);
		actor->rq_next = NULL;
		if (bw->local_tail != NULL)
			bw->local_tail->rq_next = actor;
		else
			bw->local_head = actor;
		bw->local_tail = actor;
		qlen = __atomic_add_fetch(&bw->local_count, 1, __ATOMIC_RELEASE);
		pthread_cond_signal(&bw->local_cond);
		pthread_mutex_unlock(&bw->local_mutex);

		/* If preferred worker has backlog or is busy, nudge neighbor to steal. */
		if ((qlen > 1 || __atomic_load_n(&bw->busy, __ATOMIC_RELAXED)) &&
		    live > 1) {
			__atomic_add_fetch(&pool.steal_epoch, 1,
			    __ATOMIC_RELEASE);
			pane_actor_wake_bg((slot + 1) % live);
		}
	}
}

/*
 * Execute one bounded quantum for a PaneActor on a worker thread.
 * On entry: actor->state == PA_RUNNING (exclusive ownership).
 */
static void
pane_actor_run_quantum(struct pane_actor *actor, int is_vis_worker)
{
	u_char			 stack_buf[PANE_READ_CHUNK];
	uint32_t		 tier, preq;
	uint64_t		 t0, now, max_ns;
	size_t			 max_bytes, total_bytes = 0;
	int			 hit_eagain = 0, hit_alt_wait = 0, se_full = 0;

	pane_worker_time = time(NULL);

	/* Immediate handoff or exclusive command check before doing any I/O. */
	preq = __atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST);
	if (preq & PAUSE_ACQUIRE_MAIN) {
		pthread_mutex_lock(&actor->ctrl_mutex);
		__atomic_store_n(&actor->state, PA_MAIN_OWNED, __ATOMIC_SEQ_CST);
		pthread_cond_broadcast(&actor->ctrl_cond);
		pthread_mutex_unlock(&actor->ctrl_mutex);
		return;
	}
	if (preq & PAUSE_CMD)
		pane_actor_service_cmd_req(actor);

	/* If live async resize is pending, acknowledge read boundary & hand off to P4. */
	if (__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		pthread_mutex_lock(&actor->ctrl_mutex);
		if (__atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST) &
		    PAUSE_ACQUIRE_MAIN) {
			__atomic_store_n(&actor->live_resize_pending, 0,
			    __ATOMIC_RELEASE);
			__atomic_store_n(&actor->resize_read_held, 0,
			    __ATOMIC_RELEASE);
			__atomic_store_n(&actor->state, PA_MAIN_OWNED,
			    __ATOMIC_SEQ_CST);
			pthread_cond_broadcast(&actor->ctrl_cond);
		} else {
			if (__atomic_exchange_n(&actor->resize_read_held, 1,
			    __ATOMIC_ACQ_REL) == 0)
				pane_actor_notify_main(actor);
			__atomic_store_n(&actor->state, PA_QUEUED,
			    __ATOMIC_SEQ_CST);
			pane_actor_enqueue(actor, 1);
		}
		pthread_mutex_unlock(&actor->ctrl_mutex);
		return;
	}

	/* Service sync snapshot request if woken specifically for it. */
	if ((preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT)) &&
	    !__atomic_load_n(&actor->alt_layout_waiting, __ATOMIC_ACQUIRE))
		pane_actor_service_sync_req(actor);

	/* Check ground & BSU/ESU timeouts before reading. */
	now = mono_ns();
	if (actor->ictx != NULL)
		input_actor_check_ground_timeout(actor->ictx, now / 1000000ULL);
	if (actor->sync_deadline_ns != 0 && now >= actor->sync_deadline_ns) {
		actor->live_screen.mode &= ~MODE_SYNC;
		actor->sync_deadline_ns = 0;
		actor->sync_flushed = 1;
	}
#ifdef ENABLE_IMAGES
	{
		uint64_t ev_ep = image_get_evict_epoch();

		if (actor->evict_epoch != ev_ep) {
			actor->evict_epoch = ev_ep;
			if (image_grid_prune_evicted(actor->live_screen.grid))
				actor->viewport_dirty = 1;
			if (actor->live_screen.saved_grid != NULL)
				image_grid_prune_evicted(
				    actor->live_screen.saved_grid);
			input_prune_evicted_images(actor->ictx);
		}
	}
#endif

	tier = __atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE);
	if (tier <= PANE_QOS_VISIBLE) {
		if (actor->live_screen.grid->dirty == NULL)
			grid_dirty_enable(actor->live_screen.grid);
	} else {
		if (actor->live_screen.grid->dirty != NULL)
			grid_dirty_free(actor->live_screen.grid);
	}
	if (tier <= PANE_QOS_VISIBLE || is_vis_worker) {
		max_bytes = PANE_VIS_QUANTUM_BYTES;
		max_ns = PANE_VIS_QUANTUM_NS;
	} else {
		max_bytes = PANE_BG_QUANTUM_BYTES;
		max_ns = PANE_BG_QUANTUM_NS;
	}

	t0 = now;
	while (total_bytes < max_bytes) {
		const u_char	*buf;
		size_t		 len, used;
		int		 from_unread = 0;

		preq = __atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST);
		if (preq & (PAUSE_ACQUIRE_MAIN | PAUSE_CMD))
			break;
		if (__atomic_load_n(&actor->live_resize_pending,
		    __ATOMIC_ACQUIRE))
			break;
		if (__atomic_load_n(&actor->alt_layout_waiting,
		    __ATOMIC_ACQUIRE)) {
			/* Parked on alt-screen scrollbar layout sync. */
			hit_alt_wait = 1;
			break;
		}
		if (preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
			pane_actor_service_sync_req(actor);
		if (__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE)) {
			/* Parked on se_ring backpressure: allow timers/sync only. */
			se_full = 1;
			break;
		}

		if (__atomic_load_n(&actor->pty_resize_waiting,
		    __ATOMIC_ACQUIRE)) {
			/* Hold PTY reads until Main flushes TIOCSWINSZ. */
			hit_eagain = 1;
			break;
		}
		if (actor->unread_off < actor->unread_len) {
			buf = actor->unread_buf + actor->unread_off;
			len = actor->unread_len - actor->unread_off;
			from_unread = 1;
		} else if (__atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE)) {
			hit_eagain = 1;
			break;
		} else {
			ssize_t n;

			do
				n = read(actor->pty_fd, stack_buf,
				    sizeof stack_buf);
			while (n == -1 && errno == EINTR);
			if (n < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK) {
					hit_eagain = 1;
					break;
				}
				actor->io_errno = errno;
				__atomic_store_n(&actor->eof_seen, 1,
				    __ATOMIC_RELEASE);
				(void)pane_actor_push_se(actor, SE_EOF, 0,
				    errno, pane_worker_time, NULL, 0);
				pane_actor_notify_main(actor);
				hit_eagain = 1;
				break;
			}
			if (n == 0) {
				actor->io_errno = 0;
				__atomic_store_n(&actor->eof_seen, 1,
				    __ATOMIC_RELEASE);
				(void)pane_actor_push_se(actor, SE_EOF, 0, 0,
				    pane_worker_time, NULL, 0);
				pane_actor_notify_main(actor);
				hit_eagain = 1;
				break;
			}
			buf = stack_buf;
			len = (size_t)n;
		}

		used = input_actor_parse(actor->ictx, actor,
		    &actor->live_screen, buf, len);
		total_bytes += used;
		if (used != 0) {
			uint32_t pgen = __atomic_load_n(&actor->pipe_out_gen,
			    __ATOMIC_ACQUIRE);

			actor->viewport_dirty = 1;
			if (pgen != 0 && pane_actor_push_se(actor, SE_PIPE_DATA,
			    pgen, 0, pane_worker_time, buf, used))
				se_full = 1;
		}

		if (from_unread) {
			actor->unread_off += used;
			if (actor->unread_off == actor->unread_len) {
				actor->unread_off = actor->unread_len = 0;
				__atomic_store_n(&actor->has_unread, 0,
				    __ATOMIC_RELEASE);
			}
		} else if (used < len) {
			pane_actor_save_unread(actor, buf + used, len - used);
		}

		if (__atomic_load_n(&actor->alt_layout_waiting,
		    __ATOMIC_ACQUIRE)) {
			hit_alt_wait = 1;
			break;
		}
		if (se_full || input_actor_did_yield(actor->ictx) || used < len) {
			/* se_ring watermark hit: pause briefly for Main to drain. */
			se_full = 1;
			break;
		}

		now = mono_ns();
		if (now - t0 >= max_ns)
			break;
		/* Background worker yields promptly if visible queue needs help. */
		if (!is_vis_worker &&
		    __atomic_load_n(&pool.vis_q_len, __ATOMIC_RELAXED) >
		    __atomic_load_n(&pool.vis_live, __ATOMIC_RELAXED))
			break;
	}

	now = mono_ns();
#ifdef ENABLE_IMAGES
	__atomic_store_n(&actor->has_images,
	    (actor->live_screen.grid->images != NULL ||
	    (actor->live_screen.saved_grid != NULL &&
	    actor->live_screen.saved_grid->images != NULL) ||
	    input_has_kitty_images(actor->ictx)) ? 1 : 0, __ATOMIC_RELEASE);
#endif
	pane_actor_update_pub_meta(actor, total_bytes);
	pane_actor_update_deadline(actor);

	/* Service any exclusive command or sync snapshot that arrived during the quantum. */
	if (__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) & PAUSE_CMD)
		pane_actor_service_cmd_req(actor);
	if (!hit_alt_wait &&
	    !__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE) &&
	    (__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) &
	    (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT)))
		pane_actor_service_sync_req(actor);

	/* Coalesced activity notification: always notify on idle (hit_eagain) or throttle. */
	tier = __atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE);
	if (total_bytes != 0)
		__atomic_store_n(&actor->activity_pending, 1, __ATOMIC_RELEASE);
	if (__atomic_load_n(&actor->activity_pending, __ATOMIC_ACQUIRE) &&
	    (hit_eagain || actor->last_activity_notify_ns == 0 ||
	    now - actor->last_activity_notify_ns >= PANE_ACTIVITY_THROTTLE_NS)) {
		actor->last_activity_notify_ns = now;
		pane_actor_notify_main(actor);
	}

	if (hit_alt_wait ||
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		/*
		 * pane-scrollbars=on alt-screen layout sync or deferred
		 * M-pool width reflow pending: wait for resize/reflow before
		 * publishing the post-alt viewport frame.
		 */
		pane_actor_notify_main(actor);
	} else if (tier <= PANE_QOS_VISIBLE &&
	    (actor->viewport_dirty || actor->sync_flushed) &&
	    !(actor->live_screen.mode & MODE_SYNC)) {
		/*
		 * Publish immediately on burst end / ESU;
		 * cap continuous mid-flood publication at 250 Hz (4 ms) so
		 * Main redraw never churns thousands of discarded frames/sec.
		 */
		if (hit_eagain || actor->sync_flushed ||
		    actor->last_frame_ns == 0 ||
		    now - actor->last_frame_ns >= 4000000ULL) {
			int was_sync = actor->sync_flushed;

			actor->viewport_dirty = 0;
			actor->sync_flushed = 0;
			actor->last_frame_ns = now;
			actor->from_sync_publish = was_sync;
			pane_actor_publish_frame(actor);
			actor->from_sync_publish = 0;
		}
	} else if (pane_actor_has_se(actor)) {
		pane_actor_notify_main(actor);
	}

	/* Bounded amortized reclaim on this worker's TLS retired_rows. */
	{
		uint64_t retired = grid_rows_retired_count();
		u_int budget = retired >= PANE_RETIRED_SOFT ? 512 : 64;

		grid_rows_reclaim(budget);
		if (retired >= PANE_RETIRED_SOFT)
			xpool_worker_drain();
	}

	/* Apply hard-watermark reclaim before locking ctrl_mutex. */
	if (!hit_alt_wait && !se_full && !hit_eagain &&
	    !__atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE) &&
	    tier >= PANE_QOS_BACKGROUND &&
	    grid_rows_retired_count() >= PANE_RETIRED_HARD) {
		while (grid_rows_reclaim(256))
			;
		xpool_worker_drain();
	}

	/*
	 * Final state transition serialized under ctrl_mutex so Main's
	 * pane_actor_acquire_main() / pane_actor_destroy() can NEVER observe
	 * the released state and free(actor) while we still touch actor in
	 * notify_main / enqueue / rearm_epoll (strict Level 1 -> Level 2/3/4).
	 */
	pthread_mutex_lock(&actor->ctrl_mutex);
	preq = __atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST);
	if (preq & PAUSE_ACQUIRE_MAIN) {
		__atomic_store_n(&actor->state, PA_MAIN_OWNED,
		    __ATOMIC_SEQ_CST);
		pthread_cond_broadcast(&actor->ctrl_cond);
	} else if (hit_alt_wait &&
	    __atomic_load_n(&actor->alt_layout_waiting, __ATOMIC_ACQUIRE)) {
		if (__atomic_load_n(&actor->live_resize_pending,
		    __ATOMIC_ACQUIRE))
			__atomic_store_n(&actor->resize_read_held, 1,
			    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->state, PA_IDLE, __ATOMIC_SEQ_CST);
		if (preq & PAUSE_MAIN_URGENT)
			pthread_cond_broadcast(&actor->ctrl_cond);
		pane_actor_notify_main(actor);
	} else if (se_full) {
		u_int used = (actor->se_head - actor->se_tail) &
		    (actor->se_cap - 1);
		if (used >= PANE_SE_LOW_ITEMS ||
		    actor->se_payload_bytes >= PANE_SE_LOW_BYTES) {
			/*
			 * High se_ring watermark hit: park in PA_IDLE without
			 * rearming epoll until Main drains below low watermark.
			 * Acknowledge any dispatched resize read boundary too.
			 */
			if (__atomic_load_n(&actor->live_resize_pending,
			    __ATOMIC_ACQUIRE))
				__atomic_store_n(&actor->resize_read_held, 1,
				    __ATOMIC_RELEASE);
			__atomic_store_n(&actor->se_parked, 1, __ATOMIC_RELEASE);
			__atomic_store_n(&actor->state, PA_IDLE,
			    __ATOMIC_SEQ_CST);
			if (preq & PAUSE_MAIN_URGENT)
				pthread_cond_broadcast(&actor->ctrl_cond);
			pane_actor_notify_main(actor);
		} else {
			__atomic_store_n(&actor->se_parked, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&actor->state, PA_QUEUED,
			    __ATOMIC_SEQ_CST);
			pane_actor_notify_main(actor);
			pane_actor_enqueue(actor, 0);
		}
	} else if (__atomic_load_n(&actor->live_resize_pending,
	    __ATOMIC_ACQUIRE)) {
		if (__atomic_exchange_n(&actor->resize_read_held, 1,
		    __ATOMIC_ACQ_REL) == 0)
			pane_actor_notify_main(actor);
		__atomic_store_n(&actor->state, PA_QUEUED, __ATOMIC_SEQ_CST);
		pane_actor_enqueue(actor, 1);
	} else if ((!hit_eagain ||
	    (actor->unread_off < actor->unread_len &&
	    !__atomic_load_n(&actor->pty_resize_waiting, __ATOMIC_ACQUIRE))) &&
	    !__atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&actor->state, PA_QUEUED, __ATOMIC_SEQ_CST);
		pane_actor_enqueue(actor, 0);
	} else {
#ifdef ENABLE_IMAGES
		int my_has_images = __atomic_load_n(&actor->has_images,
		    __ATOMIC_RELAXED);
		uint64_t my_evict_epoch = actor->evict_epoch;
#endif
		__atomic_store_n(&actor->state, PA_IDLE, __ATOMIC_SEQ_CST);
		if (preq & PAUSE_MAIN_URGENT)
			pthread_cond_broadcast(&actor->ctrl_cond);
#ifdef ENABLE_IMAGES
		/*
		 * Dekker recheck after publishing PA_IDLE using the pre-idle
		 * local snapshot so we never race with a successor worker
		 * updating actor->evict_epoch.
		 */
		if (my_has_images && my_evict_epoch != image_get_evict_epoch()) {
			uint32_t exp = PA_IDLE;

			if (__atomic_compare_exchange_n(&actor->state, &exp,
			    PA_QUEUED, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
				pane_actor_enqueue(actor, 0);
		} else
#endif
		pane_actor_rearm_epoll(actor);
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);
}

/* Execute an async live-pane width reflow on a Background Pool worker (P4). */
static void
pane_actor_run_live_reflow(struct pane_actor *actor)
{
	struct screen	*s = &actor->live_screen;
	uint64_t	 gen;
	u_int		 sx, sy;
	int		 cancelled, superseded;

	pane_worker_time = time(NULL);

	if (__atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST) &
	    PAUSE_ACQUIRE_MAIN) {
		__atomic_store_n(&actor->live_resize_pending, 0,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->resize_read_held, 0,
		    __ATOMIC_RELEASE);
		pthread_mutex_lock(&actor->ctrl_mutex);
		__atomic_store_n(&actor->state, PA_MAIN_OWNED, __ATOMIC_SEQ_CST);
		pthread_cond_broadcast(&actor->ctrl_cond);
		pthread_mutex_unlock(&actor->ctrl_mutex);
		return;
	}

	if (__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) & PAUSE_CMD)
		pane_actor_service_cmd_req(actor);
	if (!__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		/* Command already completed/cancelled this live resize. */
		pthread_mutex_lock(&actor->ctrl_mutex);
		if (__atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST) &
		    PAUSE_ACQUIRE_MAIN) {
			__atomic_store_n(&actor->state, PA_MAIN_OWNED,
			    __ATOMIC_SEQ_CST);
			pthread_cond_broadcast(&actor->ctrl_cond);
		} else if (actor->unread_off < actor->unread_len &&
		    !__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE) &&
		    !__atomic_load_n(&actor->alt_layout_waiting,
		    __ATOMIC_ACQUIRE) &&
		    !__atomic_load_n(&actor->pty_resize_waiting,
		    __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&actor->state, PA_QUEUED,
			    __ATOMIC_SEQ_CST);
			pane_actor_enqueue(actor, 0);
		} else {
			__atomic_store_n(&actor->state, PA_IDLE,
			    __ATOMIC_SEQ_CST);
			if (__atomic_load_n(&actor->pause_req,
			    __ATOMIC_SEQ_CST) & PAUSE_MAIN_URGENT)
				pthread_cond_broadcast(&actor->ctrl_cond);
			pane_actor_rearm_epoll(actor);
		}
		pthread_mutex_unlock(&actor->ctrl_mutex);
		return;
	}

	if (__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) &
	    PAUSE_SYNC_VIEWPORT)
		pane_actor_service_sync_req(actor);

	if (__atomic_exchange_n(&actor->resize_read_held, 1,
	    __ATOMIC_ACQ_REL) == 0)
		pane_actor_notify_main(actor);

	/* Resolve any MODE_SYNC started before or during debounce before resizing/publishing. */
	if (s->mode & MODE_SYNC) {
		s->mode &= ~MODE_SYNC;
		actor->sync_deadline_ns = 0;
		actor->sync_flushed = 1;
		grid_dirty_mark_full(s->grid);
		__atomic_store_n(&actor->force_full_frame, 1, __ATOMIC_RELEASE);
		pane_actor_update_deadline(actor);
	}

	pthread_mutex_lock(&actor->ctrl_mutex);
	gen = actor->resize_gen;
	sx = actor->resize_target_sx;
	sy = actor->resize_target_sy;
	pthread_mutex_unlock(&actor->ctrl_mutex);

	/* Keep a snapshot backup in case cooperative cancellation aborts mid-reflow. */
	if (__atomic_load_n(&actor->cancel_resize, __ATOMIC_ACQUIRE)) {
		cancelled = 1;
	} else if (s->grid->sx != sx && s->saved_grid == NULL) {
		struct screen work;
		size_t tabs_size;

		memset(&work, 0, sizeof work);
		work.cx = s->cx;
		work.cy = s->cy;
		work.rupper = s->rupper;
		work.rlower = s->rlower;
		work.mode = s->mode;
		work.grid = grid_create(0, 0, s->grid->hlimit);
		grid_share_lines(work.grid, s->grid);
		work.grid->flags = s->grid->flags;
		work.grid->scroll_generation = s->grid->scroll_generation;
		work.grid->scroll_added = s->grid->scroll_added;
		work.grid->scroll_collected = s->grid->scroll_collected;
		tabs_size = bitstr_size(screen_size_x(s)) * sizeof *s->tabs;
		work.tabs = xmalloc(tabs_size);
		memcpy(work.tabs, s->tabs, tabs_size);

		grid_reflow_cancel_ptr = &actor->cancel_resize;
		screen_resize(&work, sx, sy, 1);
		grid_reflow_cancel_ptr = NULL;
		cancelled = grid_reflow_cancelled;

		if (!cancelled) {
			struct grid *old_grid = s->grid;

#ifdef ENABLE_IMAGES
			image_grid_resize_width(work.grid, sx);
#endif
			s->grid = work.grid;
			s->cx = work.cx;
			s->cy = work.cy;
			s->rupper = work.rupper;
			s->rlower = work.rlower;
			free(s->tabs);
			s->tabs = work.tabs;
			pane_actor_retire_grid(old_grid);
			actor->viewport_dirty = 1;
		} else {
			pane_actor_retire_grid(work.grid);
			free(work.tabs);
		}
	} else {
		screen_resize(s, sx, sy, 0);
		actor->viewport_dirty = 1;
		cancelled = 0;
	}

	pane_actor_update_pub_meta(actor, 0);

	/*
	 * Check whether a newer resize generation was dispatched while we ran.
	 * Only clear live_resize_pending & resize_read_held when our reflow
	 * actually COMPLETED (neither superseded nor cancelled), so a cancelled
	 * reflow waiting for a newer debounced drag never resumes PTY reads at
	 * the pre-resize width!
	 */
	pthread_mutex_lock(&actor->ctrl_mutex);
	superseded = (actor->resize_gen != gen);
	if (!superseded && !cancelled) {
		__atomic_store_n(&actor->live_resize_pending, 0,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->resize_read_held, 0,
		    __ATOMIC_RELEASE);
		actor->completed_sx = s->grid->sx;
		actor->completed_sy = s->grid->sy;
		actor->completed_gen = gen;
		__atomic_store_n(&actor->resize_completed, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);

	/* Service any exclusive command that arrived during reflow (e.g. clear-history/resize). */
	if (__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) & PAUSE_CMD)
		pane_actor_service_cmd_req(actor);

	/* Service pending sync snapshot ONLY if we finished the latest geometry. */
	if (!superseded && !cancelled &&
	    (__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) &
	    (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT)))
		pane_actor_service_sync_req(actor);

	if (!superseded && !cancelled) {
		if (__atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE) <=
		    PANE_QOS_VISIBLE) {
			actor->viewport_dirty = 0;
			actor->sync_flushed = 0;
			pane_actor_publish_frame(actor);
		} else {
			pane_actor_notify_main(actor);
		}
	}

	/* Return actor to PA_MAIN_OWNED / PA_QUEUED / PA_IDLE under ctrl_mutex. */
	pthread_mutex_lock(&actor->ctrl_mutex);
	if (__atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST) &
	    PAUSE_ACQUIRE_MAIN) {
		__atomic_store_n(&actor->live_resize_pending, 0,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->resize_read_held, 0,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->state, PA_MAIN_OWNED,
		    __ATOMIC_SEQ_CST);
		pthread_cond_broadcast(&actor->ctrl_cond);
	} else if (actor->resize_gen != gen &&
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		/* Newer resize target already dispatched: immediately re-run P4. */
		__atomic_store_n(&actor->cancel_resize, 0, __ATOMIC_RELEASE);
		if (__atomic_exchange_n(&actor->resize_read_held, 1,
		    __ATOMIC_ACQ_REL) == 0)
			pane_actor_notify_main(actor);
		__atomic_store_n(&actor->live_resize_pending, 1,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->state, PA_QUEUED, __ATOMIC_SEQ_CST);
		pane_actor_enqueue(actor, 1);
	} else if (cancelled &&
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		/*
		 * Reflow was cancelled while successor drag is still in its
		 * 48ms debounce window: park in PA_IDLE WITHOUT rearming epoll
		 * reads (live_resize_pending & resize_read_held remain 1).
		 */
		__atomic_store_n(&actor->state, PA_IDLE, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST) &
		    PAUSE_MAIN_URGENT)
			pthread_cond_broadcast(&actor->ctrl_cond);
	} else if (actor->unread_off < actor->unread_len &&
	    !__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->alt_layout_waiting, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->pty_resize_waiting, __ATOMIC_ACQUIRE)) {
		/* Unparsed suffix remains in memory: resume parsing promptly. */
		__atomic_store_n(&actor->state, PA_QUEUED, __ATOMIC_SEQ_CST);
		pane_actor_enqueue(actor, 0);
	} else {
#ifdef ENABLE_IMAGES
		int my_has_images = __atomic_load_n(&actor->has_images,
		    __ATOMIC_RELAXED);
		uint64_t my_evict_epoch = actor->evict_epoch;
#endif
		__atomic_store_n(&actor->state, PA_IDLE, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST) &
		    PAUSE_MAIN_URGENT)
			pthread_cond_broadcast(&actor->ctrl_cond);
		if (__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&actor->alt_layout_waiting,
		    __ATOMIC_ACQUIRE))
			pane_actor_notify_main(actor);
#ifdef ENABLE_IMAGES
		else if (my_has_images &&
		    my_evict_epoch != image_get_evict_epoch()) {
			uint32_t exp = PA_IDLE;

			if (__atomic_compare_exchange_n(&actor->state, &exp,
			    PA_QUEUED, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
				pane_actor_enqueue(actor, 0);
		}
#endif
		else
			pane_actor_rearm_epoll(actor);
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);
}

/* Execute a copy-mode async width reflow job on a Background Pool worker. */
static void
pane_actor_run_copy_job(struct pane_copy_job *job)
{
	struct pane_actor	*actor = job->actor;
	struct screen		*s = &job->screen;
	struct pane_copy_job	**link;
	u_int			 wx = 0, wy = 0, mwx = 0, mwy = 0;
	int			 reflow = (screen_size_x(s) != job->sx);

	pane_worker_time = time(NULL);

	job->mapped_x = job->anchor_x;
	job->mapped_y = job->anchor_y;
	job->mapped_mx = job->anchor_mx;
	job->mapped_my = job->anchor_my;
	if (!__atomic_load_n(&job->cancel_req, __ATOMIC_ACQUIRE)) {
		if (reflow) {
			grid_wrap_position(s->grid, job->anchor_x,
			    job->anchor_y, &wx, &wy);
			if (job->has_mark)
				grid_wrap_position(s->grid, job->anchor_mx,
				    job->anchor_my, &mwx, &mwy);
		}
		grid_reflow_cancel_ptr = &job->cancel_req;
		screen_resize_cursor(s, job->sx, job->sy, 1, 0, 0);
		grid_reflow_cancel_ptr = NULL;
		if (grid_reflow_cancelled ||
		    __atomic_load_n(&job->cancel_req, __ATOMIC_ACQUIRE))
			job->cancelled = 1;
		else if (reflow) {
#ifdef ENABLE_IMAGES
			image_grid_resize_width(s->grid, job->sx);
#endif
			grid_unwrap_position(s->grid, &job->mapped_x,
			    &job->mapped_y, wx, wy);
			if (job->has_mark)
				grid_unwrap_position(s->grid, &job->mapped_mx,
				    &job->mapped_my, mwx, mwy);
		}
	} else {
		job->cancelled = 1;
	}

	pthread_mutex_lock(&actor->ctrl_mutex);
	for (link = &actor->copy_active; *link != NULL;
	    link = &(*link)->actor_next) {
		if (*link == job) {
			*link = job->actor_next;
			job->actor_next = NULL;
			break;
		}
	}
	if (!job->cancelled &&
	    !__atomic_load_n(&job->cancel_req, __ATOMIC_ACQUIRE) &&
	    job->token == actor->copy_latest_token) {
		if (actor->copy_complete != NULL)
			pane_actor_copy_job_free(actor->copy_complete);
		actor->copy_complete = job;
		pane_actor_notify_main(actor);
	} else {
		pane_actor_copy_job_free(job);
	}
	if (actor->copy_jobs_inflight > 0)
		actor->copy_jobs_inflight--;
	pthread_cond_broadcast(&actor->ctrl_cond);
	pthread_mutex_unlock(&actor->ctrl_mutex);
}

/* Execute a copy-mode async search job on a Background Pool worker. */
static void
pane_actor_run_search_job(struct pane_search_job *job)
{
	struct pane_actor	*actor = job->actor;
	struct pane_search_job	**link;
	struct pane_search_job	*to_free = NULL;
	int			 kind = job->kind;

	pane_worker_time = time(NULL);

	if (!__atomic_load_n(&job->cancel_req, __ATOMIC_ACQUIRE))
		window_copy_search_actor_run(job, &job->cancel_req);
	else
		job->cancelled = 1;

	pthread_mutex_lock(&actor->ctrl_mutex);
	for (link = &actor->search_active; *link != NULL;
	    link = &(*link)->actor_next) {
		if (*link == job) {
			*link = job->actor_next;
			job->actor_next = NULL;
			break;
		}
	}
	if (!job->cancelled &&
	    !__atomic_load_n(&job->cancel_req, __ATOMIC_ACQUIRE) &&
	    job->token == actor->search_latest_token[kind]) {
		to_free = actor->search_complete[kind];
		actor->search_complete[kind] = job;
		pane_actor_notify_main(actor);
	} else {
		to_free = job;
	}
	if (actor->search_jobs_inflight > 0)
		actor->search_jobs_inflight--;
	pthread_cond_broadcast(&actor->ctrl_cond);
	pthread_mutex_unlock(&actor->ctrl_mutex);

	if (to_free != NULL)
		pane_actor_search_job_free(to_free);
}

/* Execute a pool-level async capture-pane job on a Background Pool worker. */
static void
pane_actor_run_capture_job(struct pane_capture_job *job)
{
	pane_worker_time = time(NULL);

	if (!__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
		cmd_capture_pane_actor_run(job, &pool.stopping);
	else
		job->cancelled = 1;

	/* Free the isolated COW snapshot right here on the worker thread. */
	if (job->snap != NULL) {
		pane_actor_screen_free_partial(job->snap);
		job->snap = NULL;
	}

	pthread_mutex_lock(&pool.main_ready_mutex);
	job->next = NULL;
	if (pool.capture_complete_tail != NULL)
		pool.capture_complete_tail->next = job;
	else
		pool.capture_complete_head = job;
	pool.capture_complete_tail = job;
	pthread_mutex_unlock(&pool.main_ready_mutex);

	if (__atomic_exchange_n(&pool.main_notified_efd, 1,
	    __ATOMIC_ACQ_REL) == 0)
		os_notify_poke(&pool.main_notify);
}

/* Pop one high-priority visible actor (P1 before P2). */
static struct pane_actor *
pane_pool_pop_visible(int blocking)
{
	struct pane_actor	*actor = NULL;
	int			 tier;

	pthread_mutex_lock(&pool.vis_mutex);
	for (;;) {
		int prioritize = __atomic_load_n(&pool.acquire_waiters,
		    __ATOMIC_ACQUIRE) != 0;

		if (prioritize) {
			for (tier = 0; tier < 2 && actor == NULL; tier++) {
				struct pane_actor **link;

				for (link = &pool.vis_head[tier];
				    *link != NULL;
				    link = &(*link)->rq_next) {
					if (__atomic_load_n(&(*link)->pause_req,
					    __ATOMIC_ACQUIRE) &
					    PAUSE_MAIN_URGENT) {
						actor = *link;
						*link = actor->rq_next;
						if (pool.vis_tail[tier] ==
						    actor) {
							pool.vis_tail[tier] =
							    (link == &pool.vis_head[tier]) ?
							    NULL :
							    (struct pane_actor *)((char *)link -
							    offsetof(struct pane_actor,
							    rq_next));
						}
						actor->rq_next = NULL;
						__atomic_sub_fetch(
						    &pool.vis_q_len, 1,
						    __ATOMIC_ACQ_REL);
						break;
					}
				}
			}
		}
		/* Bounded fairness guard: prevent P1 flood from starving P2. */
		if (actor == NULL && pool.vis_p2_skip >= 4 &&
		    pool.vis_head[1] != NULL) {
			actor = pool.vis_head[1];
			pool.vis_head[1] = actor->rq_next;
			if (pool.vis_head[1] == NULL)
				pool.vis_tail[1] = NULL;
			actor->rq_next = NULL;
			__atomic_sub_fetch(&pool.vis_q_len, 1,
			    __ATOMIC_ACQ_REL);
			pool.vis_p2_skip = 0;
		}
		for (tier = 0; tier < 2 && actor == NULL; tier++) {
			if (pool.vis_head[tier] != NULL) {
				actor = pool.vis_head[tier];
				pool.vis_head[tier] = actor->rq_next;
				if (pool.vis_head[tier] == NULL)
					pool.vis_tail[tier] = NULL;
				actor->rq_next = NULL;
				__atomic_sub_fetch(&pool.vis_q_len, 1,
				    __ATOMIC_ACQ_REL);
				if (tier == 0 && pool.vis_head[1] != NULL)
					pool.vis_p2_skip++;
				else
					pool.vis_p2_skip = 0;
				break;
			}
		}
		if (actor != NULL || !blocking ||
		    __atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
			break;
		pthread_cond_wait(&pool.vis_cond, &pool.vis_mutex);
	}
	pthread_mutex_unlock(&pool.vis_mutex);
	return (actor);
}

/* Dedicated Visible Fast-Lane Worker thread loop (P1 / P2 ONLY!). */
static void *
pane_vis_worker_main(void *arg)
{
	struct pane_vis_worker	*vw = arg;
	struct pane_actor	*actor;
	char			 name[16];

	pane_worker_thread = 1;
	pane_worker_is_vis = 1;
	snprintf(name, sizeof name, "tmux-v%u", vw->id);
	os_set_thread_name(name);

	for (;;) {
		actor = pane_pool_pop_visible(1);
		if (actor == NULL)
			break;
		__atomic_store_n(&actor->state, PA_RUNNING, __ATOMIC_SEQ_CST);
		pane_actor_run_quantum(actor, 1);
		if (__atomic_load_n(&pool.vis_q_len, __ATOMIC_RELAXED) == 0) {
			while (grid_rows_reclaim(64)) {
				if (__atomic_load_n(&pool.vis_q_len,
				    __ATOMIC_RELAXED) != 0)
					break;
			}
			xpool_worker_drain();
		}
	}

	while (grid_rows_reclaim(64))
		;
	xpool_worker_cleanup();
	return (NULL);
}

/* Try non-blocking pop of ONLY an urgent actor from a worker's local queue. */
static struct pane_actor *
pane_bg_try_pop_local_urgent(struct pane_bg_worker *bw)
{
	struct pane_actor	*actor = NULL;
	struct pane_actor	**link;

	if (__atomic_load_n(&bw->local_count, __ATOMIC_RELAXED) == 0)
		return (NULL);
	pthread_mutex_lock(&bw->local_mutex);
	for (link = &bw->local_head; *link != NULL; link = &(*link)->rq_next) {
		if (__atomic_load_n(&(*link)->pause_req, __ATOMIC_ACQUIRE) &
		    PAUSE_MAIN_URGENT) {
			actor = *link;
			*link = actor->rq_next;
			if (bw->local_tail == actor) {
				bw->local_tail =
				    (link == &bw->local_head) ? NULL :
				    (struct pane_actor *)((char *)link -
				    offsetof(struct pane_actor, rq_next));
			}
			actor->rq_next = NULL;
			__atomic_sub_fetch(&bw->local_count, 1,
			    __ATOMIC_RELEASE);
			break;
		}
	}
	pthread_mutex_unlock(&bw->local_mutex);
	return (actor);
}

/* Try non-blocking pop from a background worker's local P3 RR queue. */
static struct pane_actor *
pane_bg_try_pop_local(struct pane_bg_worker *bw)
{
	struct pane_actor	*actor = NULL;
	int			 prioritize;

	pthread_mutex_lock(&bw->local_mutex);
	prioritize = __atomic_load_n(&pool.acquire_waiters,
	    __ATOMIC_ACQUIRE) != 0;
	if (prioritize && bw->local_head != NULL) {
		struct pane_actor **link;

		for (link = &bw->local_head; *link != NULL;
		    link = &(*link)->rq_next) {
			if (__atomic_load_n(&(*link)->pause_req,
			    __ATOMIC_ACQUIRE) & PAUSE_MAIN_URGENT) {
				actor = *link;
				*link = actor->rq_next;
				if (bw->local_tail == actor) {
					bw->local_tail =
					    (link == &bw->local_head) ? NULL :
					    (struct pane_actor *)((char *)link -
					    offsetof(struct pane_actor,
					    rq_next));
				}
				actor->rq_next = NULL;
				__atomic_sub_fetch(&bw->local_count, 1,
				    __ATOMIC_RELEASE);
				break;
			}
		}
	}
	if (actor == NULL && bw->local_head != NULL) {
		actor = bw->local_head;
		bw->local_head = actor->rq_next;
		if (bw->local_head == NULL)
			bw->local_tail = NULL;
		actor->rq_next = NULL;
		__atomic_sub_fetch(&bw->local_count, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&bw->local_mutex);
	return (actor);
}

/* Background Worker thread loop: Vis-overflow -> Local P3 -> Steal -> P4 Reflow. */
static void *
pane_bg_worker_main(void *arg)
{
	struct pane_bg_worker	*bw = arg;
	struct pane_actor	*actor;
	struct pane_copy_job	*cjob;
	struct pane_search_job	*sjob;
	struct pane_capture_job	*capjob;
	char			 name[16];

	pane_worker_thread = 1;
	snprintf(name, sizeof name, "tmux-b%u", bw->id);
	os_set_thread_name(name);

	{
	u_int p3_streak = 0, vis_streak = 0;

	for (;;) {
		u_int live, i;
		uint64_t seen_steal, seen_urgent;
		int reflow_throttled = 0;
		int yield_to_p4;

		if (__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
			break;

		/*
		 * 1. Assist visible queue ONLY if >V visible panes are queued,
		 *    no Main acquire waiter needs background/P4 service, and
		 *    our visible-assist burst budget has not been exhausted.
		 */
		if (vis_streak < 4 &&
		    __atomic_load_n(&pool.acquire_waiters,
		    __ATOMIC_ACQUIRE) == 0 &&
		    __atomic_load_n(&pool.vis_q_len, __ATOMIC_RELAXED) >
		    __atomic_load_n(&pool.vis_live, __ATOMIC_RELAXED)) {
			actor = pane_pool_pop_visible(0);
			if (actor != NULL) {
				vis_streak++;
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				__atomic_store_n(&actor->state, PA_RUNNING,
				    __ATOMIC_SEQ_CST);
				pane_actor_run_quantum(actor, 0);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				continue;
			}
		}
		vis_streak = 0;

		/*
		 * 1b. When Main is urgently waiting on an acquire/sync barrier,
		 *     scan own + sibling local queues for PAUSE_MAIN_URGENT
		 *     BEFORE running any ordinary local P3 quantum so a busy
		 *     worker cannot delay Main behind an unrelated reflow.
		 */
		if (__atomic_load_n(&pool.acquire_waiters,
		    __ATOMIC_ACQUIRE) != 0) {
			live = __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE);
			actor = NULL;
			for (i = 0; i < live; i++) {
				struct pane_bg_worker *victim =
				    &pool.bg[(bw->id + i) % live];
				actor = pane_bg_try_pop_local_urgent(victim);
				if (actor != NULL)
					break;
			}
			if (actor != NULL) {
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				__atomic_store_n(&actor->state, PA_RUNNING,
				    __ATOMIC_SEQ_CST);
				pane_actor_run_quantum(actor, 0);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				continue;
			}
		}

		/*
		 * Guarantee bounded P4 progress (copy-job cancellation, reflow,
		 * destroy/quiesce waits) even under TMUX_WORKER_THREADS=1.
		 */
		yield_to_p4 = (p3_streak >= 4 &&
		    __atomic_load_n(&pool.reflow_pending, __ATOMIC_ACQUIRE) != 0);

		/* 2. Preferred-worker local P3 FIFO queue (99% case: owner==self xpool!). */
		if (!yield_to_p4) {
			actor = pane_bg_try_pop_local(bw);
			if (actor != NULL) {
				p3_streak++;
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				__atomic_store_n(&actor->state, PA_RUNNING,
				    __ATOMIC_SEQ_CST);
				pane_actor_run_quantum(actor, 0);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				continue;
			}
		}

		/* 3. Work-Stealing across sibling background workers. */
		seen_steal = __atomic_load_n(&pool.steal_epoch,
		    __ATOMIC_ACQUIRE);
		live = __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE);
		actor = NULL;
		if (!yield_to_p4) {
			for (i = 1; i < live; i++) {
				struct pane_bg_worker *victim =
				    &pool.bg[(bw->id + i) % live];
				if (__atomic_load_n(&victim->local_count,
				    __ATOMIC_RELAXED) == 0)
					continue;
				actor = pane_bg_try_pop_local(victim);
				if (actor != NULL)
					break;
			}
			if (actor != NULL) {
				p3_streak++;
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				__atomic_store_n(&actor->state, PA_RUNNING,
				    __ATOMIC_SEQ_CST);
				pane_actor_run_quantum(actor, 0);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				continue;
			}
		}
		p3_streak = 0;

		/* 4. P4 Heavy work: async live resize, copy resize, retired grids. */
		seen_urgent = __atomic_load_n(&pool.urgent_epoch,
		    __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&pool.reflow_pending, __ATOMIC_ACQUIRE) != 0) {
			struct pane_retired_grid *rg = NULL;
			struct pane_actor *vp_actor = NULL;
#ifdef ENABLE_IMAGES
			struct pane_sixel_job *sxjob = NULL;
#endif
			u_int max_reflow = live > 1 ? live - 1 : 1;

			actor = NULL;
			cjob = NULL;
			sjob = NULL;
			capjob = NULL;
			pthread_mutex_lock(&pool.reflow_mutex);
			if (pool.global_retired_grids != NULL) {
				rg = pool.global_retired_grids;
				pool.global_retired_grids = rg->next;
				rg->next = NULL;
				__atomic_sub_fetch(&pool.reflow_pending, 1,
				    __ATOMIC_ACQ_REL);
			} else if (pool.reflow_running < max_reflow) {
				if (pool.search_head != NULL &&
				    ((pool.copy_head == NULL &&
				    pool.capture_head == NULL &&
				    pool.reflow_head == NULL) ||
				    pool.search_streak < 2)) {
					sjob = pool.search_head;
					pool.search_head = sjob->next;
					if (pool.search_head == NULL)
						pool.search_tail = NULL;
					sjob->next = NULL;
					pool.search_streak++;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
				} else if (pool.copy_head != NULL &&
				    ((pool.reflow_head == NULL &&
				    pool.capture_head == NULL) ||
				    pool.copy_skip >= 2)) {
					pool.search_streak = 0;
					cjob = pool.copy_head;
					pool.copy_head = cjob->next;
					if (pool.copy_head == NULL)
						pool.copy_tail = NULL;
					cjob->next = NULL;
					pool.copy_skip = 0;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
				} else if (pool.capture_head != NULL &&
				    (pool.reflow_head == NULL ||
				    pool.copy_skip >= 1)) {
					pool.search_streak = 0;
					capjob = pool.capture_head;
					pool.capture_head = capjob->next;
					if (pool.capture_head == NULL)
						pool.capture_tail = NULL;
					capjob->next = NULL;
					pool.copy_skip = 0;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
				} else if (pool.reflow_head != NULL) {
					pool.search_streak = 0;
					actor = pool.reflow_head;
					pool.reflow_head = actor->reflow_next;
					if (pool.reflow_head == NULL)
						pool.reflow_tail = NULL;
					actor->reflow_next = NULL;
					if (pool.copy_head != NULL ||
					    pool.capture_head != NULL)
						pool.copy_skip++;
					else
						pool.copy_skip = 0;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
				} else if (pool.copy_head != NULL) {
					pool.search_streak = 0;
					cjob = pool.copy_head;
					pool.copy_head = cjob->next;
					if (pool.copy_head == NULL)
						pool.copy_tail = NULL;
					cjob->next = NULL;
					pool.copy_skip = 0;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
				} else if (pool.capture_head != NULL) {
					pool.search_streak = 0;
					capjob = pool.capture_head;
					pool.capture_head = capjob->next;
					if (pool.capture_head == NULL)
						pool.capture_tail = NULL;
					capjob->next = NULL;
					pool.copy_skip = 0;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
#ifdef ENABLE_IMAGES
				} else if (pool.sixel_head != NULL) {
					sxjob = pool.sixel_head;
					pool.sixel_head = sxjob->next;
					if (pool.sixel_head == NULL)
						pool.sixel_tail = NULL;
					sxjob->next = NULL;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
#endif
				}
			} else if (pool.reflow_head != NULL) {
				/*
				 * Even at max_reflow, always service queued
				 * actors waiting on PAUSE_ACQUIRE_MAIN or
				 * PAUSE_SYNC_VIEWPORT (neither runs a reflow).
				 */
				struct pane_actor **rlink;

				for (rlink = &pool.reflow_head; *rlink != NULL;
				    rlink = &(*rlink)->reflow_next) {
					uint32_t pq = __atomic_load_n(
					    &(*rlink)->pause_req,
					    __ATOMIC_ACQUIRE);

					if (pq & (PAUSE_ACQUIRE_MAIN |
					    PAUSE_SYNC_VIEWPORT | PAUSE_CMD)) {
						struct pane_actor *cand = *rlink;

						*rlink = cand->reflow_next;
						if (pool.reflow_tail == cand) {
							pool.reflow_tail =
							    (rlink == &pool.reflow_head) ?
							    NULL :
							    (struct pane_actor *)((char *)rlink -
							    offsetof(struct pane_actor,
							    reflow_next));
						}
						cand->reflow_next = NULL;
						__atomic_sub_fetch(
						    &pool.reflow_pending, 1,
						    __ATOMIC_ACQ_REL);
						if (pq & PAUSE_ACQUIRE_MAIN) {
							actor = cand;
							pool.reflow_running++;
						} else {
							vp_actor = cand;
						}
						break;
					}
				}
				if (actor == NULL && vp_actor == NULL)
					reflow_throttled = 1;
			} else {
				reflow_throttled = 1;
			}
			pthread_mutex_unlock(&pool.reflow_mutex);

			if (rg != NULL) {
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				pane_actor_drain_retired_list(&rg, 1);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				continue;
			}
			if (vp_actor != NULL) {
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				__atomic_store_n(&vp_actor->state, PA_RUNNING,
				    __ATOMIC_SEQ_CST);
				if (__atomic_load_n(&vp_actor->pause_req,
				    __ATOMIC_ACQUIRE) & PAUSE_CMD)
					pane_actor_service_cmd_req(vp_actor);
				if (__atomic_load_n(&vp_actor->pause_req,
				    __ATOMIC_ACQUIRE) &
				    (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
					pane_actor_service_sync_req(vp_actor);
				pthread_mutex_lock(&vp_actor->ctrl_mutex);
				if (__atomic_load_n(&vp_actor->pause_req,
				    __ATOMIC_SEQ_CST) & PAUSE_ACQUIRE_MAIN) {
					__atomic_store_n(
					    &vp_actor->live_resize_pending, 0,
					    __ATOMIC_RELEASE);
					__atomic_store_n(
					    &vp_actor->resize_read_held, 0,
					    __ATOMIC_RELEASE);
					__atomic_store_n(&vp_actor->state,
					    PA_MAIN_OWNED, __ATOMIC_SEQ_CST);
					pthread_cond_broadcast(
					    &vp_actor->ctrl_cond);
				} else if (__atomic_load_n(
				    &vp_actor->live_resize_pending,
				    __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&vp_actor->state,
					    PA_QUEUED, __ATOMIC_SEQ_CST);
					pane_actor_enqueue(vp_actor, 1);
				} else if (vp_actor->unread_off <
				    vp_actor->unread_len &&
				    !__atomic_load_n(&vp_actor->se_parked,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(
				    &vp_actor->alt_layout_waiting,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(
				    &vp_actor->pty_resize_waiting,
				    __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&vp_actor->state,
					    PA_QUEUED, __ATOMIC_SEQ_CST);
					pane_actor_enqueue(vp_actor, 0);
				} else {
					__atomic_store_n(&vp_actor->state,
					    PA_IDLE, __ATOMIC_SEQ_CST);
					if (__atomic_load_n(
					    &vp_actor->pause_req,
					    __ATOMIC_SEQ_CST) &
					    PAUSE_MAIN_URGENT)
						pthread_cond_broadcast(
						    &vp_actor->ctrl_cond);
					pane_actor_rearm_epoll(vp_actor);
				}
				pthread_mutex_unlock(&vp_actor->ctrl_mutex);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				continue;
			}
			if (actor != NULL) {
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				__atomic_store_n(&actor->state, PA_RUNNING,
				    __ATOMIC_SEQ_CST);
				pane_actor_run_live_reflow(actor);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				pthread_mutex_lock(&pool.reflow_mutex);
				pool.reflow_running--;
				pthread_mutex_unlock(&pool.reflow_mutex);
				if (__atomic_load_n(&pool.reflow_pending,
				    __ATOMIC_ACQUIRE) != 0) {
					__atomic_add_fetch(&pool.urgent_epoch,
					    1, __ATOMIC_ACQ_REL);
					pane_actor_wake_any_bg();
				}
				continue;
			}
			if (cjob != NULL) {
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				pane_actor_run_copy_job(cjob);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				pthread_mutex_lock(&pool.reflow_mutex);
				pool.reflow_running--;
				pthread_mutex_unlock(&pool.reflow_mutex);
				if (__atomic_load_n(&pool.reflow_pending,
				    __ATOMIC_ACQUIRE) != 0) {
					__atomic_add_fetch(&pool.urgent_epoch,
					    1, __ATOMIC_ACQ_REL);
					pane_actor_wake_any_bg();
				}
				continue;
			}
			if (sjob != NULL) {
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				pane_actor_run_search_job(sjob);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				pthread_mutex_lock(&pool.reflow_mutex);
				pool.reflow_running--;
				pthread_mutex_unlock(&pool.reflow_mutex);
				if (__atomic_load_n(&pool.reflow_pending,
				    __ATOMIC_ACQUIRE) != 0) {
					__atomic_add_fetch(&pool.urgent_epoch,
					    1, __ATOMIC_ACQ_REL);
					pane_actor_wake_any_bg();
				}
				continue;
			}
			if (capjob != NULL) {
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				pane_actor_run_capture_job(capjob);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				pthread_mutex_lock(&pool.reflow_mutex);
				pool.reflow_running--;
				pthread_mutex_unlock(&pool.reflow_mutex);
				if (__atomic_load_n(&pool.reflow_pending,
				    __ATOMIC_ACQUIRE) != 0) {
					__atomic_add_fetch(&pool.urgent_epoch,
					    1, __ATOMIC_ACQ_REL);
					pane_actor_wake_any_bg();
				}
				continue;
			}
#ifdef ENABLE_IMAGES
			if (sxjob != NULL) {
				__atomic_store_n(&bw->busy, 1, __ATOMIC_RELAXED);
				sixel_preencode(sxjob->im);
				image_free(sxjob->im);
				free(sxjob);
				__atomic_store_n(&bw->busy, 0, __ATOMIC_RELAXED);
				pthread_mutex_lock(&pool.reflow_mutex);
				pool.reflow_running--;
				pthread_mutex_unlock(&pool.reflow_mutex);
				if (__atomic_load_n(&pool.reflow_pending,
				    __ATOMIC_ACQUIRE) != 0) {
					__atomic_add_fetch(&pool.urgent_epoch,
					    1, __ATOMIC_ACQ_REL);
					pane_actor_wake_any_bg();
				}
				continue;
			}
#endif
		}

		/* 5. Drain TLS rows/xpool before sleeping. */
		while (grid_rows_reclaim(64)) {
			if (__atomic_load_n(&bw->local_count,
			    __ATOMIC_RELAXED) != 0)
				break;
		}
		xpool_worker_drain();

		/* Sleep on local_cond until new work arrives or shutdown. */
		pthread_mutex_lock(&bw->local_mutex);
		while (bw->local_head == NULL &&
		    !__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE) &&
		    __atomic_load_n(&pool.steal_epoch, __ATOMIC_ACQUIRE) ==
		    seen_steal &&
		    ((reflow_throttled &&
		    __atomic_load_n(&pool.urgent_epoch, __ATOMIC_ACQUIRE) ==
		    seen_urgent) ||
		    __atomic_load_n(&pool.reflow_pending, __ATOMIC_RELAXED) == 0) &&
		    (__atomic_load_n(&pool.acquire_waiters, __ATOMIC_ACQUIRE) !=
		    0 ||
		    __atomic_load_n(&pool.vis_q_len, __ATOMIC_RELAXED) <=
		    __atomic_load_n(&pool.vis_live, __ATOMIC_RELAXED)))
			pthread_cond_wait(&bw->local_cond, &bw->local_mutex);
		pthread_mutex_unlock(&bw->local_mutex);
	}
	}

	while (grid_rows_reclaim(64))
		;
	xpool_worker_cleanup();
	return (NULL);
}

/* Process pending synchronous ADD/DEL commands inside the poller thread. */
static void
pane_epoll_process_cmds(void)
{
	struct epoll_cmd	*cmd;
	struct pane_actor	**link;

	pthread_mutex_lock(&pool.epoll_cmd_mutex);
	while ((cmd = pool.epoll_cmd_head) != NULL) {
		pool.epoll_cmd_head = cmd->next;
		if (pool.epoll_cmd_head == NULL)
			pool.epoll_cmd_tail = NULL;
		pthread_mutex_unlock(&pool.epoll_cmd_mutex);

		if (cmd->type == EPOLL_CMD_ADD) {
			if (os_poller_add_disabled(&pool.poller,
			    cmd->actor->pty_fd, cmd->actor) == 0) {
				cmd->actor->bp_deferred = 0;
				cmd->actor->epoll_next = pool.epoll_actors;
				pool.epoll_actors = cmd->actor;
				cmd->ret = 0;
				cmd->err = 0;
			} else {
				cmd->err = errno;
				cmd->ret = -1;
			}
		} else if (cmd->type == EPOLL_CMD_DEL) {
			os_poller_del(&pool.poller, cmd->actor->pty_fd);
			cmd->actor->bp_deferred = 0;
			for (link = &pool.epoll_actors; *link != NULL;
			    link = &(*link)->epoll_next) {
				if (*link == cmd->actor) {
					*link = cmd->actor->epoll_next;
					cmd->actor->epoll_next = NULL;
					break;
				}
			}
			cmd->ret = 0;
		}

		pthread_mutex_lock(&pool.epoll_cmd_mutex);
		cmd->done = 1;
		pthread_cond_broadcast(&pool.epoll_cmd_cond);
	}
	pthread_mutex_unlock(&pool.epoll_cmd_mutex);
}

/* Dedicated lightweight poller dispatcher thread (1 thread total). */
static void *
pane_epoll_thread_main(__unused void *arg)
{
	void			*ready[128];
	int			 n, i, timeout_ms, have_bp = 0;

	pane_worker_thread = 1;
	os_set_thread_name(os_poller_thread_name());

	for (;;) {
		pane_epoll_process_cmds();
		if (__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
			break;

		/* Release any backpressure-deferred P3 actors once retired drops. */
		if (have_bp && grid_rows_retired_count() < PANE_RETIRED_HARD) {
			struct pane_actor *a;

			have_bp = 0;
			for (a = pool.epoll_actors; a != NULL;
			    a = a->epoll_next) {
				if (a->bp_deferred) {
					a->bp_deferred = 0;
					if (__atomic_load_n(&a->state,
					    __ATOMIC_ACQUIRE) == PA_IDLE)
						pane_actor_rearm_epoll(a);
				}
			}
		}

		if (have_bp)
			timeout_ms = 2;
		else if (__atomic_load_n(&pool.active_deadlines,
		    __ATOMIC_ACQUIRE) != 0)
			timeout_ms = 100;
		else
			timeout_ms = -1;
		n = os_poller_wait(&pool.poller, ready, nitems(ready),
		    timeout_ms);
		if (n < 0) {
			__atomic_store_n(&pool.poller_errno, errno,
			    __ATOMIC_RELEASE);
			__atomic_store_n(&pool.epoll_failed, 1,
			    __ATOMIC_RELEASE);
			break;
		}
		if (__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
			break;

		for (i = 0; i < n; i++) {
			struct pane_actor *actor = ready[i];
			uint32_t exp = PA_IDLE;

			if (actor == NULL)
				continue;
			/* Hard retired-memory watermark backpressure on P3 (no spin!). */
			if (__atomic_load_n(&actor->qos_tier,
			    __ATOMIC_RELAXED) >= PANE_QOS_BACKGROUND &&
			    grid_rows_retired_count() >= PANE_RETIRED_HARD) {
				actor->bp_deferred = 1;
				have_bp = 1;
				pane_actor_wake_any_bg();
				continue;
			}
			if (__atomic_compare_exchange_n(&actor->state, &exp,
			    PA_QUEUED, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
				pane_actor_enqueue(actor, 0);
		}

		/* Check any expired ground/BSU deadlines on idle actors. */
		if (__atomic_load_n(&pool.active_deadlines,
		    __ATOMIC_ACQUIRE) != 0) {
			uint64_t now_ms = mono_ms();
			struct pane_actor *a;

			for (a = pool.epoll_actors; a != NULL;
			    a = a->epoll_next) {
				uint64_t dl = __atomic_load_n(&a->deadline_ms,
				    __ATOMIC_ACQUIRE);
				uint32_t exp = PA_IDLE;

				if (dl != 0 && now_ms >= dl &&
				    __atomic_compare_exchange_n(&a->state, &exp,
				    PA_QUEUED, 0, __ATOMIC_ACQ_REL,
				    __ATOMIC_RELAXED))
					pane_actor_enqueue(a, 0);
			}
		}
	}

	if (__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
		pane_epoll_process_cmds();

	/*
	 * Synchronize dispatcher exit with command submission under
	 * epoll_cmd_mutex so waiters can never block forever after exit.
	 */
	pthread_mutex_lock(&pool.epoll_cmd_mutex);
	__atomic_store_n(&pool.epoll_live, 0, __ATOMIC_RELEASE);
	while (pool.epoll_cmd_head != NULL) {
		struct epoll_cmd *cmd = pool.epoll_cmd_head;

		pool.epoll_cmd_head = cmd->next;
		if (pool.epoll_cmd_head == NULL)
			pool.epoll_cmd_tail = NULL;
		cmd->ret = -1;
		cmd->err = EIO;
		cmd->done = 1;
	}
	pthread_cond_broadcast(&pool.epoll_cmd_cond);
	pthread_mutex_unlock(&pool.epoll_cmd_mutex);

	if (__atomic_load_n(&pool.epoll_failed, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
		os_notify_poke(&pool.main_notify);
	xpool_worker_cleanup();
	return (NULL);
}

static int
pane_epoll_send_cmd(enum epoll_cmd_type type, struct pane_actor *actor)
{
	struct epoll_cmd cmd;

	memset(&cmd, 0, sizeof cmd);
	cmd.type = type;
	cmd.actor = actor;
	cmd.ret = -1;

	pthread_mutex_lock(&pool.epoll_cmd_mutex);
	if (!pool.started ||
	    !__atomic_load_n(&pool.epoll_live, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&pool.epoll_cmd_mutex);
		errno = EIO;
		return (-1);
	}
	if (pool.epoll_cmd_tail != NULL)
		pool.epoll_cmd_tail->next = &cmd;
	else
		pool.epoll_cmd_head = &cmd;
	pool.epoll_cmd_tail = &cmd;
	pane_actor_wake_epoll();
	while (!cmd.done)
		pthread_cond_wait(&pool.epoll_cmd_cond, &pool.epoll_cmd_mutex);
	pthread_mutex_unlock(&pool.epoll_cmd_mutex);
	if (cmd.ret != 0)
		errno = cmd.err != 0 ? cmd.err : EIO;
	return (cmd.ret);
}

static void
pane_pool_ensure_vis_workers(u_int want)
{
	u_int live;

	if (!pool.started)
		return;
	if (want > pool.vis_max)
		want = pool.vis_max;
	live = __atomic_load_n(&pool.vis_live, __ATOMIC_ACQUIRE);
	while (live < want) {
		pool.vis[live].id = live;
		if (pane_actor_spawn_thread(&pool.vis[live].thread,
		    pane_vis_worker_main, &pool.vis[live]) != 0)
			break;
		pool.vis[live].started = 1;
		live++;
		__atomic_store_n(&pool.vis_live, live, __ATOMIC_RELEASE);
	}
}

static void
pane_pool_ensure_bg_workers(u_int want)
{
	u_int live;

	if (!pool.started)
		return;
	if (want < 1)
		want = 1;
	if (want > pool.bg_max)
		want = pool.bg_max;
	live = __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE);
	while (live < want) {
		pool.bg[live].id = live;
		if (pane_actor_spawn_thread(&pool.bg[live].thread,
		    pane_bg_worker_main, &pool.bg[live]) != 0)
			break;
		pool.bg[live].started = 1;
		live++;
		__atomic_store_n(&pool.bg_live, live, __ATOMIC_RELEASE);
	}
}

static int
pane_pool_ensure_started(void)
{
	u_int			i;
	int			rc, saved;

	if (!pool.initialized)
		pane_actors_init();
	if (pool.started)
		return (1);

	pool.stopping = 0;
	if (os_poller_open(&pool.poller) != 0)
		return (0);
	if (os_notify_open(&pool.main_notify) != 0) {
		saved = errno;
		os_poller_close(&pool.poller);
		errno = saved != 0 ? saved : EIO;
		return (0);
	}

	for (i = 0; i < PANE_BG_MAX; i++) {
		pool.bg[i].local_head = pool.bg[i].local_tail = NULL;
		pool.bg[i].local_count = 0;
		pool.bg[i].started = 0;
	}
	for (i = 0; i < PANE_VIS_MAX; i++)
		pool.vis[i].started = 0;

	event_set(&pool.main_event, os_notify_read_fd(&pool.main_notify),
	    EV_READ | EV_PERSIST, pane_actor_main_drain_cb, NULL);
	if (event_add(&pool.main_event, NULL) != 0) {
		saved = errno;
		os_notify_close(&pool.main_notify);
		os_poller_close(&pool.poller);
		errno = saved != 0 ? saved : EIO;
		return (0);
	}
	pool.main_event_added = 1;

	__atomic_store_n(&pool.epoll_failed, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&pool.epoll_live, 1, __ATOMIC_RELEASE);
	if ((rc = pane_actor_spawn_thread(&pool.epoll_thread,
	    pane_epoll_thread_main, NULL)) != 0) {
		__atomic_store_n(&pool.epoll_live, 0, __ATOMIC_RELEASE);
		event_del(&pool.main_event);
		pool.main_event_added = 0;
		os_notify_close(&pool.main_notify);
		os_poller_close(&pool.poller);
		errno = rc;
		return (0);
	}
	pool.epoll_started = 1;
	pool.started = 1;

	/* Start initial background worker; tear down pool if no worker started. */
	pane_pool_ensure_bg_workers(1);
	if (__atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0) {
		pane_actor_quiesce_pool(1);
		errno = EAGAIN;
		return (0);
	}
	return (1);
}

void
pane_actors_init(void)
{
	const char	*val;
	long		 nproc;
	u_int		 i;

	if (pool.initialized)
		return;
	memset(&pool, 0, sizeof pool);
	os_poller_init_empty(&pool.poller);
	os_notify_init_empty(&pool.main_notify);

	pane_actors_init_grid_memory();

	/* Decision D2: M = clamp(nproc, 4, 32), overrideable via env. */
	nproc = sysconf(_SC_NPROCESSORS_ONLN);
	if (nproc < 4)
		nproc = 4;
	if (nproc > (long)PANE_BG_MAX)
		nproc = (long)PANE_BG_MAX;
	pool.bg_max = (u_int)nproc;
	val = getenv("TMUX_WORKER_THREADS");
	if (val != NULL && *val != '\0') {
		long v = strtol(val, NULL, 10);
		if (v >= 1 && v <= (long)PANE_BG_MAX)
			pool.bg_max = (u_int)v;
	}

	/* Visible Fast-Lane Pool: cap at 8 by default, overrideable [1..16]. */
	pool.vis_max = 8;
	val = getenv("TMUX_VISIBLE_WORKERS");
	if (val != NULL && *val != '\0') {
		long v = strtol(val, NULL, 10);
		if (v >= 1 && v <= (long)PANE_VIS_MAX)
			pool.vis_max = (u_int)v;
	}

	pthread_mutex_init(&pool.epoll_cmd_mutex, NULL);
	pthread_cond_init(&pool.epoll_cmd_cond, NULL);
	pthread_mutex_init(&pool.vis_mutex, NULL);
	pthread_cond_init(&pool.vis_cond, NULL);
	pthread_mutex_init(&pool.reflow_mutex, NULL);
	pthread_mutex_init(&pool.main_ready_mutex, NULL);
	for (i = 0; i < PANE_BG_MAX; i++) {
		pthread_mutex_init(&pool.bg[i].local_mutex, NULL);
		pthread_cond_init(&pool.bg[i].local_cond, NULL);
	}
	pool.initialized = 1;
}

/* Populate actor->cfg from Main-owned pane/window/global options. */
void
pane_actor_refresh_config(struct window_pane *wp)
{
	struct pane_actor		*actor = wp->actor;
	struct pane_actor_config	 cfg;

	if (actor == NULL)
		return;
	memset(&cfg, 0, sizeof cfg);
	cfg.scroll_on_clear = TAILQ_EMPTY(&wp->modes) &&
	    options_get_number(wp->options, "scroll-on-clear") ? 1 : 0;
	cfg.extended_keys = (uint8_t)options_get_number(global_options,
	    "extended-keys");
	cfg.set_clipboard = (uint8_t)options_get_number(global_options,
	    "set-clipboard");
	cfg.cursor_style = (uint8_t)options_get_number(wp->options,
	    "cursor-style");
	cfg.allow_set_title = (uint8_t)(options_get_number(wp->options,
	    "allow-set-title") != 0);
	cfg.allow_rename = (uint8_t)(options_get_number(wp->options,
	    "allow-rename") != 0);
	cfg.allow_passthrough = (uint8_t)options_get_number(wp->options,
	    "allow-passthrough");
	cfg.alternate_screen = (uint8_t)(options_get_number(wp->options,
	    "alternate-screen") != 0);
	cfg.pane_scrollbars_reserve = (uint8_t)(wp->window != NULL &&
	    wp->window->sb == PANE_SCROLLBARS_ALWAYS);
	if (wp->window != NULL) {
		cfg.xpixel = wp->window->xpixel;
		cfg.ypixel = wp->window->ypixel;
	}

	pthread_mutex_lock(&actor->ctrl_mutex);
	actor->cfg = cfg;
	pthread_mutex_unlock(&actor->ctrl_mutex);
}

void
pane_actor_refresh_all_configs(void)
{
	struct pane_actor *a;

	for (a = pool.all_actors; a != NULL; a = a->all_next)
		pane_actor_refresh_config(a->wp);
}

static uint32_t
pane_actor_compute_tier(struct window_pane *wp)
{
	struct client	*c;
	struct window	*w;
	uint32_t	 tier = PANE_QOS_BACKGROUND;

	if (wp == NULL || wp->window == NULL || !window_pane_is_visible(wp))
		return (PANE_QOS_BACKGROUND);
	TAILQ_FOREACH(c, &clients, entry) {
		if (c->session == NULL || c->session->curw == NULL ||
		    (c->flags & CLIENT_UNATTACHEDFLAGS))
			continue;
		w = c->session->curw->window;
		if (w != wp->window)
			continue;
		if (wp == w->active)
			return (PANE_QOS_FOCUSED);
		tier = PANE_QOS_VISIBLE;
	}
	return (tier);
}

static int
pane_actor_eligible_for_pool(struct window_pane *wp)
{
	if (wp == NULL || wp->fd == -1 || wp->actor == NULL ||
	    wp->ictx == NULL)
		return (0);
	if (!pool.started ||
	    !__atomic_load_n(&pool.epoll_live, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0)
		return (0);
	if (__atomic_load_n(&wp->actor->eof_seen, __ATOMIC_ACQUIRE) ||
	    wp->actor->eof_delivered)
		return (0);
	return (1);
}

/*
 * Move authoritative data-plane screen state from wp->base -> actor->live_screen,
 * leaving a valid Viewport-Only display shell (hsize == 0, rows == NULL) on
 * wp->base so Main rendering (tty_draw_pane) never touches live_screen.
 */
static void
pane_actor_move_screen_to_actor(struct window_pane *wp,
    struct pane_actor *actor)
{
	struct screen	*base = &wp->base;
	struct screen	*live = &actor->live_screen;
	struct grid	*shell_gd;

	/* Free any leftover write_list on base before handoff. */
	if (base->write_list != NULL)
		screen_write_free_list(base);

	/* Transfer authoritative fields (keep title/path/titles/progress on base!). */
	memset(live, 0, sizeof *live);
	live->grid = base->grid;
	live->saved_grid = base->saved_grid;
	live->saved_cx = base->saved_cx;
	live->saved_cy = base->saved_cy;
	live->saved_cell = base->saved_cell;
	live->saved_flags = base->saved_flags;
	live->cx = base->cx;
	live->cy = base->cy;
	live->cstyle = base->cstyle;
	live->default_cstyle = base->default_cstyle;
	live->ccolour = base->ccolour;
	live->default_ccolour = base->default_ccolour;
	live->rupper = base->rupper;
	live->rlower = base->rlower;
	live->mode = base->mode;
	live->default_mode = base->default_mode;
	live->tabs = base->tabs;
	live->hyperlinks = base->hyperlinks;

	/* Build valid Viewport-Only shell on wp->base (hsize=0, rows=NULL, hlimit preserved). */
	shell_gd = grid_create(live->grid->sx, live->grid->sy,
	    live->grid->hlimit);
	shell_gd->flags = live->grid->flags;
	grid_share_viewport(shell_gd->viewport, live->grid->viewport,
	    live->grid->sy);
	if (live->grid->sized_text != NULL && text_sizing_visible(live->grid))
		text_sizing_copy(shell_gd, 0, live->grid, live->grid->hsize,
		    live->grid->sy);
#ifdef ENABLE_IMAGES
	if (live->grid->images != NULL && image_grid_visible(live->grid))
		image_grid_duplicate_lines(shell_gd, 0, live->grid,
		    live->grid->hsize, live->grid->sy);
	__atomic_store_n(&actor->has_images,
	    (live->grid->images != NULL ||
	    (live->saved_grid != NULL && live->saved_grid->images != NULL) ||
	    input_has_kitty_images(wp->ictx)) ? 1 : 0, __ATOMIC_RELEASE);
	actor->evict_epoch = image_get_evict_epoch();
#endif

	base->grid = shell_gd;
	base->saved_grid = NULL;
	base->tabs = NULL;
	/* Share refcounted hyperlinks set ONCE (zero per-frame mutex traffic!). */
	base->hyperlinks = hyperlinks_copy(live->hyperlinks);

	actor->live_sx = live->grid->sx;
	actor->live_sy = live->grid->sy;
	actor->shell_hsize = live->grid->hsize;
	actor->viewport_dirty = 0;
	actor->sync_flushed = 0;
	actor->from_sync_publish = 0;
	__atomic_store_n(&actor->force_full_frame, 0, __ATOMIC_RELEASE);
	{
		int has_sized = (live->grid->sized_text != NULL &&
		    text_sizing_visible(live->grid));

		if (__atomic_load_n(&actor->qos_tier, __ATOMIC_RELAXED) <=
		    PANE_QOS_VISIBLE) {
			grid_dirty_enable(live->grid);
			grid_dirty_reset(live->grid);
		} else {
			grid_dirty_free(live->grid);
		}
		pane_actor_record_last_pub(actor, has_sized);
	}
	if (live->mode & MODE_SYNC) {
		actor->sync_deadline_ns = wp->sync_deadline_ns != 0 ?
		    wp->sync_deadline_ns : mono_ns() + 1000000000ULL;
	} else {
		actor->sync_deadline_ns = 0;
	}

	pane_actor_update_pub_meta(actor, 0);
}

/* Move authoritative data-plane screen state back from actor->live_screen -> wp->base. */
static void
pane_actor_move_screen_to_main(struct window_pane *wp,
    struct pane_actor *actor)
{
	struct screen	*base = &wp->base;
	struct screen	*live = &actor->live_screen;

	if (live->grid == NULL)
		return;

	grid_dirty_free(live->grid);
	if (base->write_list != NULL)
		screen_write_free_list(base);
	if (base->grid != NULL) {
		if (base->grid->hsize >= 4096)
			pane_actor_retire_grid(base->grid);
		else
			grid_destroy(base->grid);
	}
	if (base->saved_grid != NULL)
		grid_destroy(base->saved_grid);
	if (base->hyperlinks != NULL)
		hyperlinks_free(base->hyperlinks);
	free(base->tabs);

	base->grid = live->grid;
	base->saved_grid = live->saved_grid;
	base->saved_cx = live->saved_cx;
	base->saved_cy = live->saved_cy;
	base->saved_cell = live->saved_cell;
	base->saved_flags = live->saved_flags;
	base->cx = live->cx;
	base->cy = live->cy;
	base->cstyle = live->cstyle;
	base->default_cstyle = live->default_cstyle;
	base->ccolour = live->ccolour;
	base->default_ccolour = live->default_ccolour;
	base->rupper = live->rupper;
	base->rlower = live->rlower;
	base->mode = live->mode;
	base->default_mode = live->default_mode;
	base->tabs = live->tabs;
	base->hyperlinks = live->hyperlinks;

	memset(live, 0, sizeof *live);
	actor->live_sx = base->grid->sx;
	actor->live_sy = base->grid->sy;
}

static int
pane_actor_handover_to_pool(struct window_pane *wp)
{
	struct pane_actor *actor = wp->actor;
	int has_unread;

	if (actor == NULL ||
	    __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (0);
	if (!pane_actor_eligible_for_pool(wp))
		return (0);

	/*
	 * Register pty_fd in poller BEFORE moving screen state so any failure
	 * leaves Main ownership untouched.
	 */
	if (!actor->epoll_registered) {
		if (pane_epoll_send_cmd(EPOLL_CMD_ADD, actor) != 0)
			return (0);
		actor->epoll_registered = 1;
	}

	pane_actor_refresh_config(wp);

	/* Clear any Main-side BSU timer; actor manages its own monotonic deadline. */
	if (event_initialized(&wp->sync_timer) &&
	    evtimer_pending(&wp->sync_timer, NULL))
		evtimer_del(&wp->sync_timer);

	pane_actor_move_screen_to_actor(wp, actor);
	actor->ictx = wp->ictx;
	input_actor_prepare_handover(actor->ictx, actor);
	pane_actor_update_deadline(actor);

	__atomic_store_n(&actor->pause_req, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->se_parked, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->alt_layout_waiting, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pty_resize_waiting, 0, __ATOMIC_RELEASE);
	has_unread = (actor->unread_off < actor->unread_len) ||
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE);

	if (has_unread) {
		__atomic_store_n(&actor->state, PA_QUEUED, __ATOMIC_SEQ_CST);
		pane_actor_enqueue(actor,
		    __atomic_load_n(&actor->live_resize_pending,
		    __ATOMIC_ACQUIRE) ? 1 : 0);
	} else {
		__atomic_store_n(&actor->state, PA_IDLE, __ATOMIC_SEQ_CST);
		pane_actor_rearm_epoll(actor);
	}
	return (1);
}

/* Complete Main-side layout/border/scrollbar work for CSI ?47/1047/1049 h/l. */
static void
pane_actor_handle_alt_layout(struct window_pane *wp, struct pane_actor *actor,
    uint32_t flags)
{
	struct window *w = wp->window;

	if (w != NULL) {
		if (flags & SE_ALT_ENTER) {
			int pending = !TAILQ_EMPTY(&wp->resize_queue);

			window_pane_clear_resizes(wp, NULL);
			if (event_initialized(&wp->resize_timer))
				evtimer_del(&wp->resize_timer);
			layout_fix_panes(w, NULL);
			if (actor->resize_requested ||
			    __atomic_load_n(&actor->live_resize_pending,
			    __ATOMIC_ACQUIRE) ||
			    actor->live_sx != wp->sx ||
			    actor->live_sy != wp->sy)
				(void)pane_actor_resize_sync(wp, wp->sx, wp->sy,
				    actor->live_sx);
			if (pending || !TAILQ_EMPTY(&wp->resize_queue)) {
				window_pane_send_resize(wp, wp->sx, wp->sy);
				window_pane_clear_resizes(wp, NULL);
			}
		} else {
			layout_fix_panes(w, NULL);
		}
		server_redraw_window_borders(w);
	}
	if (TAILQ_EMPTY(&wp->modes))
		wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;

	if (flags & SE_ALT_WAIT) {
		pthread_mutex_lock(&actor->ctrl_mutex);
		__atomic_store_n(&actor->alt_layout_waiting, 0,
		    __ATOMIC_RELEASE);
		if (__atomic_load_n(&actor->state, __ATOMIC_SEQ_CST) ==
		    PA_IDLE) {
			int pending_res = __atomic_load_n(
			    &actor->live_resize_pending, __ATOMIC_ACQUIRE);

			if (pending_res) {
				if (!__atomic_load_n(&actor->cancel_resize,
				    __ATOMIC_ACQUIRE)) {
					uint32_t exp = PA_IDLE;

					if (__atomic_compare_exchange_n(
					    &actor->state, &exp, PA_QUEUED, 0,
					    __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
						pane_actor_enqueue(actor, 1);
				}
			} else if (!__atomic_load_n(&actor->se_parked,
			    __ATOMIC_ACQUIRE) &&
			    !__atomic_load_n(&actor->pty_resize_waiting,
			    __ATOMIC_ACQUIRE)) {
				if (__atomic_load_n(&actor->has_unread,
				    __ATOMIC_ACQUIRE) ||
				    __atomic_load_n(&actor->force_full_frame,
				    __ATOMIC_ACQUIRE)) {
					uint32_t exp = PA_IDLE;

					if (__atomic_compare_exchange_n(
					    &actor->state, &exp, PA_QUEUED, 0,
					    __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
						pane_actor_enqueue(actor, 0);
				} else {
					pane_actor_rearm_epoll(actor);
				}
			}
		}
		pthread_mutex_unlock(&actor->ctrl_mutex);
	}
}

/* Drain side effects for one actor on Main (bounded by max_items; 0 = unlimited). */
static void
pane_actor_drain_se(struct window_pane *wp, struct pane_actor *actor,
    u_int max_items)
{
	struct pane_side_effect	se;
	u_int			done = 0;
	int			saw_activity;

	if (actor->in_drain_se)
		return;
	actor->in_drain_se++;

	saw_activity = __atomic_exchange_n(&actor->activity_pending, 0,
	    __ATOMIC_ACQ_REL) != 0;

	while ((max_items == 0 || done < max_items) &&
	    pane_actor_pop_se(actor, &se)) {
		done++;
		if (se.type == SE_PIPE_DATA) {
			if (wp->pipe_fd != -1 && wp->pipe_out &&
			    wp->pipe_event != NULL && se.flags == wp->pipe_gen &&
			    se.len != 0) {
				const u_char *pdata = se.payload != NULL ?
				    se.payload : se.inline_buf;
				bufferevent_write(wp->pipe_event, pdata, se.len);
			}
		} else if (se.type == SE_ALT_LAYOUT) {
			pane_actor_handle_alt_layout(wp, actor, se.flags);
		} else if (se.type == SE_EOF) {
			actor->eof_delivered = 1;
		} else {
			input_actor_apply_se(wp, &se);
		}
		pane_actor_se_free_fields(&se);
	}

	actor->in_drain_se--;

	if (saw_activity) {
		uint64_t total = __atomic_load_n(
		    &actor->pub_meta.bytes_received, __ATOMIC_ACQUIRE);
		if (total > actor->main_accounted_bytes) {
			wp->last_output_time = time(NULL);
			actor->main_accounted_bytes = total;
		}
		wp->output_generation++;
		if (wp->window != NULL)
			window_update_activity(wp->window);
		if (~wp->flags & PANE_ACTIVITY) {
			wp->flags |= PANE_ACTIVITY;
			events_fire_pane("pane-activity", wp);
		}
		wp->flags |= PANE_CHANGED;
		if (!TAILQ_EMPTY(&wp->modes))
			wp->flags |= PANE_UNSEENCHANGES;
	}
}

/* Install a Viewport-Only render frame onto wp->base (Main thread only). */
static void
pane_actor_apply_frame(struct window_pane *wp, struct pane_render_frame *f)
{
	struct pane_actor	*actor = wp->actor;
	struct screen		*base = &wp->base;
	struct grid		*gd = base->grid;
	u_int			 y, i, old_cx = base->cx, old_cy = base->cy;
	int			 resized = 0, hsize_changed;

	hsize_changed = (actor != NULL && actor->shell_hsize != f->hsize_hint);

	if (f->incremental) {
		u_int abs_scroll = (u_int)(f->scrolled > 0 ?
		    f->scrolled : -f->scrolled);
		int can_direct = (wp->screen == &wp->base &&
		    !(wp->flags & PANE_REDRAW) &&
		    f->sx == wp->sx && f->sy == wp->sy &&
		    !pane_actor_resize_pending(wp) && wp->prompt == NULL);

		if (gd == NULL || gd->sx != f->sx || gd->sy != f->sy ||
		    gd->rows != NULL || gd->sized_text != NULL ||
		    (f->scrolled != 0 && (f->scroll_rlower >= gd->sy ||
		    f->scroll_rupper > f->scroll_rlower ||
		    abs_scroll >= f->scroll_rlower - f->scroll_rupper + 1))) {
			pane_actor_frame_free(f);
			pane_actor_sync_screen(wp, 0);
			if (wp->screen == &wp->base)
				wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;
			return;
		}
		gd->hlimit = f->hlimit;
		gd->flags = f->grid_flags;
		if (base->saved_grid != NULL) {
			grid_destroy(base->saved_grid);
			base->saved_grid = NULL;
		}
		if (f->scrolled != 0) {
			u_int ru = f->scroll_rupper, rl = f->scroll_rlower;
			u_int ry = rl - ru + 1;

#ifdef ENABLE_IMAGES
			if (can_direct && gd->images != NULL)
				image_redraw_scroll_region(wp, ru, rl);
#endif
			if (f->scrolled > 0) {
				grid_release_viewport_lines(gd, ru, abs_scroll);
				memmove(&gd->viewport[ru],
				    &gd->viewport[ru + abs_scroll],
				    (ry - abs_scroll) * sizeof *gd->viewport);
				memset(&gd->viewport[rl + 1 - abs_scroll], 0,
				    abs_scroll * sizeof *gd->viewport);
			} else {
				grid_release_viewport_lines(gd,
				    rl + 1 - abs_scroll, abs_scroll);
				memmove(&gd->viewport[ru + abs_scroll],
				    &gd->viewport[ru],
				    (ry - abs_scroll) * sizeof *gd->viewport);
				memset(&gd->viewport[ru], 0,
				    abs_scroll * sizeof *gd->viewport);
			}
#ifdef ENABLE_IMAGES
			if (gd->images != NULL)
				image_grid_apply_scroll(gd, ru, rl,
				    f->scrolled);
#endif
		}
		for (i = 0; i < f->ndirty; i++) {
			u_int ry = f->dirty_rows[i].y;

			if (ry >= gd->sy)
				continue;
			grid_release_viewport_lines(gd, ry, 1);
			gd->viewport[ry] = f->viewport[i];
			f->viewport[i].celldata = NULL;
			f->viewport[i].extddata = NULL;
		}

		base->cx = f->cx;
		base->cy = f->cy;
		base->rupper = f->rupper;
		base->rlower = f->rlower;
		base->mode = f->mode;
		base->cstyle = f->cstyle;
		base->ccolour = f->ccolour;
		if (actor != NULL)
			actor->shell_hsize = f->hsize_hint;
		if (base->cx != old_cx || base->cy != old_cy)
			screen_write_schedule_offset(wp);

		if (wp->screen == &wp->base && !(wp->flags & PANE_REDRAW) &&
		    (f->scrolled != 0 || f->ndirty != 0)) {
			if (can_direct) {
				screen_write_redraw_pane_ranges(wp, f->scrolled,
				    f->scroll_rupper, f->scroll_rlower,
				    f->scroll_bg, f->dirty_rows, f->ndirty,
				    f->from_sync);
			} else if (wp->prompt != NULL && wp->window != NULL &&
			    window_pane_is_visible(wp) &&
			    f->sx == wp->sx && f->sy == wp->sy &&
			    !pane_actor_resize_pending(wp)) {
				/*
				 * Use span-aware damage rendering so an active
				 * pane prompt is composited without overwriting
				 * overlapping foreground floating panes.
				 */
				redraw_damage_window_signed(wp->window,
				    wp->xoff, wp->yoff, wp->sx, wp->sy, 0);
			} else if (wp->window == NULL ||
			    window_pane_is_visible(wp)) {
				wp->flags |= PANE_REDRAW;
			}
		}
		if (window_pane_scrollbar_visible(wp) &&
		    (hsize_changed || wp->sb_auto_visible))
			wp->flags |= PANE_REDRAWSCROLLBAR;

		pane_actor_frame_free(f);
		return;
	}

	if (gd == NULL || gd->sx != f->sx || gd->sy != f->sy) {
		if (base->write_list != NULL)
			screen_write_free_list(base);
		if (gd != NULL)
			grid_destroy(gd);
		base->grid = gd = grid_create(f->sx, f->sy, f->hlimit);
		resized = 1;
	} else {
		/*
		 * Free outgoing OSC 66 sized-text metadata BEFORE altering
		 * hsize/row_first so grid_free_lines() never tries to clear an
		 * old multirow block indexed in stale grid coordinates.
		 */
		if (gd->sized_text != NULL)
			text_sizing_free(gd);
#ifdef ENABLE_IMAGES
		if (gd->images != NULL)
			image_grid_free(gd);
#endif
		if (gd->rows != NULL) {
			/* Drop any temporary COW history snapshot from sync_screen! */
			grid_rows_release(gd);
			gd->hsize = 0;
		}
		gd->row_first = 0;
		gd->hlimit = f->hlimit;
		grid_free_lines(gd, 0, gd->sy);
	}
	gd->flags = f->grid_flags;
	if (base->saved_grid != NULL) {
		grid_destroy(base->saved_grid);
		base->saved_grid = NULL;
	}

	for (y = 0; y < f->sy; y++) {
		gd->viewport[y] = f->viewport[y];
		f->viewport[y].celldata = NULL;
		f->viewport[y].extddata = NULL;
	}

	gd->sized_text = f->sized_text;
	f->sized_text = NULL;
#ifdef ENABLE_IMAGES
	gd->images = f->images;
	f->images = NULL;
	if (gd->images != NULL)
		image_grid_prune_evicted(gd);
#endif

	base->cx = f->cx;
	base->cy = f->cy;
	base->rupper = f->rupper;
	base->rlower = f->rlower;
	base->mode = f->mode;
	base->cstyle = f->cstyle;
	base->ccolour = f->ccolour;
	if (actor != NULL)
		actor->shell_hsize = f->hsize_hint;
	if (base->cx != old_cx || base->cy != old_cy)
		screen_write_schedule_offset(wp);

	if (wp->screen == &wp->base &&
	    (wp->window == NULL || window_pane_is_visible(wp)))
		wp->flags |= PANE_REDRAW;
	if (window_pane_scrollbar_visible(wp) &&
	    (resized || hsize_changed || wp->sb_auto_visible))
		wp->flags |= PANE_REDRAWSCROLLBAR;

	pane_actor_frame_free(f);
}

/* Install a full COW sync snapshot onto wp->base (Main thread only). */
static void
pane_actor_install_snapshot(struct window_pane *wp, struct screen *snap,
    int had_pending)
{
	struct screen *base = &wp->base;

	if (base->write_list != NULL)
		screen_write_free_list(base);
	if (base->grid != NULL) {
		if (base->grid->hsize >= 4096)
			pane_actor_retire_grid(base->grid);
		else
			grid_destroy(base->grid);
	}
	if (base->saved_grid != NULL) {
		grid_destroy(base->saved_grid);
		base->saved_grid = NULL;
	}
	if (base->hyperlinks != NULL)
		hyperlinks_free(base->hyperlinks);
	free(base->tabs);

	base->grid = snap->grid;
	base->cx = snap->cx;
	base->cy = snap->cy;
	base->cstyle = snap->cstyle;
	base->default_cstyle = snap->default_cstyle;
	base->ccolour = snap->ccolour;
	base->default_ccolour = snap->default_ccolour;
	base->rupper = snap->rupper;
	base->rlower = snap->rlower;
	base->mode = snap->mode;
	base->default_mode = snap->default_mode;
	base->tabs = snap->tabs;
	base->hyperlinks = snap->hyperlinks;
	if (wp->actor != NULL && base->grid != NULL)
		wp->actor->shell_hsize = pane_actor_history_size(wp);
	if (had_pending && wp->screen == &wp->base)
		wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;
	free(snap);
}

/*
 * Pull authoritative ownership of wp->base + wp->ictx back to Main.
 * Strictly reserved for EOF delivery, pane teardown, and Live Upgrade quiesce.
 */
static void
pane_actor_stop_to_main(struct window_pane *wp, int for_destroy,
    int skip_resize)
{
	struct pane_actor		*actor = wp != NULL ? wp->actor : NULL;
	struct pane_render_frame	*f;
	struct screen			*stale_snap;
	int				 waiting = 0, moved_screen = 0;
	int				 had_pending_frame = 0;

	if (actor == NULL)
		return;

	__atomic_fetch_or(&actor->pause_req, PAUSE_ACQUIRE_MAIN,
	    __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&actor->cancel_resize, 1, __ATOMIC_RELEASE);
		pane_actor_wake_any_bg();
	}

	pthread_mutex_lock(&actor->ctrl_mutex);
	for (;;) {
		uint32_t st = __atomic_load_n(&actor->state, __ATOMIC_SEQ_CST);

		if (st == PA_MAIN_OWNED || st == PA_QUIESCED)
			break;
		if (st == PA_IDLE) {
			if (__atomic_compare_exchange_n(&actor->state, &st,
			    PA_MAIN_OWNED, 0, __ATOMIC_SEQ_CST,
			    __ATOMIC_SEQ_CST))
				break;
			continue;
		}
		if (!waiting) {
			__atomic_add_fetch(&pool.acquire_waiters, 1,
			    __ATOMIC_ACQ_REL);
			__atomic_add_fetch(&pool.urgent_epoch, 1,
			    __ATOMIC_SEQ_CST);
			waiting = 1;
			pane_actor_wake_any_bg();
			pthread_mutex_lock(&pool.vis_mutex);
			pthread_cond_broadcast(&pool.vis_cond);
			pthread_mutex_unlock(&pool.vis_mutex);
		}
		pthread_cond_wait(&actor->ctrl_cond, &actor->ctrl_mutex);
	}
	if (waiting) {
		if (__atomic_sub_fetch(&pool.acquire_waiters, 1,
		    __ATOMIC_ACQ_REL) == 0 &&
		    __atomic_load_n(&pool.vis_q_len, __ATOMIC_RELAXED) >
		    __atomic_load_n(&pool.vis_live, __ATOMIC_RELAXED))
			pane_actor_wake_any_bg();
	}
	__atomic_store_n(&actor->se_parked, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->alt_layout_waiting, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->live_resize_pending, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->resize_read_held, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pty_resize_waiting, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->cancel_resize, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->resize_completed, 0, __ATOMIC_RELEASE);
	actor->resize_gen++;
	/* Discard any pending sync_snapshot before moving authoritative screen. */
	stale_snap = actor->sync_snapshot;
	if (stale_snap != NULL) {
		actor->sync_snapshot = NULL;
		actor->sync_ready = 0;
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);
	if (stale_snap != NULL)
		pane_actor_snapshot_free(stale_snap);

	/*
	 * Consume any unconsumed viewport frame. If a completed synchronized
	 * frame (A) is pending in pending_frame OR already installed on
	 * wp->base awaiting paint (PANE_REDRAW set, MODE_SYNC clear) while
	 * live_screen is already in a subsequent synchronized update (B,
	 * MODE_SYNC active), paint A to attached visible clients before
	 * replacing wp->base with B so clients display A rather than stale
	 * pre-A output while B remains in flight.
	 */
	f = __atomic_exchange_n(&actor->pending_frame, NULL, __ATOMIC_ACQ_REL);
	{
		int flush_completed = 0;

		if (!for_destroy && actor->live_screen.grid != NULL &&
		    (actor->live_screen.mode & MODE_SYNC) &&
		    wp->window != NULL && wp->screen == &wp->base &&
		    __atomic_load_n(&actor->qos_tier, __ATOMIC_RELAXED) <=
		    PANE_QOS_VISIBLE) {
			if (f != NULL && f->sx == wp->sx && f->sy == wp->sy) {
				pane_actor_apply_frame(wp, f);
				f = NULL;
				flush_completed = 1;
			} else if (f == NULL && (wp->flags & PANE_REDRAW) &&
			    !(wp->base.mode & MODE_SYNC) &&
			    wp->base.grid != NULL &&
			    wp->base.grid->sx == wp->sx &&
			    wp->base.grid->sy == wp->sy) {
				flush_completed = 1;
			}
		}
		if (flush_completed) {
			struct client *c;

			TAILQ_FOREACH(c, &clients, entry) {
				if (c->session == NULL ||
				    (c->flags & (CLIENT_UNATTACHEDFLAGS|
				    CLIENT_SUSPENDED|
				    CLIENT_DEAD|CLIENT_EXITED)) ||
				    !(c->tty.flags & TTY_OPENED) ||
				    !redraw_client_has_window(c, wp->window))
					continue;
				redraw_pane(c, wp);
				server_client_reset_state(c);
			}
			wp->flags &= ~(PANE_REDRAW | PANE_REDRAWSCROLLBAR);
		}
		if (f != NULL) {
			had_pending_frame = 1;
			pane_actor_frame_free(f);
		}
	}

	if (actor->has_active_deadline) {
		actor->has_active_deadline = 0;
		__atomic_store_n(&actor->deadline_ms, 0, __ATOMIC_RELEASE);
		__atomic_sub_fetch(&pool.active_deadlines, 1, __ATOMIC_ACQ_REL);
	}

	/* Move authoritative screen & ictx back to wp->base / wp->ictx. */
	if (actor->live_screen.grid != NULL) {
		pane_actor_move_screen_to_main(wp, actor);
		moved_screen = 1;
		if (actor->ictx != NULL) {
			input_actor_restore_main(actor->ictx);
			actor->ictx = NULL;
		}
#ifdef ENABLE_IMAGES
		if (!for_destroy) {
			image_grid_prune_evicted(wp->base.grid);
			if (wp->base.saved_grid != NULL)
				image_grid_prune_evicted(wp->base.saved_grid);
			input_prune_evicted_images(wp->ictx);
		}
#endif
	}

	if (for_destroy) {
		/* Never fire pane/window events or run barriers on a dying window! */
		return;
	}

	/*
	 * Preserve MODE_SYNC deadline and full-viewport dirty indication ONLY
	 * on an actual worker -> Main screen transfer (never overwrite Main's
	 * active deadline on an idempotent re-acquire like capture-pane -P).
	 */
	if (moved_screen) {
		if (wp->base.mode & MODE_SYNC) {
			uint64_t now = mono_ns();

			screen_write_sync_mark_all_dirty(wp);
			wp->sync_deadline_ns = actor->sync_deadline_ns != 0 ?
			    actor->sync_deadline_ns : now + 1000000000ULL;
			if (now >= wp->sync_deadline_ns) {
				screen_write_arm_sync_timer(wp, 0);
			} else {
				uint64_t rem_us = (wp->sync_deadline_ns - now +
				    999ULL) / 1000ULL;
				if (rem_us == 0)
					rem_us = 1;
				screen_write_arm_sync_timer(wp, rem_us);
			}
		} else {
			wp->sync_deadline_ns = 0;
			if ((had_pending_frame || actor->viewport_dirty ||
			    actor->sync_flushed) && wp->screen == &wp->base)
				wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;
		}
		actor->viewport_dirty = 0;
		actor->sync_flushed = 0;
	}

	/* Complete any debounced or cancelled async live resize synchronously. */
	if (actor->resize_requested) {
		if (actor->resize_timer_armed) {
			evtimer_del(&actor->resize_timer);
			actor->resize_timer_armed = 0;
		}
		actor->resize_requested = 0;
		__atomic_store_n(&actor->live_resize_pending, 0,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->resize_read_held, 0,
		    __ATOMIC_RELEASE);
		if (!skip_resize && wp->base.grid != NULL &&
		    (wp->base.grid->sx != wp->sx ||
		    wp->base.grid->sy != wp->sy)) {
			screen_write_stop_sync(wp);
			screen_resize(&wp->base, wp->sx, wp->sy,
			    wp->base.saved_grid == NULL);
#ifdef ENABLE_IMAGES
			image_grid_resize_width(wp->base.grid, wp->sx);
#endif
		}
		actor->live_sx = wp->sx;
		actor->live_sy = wp->sy;
	}

	/* Sync accounted bytes & drain ALL side effects in exact order. */
	{
		uint64_t total = __atomic_load_n(
		    &actor->pub_meta.bytes_received, __ATOMIC_ACQUIRE);
		if (total > actor->main_accounted_bytes) {
			wp->last_output_time = time(NULL);
			actor->main_accounted_bytes = total;
		}
	}
	pane_actor_drain_se(wp, actor, 0);
}

static int
pane_actor_can_drain_se_locked(struct window_pane *wp, struct pane_actor *actor)
{
	struct window_mode_entry *wme;

	if (actor->in_drain_se)
		return (0);
	wme = TAILQ_FIRST(&wp->modes);
	if (wme != NULL && wme->screen == NULL)
		return (0);
	return (actor->se_head != actor->se_tail);
}

static int
pane_actor_can_drain_se(struct window_pane *wp, struct pane_actor *actor)
{
	struct window_mode_entry *wme;

	if (actor->in_drain_se)
		return (0);
	wme = TAILQ_FIRST(&wp->modes);
	if (wme != NULL && wme->screen == NULL)
		return (0);
	return (pane_actor_has_se(actor));
}

void
pane_actor_drain_pending_se(struct window_pane *wp)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor != NULL && pane_actor_can_drain_se(wp, actor))
		pane_actor_drain_se(wp, actor, 0);
}

/*
 * Execute an exclusive in-place command on actor->live_screen without ever
 * moving screen ownership to PA_MAIN_OWNED. Returns 1 if handled on the
 * actor, or 0 if the pane has no active actor (caller mutates wp->base).
 */
static int
pane_actor_exec_cmd(struct window_pane *wp, struct pane_actor_cmd *cmd)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	uint32_t		 st;
	int			 waiting = 0;

	if (actor == NULL)
		return (0);
	st = __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE);
	if (st == PA_MAIN_OWNED || st == PA_QUIESCED)
		return (0);

	if (cmd->cancel_resize) {
		if (actor->resize_timer_armed) {
			evtimer_del(&actor->resize_timer);
			actor->resize_timer_armed = 0;
		}
		if (__atomic_load_n(&actor->live_resize_pending,
		    __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&actor->cancel_resize, 1,
			    __ATOMIC_RELEASE);
			pane_actor_wake_any_bg();
		}
	}

	pthread_mutex_lock(&actor->ctrl_mutex);
	if (cmd->cancel_resize)
		actor->resize_gen++;
	actor->pending_cmd = cmd;
	cmd->done = 0;
	__atomic_fetch_or(&actor->pause_req, PAUSE_CMD, __ATOMIC_SEQ_CST);

	for (;;) {
		if (cmd->done)
			break;
		st = __atomic_load_n(&actor->state, __ATOMIC_SEQ_CST);
		if (st == PA_MAIN_OWNED || st == PA_QUIESCED) {
			actor->pending_cmd = NULL;
			__atomic_fetch_and(&actor->pause_req, ~PAUSE_CMD,
			    __ATOMIC_RELEASE);
			break;
		}
		if (st == PA_IDLE) {
			uint32_t exp = PA_IDLE;

			if (__atomic_compare_exchange_n(&actor->state, &exp,
			    PA_MAIN_OWNED, 0, __ATOMIC_SEQ_CST,
			    __ATOMIC_SEQ_CST)) {
				actor->pending_cmd = NULL;
				__atomic_fetch_and(&actor->pause_req,
				    ~PAUSE_CMD, __ATOMIC_RELEASE);
				if (waiting && __atomic_sub_fetch(
				    &pool.acquire_waiters, 1,
				    __ATOMIC_ACQ_REL) == 0 &&
				    __atomic_load_n(&pool.vis_q_len,
				    __ATOMIC_RELAXED) >
				    __atomic_load_n(&pool.vis_live,
				    __ATOMIC_RELAXED))
					pane_actor_wake_any_bg();
				waiting = 0;
				pthread_mutex_unlock(&actor->ctrl_mutex);

				pane_actor_run_cmd_body(actor, cmd);

				pthread_mutex_lock(&actor->ctrl_mutex);
				if (cmd->cancel_resize) {
					__atomic_store_n(
					    &actor->live_resize_pending, 0,
					    __ATOMIC_RELEASE);
					__atomic_store_n(
					    &actor->resize_read_held, 0,
					    __ATOMIC_RELEASE);
					__atomic_store_n(
					    &actor->pty_resize_waiting, 0,
					    __ATOMIC_RELEASE);
					__atomic_store_n(
					    &actor->cancel_resize, 0,
					    __ATOMIC_RELEASE);
					__atomic_store_n(
					    &actor->resize_completed, 0,
					    __ATOMIC_RELEASE);
				}
				if (actor->unread_off < actor->unread_len &&
				    !__atomic_load_n(&actor->se_parked,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(&actor->alt_layout_waiting,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(
				    &actor->live_resize_pending,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(&actor->pty_resize_waiting,
				    __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&actor->state,
					    PA_QUEUED, __ATOMIC_SEQ_CST);
					pane_actor_enqueue(actor, 0);
				} else {
					__atomic_store_n(&actor->state,
					    PA_IDLE, __ATOMIC_SEQ_CST);
					pane_actor_rearm_epoll(actor);
				}
				cmd->done = 1;
				break;
			}
			continue;
		}
		if (!waiting) {
			__atomic_add_fetch(&pool.acquire_waiters, 1,
			    __ATOMIC_ACQ_REL);
			__atomic_add_fetch(&pool.urgent_epoch, 1,
			    __ATOMIC_SEQ_CST);
			waiting = 1;
			pane_actor_wake_any_bg();
			pthread_mutex_lock(&pool.vis_mutex);
			pthread_cond_broadcast(&pool.vis_cond);
			pthread_mutex_unlock(&pool.vis_mutex);
		}
		pthread_cond_wait(&actor->ctrl_cond, &actor->ctrl_mutex);
	}
	if (waiting && __atomic_sub_fetch(&pool.acquire_waiters, 1,
	    __ATOMIC_ACQ_REL) == 0 &&
	    __atomic_load_n(&pool.vis_q_len, __ATOMIC_RELAXED) >
	    __atomic_load_n(&pool.vis_live, __ATOMIC_RELAXED))
		pane_actor_wake_any_bg();
	pthread_mutex_unlock(&actor->ctrl_mutex);

	if (!cmd->done)
		return (0);
	if (cmd->cancel_resize) {
		actor->resize_requested = 0;
		if (cmd->sx != 0 && cmd->sy != 0) {
			actor->live_sx = cmd->sx;
			actor->live_sy = cmd->sy;
		}
	}
	if (cmd->shell_snap != NULL) {
		pane_actor_install_snapshot(wp, cmd->shell_snap, 1);
		cmd->shell_snap = NULL;
	}
	if (cmd->snap != NULL && !cmd->is_private) {
		pane_actor_install_snapshot(wp, cmd->snap, 1);
		cmd->snap = NULL;
	}
	return (1);
}

int
pane_actor_clear_history(struct window_pane *wp, int reset_hyperlinks)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_actor_cmd	 cmd;

	if (actor == NULL)
		return (0);
	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_CLEAR_HISTORY;
	cmd.flag = reset_hyperlinks;
	cmd.cancel_resize = 1;
	if (actor->resize_requested ||
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		cmd.sx = wp->sx;
		cmd.sy = wp->sy;
	}
	return (pane_actor_exec_cmd(wp, &cmd));
}

int
pane_actor_reset(struct window_pane *wp)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_actor_cmd	 cmd;

	if (actor == NULL)
		return (0);
	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_RESET;
	cmd.flag = (options_get_number(global_options, "extended-keys") == 2);
	cmd.cancel_resize = 1;
	if (actor->resize_requested ||
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		cmd.sx = wp->sx;
		cmd.sy = wp->sy;
	}
	return (pane_actor_exec_cmd(wp, &cmd));
}

int
pane_actor_trim_history(struct window_pane *wp)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_actor_cmd	 cmd;

	if (actor == NULL)
		return (0);
	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_TRIM_HISTORY;
	cmd.cancel_resize = 1;
	if (actor->resize_requested ||
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		cmd.sx = wp->sx;
		cmd.sy = wp->sy;
	}
	return (pane_actor_exec_cmd(wp, &cmd));
}

int
pane_actor_set_history_limit(struct window_pane *wp, u_int limit,
    u_int *old_hsize, u_int *new_hsize)
{
	struct pane_actor_cmd	cmd;

	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_SET_HLIMIT;
	cmd.hlimit = limit;
	if (!pane_actor_exec_cmd(wp, &cmd))
		return (0);
	if (wp->base.grid != NULL)
		wp->base.grid->hlimit = limit;
	if (old_hsize != NULL)
		*old_hsize = cmd.old_hsize;
	if (new_hsize != NULL)
		*new_hsize = cmd.new_hsize;
	return (1);
}

int
pane_actor_set_default_cursor(struct window_pane *wp, int ccolour, int cstyle,
    int mode)
{
	struct pane_actor_cmd	cmd;

	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_SET_DEFAULT_CURSOR;
	cmd.ccolour = ccolour;
	cmd.cstyle = cstyle;
	cmd.mode = mode;
	return (pane_actor_exec_cmd(wp, &cmd));
}

int
pane_actor_resize_sync(struct window_pane *wp, u_int sx, u_int sy, u_int osx)
{
	struct pane_actor_cmd	cmd;

	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_RESIZE;
	cmd.sx = sx;
	cmd.sy = sy;
	cmd.osx = osx;
	cmd.cancel_resize = 1;
	return (pane_actor_exec_cmd(wp, &cmd));
}

int
pane_actor_copy_pending(struct window_pane *wp, u_char **data_out,
    size_t *len_out)
{
	struct pane_actor_cmd	cmd;

	*data_out = NULL;
	*len_out = 0;
	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_COPY_PENDING;
	if (!pane_actor_exec_cmd(wp, &cmd))
		return (0);
	*data_out = cmd.pending_buf;
	*len_out = cmd.pending_len;
	return (1);
}

struct screen *
pane_actor_capture_alt_snapshot(struct window_pane *wp, int *had_alt_out)
{
	struct pane_actor_cmd	cmd;

	if (had_alt_out != NULL)
		*had_alt_out = -1;
	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_SNAP_ALT;
	cmd.is_private = 1;
	if (!pane_actor_exec_cmd(wp, &cmd))
		return (NULL);
	if (had_alt_out != NULL)
		*had_alt_out = cmd.had_alt;
	return (cmd.snap);
}

/* Flush any pending debounced/async width resize in-place and take a snapshot. */
static struct screen *
pane_actor_flush_resize_and_snap(struct window_pane *wp, int need_history,
    int is_private)
{
	struct pane_actor_cmd	cmd;

	memset(&cmd, 0, sizeof cmd);
	cmd.type = PANE_CMD_FLUSH_RESIZE_SNAP;
	cmd.sx = wp->sx;
	cmd.sy = wp->sy;
	cmd.flag = need_history;
	cmd.is_private = is_private;
	cmd.cancel_resize = 1;
	if (!pane_actor_exec_cmd(wp, &cmd))
		return (NULL);
	return (is_private ? cmd.snap : NULL);
}

/*
 * Fast read-only screen synchronization (for capture-pane, copy-mode entry,
 * window_pane_search, choose-tree preview, or HIDDEN->VISIBLE first frame).
 * When is_private is set, returns an isolated COW snapshot for the caller to
 * free via pane_actor_snapshot_free() without modifying wp->base or damage.
 */
static struct screen *
pane_actor_sync_internal(struct window_pane *wp, int need_history,
    int is_private)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct screen		*snap = NULL;
	uint32_t		 st, bit;
	int			 had_pending = 0;

	if (actor == NULL)
		return (NULL);

retry:
	if (pane_actor_can_drain_se(wp, actor))
		pane_actor_drain_se(wp, actor, 0);

	st = __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE);
	if (st == PA_MAIN_OWNED || st == PA_QUIESCED)
		return (NULL);

	/* If waiting on a pending width resize, flush in-place on the actor. */
	if (need_history && (actor->resize_timer_armed ||
	    (actor->resize_requested && st == PA_IDLE))) {
		return (pane_actor_flush_resize_and_snap(wp, need_history,
		    is_private));
	}

	/* Serialize under ctrl_mutex: fast PA_IDLE snapshot or bounded worker sync. */
	bit = need_history ? PAUSE_SYNC_SNAP : PAUSE_SYNC_VIEWPORT;
	pthread_mutex_lock(&actor->ctrl_mutex);
	actor->sync_want_history = need_history;
	actor->sync_private = is_private;
	actor->sync_ready = 0;
	__atomic_fetch_or(&actor->pause_req, bit, __ATOMIC_SEQ_CST);

	{
	int waiting = 0;

	for (;;) {
		if (actor->sync_ready) {
			snap = actor->sync_snapshot;
			had_pending = actor->sync_had_pending;
			actor->sync_snapshot = NULL;
			actor->sync_had_pending = 0;
			actor->sync_ready = 0;
			break;
		}
		st = __atomic_load_n(&actor->state, __ATOMIC_SEQ_CST);
		if (st == PA_MAIN_OWNED || st == PA_QUIESCED) {
			__atomic_fetch_and(&actor->pause_req, ~bit,
			    __ATOMIC_RELEASE);
			break;
		}
		if (st == PA_IDLE) {
			uint32_t exp = PA_IDLE;

			if (__atomic_load_n(&actor->alt_layout_waiting,
			    __ATOMIC_ACQUIRE) &&
			    pane_actor_can_drain_se_locked(wp, actor)) {
				__atomic_fetch_and(&actor->pause_req, ~bit,
				    __ATOMIC_RELEASE);
				if (waiting && __atomic_sub_fetch(
				    &pool.acquire_waiters, 1,
				    __ATOMIC_ACQ_REL) == 0 &&
				    __atomic_load_n(&pool.vis_q_len,
				    __ATOMIC_RELAXED) >
				    __atomic_load_n(&pool.vis_live,
				    __ATOMIC_RELAXED))
					pane_actor_wake_any_bg();
				pthread_mutex_unlock(&actor->ctrl_mutex);
				goto retry;
			}
			if (need_history && (actor->resize_requested ||
			    __atomic_load_n(&actor->live_resize_pending,
			    __ATOMIC_ACQUIRE))) {
				__atomic_fetch_and(&actor->pause_req, ~bit,
				    __ATOMIC_RELEASE);
				if (waiting && __atomic_sub_fetch(
				    &pool.acquire_waiters, 1,
				    __ATOMIC_ACQ_REL) == 0 &&
				    __atomic_load_n(&pool.vis_q_len,
				    __ATOMIC_RELAXED) >
				    __atomic_load_n(&pool.vis_live,
				    __ATOMIC_RELAXED))
					pane_actor_wake_any_bg();
				pthread_mutex_unlock(&actor->ctrl_mutex);
				return (pane_actor_flush_resize_and_snap(wp,
				    need_history, is_private));
			}
			if (__atomic_compare_exchange_n(&actor->state, &exp,
			    PA_MAIN_OWNED, 0, __ATOMIC_SEQ_CST,
			    __ATOMIC_SEQ_CST)) {
				__atomic_fetch_and(&actor->pause_req, ~bit,
				    __ATOMIC_RELEASE);
				if (waiting && __atomic_sub_fetch(
				    &pool.acquire_waiters, 1,
				    __ATOMIC_ACQ_REL) == 0 &&
				    __atomic_load_n(&pool.vis_q_len,
				    __ATOMIC_RELAXED) >
				    __atomic_load_n(&pool.vis_live,
				    __ATOMIC_RELAXED))
					pane_actor_wake_any_bg();
				pthread_mutex_unlock(&actor->ctrl_mutex);
				snap = pane_actor_take_sync_snapshot(actor,
				    need_history, is_private, &had_pending);
				__atomic_store_n(&actor->state, PA_IDLE,
				    __ATOMIC_SEQ_CST);
				if (!__atomic_load_n(&actor->se_parked,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(&actor->alt_layout_waiting,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(&actor->live_resize_pending,
				    __ATOMIC_ACQUIRE))
					pane_actor_rearm_epoll(actor);
				if (pane_actor_can_drain_se(wp, actor))
					pane_actor_drain_se(wp, actor, 0);
				if (is_private)
					return (snap);
				pane_actor_install_snapshot(wp, snap,
				    had_pending);
				return (NULL);
			}
			continue;
		}
		if (!waiting) {
			__atomic_add_fetch(&pool.acquire_waiters, 1,
			    __ATOMIC_ACQ_REL);
			__atomic_add_fetch(&pool.urgent_epoch, 1,
			    __ATOMIC_SEQ_CST);
			waiting = 1;
			pane_actor_wake_any_bg();
			pthread_mutex_lock(&pool.vis_mutex);
			pthread_cond_broadcast(&pool.vis_cond);
			pthread_mutex_unlock(&pool.vis_mutex);
		}
		pthread_cond_wait(&actor->ctrl_cond, &actor->ctrl_mutex);
	}
	if (waiting && __atomic_sub_fetch(&pool.acquire_waiters, 1,
	    __ATOMIC_ACQ_REL) == 0 &&
	    __atomic_load_n(&pool.vis_q_len, __ATOMIC_RELAXED) >
	    __atomic_load_n(&pool.vis_live, __ATOMIC_RELAXED))
		pane_actor_wake_any_bg();
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);

	if (pane_actor_can_drain_se(wp, actor))
		pane_actor_drain_se(wp, actor, 0);
	if (is_private)
		return (snap);
	if (snap != NULL)
		pane_actor_install_snapshot(wp, snap, had_pending);
	return (NULL);
}

static void
pane_actor_sync_screen(struct window_pane *wp, int need_history)
{
	(void)pane_actor_sync_internal(wp, need_history, 0);
}

struct screen *
pane_actor_capture_snapshot(struct window_pane *wp, int need_history)
{
	return (pane_actor_sync_internal(wp, need_history, 1));
}

/*
 * Fast viewport-only snapshot for read-only UI/format callers (format.c,
 * choose-tree, window-panes, window-client) that only inspect viewport cells,
 * cursor position, and hyperlinks. When a VISIBLE pane is idle with no pending
 * frame, resize, park state, or MODE_SYNC update, wp->base already holds the
 * exact latest viewport mirror, so return NULL to read wp->base directly with
 * zero cross-thread PAUSE_CMD round-trip or grid allocation.
 */
struct screen *
pane_actor_capture_viewport_fast(struct window_pane *wp)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;

	if (actor == NULL)
		return (NULL);
	if (__atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE) <=
	    PANE_QOS_VISIBLE &&
	    __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE) == PA_IDLE &&
	    __atomic_load_n(&actor->pending_frame, __ATOMIC_ACQUIRE) == NULL &&
	    !__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->alt_layout_waiting, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->pty_resize_waiting, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->has_unread, __ATOMIC_ACQUIRE) &&
	    !(__atomic_load_n(&actor->pub_meta.mode, __ATOMIC_ACQUIRE) &
	    MODE_SYNC) &&
	    wp->base.grid != NULL &&
	    wp->base.grid->sx == wp->sx && wp->base.grid->sy == wp->sy)
		return (NULL);
	return (pane_actor_sync_internal(wp, 0, 1));
}

void
pane_actor_snapshot_free(struct screen *snap)
{
	if (snap == NULL)
		return;
	if (snap->grid != NULL) {
		pane_actor_retire_grid(snap->grid);
		snap->grid = NULL;
	}
	pane_actor_screen_free_partial(snap);
}

/* Process one woken actor inside Main's unified Global Tick Budget drain pass. */
static void
pane_actor_main_process_one(struct pane_actor *actor)
{
	struct window_pane		*wp = actor->wp;
	struct pane_render_frame	*f;
	struct pane_copy_job		*cjob = NULL;
	struct pane_search_job		*sjump = NULL, *smarks = NULL;

	/* 1. Drain up to 256 side effects (preserving exact order). */
	pane_actor_drain_se(wp, actor, 256);

	/* 1b. Unpark actor if side-effect ring drained below low watermark. */
	if (__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE)) {
		pthread_mutex_lock(&actor->ctrl_mutex);
		if (__atomic_load_n(&actor->se_parked, __ATOMIC_RELAXED)) {
			u_int used = (actor->se_head - actor->se_tail) &
			    (actor->se_cap - 1);
			if (used < PANE_SE_LOW_ITEMS &&
			    actor->se_payload_bytes < PANE_SE_LOW_BYTES) {
				uint32_t exp = PA_IDLE;
				int pending_res = __atomic_load_n(
				    &actor->live_resize_pending,
				    __ATOMIC_ACQUIRE);

				__atomic_store_n(&actor->se_parked, 0,
				    __ATOMIC_RELEASE);
				if ((pending_res ?
				    !__atomic_load_n(&actor->cancel_resize,
				    __ATOMIC_ACQUIRE) :
				    (!__atomic_load_n(
				    &actor->alt_layout_waiting,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(&actor->pty_resize_waiting,
				    __ATOMIC_ACQUIRE))) &&
				    __atomic_compare_exchange_n(&actor->state,
				    &exp, PA_QUEUED, 0, __ATOMIC_SEQ_CST,
				    __ATOMIC_RELAXED))
					pane_actor_enqueue(actor,
					    pending_res ? 1 : 0);
			}
		}
		pthread_mutex_unlock(&actor->ctrl_mutex);
	}

	/* 2. Complete any finished copy-mode async resize or search jobs. */
	pthread_mutex_lock(&actor->ctrl_mutex);
	cjob = actor->copy_complete;
	actor->copy_complete = NULL;
	sjump = actor->search_complete[PANE_SEARCH_KIND_JUMP];
	actor->search_complete[PANE_SEARCH_KIND_JUMP] = NULL;
	smarks = actor->search_complete[PANE_SEARCH_KIND_MARKS];
	actor->search_complete[PANE_SEARCH_KIND_MARKS] = NULL;
	pthread_mutex_unlock(&actor->ctrl_mutex);
	if (cjob != NULL)
		window_copy_actor_finish(wp, cjob);
	if (sjump != NULL)
		window_copy_search_actor_finish(wp, sjump);
	if (smarks != NULL)
		window_copy_search_actor_finish(wp, smarks);

	/* 3. Handle completed async live resize (generation-checked!). */
	if (__atomic_exchange_n(&actor->resize_completed, 0,
	    __ATOMIC_ACQ_REL) != 0) {
		uint64_t cgen, cur_gen;
		u_int csx, csy;

		pthread_mutex_lock(&actor->ctrl_mutex);
		csx = actor->completed_sx;
		csy = actor->completed_sy;
		cgen = actor->completed_gen;
		cur_gen = actor->resize_gen;
		pthread_mutex_unlock(&actor->ctrl_mutex);
		if (cgen == cur_gen) {
			actor->live_sx = csx;
			actor->live_sy = csy;
			if (actor->resize_requested) {
				if (actor->live_sx != wp->sx ||
				    actor->live_sy != wp->sy) {
					if (!actor->resize_timer_armed &&
					    !__atomic_load_n(
					    &actor->live_resize_pending,
					    __ATOMIC_ACQUIRE)) {
						struct timeval tv = {
						    .tv_usec =
						    PANE_RESIZE_DEBOUNCE_US
						};
						if (evtimer_add(
						    &actor->resize_timer,
						    &tv) == 0)
							actor->resize_timer_armed = 1;
					}
				} else if (!actor->resize_timer_armed) {
					actor->resize_requested = 0;
				}
			}
			wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;
		}
	}

	/* 4. Consume latest published Viewport-Only render frame (auto-coalesced). */
	f = __atomic_exchange_n(&actor->pending_frame, NULL, __ATOMIC_ACQ_REL);
	if (f != NULL) {
		if (__atomic_load_n(&actor->qos_tier, __ATOMIC_RELAXED) <=
		    PANE_QOS_VISIBLE)
			pane_actor_apply_frame(wp, f);
		else
			pane_actor_frame_free(f);
	}

	/* 6. If more side effects remain, keep actor queued for next tick. */
	if (pane_actor_has_se(actor))
		pane_actor_notify_main(actor);

	/* 7. Deliver EOF last (after all preceding output & side effects). */
	if (actor->eof_delivered && !actor->eof_notified) {
		int skip_resize = !options_get_number(wp->options,
		    "remain-on-exit") &&
		    (wp->flags & PANE_STATUSREADY) &&
		    (wp->pipe_fd == -1 || wp->pipe_event == NULL ||
		    EVBUFFER_LENGTH(wp->pipe_event->output) == 0) &&
		    wp->wait_item == NULL && wp->editor == NULL;

		actor->eof_notified = 1;
		pane_actor_stop_to_main(wp, 0, skip_resize);
		window_pane_io_eof(wp); /* May destroy wp & actor! */
	}
}

#ifdef ENABLE_IMAGES
/* Notify Main that global image eviction occurred (callable from any thread). */
void
pane_actor_notify_image_evict(void)
{
	__atomic_store_n(&pool.image_evict_pending, 1, __ATOMIC_RELEASE);
	if (!pool.started)
		return;
	if (__atomic_exchange_n(&pool.main_notified_efd, 1,
	    __ATOMIC_ACQ_REL) == 0)
		os_notify_poke(&pool.main_notify);
}

/* Sweep evicted image tombstones on Main and nudge idle image-bearing actors. */
static void
pane_actor_handle_image_evict(void)
{
	struct client			*c;
	struct window_pane		*wp;
	struct window_mode_entry	*wme;
	struct pane_actor		*a;

	TAILQ_FOREACH(c, &clients, entry)
		image_tty_free(&c->tty, 1);

	RB_FOREACH(wp, window_pane_tree, &all_window_panes) {
		TAILQ_FOREACH(wme, &wp->modes, entry)
			window_copy_prune_evicted_images(wme);
		a = wp->actor;
		if (a == NULL || __atomic_load_n(&a->state,
		    __ATOMIC_ACQUIRE) == PA_MAIN_OWNED) {
			image_grid_prune_evicted(wp->base.grid);
			if (wp->base.saved_grid != NULL)
				image_grid_prune_evicted(wp->base.saved_grid);
			input_prune_evicted_images(wp->ictx);
		} else {
			/* Prune Main's display shell immediately. */
			image_grid_prune_evicted(wp->base.grid);
			if (__atomic_load_n(&a->has_images, __ATOMIC_ACQUIRE)) {
				uint32_t exp = PA_IDLE;

				if (__atomic_compare_exchange_n(&a->state, &exp,
				    PA_QUEUED, 0, __ATOMIC_SEQ_CST,
				    __ATOMIC_RELAXED))
					pane_actor_enqueue(a, 0);
			}
		}
	}

	TAILQ_FOREACH(c, &clients, entry)
		server_redraw_client(c);
}

/* Drain pending image eviction on Main even when worker pool has not started. */
void
pane_actor_poll_image_evict(void)
{
	if (__atomic_load_n(&pool.image_evict_pending, __ATOMIC_ACQUIRE) &&
	    __atomic_exchange_n(&pool.image_evict_pending, 0, __ATOMIC_ACQ_REL))
		pane_actor_handle_image_evict();
}
#endif

/*
 * Unified Main Coordinator Drain Pass (1 shared eventfd, 350us hard budget).
 * Strictly serves P1 Focused -> P2 Visible -> P3 Background (cross-tick RR).
 */
static void
pane_actor_main_drain_cb(__unused int fd, __unused short events,
    __unused void *arg)
{
	struct pane_actor	*list, *actor, *next;
	struct pane_capture_job	*cap_list, *capjob;
	uint64_t		 t0 = mono_ns();
	int			 tier, more = 0;
	int			 ran_tier[3] = { 0, 0, 0 };

	os_notify_drain(&pool.main_notify);
	__atomic_store_n(&pool.main_notified_efd, 0, __ATOMIC_SEQ_CST);

#ifdef ENABLE_IMAGES
	if (__atomic_exchange_n(&pool.image_evict_pending, 0, __ATOMIC_ACQ_REL))
		pane_actor_handle_image_evict();
#endif

	if (__atomic_exchange_n(&pool.epoll_failed, 0, __ATOMIC_ACQ_REL)) {
		int err = __atomic_load_n(&pool.poller_errno, __ATOMIC_ACQUIRE);

		fatalx("pane poller (%s) failed: %s (errno=%d)",
		    os_poller_thread_name(), strerror(err), err);
	}

	/* Steal newly notified actors + completed async captures into Main. */
	pthread_mutex_lock(&pool.main_ready_mutex);
	list = pool.main_ready_head;
	pool.main_ready_head = pool.main_ready_tail = NULL;
	cap_list = pool.capture_complete_head;
	pool.capture_complete_head = pool.capture_complete_tail = NULL;
	pthread_mutex_unlock(&pool.main_ready_mutex);

	while ((capjob = cap_list) != NULL) {
		cap_list = capjob->next;
		capjob->next = NULL;
		if (pool.capture_active > 0)
			pool.capture_active--;
		cmd_capture_pane_actor_finish(capjob, 0);
	}

	for (actor = list; actor != NULL; actor = next) {
		uint32_t t = __atomic_load_n(&actor->qos_tier,
		    __ATOMIC_RELAXED);
		if (t > PANE_QOS_BACKGROUND)
			t = PANE_QOS_BACKGROUND;
		next = actor->main_next;
		actor->main_next = NULL;
		if (pool.main_q_tail[t] != NULL)
			pool.main_q_tail[t]->main_next = actor;
		else
			pool.main_q_head[t] = actor;
		pool.main_q_tail[t] = actor;
	}

	/*
	 * Starvation guard: if higher-priority traffic exhausted the 350us
	 * budget on two consecutive callbacks while P2 (visible unfocused) or
	 * P3 (background) work is queued, service one actor from each starved
	 * tier first so replies, EOF delivery, and unparking always progress.
	 */
	for (tier = PANE_QOS_VISIBLE; tier <= PANE_QOS_BACKGROUND; tier++) {
		if (pool.main_skip[tier] >= 2 &&
		    pool.main_q_head[tier] != NULL) {
			actor = pool.main_q_head[tier];
			pool.main_q_head[tier] = actor->main_next;
			if (pool.main_q_head[tier] == NULL)
				pool.main_q_tail[tier] = NULL;
			actor->main_next = NULL;
			__atomic_store_n(&actor->main_notified, 0,
			    __ATOMIC_RELEASE);
			pane_actor_main_process_one(actor);
			ran_tier[tier] = 1;
			pool.main_skip[tier] = 0;
		}
	}

	for (tier = 0; tier < 3; tier++) {
		while ((actor = pool.main_q_head[tier]) != NULL) {
			pool.main_q_head[tier] = actor->main_next;
			if (pool.main_q_head[tier] == NULL)
				pool.main_q_tail[tier] = NULL;
			actor->main_next = NULL;
			__atomic_store_n(&actor->main_notified, 0,
			    __ATOMIC_RELEASE);

			pane_actor_main_process_one(actor);
			ran_tier[tier] = 1;
			pool.main_skip[tier] = 0;

			if (mono_ns() - t0 >= PANE_MAIN_BUDGET_NS) {
				int st_tier;

				for (st_tier = PANE_QOS_VISIBLE;
				    st_tier <= PANE_QOS_BACKGROUND;
				    st_tier++) {
					if (!ran_tier[st_tier] &&
					    pool.main_q_head[st_tier] != NULL)
						pool.main_skip[st_tier]++;
				}
				more = 1;
				goto out;
			}
		}
	}
	pool.main_skip[PANE_QOS_VISIBLE] = 0;
	pool.main_skip[PANE_QOS_BACKGROUND] = 0;

out:
	hyperlinks_gc();
	if (!more) {
		for (tier = 0; tier < 3; tier++) {
			if (pool.main_q_head[tier] != NULL) {
				more = 1;
				break;
			}
		}
	}
	if (more && __atomic_exchange_n(&pool.main_notified_efd, 1,
	    __ATOMIC_ACQ_REL) == 0)
		os_notify_poke(&pool.main_notify);
}

/*
 * Refresh client-attached visibility tiers for all panes (called once per
 * server_client_loop before redraw). Lazy-spawns V visible fast-lane threads
 * and immediately syncs first viewport frame when a pane transitions
 * HIDDEN -> VISIBLE/FOCUSED.
 */
void
pane_actor_refresh_visibility(void)
{
	struct client		*c;
	struct window		*w;
	struct window_pane	*wp;
	struct pane_actor	*a;
	uint64_t		 epoch;
	u_int			 vis_count = 0;
#ifdef ENABLE_IMAGES
	u_int			 sixel_cw = 0, sixel_ch = 0;
#endif

#ifdef ENABLE_IMAGES
	if (__atomic_exchange_n(&pool.image_evict_pending, 0, __ATOMIC_ACQ_REL))
		pane_actor_handle_image_evict();
#endif
	if (pool.all_actors == NULL) {
#ifdef ENABLE_IMAGES
		sixel_set_client_cell(0, 0);
#endif
		return;
	}
	epoch = ++pool.vis_epoch;

	TAILQ_FOREACH(c, &clients, entry) {
		if (c->session == NULL || c->session->curw == NULL ||
		    (c->flags & CLIENT_UNATTACHEDFLAGS))
			continue;
#ifdef ENABLE_IMAGES
		if (sixel_cw == 0 && sixel_select(&c->tty)) {
			sixel_cw = c->tty.xpixel;
			sixel_ch = c->tty.ypixel;
		}
#endif
		w = c->session->curw->window;
		if (w == NULL)
			continue;
		TAILQ_FOREACH(wp, &w->panes, entry) {
			a = wp->actor;
			if (a == NULL || !window_pane_is_visible(wp))
				continue;
			if (a->vis_epoch != epoch) {
				a->vis_epoch = epoch;
				vis_count++;
				a->last_qos_tier = (wp == w->active) ?
				    PANE_QOS_FOCUSED : PANE_QOS_VISIBLE;
			} else if (wp == w->active) {
				a->last_qos_tier = PANE_QOS_FOCUSED;
			}
		}
	}
#ifdef ENABLE_IMAGES
	sixel_set_client_cell(sixel_cw, sixel_ch);
#endif

	if (vis_count != 0)
		pane_pool_ensure_vis_workers(vis_count);

	for (a = pool.all_actors; a != NULL; a = a->all_next) {
		uint32_t new_tier = (a->vis_epoch == epoch) ?
		    a->last_qos_tier : PANE_QOS_BACKGROUND;
		uint32_t old_tier = __atomic_load_n(&a->qos_tier,
		    __ATOMIC_RELAXED);
		uint32_t st = __atomic_load_n(&a->state, __ATOMIC_ACQUIRE);

		a->last_qos_tier = new_tier;
		if (new_tier == old_tier)
			continue;
		__atomic_store_n(&a->qos_tier, new_tier, __ATOMIC_RELEASE);

		if (old_tier == PANE_QOS_BACKGROUND &&
		    new_tier <= PANE_QOS_VISIBLE) {
			/* Transitioned HIDDEN -> VISIBLE: sync viewport directly. */
			if (st != PA_MAIN_OWNED && st != PA_QUIESCED)
				pane_actor_sync_screen(a->wp, 0);
			if (a->wp->screen == &a->wp->base)
				a->wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;
		} else if (old_tier <= PANE_QOS_VISIBLE &&
		    new_tier == PANE_QOS_BACKGROUND) {
			/* Transitioned VISIBLE -> HIDDEN: discard queued frame & stay in M pool. */
			struct pane_render_frame *f = __atomic_exchange_n(
			    &a->pending_frame, NULL, __ATOMIC_ACQ_REL);
			pane_actor_frame_free(f);
			__atomic_store_n(&a->force_full_frame, 1,
			    __ATOMIC_RELEASE);
		}
	}
}

int
pane_actor_start(struct window_pane *wp)
{
	struct pane_actor	*actor;
	uint32_t		 tier;

	if (wp == NULL || wp->fd == -1)
		return (0);
	if (wp->actor != NULL)
		return (__atomic_load_n(&wp->actor->state, __ATOMIC_ACQUIRE) !=
		    PA_MAIN_OWNED);
	if (!pane_pool_ensure_started())
		return (0);

	tier = pane_actor_compute_tier(wp);
	actor = xcalloc(1, sizeof *actor);
	actor->wp = wp;
	actor->pty_fd = wp->fd;
	actor->preferred_worker = pool.rr_assign++;
	actor->state = PA_MAIN_OWNED;
	actor->qos_tier = tier;
	actor->last_qos_tier = tier;
	actor->pipe_out_gen = (wp->pipe_fd != -1 && wp->pipe_out) ?
	    wp->pipe_gen : 0;
	actor->se_cap = PANE_SE_RING_CAP;
	actor->se_ring = xcalloc(actor->se_cap, sizeof *actor->se_ring);
	pthread_mutex_init(&actor->ctrl_mutex, NULL);
	pthread_cond_init(&actor->ctrl_cond, NULL);
	evtimer_set(&actor->resize_timer, pane_actor_resize_timer_cb, actor);

	actor->all_next = pool.all_actors;
	pool.all_actors = actor;
	pool.active_panes++;
	wp->actor = actor;

	pane_pool_ensure_bg_workers(pool.active_panes);
	if (tier <= PANE_QOS_VISIBLE)
		pane_pool_ensure_vis_workers(1);
	pane_actor_refresh_config(wp);

	if (pane_actor_eligible_for_pool(wp) &&
	    pane_actor_handover_to_pool(wp))
		return (1);
	{
		int saved = errno;

		pane_actor_destroy(wp);
		errno = saved != 0 ? saved : EIO;
	}
	return (0);
}

/*
 * Cancel all copy-mode reflow jobs for actor and purge any still-queued jobs
 * directly from pool.copy_head so Main never blocks waiting on queued jobs.
 * Caller must hold actor->ctrl_mutex (Level 1); acquires pool.reflow_mutex
 * (Level 2) briefly and returns a list of purged jobs to free outside locks.
 */
static struct pane_copy_job *
pane_actor_cancel_and_purge_copy_locked(struct pane_actor *actor,
    int *had_jobs_out)
{
	struct pane_copy_job	*j, *purged = NULL, **qlink, **alink;
	int			 had = 0;

	for (j = actor->copy_active; j != NULL; j = j->actor_next) {
		__atomic_store_n(&j->cancel_req, 1, __ATOMIC_RELEASE);
		had = 1;
	}
	if (actor->copy_complete != NULL)
		had = 1;

	pthread_mutex_lock(&pool.reflow_mutex);
	qlink = &pool.copy_head;
	while (*qlink != NULL) {
		j = *qlink;
		if (j->actor != actor) {
			qlink = &j->next;
			continue;
		}
		*qlink = j->next;
		if (pool.copy_tail == j) {
			pool.copy_tail = (qlink == &pool.copy_head) ? NULL :
			    (struct pane_copy_job *)((char *)qlink -
			    offsetof(struct pane_copy_job, next));
		}
		__atomic_sub_fetch(&pool.reflow_pending, 1, __ATOMIC_ACQ_REL);
		for (alink = &actor->copy_active; *alink != NULL;
		    alink = &(*alink)->actor_next) {
			if (*alink == j) {
				*alink = j->actor_next;
				j->actor_next = NULL;
				break;
			}
		}
		if (actor->copy_jobs_inflight > 0)
			actor->copy_jobs_inflight--;
		j->next = purged;
		purged = j;
	}
	pthread_mutex_unlock(&pool.reflow_mutex);

	if (had_jobs_out != NULL)
		*had_jobs_out = had;
	return (purged);
}

static void
pane_actor_free_purged_copy_jobs(struct pane_copy_job *purged)
{
	struct pane_copy_job *j;

	while ((j = purged) != NULL) {
		purged = j->next;
		pane_actor_copy_job_free(j);
	}
}

/*
 * Cancel matching in-flight copy-mode search jobs for actor and purge queued
 * ones directly from pool.search_head so teardown/cancel never stalls behind
 * unrelated P4 work. Caller holds actor->ctrl_mutex (Level 1).
 */
static struct pane_search_job *
pane_actor_cancel_and_purge_search_locked(struct pane_actor *actor,
    uint32_t mask, struct pane_search_job **comp_out)
{
	struct pane_search_job	*j, *purged = NULL, *comp = NULL;
	struct pane_search_job	**qlink, **alink;
	int			 k;

	for (k = 0; k < 2; k++) {
		if ((mask & (1U << k)) == 0)
			continue;
		actor->search_latest_token[k] = 0;
		if (actor->search_complete[k] != NULL) {
			actor->search_complete[k]->next = comp;
			comp = actor->search_complete[k];
			actor->search_complete[k] = NULL;
		}
	}
	for (j = actor->search_active; j != NULL; j = j->actor_next) {
		if (mask & (1U << j->kind))
			__atomic_store_n(&j->cancel_req, 1, __ATOMIC_RELEASE);
	}

	pthread_mutex_lock(&pool.reflow_mutex);
	qlink = &pool.search_head;
	while (*qlink != NULL) {
		j = *qlink;
		if (j->actor != actor || (mask & (1U << j->kind)) == 0) {
			qlink = &j->next;
			continue;
		}
		*qlink = j->next;
		if (pool.search_tail == j) {
			pool.search_tail = (qlink == &pool.search_head) ? NULL :
			    (struct pane_search_job *)((char *)qlink -
			    offsetof(struct pane_search_job, next));
		}
		__atomic_sub_fetch(&pool.reflow_pending, 1, __ATOMIC_ACQ_REL);
		for (alink = &actor->search_active; *alink != NULL;
		    alink = &(*alink)->actor_next) {
			if (*alink == j) {
				*alink = j->actor_next;
				j->actor_next = NULL;
				break;
			}
		}
		if (actor->search_jobs_inflight > 0)
			actor->search_jobs_inflight--;
		j->next = purged;
		purged = j;
	}
	pthread_mutex_unlock(&pool.reflow_mutex);

	if (comp_out != NULL)
		*comp_out = comp;
	else {
		while (comp != NULL) {
			j = comp->next;
			comp->next = purged;
			purged = comp;
			comp = j;
		}
	}
	return (purged);
}

static void
pane_actor_free_search_list(struct pane_search_job *list)
{
	struct pane_search_job *j;

	while ((j = list) != NULL) {
		list = j->next;
		pane_actor_search_job_free(j);
	}
}

void
pane_actor_destroy(struct window_pane *wp)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_actor	**link;
	struct pane_copy_job	*purged, *comp;
	struct pane_search_job	*spurged, *scomp = NULL;
	struct pane_side_effect	 se;
	int			 tier;

	if (actor == NULL)
		return;

	if (actor->resize_timer_armed) {
		evtimer_del(&actor->resize_timer);
		actor->resize_timer_armed = 0;
	}

	/* 1. Pull authoritative ownership back to Main (stops any parse/reflow, no events). */
	pane_actor_stop_to_main(wp, 1, 1);
	/* Finish synchronized output before checkpointing so v1 downgrade has no stuck MODE_SYNC. */
	screen_write_stop_sync(wp);

	__atomic_store_n(&actor->state, PA_QUIESCED, __ATOMIC_SEQ_CST);

	/* 2. Cancel, purge queued jobs immediately, and wait for any running job. */
	pthread_mutex_lock(&actor->ctrl_mutex);
	purged = pane_actor_cancel_and_purge_copy_locked(actor, NULL);
	spurged = pane_actor_cancel_and_purge_search_locked(actor,
	    PANE_SEARCH_CANCEL_ALL, &scomp);
	while (actor->copy_jobs_inflight > 0 || actor->search_jobs_inflight > 0)
		pthread_cond_wait(&actor->ctrl_cond, &actor->ctrl_mutex);
	comp = actor->copy_complete;
	actor->copy_complete = NULL;
	for (tier = 0; tier < 2; tier++) {
		if (actor->search_complete[tier] != NULL) {
			actor->search_complete[tier]->next = scomp;
			scomp = actor->search_complete[tier];
			actor->search_complete[tier] = NULL;
		}
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);
	pane_actor_free_purged_copy_jobs(purged);
	pane_actor_copy_job_free(comp);
	pane_actor_free_search_list(spurged);
	pane_actor_free_search_list(scomp);

	/* 3. Synchronously remove fd from epoll thread BEFORE freeing actor! */
	if (actor->epoll_registered) {
		pane_epoll_send_cmd(EPOLL_CMD_DEL, actor);
		actor->epoll_registered = 0;
	}

	/* 4. Unlink from Main ready lists & global registry. */
	pthread_mutex_lock(&pool.main_ready_mutex);
	for (link = &pool.main_ready_head; *link != NULL;
	    link = &(*link)->main_next) {
		if (*link == actor) {
			*link = actor->main_next;
			if (pool.main_ready_tail == actor) {
				pool.main_ready_tail =
				    (link == &pool.main_ready_head) ? NULL :
				    (struct pane_actor *)((char *)link -
				    offsetof(struct pane_actor, main_next));
			}
			break;
		}
	}
	pthread_mutex_unlock(&pool.main_ready_mutex);

	for (tier = 0; tier < 3; tier++) {
		for (link = &pool.main_q_head[tier]; *link != NULL;
		    link = &(*link)->main_next) {
			if (*link == actor) {
				*link = actor->main_next;
				if (pool.main_q_tail[tier] == actor) {
					pool.main_q_tail[tier] =
					    (link == &pool.main_q_head[tier]) ?
					    NULL :
					    (struct pane_actor *)((char *)link -
					    offsetof(struct pane_actor,
					    main_next));
				}
				break;
			}
		}
	}

	for (link = &pool.all_actors; *link != NULL; link = &(*link)->all_next) {
		if (*link == actor) {
			*link = actor->all_next;
			break;
		}
	}
	if (pool.active_panes > 0)
		pool.active_panes--;

	while (pane_actor_pop_se(actor, &se)) {
		if (se.type == SE_PIPE_DATA && wp->pipe_fd != -1 &&
		    wp->pipe_out && wp->pipe_event != NULL &&
		    se.flags == wp->pipe_gen && se.len != 0) {
			const u_char *pdata = se.payload != NULL ?
			    se.payload : se.inline_buf;

			bufferevent_write(wp->pipe_event, pdata, se.len);
		}
		pane_actor_se_free_fields(&se);
	}
	if (wp->pipe_fd != -1 && wp->pipe_out && wp->pipe_event != NULL &&
	    actor->unread_off < actor->unread_len &&
	    actor->unread_pipe_gen == wp->pipe_gen) {
		bufferevent_write(wp->pipe_event,
		    actor->unread_buf + actor->unread_off,
		    actor->unread_len - actor->unread_off);
		actor->unread_off = actor->unread_len = 0;
	}
	pane_actor_frame_free(__atomic_exchange_n(&actor->pending_frame, NULL,
	    __ATOMIC_ACQ_REL));
	pane_actor_snapshot_free(actor->sync_snapshot);
	actor->sync_snapshot = NULL;
	free(actor->unread_buf);
	free(actor->se_ring);
	pthread_cond_destroy(&actor->ctrl_cond);
	pthread_mutex_destroy(&actor->ctrl_mutex);
	wp->actor = NULL;
	free(actor);
}

void
pane_actor_set_pipe_out(struct window_pane *wp, uint32_t gen)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor != NULL)
		__atomic_store_n(&actor->pipe_out_gen, gen, __ATOMIC_RELEASE);
}

int
pane_actor_finished(struct window_pane *wp)
{
	struct pane_actor *actor = wp->actor;

	if (actor == NULL)
		return (1);
	if (__atomic_load_n(&actor->state, __ATOMIC_ACQUIRE) == PA_MAIN_OWNED &&
	    !__atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE))
		return (1);
	return (actor->eof_delivered &&
	    !__atomic_load_n(&actor->has_unread, __ATOMIC_ACQUIRE) &&
	    !pane_actor_has_se(actor));
}

static void
pane_actor_resize_timer_cb(__unused int fd, __unused short events, void *arg)
{
	struct pane_actor	*actor = arg;
	struct window_pane	*wp = actor->wp;
	uint32_t		 st;

	actor->resize_timer_armed = 0;
	if (!actor->resize_requested)
		return;

	st = __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE);
	if (st == PA_MAIN_OWNED || st == PA_QUIESCED) {
		actor->resize_requested = 0;
		return;
	}

	/*
	 * If a round-trip drag (e.g. 80 -> 100 -> 80) returned to the exact
	 * live dimensions inside a single debounce window before any reflow or
	 * TIOCSWINSZ was dispatched, neither the grid nor the child PTY ever
	 * left (wp->sx, wp->sy): drop the cancelled round-trip from
	 * wp->resize_queue instead of bouncing TIOCSWINSZ through 100 -> 80.
	 */
	if (!__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		u_int cur_sx = actor->live_sx, cur_sy = actor->live_sy;

		if (__atomic_load_n(&actor->resize_completed,
		    __ATOMIC_ACQUIRE)) {
			pthread_mutex_lock(&actor->ctrl_mutex);
			if (actor->completed_gen == actor->resize_gen) {
				cur_sx = actor->completed_sx;
				cur_sy = actor->completed_sy;
			}
			pthread_mutex_unlock(&actor->ctrl_mutex);
		}
		if (cur_sx == wp->sx && cur_sy == wp->sy &&
		    !(pane_actor_base_mode(wp) & MODE_SYNC)) {
			struct window_pane_resize *first =
			    TAILQ_FIRST(&wp->resize_queue);
			struct window_pane_resize *last =
			    TAILQ_LAST(&wp->resize_queue, window_pane_resizes);

			if (first != NULL && last != NULL &&
			    first->osx == wp->sx && first->osy == wp->sy &&
			    last->sx == wp->sx && last->sy == wp->sy) {
				window_pane_clear_resizes(wp, NULL);
				actor->resize_requested = 0;
				return;
			}
		}
	}

	pthread_mutex_lock(&actor->ctrl_mutex);
	actor->resize_gen++;
	actor->resize_target_sx = wp->sx;
	actor->resize_target_sy = wp->sy;
	__atomic_store_n(&actor->cancel_resize, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pty_resize_waiting,
	    !TAILQ_EMPTY(&wp->resize_queue) ? 1 : 0, __ATOMIC_RELEASE);
	if (!__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE))
		__atomic_store_n(&actor->resize_read_held, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->live_resize_pending, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&actor->ctrl_mutex);

	/* If actor is idle, read boundary is already held. */
	{
		uint32_t exp = PA_IDLE;
		if (__atomic_compare_exchange_n(&actor->state, &exp, PA_QUEUED,
		    0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			__atomic_store_n(&actor->resize_read_held, 1,
			    __ATOMIC_RELEASE);
			pane_actor_enqueue(actor, 1);
		}
	}
}

int
pane_actor_resize(struct window_pane *wp)
{
	struct pane_actor	*actor = wp->actor;
	struct timeval		 tv = { .tv_usec = PANE_RESIZE_DEBOUNCE_US };
	uint32_t		 st;

	if (actor == NULL || pane_actor_is_alternate(wp))
		return (0);
	st = __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE);
	if (st == PA_MAIN_OWNED || st == PA_QUIESCED)
		return (0);
	if (pane_actor_history_size(wp) < 4096)
		return (0);
	if (!actor->resize_requested && actor->live_sx == wp->sx)
		return (0); /* Height-only change: fast synchronous path. */

	actor->resize_requested = 1;
	if (__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE))
		__atomic_store_n(&actor->cancel_resize, 1, __ATOMIC_RELEASE);

	/* 48ms debounce collapses rapid interactive resize drags (RS-01/RS-04). */
	if (evtimer_add(&actor->resize_timer, &tv) != 0) {
		if (!__atomic_load_n(&actor->live_resize_pending,
		    __ATOMIC_ACQUIRE))
			actor->resize_requested = 0;
		return (0);
	}
	actor->resize_timer_armed = 1;
	return (1);
}

int
pane_actor_resize_pending(struct window_pane *wp)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor == NULL)
		return (0);
	/*
	 * Hold TIOCSWINSZ during the 48ms drag debounce AND until the worker
	 * acknowledges the read boundary (resize_read_held == 1, <0.4ms once
	 * debounce expires). Once read_held is set, no worker will read pty_fd
	 * again until P4 reflow finishes, so TIOCSWINSZ fires promptly without
	 * risking post-SIGWINCH child output being parsed at the old width.
	 */
	if (actor->resize_timer_armed)
		return (1);
	if (__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->resize_read_held, __ATOMIC_ACQUIRE))
		return (1);
	return (0);
}

void
pane_actor_pty_resize_flushed(struct window_pane *wp)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor == NULL)
		return;
	pthread_mutex_lock(&actor->ctrl_mutex);
	if (__atomic_exchange_n(&actor->pty_resize_waiting, 0,
	    __ATOMIC_ACQ_REL) != 0) {
		uint32_t st = __atomic_load_n(&actor->state, __ATOMIC_SEQ_CST);

		if (st == PA_IDLE &&
		    !__atomic_load_n(&actor->live_resize_pending,
		    __ATOMIC_ACQUIRE) &&
		    !__atomic_load_n(&actor->alt_layout_waiting,
		    __ATOMIC_ACQUIRE) &&
		    !__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE)) {
			if (__atomic_load_n(&actor->has_unread,
			    __ATOMIC_ACQUIRE)) {
				uint32_t exp = PA_IDLE;

				if (__atomic_compare_exchange_n(&actor->state,
				    &exp, PA_QUEUED, 0, __ATOMIC_SEQ_CST,
				    __ATOMIC_RELAXED))
					pane_actor_enqueue(actor, 0);
			} else {
				pane_actor_rearm_epoll(actor);
			}
		}
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);
}

int
pane_actor_submit_copy_job(struct window_pane *wp, struct screen *src,
    u_int sx, u_int sy, u_int cx, u_int cy, u_int mx, u_int my, uint64_t token)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_copy_job	*job, *purged;
	size_t			 tabs_size;

	if (actor == NULL || !pool.started)
		return (0);

	/* Ensure at least 1 background worker exists for P4 copy reflow. */
	pane_pool_ensure_bg_workers(1);
	if (__atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0)
		return (0);

	job = xcalloc(1, sizeof *job);
	job->actor = actor;
	job->sx = sx;
	job->sy = sy;
	job->anchor_x = cx;
	job->anchor_y = cy;
	job->anchor_mx = mx;
	job->anchor_my = my;
	job->has_mark = (my != UINT_MAX &&
	    my < src->grid->hsize + src->grid->sy);
	job->token = token;

	job->screen.cx = src->cx;
	job->screen.cy = src->cy;
	job->screen.rupper = src->rupper;
	job->screen.rlower = src->rlower;
	job->screen.mode = src->mode;
	job->screen.grid = grid_create(0, 0, src->grid->hlimit);
	grid_share_lines(job->screen.grid, src->grid);
	job->screen.grid->flags = src->grid->flags;
	job->screen.grid->scroll_generation = src->grid->scroll_generation;
	job->screen.grid->scroll_added = src->grid->scroll_added;
	job->screen.grid->scroll_collected = src->grid->scroll_collected;
	job->screen.hyperlinks = hyperlinks_copy(src->hyperlinks);
	if (src->tabs != NULL) {
		tabs_size = bitstr_size(screen_size_x(src)) * sizeof *src->tabs;
		job->screen.tabs = xmalloc(tabs_size);
		memcpy(job->screen.tabs, src->tabs, tabs_size);
	}

	pthread_mutex_lock(&actor->ctrl_mutex);
	purged = pane_actor_cancel_and_purge_copy_locked(actor, NULL);
	actor->copy_latest_token = token;
	job->actor_next = actor->copy_active;
	actor->copy_active = job;
	actor->copy_jobs_inflight++;
	pthread_mutex_unlock(&actor->ctrl_mutex);
	pane_actor_free_purged_copy_jobs(purged);

	pthread_mutex_lock(&pool.reflow_mutex);
	if (pool.copy_tail != NULL)
		pool.copy_tail->next = job;
	else
		pool.copy_head = job;
	pool.copy_tail = job;
	__atomic_add_fetch(&pool.reflow_pending, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&pool.reflow_mutex);
	pane_actor_wake_any_bg();
	return (1);
}

uint64_t
pane_actor_copy_job_token(const struct pane_copy_job *job)
{
	return (job != NULL ? job->token : 0);
}

void
pane_actor_copy_job_free(struct pane_copy_job *job)
{
	if (job == NULL)
		return;
	if (job->screen.grid != NULL) {
		if (job->screen.grid->hsize >= 4096 && pool.started &&
		    !__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
			pane_actor_retire_grid(job->screen.grid);
		else
			grid_destroy(job->screen.grid);
	}
	if (job->screen.hyperlinks != NULL)
		hyperlinks_free(job->screen.hyperlinks);
	free(job->screen.tabs);
	free(job);
}

void
pane_actor_search_job_free(struct pane_search_job *job)
{
	if (job == NULL)
		return;
	if (job->grid != NULL) {
		if (!pane_worker_thread && job->grid->hsize >= 4096 &&
		    pool.started &&
		    !__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
			pane_actor_retire_grid(job->grid);
		else
			grid_destroy(job->grid);
	}
	if (job->sgrid != NULL)
		grid_destroy(job->sgrid);
	free(job->searchstr);
	free(job->searchpos);
	free(job);
}

int
pane_actor_submit_search_job(struct window_pane *wp,
    struct pane_search_job *job)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_search_job	*purged, *comp = NULL;

	if (actor == NULL || !pool.started || job == NULL ||
	    (job->kind != PANE_SEARCH_KIND_JUMP &&
	    job->kind != PANE_SEARCH_KIND_MARKS))
		return (0);

	pane_pool_ensure_bg_workers(1);
	if (__atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0)
		return (0);

	job->actor = actor;
	job->next = NULL;
	job->actor_next = NULL;
	job->cancel_req = 0;
	job->cancelled = 0;

	pthread_mutex_lock(&actor->ctrl_mutex);
	purged = pane_actor_cancel_and_purge_search_locked(actor,
	    1U << job->kind, &comp);
	actor->search_latest_token[job->kind] = job->token;
	job->actor_next = actor->search_active;
	actor->search_active = job;
	actor->search_jobs_inflight++;
	pthread_mutex_unlock(&actor->ctrl_mutex);
	pane_actor_free_search_list(purged);
	pane_actor_free_search_list(comp);

	pthread_mutex_lock(&pool.reflow_mutex);
	if (job->kind == PANE_SEARCH_KIND_JUMP) {
		/* Interactive cursor jump goes ahead of background marks. */
		job->next = pool.search_head;
		pool.search_head = job;
		if (pool.search_tail == NULL)
			pool.search_tail = job;
	} else {
		if (pool.search_tail != NULL)
			pool.search_tail->next = job;
		else
			pool.search_head = job;
		pool.search_tail = job;
	}
	__atomic_add_fetch(&pool.reflow_pending, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&pool.reflow_mutex);
	pane_actor_wake_any_bg();
	return (1);
}

void
pane_actor_cancel_search_jobs(struct window_pane *wp, uint32_t mask)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_search_job	*purged, *comp = NULL;

	if (actor == NULL || mask == 0)
		return;

	pthread_mutex_lock(&actor->ctrl_mutex);
	purged = pane_actor_cancel_and_purge_search_locked(actor, mask, &comp);
	pthread_mutex_unlock(&actor->ctrl_mutex);
	pane_actor_free_search_list(purged);
	pane_actor_free_search_list(comp);
}

void
pane_actor_capture_job_free(struct pane_capture_job *job)
{
	if (job == NULL)
		return;
	if (job->snap != NULL) {
		if (pane_worker_thread)
			pane_actor_screen_free_partial(job->snap);
		else
			pane_actor_snapshot_free(job->snap);
		job->snap = NULL;
	}
	free(job->bufname);
	free(job->out_buf);
	free(job);
}

int
pane_actor_submit_capture_job(struct pane_capture_job *job)
{
	if (job == NULL || !pool.started ||
	    __atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
		return (0);

	pane_pool_ensure_bg_workers(1);
	if (__atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0)
		return (0);

	job->next = NULL;
	job->cancelled = 0;

	pthread_mutex_lock(&pool.reflow_mutex);
	if (pool.capture_tail != NULL)
		pool.capture_tail->next = job;
	else
		pool.capture_head = job;
	pool.capture_tail = job;
	__atomic_add_fetch(&pool.reflow_pending, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&pool.reflow_mutex);
	pool.capture_active++;
	pane_actor_wake_any_bg();
	return (1);
}

int
pane_actor_has_pending_captures(void)
{
	return (pool.capture_active != 0);
}

void
pane_actor_apply_copy_job(struct pane_copy_job *job, struct screen *dst,
    u_int *cx, u_int *cy, u_int *mx, u_int *my)
{
	struct grid	*old_grid = dst->grid;
	u_int		 hlimit = old_grid->hlimit;
	u_int		 cx_wrap = 0, cy_wrap = 0;
	u_int		 mx_wrap = 0, my_wrap = 0;
	int		 map_cur = (cx != NULL && cy != NULL &&
			     (*cx != job->anchor_x || *cy != job->anchor_y) &&
			     *cy < old_grid->hsize + old_grid->sy);
	int		 use_mapped_mark = (mx != NULL && my != NULL &&
			     job->has_mark &&
			     *mx == job->anchor_mx && *my == job->anchor_my);
	int		 map_mark = (!use_mapped_mark &&
			     mx != NULL && my != NULL &&
			     *my != UINT_MAX &&
			     *my < old_grid->hsize + old_grid->sy);

	if (map_cur && old_grid->sx != job->screen.grid->sx)
		grid_wrap_position(old_grid, *cx, *cy, &cx_wrap, &cy_wrap);
	if (map_mark && old_grid->sx != job->screen.grid->sx)
		grid_wrap_position(old_grid, *mx, *my, &mx_wrap, &my_wrap);

	if (dst->write_list != NULL &&
	    (dst->grid->sy != job->screen.grid->sy ||
	    dst->grid->sx != job->screen.grid->sx))
		screen_write_free_list(dst);

	dst->grid = job->screen.grid;
	job->screen.grid = NULL;
	dst->grid->hlimit = hlimit;
#ifdef ENABLE_IMAGES
	if (dst->grid->images != NULL)
		image_grid_prune_evicted(dst->grid);
#endif
	dst->cx = job->screen.cx;
	dst->cy = job->screen.cy;
	dst->rupper = job->screen.rupper;
	dst->rlower = job->screen.rlower;
	free(dst->tabs);
	dst->tabs = job->screen.tabs;
	job->screen.tabs = NULL;

	if (cx != NULL && cy != NULL) {
		if (!map_cur) {
			*cx = job->mapped_x;
			*cy = job->mapped_y;
		} else if (old_grid->sx != dst->grid->sx) {
			grid_unwrap_position(dst->grid, cx, cy, cx_wrap,
			    cy_wrap);
		}
	} else {
		if (cx != NULL)
			*cx = job->mapped_x;
		if (cy != NULL)
			*cy = job->mapped_y;
	}
	if (use_mapped_mark) {
		*mx = job->mapped_mx;
		*my = job->mapped_my;
	} else if (map_mark && old_grid->sx != dst->grid->sx) {
		grid_unwrap_position(dst->grid, mx, my, mx_wrap, my_wrap);
	}

	if (old_grid->hsize >= 4096 && pool.started)
		pane_actor_retire_grid(old_grid);
	else
		grid_destroy(old_grid);
	pane_actor_copy_job_free(job);
}

/* Lock-free Main-thread telemetry accessors. */
u_int
pane_actor_history_size(const struct window_pane *wp)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (__atomic_load_n(&a->pub_meta.hsize, __ATOMIC_ACQUIRE));
	return (wp != NULL && wp->base.grid != NULL ? wp->base.grid->hsize : 0);
}

void
pane_actor_history_stats(const struct window_pane *wp, u_int *lines_out,
    uint64_t *cells_out, uint64_t *extd_out)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED) {
		uint64_t s1, s2, cells, extd;
		u_int lines;

		for (;;) {
			s1 = __atomic_load_n(&a->pub_meta.hist_seq,
			    __ATOMIC_ACQUIRE);
			if (s1 & 1)
				continue;
			lines = __atomic_load_n(&a->pub_meta.hist_lines,
			    __ATOMIC_ACQUIRE);
			cells = __atomic_load_n(&a->pub_meta.hist_cells,
			    __ATOMIC_ACQUIRE);
			extd = __atomic_load_n(&a->pub_meta.hist_extd,
			    __ATOMIC_ACQUIRE);
			s2 = __atomic_load_n(&a->pub_meta.hist_seq,
			    __ATOMIC_SEQ_CST);
			if (s1 == s2)
				break;
		}
		if (lines_out != NULL)
			*lines_out = lines;
		if (cells_out != NULL)
			*cells_out = cells;
		if (extd_out != NULL)
			*extd_out = extd;
		return;
	}
	grid_byte_stats(wp != NULL ? wp->base.grid : NULL, lines_out,
	    cells_out, extd_out);
}

int
pane_actor_is_alternate(const struct window_pane *wp)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (__atomic_load_n(&a->pub_meta.is_alt, __ATOMIC_ACQUIRE));
	return (wp != NULL && SCREEN_IS_ALTERNATE(&wp->base));
}

int
pane_actor_screen_mode(const struct window_pane *wp)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (wp == NULL)
		return (0);
	if (wp->screen != &wp->base)
		return (wp->screen->mode);
	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (__atomic_load_n(&a->pub_meta.mode, __ATOMIC_ACQUIRE));
	return (wp->base.mode);
}

int
pane_actor_base_mode(const struct window_pane *wp)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (wp == NULL)
		return (0);
	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (__atomic_load_n(&a->pub_meta.mode, __ATOMIC_ACQUIRE));
	return (wp->base.mode);
}

void
pane_actor_cursor_pos(const struct window_pane *wp, u_int *cx, u_int *cy)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (wp->screen == &wp->base && a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED) {
		if (cx != NULL)
			*cx = __atomic_load_n(&a->pub_meta.cx, __ATOMIC_RELAXED);
		if (cy != NULL)
			*cy = __atomic_load_n(&a->pub_meta.cy, __ATOMIC_RELAXED);
		return;
	}
	if (cx != NULL)
		*cx = wp->screen->cx;
	if (cy != NULL)
		*cy = wp->screen->cy;
}

void
pane_actor_base_cursor_pos(const struct window_pane *wp, u_int *cx, u_int *cy)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED) {
		if (cx != NULL)
			*cx = __atomic_load_n(&a->pub_meta.cx, __ATOMIC_RELAXED);
		if (cy != NULL)
			*cy = __atomic_load_n(&a->pub_meta.cy, __ATOMIC_RELAXED);
		return;
	}
	if (cx != NULL)
		*cx = wp->base.cx;
	if (cy != NULL)
		*cy = wp->base.cy;
}

void
pane_actor_saved_cursor(const struct window_pane *wp, u_int *sx, u_int *sy)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED) {
		if (sx != NULL)
			*sx = __atomic_load_n(&a->pub_meta.saved_cx,
			    __ATOMIC_RELAXED);
		if (sy != NULL)
			*sy = __atomic_load_n(&a->pub_meta.saved_cy,
			    __ATOMIC_RELAXED);
		return;
	}
	if (sx != NULL)
		*sx = wp->base.saved_cx;
	if (sy != NULL)
		*sy = wp->base.saved_cy;
}

int
pane_actor_cursor_style(const struct window_pane *wp)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (wp->screen == &wp->base && a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (__atomic_load_n(&a->pub_meta.cstyle, __ATOMIC_RELAXED));
	return (wp->screen->cstyle);
}

int
pane_actor_cursor_colour(const struct window_pane *wp)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (wp->screen == &wp->base && a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (__atomic_load_n(&a->pub_meta.ccolour,
		    __ATOMIC_RELAXED));
	return (wp->screen->ccolour);
}

void
pane_actor_scroll_region(const struct window_pane *wp, u_int *rupper,
    u_int *rlower)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED) {
		if (rupper != NULL)
			*rupper = __atomic_load_n(&a->pub_meta.rupper,
			    __ATOMIC_RELAXED);
		if (rlower != NULL)
			*rlower = __atomic_load_n(&a->pub_meta.rlower,
			    __ATOMIC_RELAXED);
		return;
	}
	if (rupper != NULL)
		*rupper = wp->base.rupper;
	if (rlower != NULL)
		*rlower = wp->base.rlower;
}

void
pane_actor_scroll_stats(const struct window_pane *wp, u_int *added,
    u_int *collected, u_int *gen)
{
	const struct pane_actor *a = wp != NULL ? wp->actor : NULL;

	if (a != NULL &&
	    __atomic_load_n(&a->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED) {
		if (added != NULL)
			*added = __atomic_load_n(&a->pub_meta.scroll_added,
			    __ATOMIC_RELAXED);
		if (collected != NULL)
			*collected = __atomic_load_n(
			    &a->pub_meta.scroll_collected, __ATOMIC_RELAXED);
		if (gen != NULL)
			*gen = (u_int)__atomic_load_n(
			    &a->pub_meta.scroll_generation, __ATOMIC_RELAXED);
		return;
	}
	if (added != NULL)
		*added = wp->base.grid->scroll_added;
	if (collected != NULL)
		*collected = wp->base.grid->scroll_collected;
	if (gen != NULL)
		*gen = wp->base.grid->scroll_generation;
}

/* =========================================================================
 * Live Upgrade Firewall 1 hooks (called by pane-runtime.c: pane-actor-v2)
 * ========================================================================= */

void
pane_actor_quiesce_pane(struct window_pane *wp)
{
	struct pane_actor	*actor = wp->actor;
	struct pane_copy_job	*purged, *comp;
	struct pane_search_job	*spurged, *scomp = NULL;
	int			 need_resize = 0, had_copy = 0, k;

	if (actor == NULL)
		return;
	if (actor->resize_timer_armed) {
		evtimer_del(&actor->resize_timer);
		actor->resize_timer_armed = 0;
	}
	if (actor->resize_requested ||
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE)) {
		need_resize = 1;
		actor->resize_requested = 0;
	}

	pane_actor_stop_to_main(wp, 0, 0);

	/* Cancel, purge queued copy-mode jobs immediately, and wait for running. */
	{
		int had_search = 0;

		pthread_mutex_lock(&actor->ctrl_mutex);
		purged = pane_actor_cancel_and_purge_copy_locked(actor,
		    &had_copy);
		spurged = pane_actor_cancel_and_purge_search_locked(actor,
		    PANE_SEARCH_CANCEL_ALL, &scomp);
		if (spurged != NULL || scomp != NULL ||
		    actor->search_jobs_inflight > 0)
			had_search = 1;
		while (actor->copy_jobs_inflight > 0 ||
		    actor->search_jobs_inflight > 0)
			pthread_cond_wait(&actor->ctrl_cond,
			    &actor->ctrl_mutex);
		comp = actor->copy_complete;
		actor->copy_complete = NULL;
		for (k = 0; k < 2; k++) {
			if (actor->search_complete[k] != NULL) {
				actor->search_complete[k]->next = scomp;
				scomp = actor->search_complete[k];
				actor->search_complete[k] = NULL;
				had_search = 1;
			}
		}
		pthread_mutex_unlock(&actor->ctrl_mutex);
		pane_actor_free_purged_copy_jobs(purged);
		pane_actor_copy_job_free(comp);
		pane_actor_free_search_list(spurged);
		pane_actor_free_search_list(scomp);
		actor->copy_rollback_needed = had_copy || had_search;
	}

	/* Finish synchronized output before resizing or checkpointing. */
	screen_write_stop_sync(wp);
	__atomic_store_n(&actor->live_resize_pending, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->resize_read_held, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pty_resize_waiting, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->cancel_resize, 0, __ATOMIC_RELEASE);

	if (need_resize || wp->base.grid->sx != wp->sx ||
	    wp->base.grid->sy != wp->sy) {
		screen_resize(&wp->base, wp->sx, wp->sy,
		    wp->base.saved_grid == NULL);
		actor->live_sx = wp->sx;
		actor->live_sy = wp->sy;
	}

	__atomic_store_n(&actor->state, PA_QUIESCED, __ATOMIC_SEQ_CST);
}

void
pane_actor_quiesce_pool(int for_exit)
{
	u_int				 i, live;
	struct pane_actor		*a;
	struct pane_copy_job		*cjob;
	struct pane_search_job		*sjob;
	struct pane_capture_job		*capjob;
	struct pane_retired_grid	*rg;

	if (!pool.started)
		return;

	/* Signal all threads to stop cleanly and join every single one! */
	__atomic_store_n(&pool.stopping, 1, __ATOMIC_SEQ_CST);

	pane_actor_wake_epoll();
	pthread_mutex_lock(&pool.vis_mutex);
	pthread_cond_broadcast(&pool.vis_cond);
	pthread_mutex_unlock(&pool.vis_mutex);
	pane_actor_wake_any_bg();

	if (pool.epoll_started) {
		pthread_join(pool.epoll_thread, NULL);
		pool.epoll_started = 0;
		__atomic_store_n(&pool.epoll_live, 0, __ATOMIC_RELEASE);
	}
	live = __atomic_load_n(&pool.vis_live, __ATOMIC_ACQUIRE);
	for (i = 0; i < live; i++) {
		if (pool.vis[i].started) {
			pthread_join(pool.vis[i].thread, NULL);
			pool.vis[i].started = 0;
		}
	}
	__atomic_store_n(&pool.vis_live, 0, __ATOMIC_RELEASE);

	live = __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE);
	for (i = 0; i < live; i++) {
		if (pool.bg[i].started) {
			pthread_join(pool.bg[i].thread, NULL);
			pool.bg[i].started = 0;
		}
	}
	for (i = 0; i < live; i++) {
		pool.bg[i].local_head = pool.bg[i].local_tail = NULL;
		pool.bg[i].local_count = 0;
	}
	__atomic_store_n(&pool.bg_live, 0, __ATOMIC_RELEASE);

	/* Clear all queue pointers and drain any leftover retired grids on Main. */
	pool.vis_head[0] = pool.vis_tail[0] = NULL;
	pool.vis_head[1] = pool.vis_tail[1] = NULL;
	pool.vis_p2_skip = 0;
	__atomic_store_n(&pool.vis_q_len, 0, __ATOMIC_RELEASE);
	pool.reflow_head = pool.reflow_tail = NULL;
	while ((cjob = pool.copy_head) != NULL) {
		pool.copy_head = cjob->next;
		pane_actor_copy_job_free(cjob);
	}
	pool.copy_tail = NULL;
	pool.copy_skip = 0;
	while ((sjob = pool.search_head) != NULL) {
		pool.search_head = sjob->next;
		pane_actor_search_job_free(sjob);
	}
	pool.search_tail = NULL;
	pool.search_streak = 0;
	while ((capjob = pool.capture_head) != NULL) {
		pool.capture_head = capjob->next;
		capjob->next = NULL;
		if (pool.capture_active > 0)
			pool.capture_active--;
		if (!for_exit && !capjob->print_stdout) {
			int no_cancel = 0;

			cmd_capture_pane_actor_run(capjob, &no_cancel);
			cmd_capture_pane_actor_finish(capjob, 0);
		} else {
			cmd_capture_pane_actor_finish(capjob, for_exit ? 2 : 1);
		}
	}
	pool.capture_tail = NULL;
	while ((capjob = pool.capture_complete_head) != NULL) {
		pool.capture_complete_head = capjob->next;
		capjob->next = NULL;
		if (pool.capture_active > 0)
			pool.capture_active--;
		cmd_capture_pane_actor_finish(capjob, for_exit ? 2 : 0);
	}
	pool.capture_complete_tail = NULL;
	pool.capture_active = 0;
#ifdef ENABLE_IMAGES
	{
		struct pane_sixel_job *sx;

		while ((sx = pool.sixel_head) != NULL) {
			pool.sixel_head = sx->next;
			image_free(sx->im);
			free(sx);
		}
		pool.sixel_tail = NULL;
	}
#endif
	while ((rg = pool.global_retired_grids) != NULL) {
		pool.global_retired_grids = rg->next;
		grid_destroy(rg->grid);
		free(rg);
	}
	__atomic_store_n(&pool.reflow_pending, 0, __ATOMIC_RELEASE);
	pool.reflow_running = 0;
	pool.epoll_actors = NULL;
	pool.main_ready_head = pool.main_ready_tail = NULL;
	for (i = 0; i < 3; i++)
		pool.main_q_head[i] = pool.main_q_tail[i] = NULL;
	for (a = pool.all_actors; a != NULL; a = a->all_next) {
		a->epoll_registered = 0;
		a->epoll_next = NULL;
		a->main_next = NULL;
		__atomic_store_n(&a->main_notified, 0, __ATOMIC_RELEASE);
	}

	if (pool.main_event_added) {
		event_del(&pool.main_event);
		pool.main_event_added = 0;
	}
	os_poller_close(&pool.poller);
	os_notify_close(&pool.main_notify);
	__atomic_store_n(&pool.main_notified_efd, 0, __ATOMIC_RELEASE);
	pool.started = 0;
}

void
pane_actor_export_pending(struct window_pane *wp, struct pane_pending_io *out)
{
	struct pane_actor	*actor = wp->actor;
	size_t			 rem;
	u_char			*nbuf;

	if (actor == NULL)
		return;
	if (actor->unread_off < actor->unread_len) {
		rem = actor->unread_len - actor->unread_off;
		nbuf = xrealloc(out->in_data, out->in_len + rem);
		memcpy(nbuf + out->in_len,
		    actor->unread_buf + actor->unread_off, rem);
		out->in_data = nbuf;
		out->in_len += rem;
	}
	if (__atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE) ||
	    actor->eof_delivered) {
		out->eof_pending = 1;
		out->io_errno = actor->io_errno;
	}
}

void
pane_actor_resume_pool(void)
{
	if (pool.all_actors != NULL) {
		(void)pane_pool_ensure_started();
		pane_pool_ensure_bg_workers(pool.active_panes);
	}
}

void
pane_actor_resume_pane(struct window_pane *wp)
{
	struct pane_actor *actor = wp->actor;

	if (actor == NULL)
		return;
	__atomic_store_n(&actor->state, PA_MAIN_OWNED, __ATOMIC_SEQ_CST);
	__atomic_store_n(&actor->pause_req, 0, __ATOMIC_RELEASE);
	/* Return pane to the actor pool (or deliver pending EOF on next drain). */
	if (pane_actor_eligible_for_pool(wp))
		(void)pane_actor_handover_to_pool(wp);
	else if (actor->eof_delivered && !actor->eof_notified)
		pane_actor_notify_main(actor);
	if (actor->copy_rollback_needed) {
		actor->copy_rollback_needed = 0;
		window_copy_actor_rollback(wp);
	}
}

struct pane_probe_barrier {
	pthread_mutex_t	 mutex;
	pthread_cond_t	 cond;
	int		 started;
	int		 release;
};

static void *
pane_probe_thread_fn(void *arg)
{
	struct pane_probe_barrier *b = arg;

	pthread_mutex_lock(&b->mutex);
	b->started++;
	pthread_cond_broadcast(&b->cond);
	while (!b->release)
		pthread_cond_wait(&b->cond, &b->mutex);
	pthread_mutex_unlock(&b->mutex);
	return (NULL);
}

/*
 * Preflight check run by --restart-check before commit: verifies both poller +
 * notify descriptors AND that two concurrent runtime threads (dispatcher +
 * minimum background worker) can be created simultaneously in this task/cgroup.
 */
int
pane_actor_probe_runtime(char **cause)
{
	struct pane_probe_barrier	b;
	pthread_t			t[2];
	int				i, n = 0, rc = 0;

	if (os_poller_probe(cause) != 0)
		return (-1);

	memset(&b, 0, sizeof b);
	pthread_mutex_init(&b.mutex, NULL);
	pthread_cond_init(&b.cond, NULL);
	for (i = 0; i < 2; i++) {
		rc = pane_actor_spawn_thread(&t[i], pane_probe_thread_fn, &b);
		if (rc != 0)
			break;
		n++;
	}
	pthread_mutex_lock(&b.mutex);
	if (rc == 0) {
		while (b.started < 2)
			pthread_cond_wait(&b.cond, &b.mutex);
	}
	b.release = 1;
	pthread_cond_broadcast(&b.cond);
	pthread_mutex_unlock(&b.mutex);
	for (i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	pthread_cond_destroy(&b.cond);
	pthread_mutex_destroy(&b.mutex);

	if (rc != 0) {
		if (cause != NULL)
			xasprintf(cause, "pane actor thread probe failed: %s",
			    strerror(rc));
		errno = rc;
		return (-1);
	}
	return (0);
}

u_int
pane_actor_active_threads(void)
{
	return (__atomic_load_n(&pool.epoll_live, __ATOMIC_ACQUIRE) +
	    __atomic_load_n(&pool.vis_live, __ATOMIC_ACQUIRE) +
	    __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE));
}
