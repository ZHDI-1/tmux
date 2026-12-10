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
#include "pane-actor.h"
#include "pane-runtime.h"

#if defined(HAVE_SYS_EPOLL_H) && defined(HAVE_SYS_EVENTFD_H) && \
    defined(HAVE_EPOLL_CREATE1) && defined(HAVE_EVENTFD)
#define PANE_ACTOR_EPOLL_BACKEND 1
#include <sys/epoll.h>
#include <sys/eventfd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#else
#define PANE_ACTOR_EPOLL_BACKEND 0
#endif

/* Global exported TLS & runtime state (shared with grid/xpool/log/hyperlinks). */
int			 grid_memory_enabled;
__thread int		 pane_worker_thread;
__thread time_t		 pane_worker_time;

static void
pane_actors_init_grid_memory(void)
{
	const char *val = getenv("TMUX_GRID_MEMORY");

	grid_memory_enabled = (val != NULL && strcmp(val, "1") == 0);
}

#if PANE_ACTOR_EPOLL_BACKEND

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
#define PAUSE_RESIZE		(1U << 3)
#define PAUSE_MAIN_URGENT	(PAUSE_ACQUIRE_MAIN | PAUSE_SYNC_SNAP | \
				 PAUSE_SYNC_VIEWPORT)

/* Viewport-only immutable render frame (never retains gd->rows!). */
struct pane_render_frame {
	u_int			 sx, sy, hlimit;
	int			 grid_flags;
	u_int			 cx, cy;
	u_int			 rupper, rlower;
	int			 mode;
	int			 cstyle, ccolour;
	u_int			 hsize_hint;
	uint64_t		 frame_seq;
	struct grid_line	*viewport;
	struct sized_text_store	*sized_text;
	int			 full_redraw;
};

/* Standalone copy-mode async reflow job executed on Background Pool P4. */
struct pane_copy_job {
	struct pane_actor	*actor;
	struct screen		 screen;
	u_int			 sx, sy;
	u_int			 anchor_x, anchor_y;
	u_int			 mapped_x, mapped_y;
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
	uint64_t	last_output_ns;
	uint64_t	frame_seq;
};

struct pane_actor {
	/* Immutable / Main-setup fields. */
	u_int				 pane_id;
	struct window_pane		*wp;       /* Main ONLY; never deref on worker */
	int				 pty_fd;
	uint32_t			 preferred_worker;

	/* Atomic control & QoS flags. */
	uint32_t			 state;         /* enum pane_actor_state */
	uint32_t			 qos_tier;      /* enum pane_qos_tier */
	uint32_t			 pause_req;
	uint32_t			 read_paused;
	uint32_t			 main_notified;
	int				 cancel_resize;
	int				 has_unread;    /* atomic */
	uint64_t			 deadline_ms;   /* Earliest ground/sync deadline */

	/* Worker-exclusive authoritative data plane (valid when state != PA_MAIN_OWNED). */
	struct screen			 live_screen;
	struct input_ctx		*ictx;
	uint64_t			 sync_deadline_ns;
	uint64_t			 last_activity_notify_ns;
	uint64_t			 last_flood_ns;
	uint64_t			 last_frame_ns;
	u_char				*unread_buf;
	size_t				 unread_off, unread_len, unread_cap;
	int				 eof_seen;      /* atomic */
	int				 io_errno;
	int				 sync_flushed;
	int				 viewport_dirty;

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

	/* Main-side bookkeeping. */
	uint32_t			 last_qos_tier;
	uint64_t			 vis_epoch;
	uint64_t			 main_accounted_bytes;
	u_int				 main_hold_depth;   /* Main only */
	int				 vis_flood;         /* Main only */
	int				 vis_demote;        /* atomic */
	int				 eof_delivered;
	int				 epoll_registered;
	int				 has_active_deadline;
	int				 bp_deferred;       /* epoll thread only */

	/* Cross-plane mailboxes. */
	struct pane_actor_config	 cfg;               /* ctrl_mutex */
	struct pane_actor_pub_meta	 pub_meta;          /* atomic loads/stores */
	struct pane_render_frame	*pending_frame;     /* atomic exchange */
	struct screen			*sync_snapshot;     /* ctrl_mutex */
	int				 sync_want_history; /* ctrl_mutex */
	int				 sync_ready;        /* ctrl_mutex */

	pthread_mutex_t			 ctrl_mutex;
	pthread_cond_t			 ctrl_cond;

	struct pane_side_effect		*se_ring;
	u_int				 se_head, se_tail, se_cap;
	size_t				 se_payload_bytes;  /* ctrl_mutex */
	int				 se_parked;         /* atomic + ctrl_mutex */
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
	u_int			 acquire_waiters; /* atomic */
	uint64_t		 urgent_epoch; /* atomic */
	u_int			 active_panes; /* Main only */
	u_int			 rr_assign;    /* Main only */

	/* Epoll dispatcher thread. */
	int			 epoll_fd;
	int			 epoll_wake_efd;
	pthread_t		 epoll_thread;
	pthread_mutex_t		 epoll_cmd_mutex;
	pthread_cond_t		 epoll_cmd_cond;
	struct epoll_cmd	*epoll_cmd_head, *epoll_cmd_tail;
	struct pane_actor	*epoll_actors; /* epoll thread private list */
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
	pthread_cond_t		 reflow_cond;
	struct pane_actor	*reflow_head, *reflow_tail;
	struct pane_copy_job	*copy_head, *copy_tail;
	u_int			 copy_skip;    /* reflow_mutex: copy fairness guard */
	struct pane_retired_grid *global_retired_grids;
	u_int			 reflow_running;
	u_int			 reflow_pending; /* atomic */

	/* Main notification channel (1 shared eventfd + 3 QoS drain buckets). */
	int			 main_efd;
	struct event		 main_event;
	int			 main_event_added;
	pthread_mutex_t		 main_ready_mutex;
	struct pane_actor	*main_ready_head, *main_ready_tail;
	struct pane_actor	*main_q_head[3], *main_q_tail[3];
	u_int			 main_skip[3]; /* Main only: P2/P3 starvation guard */
	int			 main_notified_efd; /* atomic */

	/* Main-only actor registry & visibility epoch. */
	struct pane_actor	*all_actors;
	uint64_t		 vis_epoch;
};

static time_t		 server_time_atomic;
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
static int	 pane_actor_handover_to_pool(struct window_pane *,
		     struct evbuffer *);
static int	 pane_actor_eligible_for_pool(struct window_pane *);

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

static void
pane_actor_set_cloexec(int fd)
{
	int flags;

	if (fd < 0)
		return;
	flags = fcntl(fd, F_GETFD);
	if (flags != -1 && !(flags & FD_CLOEXEC))
		(void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static void
pane_actor_efd_poke(int efd)
{
	uint64_t one = 1;
	ssize_t n;

	if (efd < 0)
		return;
	do
		n = write(efd, &one, sizeof one);
	while (n == -1 && errno == EINTR);
}

static void
pane_actor_efd_drain(int efd)
{
	uint64_t val;
	ssize_t n;

	if (efd < 0)
		return;
	do
		n = read(efd, &val, sizeof val);
	while (n == -1 && errno == EINTR);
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
	pane_actor_efd_poke(pool.epoll_wake_efd);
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
	struct epoll_event ev;

	if (pool.epoll_fd < 0 || actor->pty_fd < 0 ||
	    __atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&actor->read_paused, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&actor->pty_resize_waiting, __ATOMIC_ACQUIRE))
		return;
	memset(&ev, 0, sizeof ev);
	ev.events = EPOLLIN | EPOLLONESHOT;
	ev.data.ptr = actor;
	(void)epoll_ctl(pool.epoll_fd, EPOLL_CTL_MOD, actor->pty_fd, &ev);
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
			pane_actor_publish_frame(actor);
		} else {
			actor->sync_flushed = 1;
		}
	}
}

static void
pane_actor_update_deadline(struct pane_actor *actor)
{
	uint64_t	g_ms = 0, s_ms = 0, best = 0;
	int		had, has;

	if (actor->ictx != NULL && input_actor_ground_deadline(actor->ictx) != 0)
		g_ms = input_actor_ground_deadline(actor->ictx);
	if (actor->sync_deadline_ns != 0)
		s_ms = actor->sync_deadline_ns / 1000000ULL;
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
		pane_actor_efd_poke(pool.main_efd);
}

/* Free a viewport-only render frame (callable from either Main or Worker). */
static void
pane_actor_frame_free(struct pane_render_frame *f)
{
	u_int y;

	if (f == NULL)
		return;
	if (f->viewport != NULL) {
		for (y = 0; y < f->sy; y++) {
			xpool_release(f->viewport[y].celldata);
			xpool_release(f->viewport[y].extddata);
		}
		free(f->viewport);
	}
	if (f->sized_text != NULL) {
		struct grid tmp;

		memset(&tmp, 0, sizeof tmp);
		tmp.sized_text = f->sized_text;
		text_sizing_free(&tmp);
	}
	free(f);
}

/* Build a Viewport-Only immutable render frame WITHOUT touching gd->rows! */
static struct pane_render_frame *
pane_actor_build_frame(struct pane_actor *actor)
{
	struct screen			*s = &actor->live_screen;
	struct grid			*gd = s->grid;
	struct pane_render_frame	*f;
	u_int				 y;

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
	f->frame_seq = ++actor->pub_meta.frame_seq;
	f->full_redraw = 1;
	f->viewport = xcalloc(gd->sy, sizeof *f->viewport);

	for (y = 0; y < gd->sy; y++) {
		struct grid_line *src = &gd->viewport[y];
		struct grid_line *dst = &f->viewport[y];

		*dst = *src;
		if (src->celldata != NULL) {
			xpool_retain(src->celldata);
			src->shared |= GRID_SHARE_CELLS;
			dst->shared |= GRID_SHARE_CELLS;
		}
		if (src->extddata != NULL) {
			xpool_retain(src->extddata);
			src->shared |= GRID_SHARE_EXTD;
			dst->shared |= GRID_SHARE_EXTD;
		}
	}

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
	return (f);
}

static void
pane_actor_publish_frame(struct pane_actor *actor)
{
	struct pane_render_frame *f, *old;

	f = pane_actor_build_frame(actor);
	old = __atomic_exchange_n(&actor->pending_frame, f, __ATOMIC_ACQ_REL);
	if (old != NULL) {
		/* Frame coalescing: drop unconsumed older frame right on Worker! */
		pane_actor_frame_free(old);
	}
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
		u_int y;

		dst->grid = grid_create(src->grid->sx, src->grid->sy,
		    src->grid->hlimit);
		dst->grid->flags = src->grid->flags;
		for (y = 0; y < src->grid->sy; y++) {
			struct grid_line *sg = &src->grid->viewport[y];
			struct grid_line *dg = &dst->grid->viewport[y];

			*dg = *sg;
			if (sg->celldata != NULL) {
				xpool_retain(sg->celldata);
				sg->shared |= GRID_SHARE_CELLS;
				dg->shared |= GRID_SHARE_CELLS;
			}
			if (sg->extddata != NULL) {
				xpool_retain(sg->extddata);
				sg->shared |= GRID_SHARE_EXTD;
				dg->shared |= GRID_SHARE_EXTD;
			}
		}
		if (src->grid->sized_text != NULL &&
		    text_sizing_visible(src->grid))
			text_sizing_copy(dst->grid, 0, src->grid,
			    src->grid->hsize, src->grid->sy);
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
pane_actor_update_pub_meta(struct pane_actor *actor, uint64_t bytes_delta,
    uint64_t now_ns)
{
	struct screen *s = &actor->live_screen;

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
	if (bytes_delta != 0) {
		__atomic_add_fetch(&actor->pub_meta.bytes_received, bytes_delta,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->pub_meta.last_output_ns, now_ns,
		    __ATOMIC_RELAXED);
	}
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
	__atomic_store_n(&actor->has_unread, 1, __ATOMIC_RELEASE);
}

static void
pane_actor_retire_grid_async(struct grid *gd)
{
	struct pane_retired_grid *node;

	if (gd == NULL)
		return;
	if (gd->hsize < 4096) {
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
	pthread_cond_signal(&pool.reflow_cond);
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

/* Complete any pending SYNC_SNAP / SYNC_VIEWPORT barrier on the worker. */
static void
pane_actor_service_sync_req(struct pane_actor *actor)
{
	uint32_t	preq;
	struct screen	*snap;
	int		want_hist;

	preq = __atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE);
	if (!(preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT)))
		return;

	pthread_mutex_lock(&actor->ctrl_mutex);
	preq = __atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE);
	if (preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT)) {
		want_hist = actor->sync_want_history ||
		    (preq & PAUSE_SYNC_SNAP) != 0;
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

		snap = pane_actor_build_full_snapshot(actor, want_hist);

		pthread_mutex_lock(&actor->ctrl_mutex);
		pane_actor_screen_free_partial(actor->sync_snapshot);
		actor->sync_snapshot = snap;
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
		pthread_cond_signal(&pool.reflow_cond);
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
	struct pane_actor_config cfg;
	uint32_t		 tier, preq;
	uint64_t		 t0, now, max_ns;
	size_t			 max_bytes, total_bytes = 0;
	int			 hit_eagain = 0, hit_barrier = 0, se_full = 0;
	int			 vis_demote = 0;
	int			 scroll_on_clear;

	pane_worker_time = time(NULL);

	/* Immediate handoff check before doing any I/O. */
	preq = __atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST);
	if (preq & PAUSE_ACQUIRE_MAIN) {
		pthread_mutex_lock(&actor->ctrl_mutex);
		__atomic_store_n(&actor->state, PA_MAIN_OWNED, __ATOMIC_SEQ_CST);
		pthread_cond_broadcast(&actor->ctrl_cond);
		pthread_mutex_unlock(&actor->ctrl_mutex);
		return;
	}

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
	if (preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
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

	pane_actor_get_config(actor, &cfg);
	scroll_on_clear = cfg.scroll_on_clear;

	tier = __atomic_load_n(&actor->qos_tier, __ATOMIC_ACQUIRE);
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
		if (preq & PAUSE_ACQUIRE_MAIN)
			break;
		if (__atomic_load_n(&actor->live_resize_pending,
		    __ATOMIC_ACQUIRE))
			break;
		if (preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
			pane_actor_service_sync_req(actor);
		if (__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE)) {
			/* Parked on se_ring backpressure: allow timers/sync only. */
			se_full = 1;
			break;
		}

		if (actor->unread_off < actor->unread_len) {
			buf = actor->unread_buf + actor->unread_off;
			len = actor->unread_len - actor->unread_off;
			from_unread = 1;
		} else if (__atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&actor->read_paused, __ATOMIC_ACQUIRE)) {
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
			/*
			 * Adaptive Visible Fast-Lane demotion: keep bulk-flood
			 * visible panes on the V pool across transient small
			 * reads for a 20 ms hysteresis window, unless Sixel or
			 * Kitty image headers arrive; demote cleanly back to
			 * Main once the burst has subsided.
			 */
			if (tier <= PANE_QOS_VISIBLE && total_bytes == 0 &&
			    len < 4096) {
				ssize_t n2;
				int is_img;

				do
					n2 = read(actor->pty_fd,
					    stack_buf + len,
					    sizeof stack_buf - len);
				while (n2 == -1 && errno == EINTR);
				if (n2 > 0)
					len += (size_t)n2;
				is_img = (len >= 2 && buf[0] == '\033' &&
				    (buf[1] == 'P' || buf[1] == '_'));
				if (len < 4096 && (is_img ||
				    actor->last_flood_ns == 0 ||
				    now - actor->last_flood_ns >=
				    20000000ULL)) {
					pane_actor_save_unread(actor, buf, len);
					__atomic_store_n(&actor->vis_demote, 1,
					    __ATOMIC_RELEASE);
					vis_demote = 1;
					break;
				}
			}
		}

		used = input_actor_parse(actor->ictx, actor,
		    &actor->live_screen, buf, len, scroll_on_clear);
		total_bytes += used;
		if (used != 0)
			actor->viewport_dirty = 1;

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

		if (input_actor_is_paused(actor->ictx)) {
			hit_barrier = 1;
			break;
		}
		if (input_actor_did_yield(actor->ictx) || used < len) {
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
	if (tier <= PANE_QOS_VISIBLE && total_bytes >= 4096)
		actor->last_flood_ns = now;
	pane_actor_update_pub_meta(actor, total_bytes, now);
	pane_actor_update_deadline(actor);

	/* Service any sync snapshot that arrived during the last chunk. */
	if (!__atomic_load_n(&actor->live_resize_pending, __ATOMIC_ACQUIRE) &&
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

	if (tier <= PANE_QOS_VISIBLE &&
	    (actor->viewport_dirty || actor->sync_flushed) &&
	    !(actor->live_screen.mode & MODE_SYNC)) {
		/*
		 * Publish immediately on burst end / barrier / demote / ESU;
		 * cap continuous mid-flood publication at 250 Hz (4 ms) so
		 * Main redraw never churns thousands of discarded frames/sec.
		 */
		if (hit_eagain || actor->sync_flushed || hit_barrier ||
		    vis_demote || actor->last_frame_ns == 0 ||
		    now - actor->last_frame_ns >= 4000000ULL) {
			actor->viewport_dirty = 0;
			actor->sync_flushed = 0;
			actor->last_frame_ns = now;
			pane_actor_publish_frame(actor);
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

	/* Push barrier SE & apply hard-watermark reclaim before locking ctrl_mutex. */
	if (hit_barrier)
		(void)pane_actor_push_se(actor, SE_BARRIER_REQUIRED, 0,
		    0, pane_worker_time, NULL, 0);
	if (!hit_barrier && !se_full && !vis_demote && !hit_eagain &&
	    !__atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->read_paused, __ATOMIC_ACQUIRE) &&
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
	} else if (hit_barrier || vis_demote) {
		__atomic_store_n(&actor->state, PA_HANDOFF_MAIN,
		    __ATOMIC_SEQ_CST);
		if (preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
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
			if (preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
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
	} else if (!hit_eagain &&
	    !__atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->read_paused, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&actor->state, PA_QUEUED, __ATOMIC_SEQ_CST);
		pane_actor_enqueue(actor, 0);
	} else {
		__atomic_store_n(&actor->state, PA_IDLE, __ATOMIC_SEQ_CST);
		if (preq & (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
			pthread_cond_broadcast(&actor->ctrl_cond);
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

	if (__atomic_load_n(&actor->pause_req, __ATOMIC_ACQUIRE) &
	    PAUSE_SYNC_VIEWPORT)
		pane_actor_service_sync_req(actor);

	if (__atomic_exchange_n(&actor->resize_read_held, 1,
	    __ATOMIC_ACQ_REL) == 0)
		pane_actor_notify_main(actor);

	/* Resolve any MODE_SYNC started during debounce before resizing/publishing. */
	if (s->mode & MODE_SYNC) {
		s->mode &= ~MODE_SYNC;
		actor->sync_deadline_ns = 0;
		actor->sync_flushed = 1;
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
	} else if (s->grid->sx != sx) {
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

			s->grid = work.grid;
			s->cx = work.cx;
			s->cy = work.cy;
			s->rupper = work.rupper;
			s->rlower = work.rlower;
			free(s->tabs);
			s->tabs = work.tabs;
			pane_actor_retire_grid_async(old_grid);
			actor->viewport_dirty = 1;
		} else {
			pane_actor_retire_grid_async(work.grid);
			free(work.tabs);
		}
	} else {
		screen_resize(s, sx, sy, 0);
		actor->viewport_dirty = 1;
		cancelled = 0;
	}

	pane_actor_update_pub_meta(actor, 0, mono_ns());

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
	} else if (actor->resize_gen != gen) {
		/* Newer resize target already dispatched: immediately re-run P4. */
		__atomic_store_n(&actor->cancel_resize, 0, __ATOMIC_RELEASE);
		if (__atomic_exchange_n(&actor->resize_read_held, 1,
		    __ATOMIC_ACQ_REL) == 0)
			pane_actor_notify_main(actor);
		__atomic_store_n(&actor->live_resize_pending, 1,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&actor->state, PA_QUEUED, __ATOMIC_SEQ_CST);
		pane_actor_enqueue(actor, 1);
	} else if (cancelled) {
		/*
		 * Reflow was cancelled while successor drag is still in its
		 * 48ms debounce window: park in PA_IDLE WITHOUT rearming epoll
		 * reads (live_resize_pending & resize_read_held remain 1).
		 */
		__atomic_store_n(&actor->state, PA_IDLE, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST) &
		    (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
			pthread_cond_broadcast(&actor->ctrl_cond);
	} else if (actor->unread_off < actor->unread_len &&
	    !__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&actor->pty_resize_waiting, __ATOMIC_ACQUIRE)) {
		/* Unparsed suffix remains in memory: resume parsing promptly. */
		__atomic_store_n(&actor->state, PA_QUEUED, __ATOMIC_SEQ_CST);
		pane_actor_enqueue(actor, 0);
	} else {
		__atomic_store_n(&actor->state, PA_IDLE, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&actor->pause_req, __ATOMIC_SEQ_CST) &
		    (PAUSE_SYNC_SNAP | PAUSE_SYNC_VIEWPORT))
			pthread_cond_broadcast(&actor->ctrl_cond);
		if (__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE))
			pane_actor_notify_main(actor);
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
	u_int			 wx = 0, wy = 0;
	int			 reflow = (screen_size_x(s) != job->sx);

	pane_worker_time = time(NULL);

	job->mapped_x = job->anchor_x;
	job->mapped_y = job->anchor_y;
	if (!__atomic_load_n(&job->cancel_req, __ATOMIC_ACQUIRE)) {
		if (reflow)
			grid_wrap_position(s->grid, job->anchor_x,
			    job->anchor_y, &wx, &wy);
		grid_reflow_cancel_ptr = &job->cancel_req;
		screen_resize_cursor(s, job->sx, job->sy, 1, 0, 0);
		grid_reflow_cancel_ptr = NULL;
		if (grid_reflow_cancelled ||
		    __atomic_load_n(&job->cancel_req, __ATOMIC_ACQUIRE))
			job->cancelled = 1;
		else if (reflow)
			grid_unwrap_position(s->grid, &job->mapped_x,
			    &job->mapped_y, wx, wy);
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
#ifdef __linux__
	snprintf(name, sizeof name, "tmux-v%u", vw->id);
	prctl(PR_SET_NAME, name, 0, 0, 0);
#else
	(void)vw;
	(void)name;
#endif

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
	screen_write_worker_cleanup();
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
	char			 name[16];

	pane_worker_thread = 1;
#ifdef __linux__
	snprintf(name, sizeof name, "tmux-b%u", bw->id);
	prctl(PR_SET_NAME, name, 0, 0, 0);
#else
	(void)name;
#endif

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
			u_int max_reflow = live > 1 ? live - 1 : 1;

			actor = NULL;
			cjob = NULL;
			pthread_mutex_lock(&pool.reflow_mutex);
			if (pool.global_retired_grids != NULL) {
				rg = pool.global_retired_grids;
				pool.global_retired_grids = rg->next;
				rg->next = NULL;
				__atomic_sub_fetch(&pool.reflow_pending, 1,
				    __ATOMIC_ACQ_REL);
			} else if (pool.reflow_running < max_reflow) {
				if (pool.copy_head != NULL &&
				    (pool.reflow_head == NULL ||
				    pool.copy_skip >= 2)) {
					cjob = pool.copy_head;
					pool.copy_head = cjob->next;
					if (pool.copy_head == NULL)
						pool.copy_tail = NULL;
					cjob->next = NULL;
					pool.copy_skip = 0;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
				} else if (pool.reflow_head != NULL) {
					actor = pool.reflow_head;
					pool.reflow_head = actor->reflow_next;
					if (pool.reflow_head == NULL)
						pool.reflow_tail = NULL;
					actor->reflow_next = NULL;
					if (pool.copy_head != NULL)
						pool.copy_skip++;
					else
						pool.copy_skip = 0;
					pool.reflow_running++;
					__atomic_sub_fetch(&pool.reflow_pending,
					    1, __ATOMIC_ACQ_REL);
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
					    PAUSE_SYNC_VIEWPORT)) {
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
				} else {
					__atomic_store_n(&vp_actor->state,
					    PA_QUEUED, __ATOMIC_SEQ_CST);
					pane_actor_enqueue(vp_actor, 1);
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
	screen_write_worker_cleanup();
	xpool_worker_cleanup();
	return (NULL);
}

/* Process pending synchronous ADD/DEL commands inside the epoll thread. */
static void
pane_epoll_process_cmds(void)
{
	struct epoll_cmd	*cmd;
	struct epoll_event	 ev;
	struct pane_actor	**link;

	pthread_mutex_lock(&pool.epoll_cmd_mutex);
	while ((cmd = pool.epoll_cmd_head) != NULL) {
		pool.epoll_cmd_head = cmd->next;
		if (pool.epoll_cmd_head == NULL)
			pool.epoll_cmd_tail = NULL;
		pthread_mutex_unlock(&pool.epoll_cmd_mutex);

		if (cmd->type == EPOLL_CMD_ADD) {
			memset(&ev, 0, sizeof ev);
			ev.events = 0; /* Armed via rearm_epoll once PA_IDLE. */
			ev.data.ptr = cmd->actor;
			if (epoll_ctl(pool.epoll_fd, EPOLL_CTL_ADD,
			    cmd->actor->pty_fd, &ev) == 0) {
				cmd->actor->bp_deferred = 0;
				cmd->actor->epoll_next = pool.epoll_actors;
				pool.epoll_actors = cmd->actor;
				cmd->ret = 0;
			} else {
				cmd->ret = -1;
			}
		} else if (cmd->type == EPOLL_CMD_DEL) {
			(void)epoll_ctl(pool.epoll_fd, EPOLL_CTL_DEL,
			    cmd->actor->pty_fd, NULL);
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

/* Dedicated lightweight epoll dispatcher thread (1 thread total). */
static void *
pane_epoll_thread_main(__unused void *arg)
{
	struct epoll_event	events[128];
	int			n, i, timeout_ms, have_bp = 0;

#ifdef __linux__
	prctl(PR_SET_NAME, "tmux-epoll", 0, 0, 0);
#endif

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
		n = epoll_wait(pool.epoll_fd, events, nitems(events),
		    timeout_ms);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			__atomic_store_n(&pool.epoll_failed, 1,
			    __ATOMIC_RELEASE);
			break;
		}
		if (__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
			break;

		for (i = 0; i < n; i++) {
			struct pane_actor *actor = events[i].data.ptr;
			uint32_t exp = PA_IDLE;

			if (actor == NULL) {
				pane_actor_efd_drain(pool.epoll_wake_efd);
				continue;
			}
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
		cmd->done = 1;
	}
	pthread_cond_broadcast(&pool.epoll_cmd_cond);
	pthread_mutex_unlock(&pool.epoll_cmd_mutex);

	if (__atomic_load_n(&pool.epoll_failed, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&pool.stopping, __ATOMIC_ACQUIRE))
		pane_actor_efd_poke(pool.main_efd);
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
	struct epoll_event	ev;
	u_int			i;

	if (!pool.initialized)
		pane_actors_init();
	if (pool.started)
		return (1);

	pool.stopping = 0;
	pool.epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if (pool.epoll_fd == -1)
		return (0);
	pool.epoll_wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	pool.main_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (pool.epoll_wake_efd == -1 || pool.main_efd == -1) {
		if (pool.epoll_wake_efd != -1)
			close(pool.epoll_wake_efd);
		if (pool.main_efd != -1)
			close(pool.main_efd);
		close(pool.epoll_fd);
		pool.epoll_fd = pool.epoll_wake_efd = pool.main_efd = -1;
		return (0);
	}

	memset(&ev, 0, sizeof ev);
	ev.events = EPOLLIN;
	ev.data.ptr = NULL;
	if (epoll_ctl(pool.epoll_fd, EPOLL_CTL_ADD, pool.epoll_wake_efd,
	    &ev) != 0) {
		close(pool.epoll_wake_efd);
		close(pool.main_efd);
		close(pool.epoll_fd);
		pool.epoll_fd = pool.epoll_wake_efd = pool.main_efd = -1;
		return (0);
	}

	for (i = 0; i < PANE_BG_MAX; i++) {
		pool.bg[i].local_head = pool.bg[i].local_tail = NULL;
		pool.bg[i].local_count = 0;
		pool.bg[i].started = 0;
	}
	for (i = 0; i < PANE_VIS_MAX; i++)
		pool.vis[i].started = 0;

	event_set(&pool.main_event, pool.main_efd, EV_READ | EV_PERSIST,
	    pane_actor_main_drain_cb, NULL);
	if (event_add(&pool.main_event, NULL) != 0) {
		close(pool.epoll_wake_efd);
		close(pool.main_efd);
		close(pool.epoll_fd);
		pool.epoll_fd = pool.epoll_wake_efd = pool.main_efd = -1;
		return (0);
	}
	pool.main_event_added = 1;

	__atomic_store_n(&pool.epoll_failed, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&pool.epoll_live, 1, __ATOMIC_RELEASE);
	if (pane_actor_spawn_thread(&pool.epoll_thread,
	    pane_epoll_thread_main, NULL) != 0) {
		__atomic_store_n(&pool.epoll_live, 0, __ATOMIC_RELEASE);
		event_del(&pool.main_event);
		pool.main_event_added = 0;
		close(pool.epoll_wake_efd);
		close(pool.main_efd);
		close(pool.epoll_fd);
		pool.epoll_fd = pool.epoll_wake_efd = pool.main_efd = -1;
		return (0);
	}
	pool.epoll_started = 1;
	pool.started = 1;

	/* Start initial background worker; tear down pool if no worker started. */
	pane_pool_ensure_bg_workers(1);
	if (__atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0) {
		pane_actor_quiesce_pool();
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
	pool.epoll_fd = -1;
	pool.epoll_wake_efd = -1;
	pool.main_efd = -1;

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
	pthread_cond_init(&pool.reflow_cond, NULL);
	pthread_mutex_init(&pool.main_ready_mutex, NULL);
	for (i = 0; i < PANE_BG_MAX; i++) {
		pthread_mutex_init(&pool.bg[i].local_mutex, NULL);
		pthread_cond_init(&pool.bg[i].local_cond, NULL);
	}
	__atomic_store_n(&server_time_atomic, time(NULL), __ATOMIC_RELAXED);
	pool.initialized = 1;
}

void
pane_actors_set_time(time_t t)
{
	__atomic_store_n(&server_time_atomic, t, __ATOMIC_RELAXED);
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
	if (wp->window != NULL) {
		cfg.xpixel = wp->window->xpixel;
		cfg.ypixel = wp->window->ypixel;
	}

	pthread_mutex_lock(&actor->ctrl_mutex);
	cfg.gen = actor->cfg.gen + 1;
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
		    (c->flags & (CLIENT_UNATTACHEDFLAGS|CLIENT_CONTROL)))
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
pane_actor_eligible_for_pool_buf(struct window_pane *wp,
    struct evbuffer *extra_buf)
{
	if (wp == NULL || wp->fd == -1 || wp->actor == NULL ||
	    wp->ictx == NULL)
		return (0);
	if (!pool.started ||
	    !__atomic_load_n(&pool.epoll_live, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0)
		return (0);
	if (wp->actor->main_hold_depth != 0)
		return (0);
	if (extra_buf != NULL && extra_buf == wp->input) {
		struct client *c;

		if (wp->pipe_fd != -1 || wp->offset.used != wp->base_offset)
			return (0);
		TAILQ_FOREACH(c, &clients, entry) {
			if (c->session != NULL && (c->flags & CLIENT_CONTROL))
				return (0);
		}
	} else if (!window_pane_io_direct(wp)) {
		return (0);
	}
	if (!grid_worker_eligible(wp->base.grid) ||
	    wp->base.sel != NULL || log_get_level() != 0)
		return (0);
	if (__atomic_load_n(&wp->actor->eof_seen, __ATOMIC_ACQUIRE) ||
	    wp->actor->eof_delivered)
		return (0);
	if (wp->actor->last_qos_tier <= PANE_QOS_VISIBLE &&
	    !wp->actor->vis_flood)
		return (0);
	return (1);
}

static int
pane_actor_eligible_for_pool(struct window_pane *wp)
{
	return (pane_actor_eligible_for_pool_buf(wp, NULL));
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
	u_int		 y;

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
	for (y = 0; y < live->grid->sy; y++) {
		struct grid_line *sg = &live->grid->viewport[y];
		struct grid_line *dg = &shell_gd->viewport[y];

		*dg = *sg;
		if (sg->celldata != NULL) {
			xpool_retain(sg->celldata);
			sg->shared |= GRID_SHARE_CELLS;
			dg->shared |= GRID_SHARE_CELLS;
		}
		if (sg->extddata != NULL) {
			xpool_retain(sg->extddata);
			sg->shared |= GRID_SHARE_EXTD;
			dg->shared |= GRID_SHARE_EXTD;
		}
	}
	if (live->grid->sized_text != NULL && text_sizing_visible(live->grid))
		text_sizing_copy(shell_gd, 0, live->grid, live->grid->hsize,
		    live->grid->sy);

	base->grid = shell_gd;
	base->saved_grid = NULL;
	base->tabs = NULL;
	/* Share refcounted hyperlinks set ONCE (zero per-frame mutex traffic!). */
	base->hyperlinks = hyperlinks_copy(live->hyperlinks);

	actor->live_sx = live->grid->sx;
	actor->live_sy = live->grid->sy;
	actor->viewport_dirty = 0;
	actor->sync_flushed = 0;
	if (live->mode & MODE_SYNC) {
		actor->sync_deadline_ns = wp->sync_deadline_ns != 0 ?
		    wp->sync_deadline_ns : mono_ns() + 1000000000ULL;
	} else {
		actor->sync_deadline_ns = 0;
	}

	pane_actor_update_pub_meta(actor, 0, mono_ns());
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

	if (base->write_list != NULL)
		screen_write_free_list(base);
	if (base->grid != NULL) {
		if (base->grid->hsize >= 4096)
			pane_actor_retire_grid_async(base->grid);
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

static void
pane_actor_drain_evbuffer_to_unread(struct pane_actor *actor,
    struct evbuffer *evb)
{
	size_t	evlen, cur;
	u_char	*nbuf;

	if (evb == NULL)
		return;
	evlen = EVBUFFER_LENGTH(evb);
	if (evlen == 0)
		return;
	cur = actor->unread_len - actor->unread_off;
	nbuf = xmalloc(cur + evlen);
	if (cur > 0)
		memcpy(nbuf, actor->unread_buf + actor->unread_off, cur);
	evbuffer_copyout(evb, nbuf + cur, evlen);
	evbuffer_drain(evb, evlen);
	free(actor->unread_buf);
	actor->unread_buf = nbuf;
	actor->unread_off = 0;
	actor->unread_len = cur + evlen;
	actor->unread_cap = cur + evlen;
	__atomic_store_n(&actor->has_unread, 1, __ATOMIC_RELEASE);
}

static int
pane_actor_handover_to_pool(struct window_pane *wp, struct evbuffer *extra_buf)
{
	struct pane_actor *actor = wp->actor;
	int has_unread;

	if (actor == NULL ||
	    __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (0);
	if (!pane_actor_eligible_for_pool_buf(wp, extra_buf))
		return (0);

	/*
	 * Register pty_fd in epoll BEFORE disabling libevent, draining
	 * evbuffers, or moving screen state so any failure leaves Main
	 * ownership and all buffered bytes completely untouched.
	 */
	if (!actor->epoll_registered) {
		if (pane_epoll_send_cmd(EPOLL_CMD_ADD, actor) != 0)
			return (0);
		actor->epoll_registered = 1;
	}

	pane_actor_refresh_config(wp);
	if (wp->event != NULL)
		bufferevent_disable(wp->event, EV_READ);
	if (extra_buf != NULL)
		pane_actor_drain_evbuffer_to_unread(actor, extra_buf);
	if (wp->event != NULL && wp->event->input != extra_buf)
		pane_actor_drain_evbuffer_to_unread(actor, wp->event->input);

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

/* Drain side effects for one actor on Main (bounded by max_items; 0 = unlimited). */
static void
pane_actor_drain_se(struct window_pane *wp, struct pane_actor *actor,
    u_int max_items)
{
	struct pane_side_effect	se;
	u_int			done = 0;
	int			saw_activity;

	saw_activity = __atomic_exchange_n(&actor->activity_pending, 0,
	    __ATOMIC_ACQ_REL) != 0;

	while ((max_items == 0 || done < max_items) &&
	    pane_actor_pop_se(actor, &se)) {
		done++;
		if (se.type == SE_ACTIVITY) {
			saw_activity = 1;
		} else if (se.type == SE_BARRIER_REQUIRED) {
			/* Handled separately after drain loop. */
		} else if (se.type == SE_EOF) {
			actor->eof_delivered = 1;
		} else {
			input_actor_apply_se(wp, &se);
		}
		pane_actor_se_free_fields(&se);
	}

	if (saw_activity) {
		uint64_t total = __atomic_load_n(
		    &actor->pub_meta.bytes_received, __ATOMIC_ACQUIRE);
		if (total > actor->main_accounted_bytes) {
			window_pane_io_advance(wp,
			    (size_t)(total - actor->main_accounted_bytes));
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
	struct screen	*base = &wp->base;
	struct grid	*gd = base->grid;
	u_int		 y;
	int		 resized = 0;

	if (gd == NULL || gd->sx != f->sx || gd->sy != f->sy) {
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

	base->cx = f->cx;
	base->cy = f->cy;
	base->rupper = f->rupper;
	base->rlower = f->rlower;
	base->mode = f->mode;
	base->cstyle = f->cstyle;
	base->ccolour = f->ccolour;

	if (wp->screen == &wp->base)
		wp->flags |= PANE_REDRAW;
	if (resized || wp->sb_auto_visible)
		wp->flags |= PANE_REDRAWSCROLLBAR;

	pane_actor_frame_free(f);
}

/* Install a full COW sync snapshot onto wp->base (Main thread only). */
static void
pane_actor_install_snapshot(struct window_pane *wp, struct screen *snap)
{
	struct screen *base = &wp->base;

	if (base->write_list != NULL)
		screen_write_free_list(base);
	if (base->grid != NULL) {
		if (base->grid->hsize >= 4096)
			pane_actor_retire_grid_async(base->grid);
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
	free(snap);
}

/*
 * Acquire authoritative ownership of wp->base + wp->ictx on Main (sub-ms).
 * Safe to call repeatedly (idempotent when already PA_MAIN_OWNED).
 */
static void
pane_actor_acquire_main_internal(struct window_pane *wp, int for_destroy,
    int skip_resize)
{
	struct pane_actor		*actor = wp != NULL ? wp->actor : NULL;
	struct pane_render_frame	*f;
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
		if (st == PA_IDLE || st == PA_HANDOFF_MAIN) {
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
	__atomic_store_n(&actor->live_resize_pending, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->resize_read_held, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->pty_resize_waiting, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->cancel_resize, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&actor->resize_completed, 0, __ATOMIC_RELEASE);
	actor->resize_gen++;
	/* Discard any pending sync_snapshot before moving authoritative screen. */
	if (actor->sync_snapshot != NULL) {
		pane_actor_screen_free_partial(actor->sync_snapshot);
		actor->sync_snapshot = NULL;
		actor->sync_ready = 0;
	}
	pthread_mutex_unlock(&actor->ctrl_mutex);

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
				    CLIENT_CONTROL|CLIENT_SUSPENDED|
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

	/*
	 * Pin Main ownership across side-effect drain and barrier replay so a
	 * nested window_pane_resize() -> pane_actor_release_main() (e.g.
	 * CSI ?1049h toggling scrollbar width) can never hand ictx back to a
	 * worker while the outer barrier handler is still executing.
	 */
	actor->main_hold_depth++;

	/* Sync accounted bytes & drain ALL side effects in exact order. */
	{
		uint64_t total = __atomic_load_n(
		    &actor->pub_meta.bytes_received, __ATOMIC_ACQUIRE);
		if (total > actor->main_accounted_bytes) {
			window_pane_io_advance(wp,
			    (size_t)(total - actor->main_accounted_bytes));
			actor->main_accounted_bytes = total;
		}
	}
	pane_actor_drain_se(wp, actor, 0);

	/* Complete any suspended Class-(d) barrier handler on Main right now! */
	if (wp->ictx != NULL && input_actor_is_paused(wp->ictx))
		input_actor_run_barrier(wp);

	actor->main_hold_depth--;
}

void
pane_actor_pin_main(struct window_pane *wp)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor != NULL)
		actor->main_hold_depth++;
}

void
pane_actor_unpin_main(struct window_pane *wp)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor != NULL && actor->main_hold_depth > 0)
		actor->main_hold_depth--;
}

void
pane_actor_acquire_main(struct window_pane *wp)
{
	pane_actor_acquire_main_internal(wp, 0, 0);
}

void
pane_actor_release_main(struct window_pane *wp)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor == NULL || actor->main_hold_depth != 0)
		return;
	if (__atomic_load_n(&actor->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return;
	if (pane_actor_eligible_for_pool(wp) &&
	    pane_actor_handover_to_pool(wp, NULL))
		return;
	/* Flush unread bytes through Main fallback if remaining on Main. */
	if (actor->unread_off < actor->unread_len) {
		size_t n = actor->unread_len - actor->unread_off;
		u_char *tmp = xmalloc(n);

		memcpy(tmp, actor->unread_buf + actor->unread_off, n);
		actor->unread_off = actor->unread_len = 0;
		__atomic_store_n(&actor->has_unread, 0, __ATOMIC_RELEASE);
		window_pane_io_data(wp, tmp, n, NULL, 0);
		free(tmp);
	}
	if (wp->event != NULL &&
	    !__atomic_load_n(&actor->read_paused, __ATOMIC_ACQUIRE))
		bufferevent_enable(wp->event, EV_READ);
}

/*
 * Deterministic single-pass Main fallback for pane_actor_sync_screen():
 * acquires authoritative ownership (draining barriers and completing any
 * pending resize), captures the requested snapshot while Main still owns the
 * authoritative screen, then releases back to the pool and installs the
 * snapshot onto the display shell (or leaves wp->base authoritative if it
 * stayed PA_MAIN_OWNED). Never returns a truncated shell or NULL tabs.
 */
static void
pane_actor_sync_via_main(struct window_pane *wp, int need_history)
{
	struct pane_actor	*actor = wp->actor;
	struct screen		*snap = NULL;

	pane_actor_acquire_main(wp);
	if (pane_actor_eligible_for_pool(wp))
		snap = pane_actor_build_screen_snapshot(&wp->base,
		    need_history);
	pane_actor_release_main(wp);
	if (snap != NULL) {
		if (__atomic_load_n(&actor->state, __ATOMIC_ACQUIRE) !=
		    PA_MAIN_OWNED)
			pane_actor_install_snapshot(wp, snap);
		else
			pane_actor_screen_free_partial(snap);
	}
}

/*
 * Fast read-only screen synchronization (for capture-pane, copy-mode entry,
 * window_pane_search, choose-tree preview, or HIDDEN->VISIBLE first frame).
 */
void
pane_actor_sync_screen(struct window_pane *wp, int need_history)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct screen		*snap = NULL;
	uint32_t		 st, bit;

	if (actor == NULL)
		return;

	st = __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE);
	if (st == PA_MAIN_OWNED || st == PA_QUIESCED)
		return;

	/* If paused on a barrier or waiting on a pending width resize, flush on Main. */
	if (st == PA_HANDOFF_MAIN ||
	    (need_history && (actor->resize_timer_armed ||
	    (actor->resize_requested && st == PA_IDLE)))) {
		pane_actor_sync_via_main(wp, need_history);
		return;
	}

	/* Serialize under ctrl_mutex: fast PA_IDLE snapshot or bounded worker sync. */
	bit = need_history ? PAUSE_SYNC_SNAP : PAUSE_SYNC_VIEWPORT;
	pthread_mutex_lock(&actor->ctrl_mutex);
	actor->sync_want_history = need_history;
	actor->sync_ready = 0;
	__atomic_fetch_or(&actor->pause_req, bit, __ATOMIC_SEQ_CST);

	{
	int waiting = 0;

	for (;;) {
		if (actor->sync_ready) {
			snap = actor->sync_snapshot;
			actor->sync_snapshot = NULL;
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
				pane_actor_sync_via_main(wp, need_history);
				return;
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
				snap = pane_actor_build_full_snapshot(actor,
				    need_history);
				__atomic_store_n(&actor->state, PA_IDLE,
				    __ATOMIC_SEQ_CST);
				if (!__atomic_load_n(&actor->se_parked,
				    __ATOMIC_ACQUIRE) &&
				    !__atomic_load_n(&actor->live_resize_pending,
				    __ATOMIC_ACQUIRE))
					pane_actor_rearm_epoll(actor);
				pane_actor_install_snapshot(wp, snap);
				return;
			}
			continue;
		}
		if (st == PA_HANDOFF_MAIN) {
			__atomic_fetch_and(&actor->pause_req, ~bit,
			    __ATOMIC_RELEASE);
			if (waiting && __atomic_sub_fetch(
			    &pool.acquire_waiters, 1, __ATOMIC_ACQ_REL) == 0 &&
			    __atomic_load_n(&pool.vis_q_len,
			    __ATOMIC_RELAXED) >
			    __atomic_load_n(&pool.vis_live, __ATOMIC_RELAXED))
				pane_actor_wake_any_bg();
			pthread_mutex_unlock(&actor->ctrl_mutex);
			pane_actor_sync_via_main(wp, need_history);
			return;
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

	if (snap != NULL)
		pane_actor_install_snapshot(wp, snap);
}

/* Process one woken actor inside Main's unified Global Tick Budget drain pass. */
static void
pane_actor_main_process_one(struct pane_actor *actor)
{
	struct window_pane		*wp = actor->wp;
	struct pane_render_frame	*f;
	struct pane_copy_job		*cjob = NULL;
	uint32_t			 st;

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
				    !__atomic_load_n(&actor->pty_resize_waiting,
				    __ATOMIC_ACQUIRE)) &&
				    __atomic_compare_exchange_n(&actor->state,
				    &exp, PA_QUEUED, 0, __ATOMIC_SEQ_CST,
				    __ATOMIC_RELAXED))
					pane_actor_enqueue(actor,
					    pending_res ? 1 : 0);
			}
		}
		pthread_mutex_unlock(&actor->ctrl_mutex);
	}

	/* 2. Complete any finished copy-mode async resize job. */
	pthread_mutex_lock(&actor->ctrl_mutex);
	cjob = actor->copy_complete;
	actor->copy_complete = NULL;
	pthread_mutex_unlock(&actor->ctrl_mutex);
	if (cjob != NULL)
		window_copy_actor_finish(wp, cjob);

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

	/* 4. If paused on a Class-(d) barrier, se_ring full, or visible demote, run on Main! */
	st = __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE);
	if (st == PA_HANDOFF_MAIN) {
		int demote = __atomic_exchange_n(&actor->vis_demote, 0,
		    __ATOMIC_ACQ_REL);
		pane_actor_acquire_main(wp);
		if (demote) {
			actor->vis_flood = 0;
			if (wp->screen == &wp->base)
				wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;
		}
		if (!actor->eof_delivered)
			pane_actor_release_main(wp);
	} else {
		/* 5. Consume latest published Viewport-Only render frame (auto-coalesced). */
		f = __atomic_exchange_n(&actor->pending_frame, NULL,
		    __ATOMIC_ACQ_REL);
		if (f != NULL) {
			if (__atomic_load_n(&actor->qos_tier, __ATOMIC_RELAXED) <=
			    PANE_QOS_VISIBLE)
				pane_actor_apply_frame(wp, f);
			else
				pane_actor_frame_free(f);
		}
	}

	/* 6. If more side effects remain, keep actor queued for next tick. */
	if (pane_actor_has_se(actor))
		pane_actor_notify_main(actor);

	/* 7. Deliver EOF last (after all preceding output & side effects). */
	if (actor->eof_delivered) {
		pane_actor_acquire_main(wp);
		if (actor->unread_off < actor->unread_len) {
			size_t n = actor->unread_len - actor->unread_off;
			u_char *tmp = xmalloc(n);

			memcpy(tmp, actor->unread_buf + actor->unread_off, n);
			actor->unread_off = actor->unread_len = 0;
			__atomic_store_n(&actor->has_unread, 0,
			    __ATOMIC_RELEASE);
			window_pane_io_data(wp, tmp, n, NULL, 0);
			free(tmp);
		}
		window_pane_io_eof(wp); /* May destroy wp & actor! */
	}
}

/*
 * Unified Main Coordinator Drain Pass (1 shared eventfd, 350us hard budget).
 * Strictly serves P1 Focused -> P2 Visible -> P3 Background (cross-tick RR).
 */
static void
pane_actor_main_drain_cb(__unused int fd, __unused short events,
    __unused void *arg)
{
	struct pane_actor	*list, *actor, *next;
	uint64_t		 t0 = mono_ns();
	int			 tier, more = 0;
	int			 ran_tier[3] = { 0, 0, 0 };

	pane_actor_efd_drain(pool.main_efd);
	__atomic_store_n(&pool.main_notified_efd, 0, __ATOMIC_SEQ_CST);

	/*
	 * If the epoll dispatcher exited unexpectedly, return all pool-owned
	 * actors to Main so libevent EV_READ takes over cleanly without stalling.
	 */
	if (__atomic_exchange_n(&pool.epoll_failed, 0, __ATOMIC_ACQ_REL)) {
		for (actor = pool.all_actors; actor != NULL; actor = next) {
			uint32_t st;

			next = actor->all_next;
			actor->epoll_registered = 0;
			st = __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE);
			if (st != PA_MAIN_OWNED && st != PA_QUIESCED) {
				pane_actor_acquire_main(actor->wp);
				pane_actor_release_main(actor->wp);
			}
		}
	}

	/* Steal newly notified actors into Main's 3 QoS buckets. */
	pthread_mutex_lock(&pool.main_ready_mutex);
	list = pool.main_ready_head;
	pool.main_ready_head = pool.main_ready_tail = NULL;
	pthread_mutex_unlock(&pool.main_ready_mutex);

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
		pane_actor_efd_poke(pool.main_efd);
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

	if (pool.all_actors == NULL)
		return;
	epoch = ++pool.vis_epoch;

	TAILQ_FOREACH(c, &clients, entry) {
		if (c->session == NULL || c->session->curw == NULL ||
		    (c->flags & (CLIENT_UNATTACHEDFLAGS|CLIENT_CONTROL)))
			continue;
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

	if (vis_count != 0)
		pane_pool_ensure_vis_workers(vis_count);

	for (a = pool.all_actors; a != NULL; a = a->all_next) {
		uint32_t new_tier = (a->vis_epoch == epoch) ?
		    a->last_qos_tier : PANE_QOS_BACKGROUND;
		uint32_t old_tier = __atomic_load_n(&a->qos_tier,
		    __ATOMIC_RELAXED);
		uint32_t st = __atomic_load_n(&a->state, __ATOMIC_ACQUIRE);

		/* Control client or pipe-pane attached: pull back to Main immediately. */
		if (st != PA_MAIN_OWNED && st != PA_QUIESCED &&
		    !window_pane_io_direct(a->wp)) {
			a->vis_flood = 0;
			__atomic_store_n(&a->vis_demote, 0, __ATOMIC_RELEASE);
			pane_actor_acquire_main(a->wp);
			pane_actor_release_main(a->wp);
			st = PA_MAIN_OWNED;
		}

		a->last_qos_tier = new_tier;
		if (new_tier == old_tier) {
			/* Re-enter pool if hidden pane became eligible again. */
			if (new_tier >= PANE_QOS_BACKGROUND &&
			    st == PA_MAIN_OWNED &&
			    pane_actor_eligible_for_pool(a->wp))
				pane_actor_handover_to_pool(a->wp, NULL);
			continue;
		}
		__atomic_store_n(&a->qos_tier, new_tier, __ATOMIC_RELEASE);

		if (old_tier == PANE_QOS_BACKGROUND &&
		    new_tier <= PANE_QOS_VISIBLE) {
			/* Transitioned HIDDEN -> VISIBLE. */
			if (st == PA_IDLE) {
				/* Idle pane: restore directly to interactive Main. */
				a->vis_flood = 0;
				__atomic_store_n(&a->vis_demote, 0,
				    __ATOMIC_RELEASE);
				pane_actor_acquire_main(a->wp);
				pane_actor_release_main(a->wp);
			} else if (st == PA_QUEUED || st == PA_RUNNING) {
				/* Actively flooding pane: keep in V fast-lane pool! */
				a->vis_flood = 1;
				pane_actor_sync_screen(a->wp, 0);
			}
			if (a->wp->screen == &a->wp->base)
				a->wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;
		} else if (old_tier <= PANE_QOS_VISIBLE &&
		    new_tier == PANE_QOS_BACKGROUND) {
			/* Transitioned VISIBLE -> HIDDEN: offload to M background pool! */
			struct pane_render_frame *f = __atomic_exchange_n(
			    &a->pending_frame, NULL, __ATOMIC_ACQ_REL);
			pane_actor_frame_free(f);
			a->vis_flood = 0;
			__atomic_store_n(&a->vis_demote, 0, __ATOMIC_RELEASE);
			if (st == PA_MAIN_OWNED &&
			    pane_actor_eligible_for_pool(a->wp))
				pane_actor_handover_to_pool(a->wp, NULL);
		}
	}
}

/*
 * Adaptive Visible Fast-Lane promotion: when an interactive visible pane
 * receives a bulk burst (>= 4 KiB) without image headers, promote it to the
 * dedicated V visible fast-lane pool so flooding never blocks Main.
 */
int
pane_actor_maybe_promote_visible(struct window_pane *wp, struct evbuffer *buf)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct client		*c;
	u_char			 hdr[64];
	size_t			 len, scan, i;
	ev_ssize_t		 copied;

	if (actor == NULL || buf == NULL || !pool.started ||
	    actor->main_hold_depth != 0)
		return (0);
	if (__atomic_load_n(&actor->state, __ATOMIC_ACQUIRE) != PA_MAIN_OWNED)
		return (0);
	if (actor->last_qos_tier > PANE_QOS_VISIBLE)
		return (0);
	len = EVBUFFER_LENGTH(buf);
	if (len < 4096)
		return (0);
	if (wp->fd == -1 || wp->ictx == NULL || wp->pipe_fd != -1 ||
	    wp->offset.used != wp->base_offset ||
	    !grid_worker_eligible(wp->base.grid) ||
	    SCREEN_IS_ALTERNATE(&wp->base) || wp->base.sel != NULL ||
	    (wp->base.mode & MODE_SYNC) || !TAILQ_EMPTY(&wp->modes) ||
	    __atomic_load_n(&actor->eof_seen, __ATOMIC_ACQUIRE) ||
	    actor->eof_delivered || log_get_level() != 0)
		return (0);
	if (buf != wp->input && EVBUFFER_LENGTH(wp->input) != 0)
		return (0);
	TAILQ_FOREACH(c, &clients, entry) {
		if (c->session != NULL && (c->flags & CLIENT_CONTROL))
			return (0);
	}

	/* Keep Sixel (\033P) and Kitty (\033_G) image bursts on Main for exact single-draw. */
	scan = len < sizeof hdr ? len : sizeof hdr;
	copied = evbuffer_copyout(buf, hdr, scan);
	if (copied < 0)
		return (0);
	for (i = 0; i + 1 < (size_t)copied; i++) {
		if (hdr[i] == '\033' && (hdr[i + 1] == 'P' || hdr[i + 1] == '_'))
			return (0);
	}

	pane_pool_ensure_vis_workers(1);
	if (__atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0 ||
	    !__atomic_load_n(&pool.epoll_live, __ATOMIC_ACQUIRE))
		return (0);

	actor->vis_flood = 1;
	actor->last_flood_ns = mono_ns();
	actor->last_frame_ns = 0;
	__atomic_store_n(&actor->vis_demote, 0, __ATOMIC_RELEASE);
	if (pane_actor_handover_to_pool(wp, buf))
		return (1);

	actor->vis_flood = 0;
	return (0);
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
	actor->pane_id = wp->id;
	actor->wp = wp;
	actor->pty_fd = wp->fd;
	actor->preferred_worker = pool.rr_assign++;
	actor->state = PA_MAIN_OWNED;
	actor->qos_tier = tier;
	actor->last_qos_tier = tier;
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

	if (pane_actor_eligible_for_pool(wp))
		return (pane_actor_handover_to_pool(wp, NULL));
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

void
pane_actor_destroy(struct window_pane *wp)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_actor	**link;
	struct pane_copy_job	*purged, *comp;
	struct pane_side_effect	 se;
	int			 tier;

	if (actor == NULL)
		return;

	if (actor->resize_timer_armed) {
		evtimer_del(&actor->resize_timer);
		actor->resize_timer_armed = 0;
	}

	/* 1. Pull authoritative ownership back to Main (stops any parse/reflow, no events). */
	pane_actor_acquire_main_internal(wp, 1, 1);
	/* Finish synchronized output before checkpointing so v1 downgrade has no stuck MODE_SYNC. */
	screen_write_stop_sync(wp);

	__atomic_store_n(&actor->state, PA_QUIESCED, __ATOMIC_SEQ_CST);

	/* 2. Cancel, purge queued jobs immediately, and wait for any running job. */
	pthread_mutex_lock(&actor->ctrl_mutex);
	purged = pane_actor_cancel_and_purge_copy_locked(actor, NULL);
	while (actor->copy_jobs_inflight > 0)
		pthread_cond_wait(&actor->ctrl_cond, &actor->ctrl_mutex);
	comp = actor->copy_complete;
	actor->copy_complete = NULL;
	pthread_mutex_unlock(&actor->ctrl_mutex);
	pane_actor_free_purged_copy_jobs(purged);
	pane_actor_copy_job_free(comp);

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

	while (pane_actor_pop_se(actor, &se))
		pane_actor_se_free_fields(&se);
	pane_actor_frame_free(__atomic_exchange_n(&actor->pending_frame, NULL,
	    __ATOMIC_ACQ_REL));
	pane_actor_screen_free_partial(actor->sync_snapshot);
	free(actor->unread_buf);
	free(actor->se_ring);
	pthread_cond_destroy(&actor->ctrl_cond);
	pthread_mutex_destroy(&actor->ctrl_mutex);
	wp->actor = NULL;
	free(actor);
}

void
pane_actor_set_read(struct window_pane *wp, int on)
{
	struct pane_actor	*actor = wp->actor;
	uint32_t		 st;

	if (actor == NULL) {
		if (wp->event != NULL) {
			if (on)
				bufferevent_enable(wp->event, EV_READ);
			else
				bufferevent_disable(wp->event, EV_READ);
		}
		return;
	}

	__atomic_store_n(&actor->read_paused, !on, __ATOMIC_RELEASE);
	st = __atomic_load_n(&actor->state, __ATOMIC_ACQUIRE);

	/* Dynamic pipe-pane or Control Mode attach: switch back to Main. */
	if (st != PA_MAIN_OWNED && !window_pane_io_direct(wp)) {
		pane_actor_acquire_main(wp);
		pane_actor_release_main(wp); /* Flushes unread_buf & enables EV_READ */
		if (!on && wp->event != NULL)
			bufferevent_disable(wp->event, EV_READ);
		return;
	}

	if (st == PA_MAIN_OWNED) {
		if (on && pane_actor_eligible_for_pool(wp) &&
		    pane_actor_handover_to_pool(wp, NULL))
			return;
		if (wp->event != NULL) {
			if (on)
				bufferevent_enable(wp->event, EV_READ);
			else
				bufferevent_disable(wp->event, EV_READ);
		}
		return;
	}

	if (on && st == PA_IDLE &&
	    !__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE))
		pane_actor_rearm_epoll(actor);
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

void
pane_actor_invalidate(struct window_pane *wp)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor == NULL)
		return;
	/*
	 * Preserve actor->resize_requested across acquire_main so commands like
	 * clear-history / send-keys -R / resize-pane -T materialize any pending
	 * debounced layout width before mutating wp->base.
	 */
	__atomic_store_n(&actor->cancel_resize, 1, __ATOMIC_RELEASE);
	pane_actor_acquire_main_internal(wp, 0, 0);
}

void
pane_actor_invalidate_for_resize(struct window_pane *wp)
{
	struct pane_actor *actor = wp != NULL ? wp->actor : NULL;

	if (actor == NULL)
		return;
	__atomic_store_n(&actor->cancel_resize, 1, __ATOMIC_RELEASE);
	pane_actor_acquire_main_internal(wp, 0, 1);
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
	if (st == PA_MAIN_OWNED) {
		/* Pane fell back to Main during debounce: resize synchronously. */
		actor->resize_requested = 0;
		screen_write_stop_sync(wp);
		screen_resize(&wp->base, wp->sx, wp->sy,
		    wp->base.saved_grid == NULL);
		actor->live_sx = wp->sx;
		actor->live_sy = wp->sy;
		wp->flags |= PANE_REDRAW | PANE_REDRAWSCROLLBAR;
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
		if (cur_sx == wp->sx && cur_sy == wp->sy) {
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

	/* If actor is idle (or parked on handoff), read boundary is already held. */
	{
		uint32_t exp = PA_IDLE;
		if (__atomic_compare_exchange_n(&actor->state, &exp, PA_QUEUED,
		    0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			__atomic_store_n(&actor->resize_read_held, 1,
			    __ATOMIC_RELEASE);
			pane_actor_enqueue(actor, 1);
		} else if (exp == PA_HANDOFF_MAIN) {
			__atomic_store_n(&actor->resize_read_held, 1,
			    __ATOMIC_RELEASE);
		}
	}
}

int
pane_actor_resize(struct window_pane *wp)
{
	struct pane_actor	*actor = wp->actor;
	struct timeval		 tv = { .tv_usec = PANE_RESIZE_DEBOUNCE_US };
	uint32_t		 st;

	if (actor == NULL || !window_pane_io_direct(wp) ||
	    pane_actor_is_alternate(wp) ||
	    (pane_actor_base_mode(wp) & MODE_SYNC))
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
		    !__atomic_load_n(&actor->se_parked, __ATOMIC_ACQUIRE)) {
			if (actor->unread_off < actor->unread_len) {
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
pane_actor_resize_copy(struct window_pane *wp)
{
	struct pane_actor	*actor = wp != NULL ? wp->actor : NULL;
	struct pane_copy_job	*purged;

	if (actor == NULL || !pool.started ||
	    __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE) == 0)
		return (0);
	pthread_mutex_lock(&actor->ctrl_mutex);
	purged = pane_actor_cancel_and_purge_copy_locked(actor, NULL);
	pthread_mutex_unlock(&actor->ctrl_mutex);
	pane_actor_free_purged_copy_jobs(purged);
	return (window_copy_actor_submit(wp, actor));
}

int
pane_actor_submit_copy_job(struct pane_actor *actor, struct screen *src,
    u_int sx, u_int sy, u_int cx, u_int cy, uint64_t token)
{
	struct pane_copy_job	*job, *purged;
	size_t			 tabs_size;

	if (actor == NULL || !pool.started || !grid_worker_eligible(src->grid))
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
	pthread_cond_signal(&pool.reflow_cond);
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
			pane_actor_retire_grid_async(job->screen.grid);
		else
			grid_destroy(job->screen.grid);
	}
	if (job->screen.hyperlinks != NULL)
		hyperlinks_free(job->screen.hyperlinks);
	free(job->screen.tabs);
	free(job);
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
	int		 map_mark = (mx != NULL && my != NULL &&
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
	if (map_mark && old_grid->sx != dst->grid->sx)
		grid_unwrap_position(dst->grid, mx, my, mx_wrap, my_wrap);

	if (old_grid->hsize >= 4096 && pool.started)
		pane_actor_retire_grid_async(old_grid);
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
	int			 need_resize = 0, had_copy = 0;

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

	pane_actor_acquire_main(wp);

	/* Cancel, purge queued copy-mode jobs immediately, and wait for running. */
	pthread_mutex_lock(&actor->ctrl_mutex);
	purged = pane_actor_cancel_and_purge_copy_locked(actor, &had_copy);
	while (actor->copy_jobs_inflight > 0)
		pthread_cond_wait(&actor->ctrl_cond, &actor->ctrl_mutex);
	comp = actor->copy_complete;
	actor->copy_complete = NULL;
	pthread_mutex_unlock(&actor->ctrl_mutex);
	pane_actor_free_purged_copy_jobs(purged);
	pane_actor_copy_job_free(comp);
	actor->copy_rollback_needed = had_copy;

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
pane_actor_quiesce_pool(void)
{
	u_int				 i, live;
	struct pane_actor		*a;
	struct pane_copy_job		*cjob;
	struct pane_retired_grid	*rg;

	if (!pool.started)
		return;

	/* Signal all threads to stop cleanly and join every single one! */
	__atomic_store_n(&pool.stopping, 1, __ATOMIC_SEQ_CST);

	pane_actor_wake_epoll();
	pthread_mutex_lock(&pool.vis_mutex);
	pthread_cond_broadcast(&pool.vis_cond);
	pthread_mutex_unlock(&pool.vis_mutex);
	pthread_mutex_lock(&pool.reflow_mutex);
	pthread_cond_broadcast(&pool.reflow_cond);
	pthread_mutex_unlock(&pool.reflow_mutex);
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
	if (pool.epoll_fd >= 0) {
		close(pool.epoll_fd);
		pool.epoll_fd = -1;
	}
	if (pool.epoll_wake_efd >= 0) {
		close(pool.epoll_wake_efd);
		pool.epoll_wake_efd = -1;
	}
	if (pool.main_efd >= 0) {
		close(pool.main_efd);
		pool.main_efd = -1;
	}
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
	/*
	 * Route rollback through pane_actor_release_main() so ineligible panes
	 * (e.g., an image barrier ran during quiesce leaving unread_buf suffix)
	 * flush unread_buf in exact order BEFORE re-enabling EV_READ.
	 */
	pane_actor_release_main(wp);
	if (actor->copy_rollback_needed) {
		actor->copy_rollback_needed = 0;
		window_copy_actor_rollback(wp);
	}
}

void
pane_actor_verify_cloexec(void)
{
	pane_actor_set_cloexec(pool.epoll_fd);
	pane_actor_set_cloexec(pool.epoll_wake_efd);
	pane_actor_set_cloexec(pool.main_efd);
}

u_int
pane_actor_active_threads(void)
{
	return (__atomic_load_n(&pool.epoll_live, __ATOMIC_ACQUIRE) +
	    __atomic_load_n(&pool.vis_live, __ATOMIC_ACQUIRE) +
	    __atomic_load_n(&pool.bg_live, __ATOMIC_ACQUIRE));
}

#else /* !PANE_ACTOR_EPOLL_BACKEND: portable Main-thread/libevent fallback */

void pane_actors_init(void) { pane_actors_init_grid_memory(); }
void pane_actors_set_time(__unused time_t t) {}
int pane_actor_start(__unused struct window_pane *wp) { return (0); }
void pane_actor_destroy(__unused struct window_pane *wp) {}

void
pane_actor_set_read(struct window_pane *wp, int on)
{
	if (wp != NULL && wp->event != NULL) {
		if (on)
			bufferevent_enable(wp->event, EV_READ);
		else
			bufferevent_disable(wp->event, EV_READ);
	}
}

int pane_actor_finished(__unused struct window_pane *wp) { return (1); }
void pane_actor_sync_screen(__unused struct window_pane *wp,
    __unused int need_history) {}
void pane_actor_acquire_main(__unused struct window_pane *wp) {}
void pane_actor_release_main(__unused struct window_pane *wp) {}
void pane_actor_invalidate(__unused struct window_pane *wp) {}
void pane_actor_invalidate_for_resize(__unused struct window_pane *wp) {}
void pane_actor_pin_main(__unused struct window_pane *wp) {}
void pane_actor_unpin_main(__unused struct window_pane *wp) {}
void pane_actor_refresh_visibility(void) {}
int pane_actor_maybe_promote_visible(__unused struct window_pane *wp,
    __unused struct evbuffer *buf) { return (0); }
void pane_actor_refresh_config(__unused struct window_pane *wp) {}
void pane_actor_refresh_all_configs(void) {}

u_int
pane_actor_history_size(const struct window_pane *wp)
{
	return (wp != NULL && wp->base.grid != NULL ? wp->base.grid->hsize : 0);
}

int
pane_actor_is_alternate(const struct window_pane *wp)
{
	return (wp != NULL && SCREEN_IS_ALTERNATE(&wp->base));
}

int
pane_actor_screen_mode(const struct window_pane *wp)
{
	return (wp != NULL && wp->screen != NULL ? wp->screen->mode : 0);
}

int
pane_actor_base_mode(const struct window_pane *wp)
{
	return (wp != NULL ? wp->base.mode : 0);
}

void
pane_actor_cursor_pos(const struct window_pane *wp, u_int *cx, u_int *cy)
{
	if (cx != NULL)
		*cx = (wp != NULL && wp->screen != NULL) ? wp->screen->cx : 0;
	if (cy != NULL)
		*cy = (wp != NULL && wp->screen != NULL) ? wp->screen->cy : 0;
}

void
pane_actor_base_cursor_pos(const struct window_pane *wp, u_int *cx, u_int *cy)
{
	if (cx != NULL)
		*cx = wp != NULL ? wp->base.cx : 0;
	if (cy != NULL)
		*cy = wp != NULL ? wp->base.cy : 0;
}

void
pane_actor_saved_cursor(const struct window_pane *wp, u_int *sx, u_int *sy)
{
	if (sx != NULL)
		*sx = wp != NULL ? wp->base.saved_cx : 0;
	if (sy != NULL)
		*sy = wp != NULL ? wp->base.saved_cy : 0;
}

int
pane_actor_cursor_style(const struct window_pane *wp)
{
	if (wp == NULL)
		return (0);
	return (wp->screen != NULL ? wp->screen->cstyle : wp->base.cstyle);
}

int
pane_actor_cursor_colour(const struct window_pane *wp)
{
	if (wp == NULL)
		return (-1);
	return (wp->screen != NULL ? wp->screen->ccolour : wp->base.ccolour);
}

void
pane_actor_scroll_region(const struct window_pane *wp, u_int *rupper,
    u_int *rlower)
{
	if (rupper != NULL)
		*rupper = wp != NULL ? wp->base.rupper : 0;
	if (rlower != NULL)
		*rlower = wp != NULL ? wp->base.rlower : 0;
}

void
pane_actor_scroll_stats(const struct window_pane *wp, u_int *added,
    u_int *collected, u_int *generation)
{
	if (added != NULL)
		*added = (wp != NULL && wp->base.grid != NULL) ?
		    wp->base.grid->scroll_added : 0;
	if (collected != NULL)
		*collected = (wp != NULL && wp->base.grid != NULL) ?
		    wp->base.grid->scroll_collected : 0;
	if (generation != NULL)
		*generation = (wp != NULL && wp->base.grid != NULL) ?
		    (u_int)wp->base.grid->scroll_generation : 0;
}

int pane_actor_resize(__unused struct window_pane *wp) { return (0); }
int pane_actor_resize_pending(__unused struct window_pane *wp) { return (0); }
void pane_actor_pty_resize_flushed(__unused struct window_pane *wp) {}
int pane_actor_resize_copy(__unused struct window_pane *wp) { return (0); }
int pane_actor_submit_copy_job(__unused struct pane_actor *actor,
    __unused struct screen *src, __unused u_int sx, __unused u_int sy,
    __unused u_int cx, __unused u_int cy, __unused uint64_t token)
{
	return (0);
}
void pane_actor_apply_copy_job(__unused struct pane_copy_job *job,
    __unused struct screen *dst, __unused u_int *cx, __unused u_int *cy,
    __unused u_int *mx, __unused u_int *my) {}
uint64_t pane_actor_copy_job_token(__unused const struct pane_copy_job *job)
{
	return (0);
}
void pane_actor_copy_job_free(__unused struct pane_copy_job *job) {}
int pane_actor_push_se(__unused struct pane_actor *actor,
    __unused enum pane_side_effect_type type, __unused uint32_t flags,
    __unused int status, __unused time_t ts, __unused const void *data,
    __unused size_t len)
{
	return (0);
}
void pane_actor_get_config(__unused struct pane_actor *actor,
    struct pane_actor_config *out)
{
	memset(out, 0, sizeof *out);
}
void pane_actor_note_sync_mode(__unused struct pane_actor *actor,
    __unused int on) {}
void pane_actor_quiesce_pane(__unused struct window_pane *wp) {}
void pane_actor_quiesce_pool(void) {}
void pane_actor_export_pending(__unused struct window_pane *wp,
    __unused struct pane_pending_io *out) {}
void pane_actor_resume_pool(void) {}
void pane_actor_resume_pane(__unused struct window_pane *wp) {}
void pane_actor_verify_cloexec(void) {}
u_int pane_actor_active_threads(void) { return (0); }

#endif /* PANE_ACTOR_EPOLL_BACKEND */
