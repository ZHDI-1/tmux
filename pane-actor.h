/* $OpenBSD$ */

/*
 * M:N PaneActor Thread Orchestrator & Physical Dual-Pool Scheduler
 * (pane-actor-v2).
 *
 * Replaces per-pane gather+worker threads (2N) and the W-shaped coordinator
 * round-trip with:
 *   - 1 lightweight epoll dispatcher thread (EPOLLONESHOT, FD_CLOEXEC)
 *   - V dedicated visible fast-lane worker threads (P1 Focused / P2 Visible
 *     only; never runs P3 background or P4 reflow)
 *   - M background worker threads (clamp(nproc, 4, 32), preferred-worker
 *     affinity + work-stealing + P4 async reflow/retire)
 *   - N pure-heap PaneActors owning persistent live_screen + input_ctx +
 *     direct non-blocking read(pty_fd) -> Headless Direct-to-Grid parse
 *   - 1 shared Main eventfd with 350us Global Tick Budget & P1->P2->P3 RR
 *     Coordinator Drain Pass
 *   - Viewport-Only immutable COW render frames (zero history radix COW)
 */

#ifndef TMUX_PANE_ACTOR_H
#define TMUX_PANE_ACTOR_H

#include <sys/types.h>
#include <stdint.h>
#include <time.h>

struct window_pane;
struct screen;
struct grid;
struct grid_line;
struct input_ctx;
struct evbuffer;
struct pane_actor;
struct pane_copy_job;
struct pane_search_job;
struct pane_capture_job;
struct pane_pending_io;
struct cmdq_item;

/* Async large capture-pane formatting job (pool-level P4 background queue). */
struct pane_capture_job {
	int			 cancelled;
	struct pane_capture_job	*next;

	/* Main-side completion context (never dereferenced on worker!). */
	struct cmdq_item	*item;
	int			 print_stdout;
	char			*bufname;

	/* Immutable inputs captured on Main (owned exclusively by job). */
	struct screen		*snap;
	int			 dump_grid;
	u_int			 top, bottom;
	int			 join_lines;
	int			 number_lines;
	int			 flags;
	int			 show_flags;
	int			 show_time;
	int			 hyperlinks;

	/* Outputs written exclusively by P4 worker before handoff to Main. */
	char			*out_buf;
	size_t			 out_len;
};

/* Async copy-mode search job kind & cancel masks (P4 background pool). */
#define PANE_SEARCH_KIND_JUMP		0
#define PANE_SEARCH_KIND_MARKS		1
#define PANE_SEARCH_CANCEL_JUMP		(1U << PANE_SEARCH_KIND_JUMP)
#define PANE_SEARCH_CANCEL_MARKS	(1U << PANE_SEARCH_KIND_MARKS)
#define PANE_SEARCH_CANCEL_ALL		(PANE_SEARCH_CANCEL_JUMP | \
					 PANE_SEARCH_CANCEL_MARKS)

struct pane_search_job {
	/* Scheduling / ownership fields managed by pane-actor.c. */
	struct pane_actor	*actor;
	int			 kind;       /* PANE_SEARCH_KIND_* */
	uint64_t		 token;
	int			 cancel_req; /* atomic */
	int			 cancelled;
	struct pane_search_job	*next;
	struct pane_search_job	*actor_next;

	/* Immutable inputs captured on Main. */
	struct grid		*grid;       /* COW-shared backing grid */
	struct grid		*sgrid;      /* 1-row needle grid */
	char			*searchstr;
	u_int			 fx, fy, endline;
	u_int			 repeat;
	int			 direction;
	int			 regex;
	int			 cis;
	int			 wrapflag;
	int			 keys;
	int			 visible_only;
	int			 is_incremental;
	int			 skip_midmark;
	int			 oldindex;
	u_int			 saved_cx, saved_cy, saved_oy;

	/* Outputs written exclusively by P4 worker before completion handoff. */
	int			 found;
	int			 bad_regex;
	u_int			 found_px, found_py;
	u_int			*searchpos;
	u_int			 searchposcount;
	u_int			 searchpossize;
	int			 searchcount;
	int			 searchmore;
	int			 stopped;
	int			 timeout;
};

/* Actor QoS tiers (Main -> Pool routing). */
enum pane_qos_tier {
	PANE_QOS_FOCUSED    = 0, /* P1: Active pane on >=1 attached client -> V pool */
	PANE_QOS_VISIBLE    = 1, /* P2: Other visible pane on >=1 attached client -> V pool */
	PANE_QOS_BACKGROUND = 2, /* P3: Hidden window / detached session -> M pool */
};

/* Actor ownership & execution state machine (stored in atomic uint32_t). */
enum pane_actor_state {
	PA_MAIN_OWNED   = 0, /* Authoritative screen + ictx live on wp->base/wp->ictx */
	PA_IDLE         = 1, /* Actor-owned, sleeping (fd armed in epoll or EOF) */
	PA_QUEUED       = 2, /* Actor-owned, sitting in visible or background runqueue */
	PA_RUNNING      = 3, /* Exclusively executing on 1 pool worker thread */
	PA_QUIESCED     = 4, /* Quiesced for live upgrade or teardown */
};

/* Flags for SE_ALT_LAYOUT. */
#define SE_ALT_ENTER		(1U << 0)
#define SE_ALT_WAIT		(1U << 1)
/* High flag bit on SEs that may emit a Main-side PTY reply/query. */
#define SE_FLAG_REPLY_BARRIER	(1U << 31)
/* Flags for SE_PTY_TX_EVENT / SE_PIPE_TX_EVENT. */
#define SE_TX_ARM		(1U << 0)
#define SE_TX_ERROR		(1U << 1)

/* Ordered asynchronous side effects pushed from PaneActor to Main. */
enum pane_side_effect_type {
	SE_BELL = 0,         /* C0 BEL -> events_fire_pane("pane-bell") + WINDOW_BELL */
	SE_TITLE_SET,        /* OSC 0/2 / non-G APC title */
	SE_TITLE_PUSH,       /* CSI 22 t */
	SE_TITLE_POP,        /* CSI 23 t */
	SE_PATH_SET,         /* OSC 7 / OSC 9;9 (flag 1 = OSC 9;9 path, 0 = OSC 7 URI) */
	SE_PROGRESS_SET,     /* OSC 9;4 (status = state, flags = percent) */
	SE_PROGRAM_STATUS,   /* OSC 7501 raw payload */
	SE_OSC133_PROMPT,    /* OSC 133 A/N (flags: bit 0=prompt, bit 1=clear 7501) */
	SE_OSC133_CMD_START, /* OSC 133 C (+ cmdline payload + ts) */
	SE_OSC133_CMD_END,   /* OSC 133 D (+ exit_status + ts) */
	SE_WINDOW_RENAME,    /* ESC k ... ST */
	SE_THEME_MODE,       /* CSI ?2031 h/l (flags: 1=on, 0=off) */
	SE_DSR_THEME,        /* CSI ?996 n theme query reply */
	SE_RIS,              /* ESC c Main-side program_status + palette clear */
	SE_DCS_PASSTHROUGH,  /* DCS tmux; passthrough rawstring (flags: all) */
	SE_OSC52_CLIPBOARD,  /* OSC 52 set/query clipboard (flags: input_end) */
	SE_OSC_PALETTE,      /* OSC 4/10/11/104/110/111 (status: opt, flags: end) */
	SE_ALT_LAYOUT,       /* CSI ?47/1047/1049 h/l Main layout/scrollbar sync */
	SE_PTY_REPLY,        /* Ordered PTY reply when Main query barrier is active */
	SE_PTY_TX_EVENT,     /* Worker PTY TX needs EV_WRITE arm or fatal error */
	SE_PIPE_TX_EVENT,    /* Worker pipe-pane -O TX needs EV_WRITE arm or error */
	SE_EOF,              /* PTY read returned 0 or fatal errno */
};

struct pane_side_effect {
	enum pane_side_effect_type	 type;
	uint32_t			 flags;
	int				 status;
	time_t				 ts;
	size_t				 len;
	u_char				*payload;
	u_char				 inline_buf[64];
};

/* Immutable option/geometry snapshot mirrored from Main to PaneActor. */
struct pane_actor_config {
	uint8_t		scroll_on_clear;
	uint8_t		extended_keys;       /* 0 / 1 / 2 */
	uint8_t		set_clipboard;       /* 0 / 1 / 2 */
	uint8_t		cursor_style;        /* 0..6 */
	uint8_t		allow_set_title;
	uint8_t		allow_rename;
	uint8_t		allow_passthrough;
	uint8_t		alternate_screen;
	uint8_t		pane_scrollbars_reserve;
	u_int		xpixel, ypixel;
};

/* Thread-local worker identity & cached wall clock (shared with grid/xpool/log). */
extern __thread int	pane_worker_thread;
extern __thread time_t	pane_worker_time;
extern int		grid_memory_enabled;

/* Lifecycle & global pool initialization. */
void	 pane_actors_init(void);
int	 pane_actor_probe_runtime(char **);

/* Per-pane actor lifecycle (replaces old pane_io_* API). */
int	 pane_actor_start(struct window_pane *);
void	 pane_actor_destroy(struct window_pane *);
void	 pane_actor_set_pipe_out(struct window_pane *, uint32_t);
void	 pane_actor_pipe_unpark(struct window_pane *);
void	 pane_actor_set_requests_pending(struct window_pane *, u_int);
int	 pane_actor_finished(struct window_pane *);

/* Read-only snapshots & in-place actor commands (Main thread only). */
struct screen *pane_actor_capture_snapshot(struct window_pane *, int);
struct screen *pane_actor_capture_alt_snapshot(struct window_pane *, int *);
void	 pane_actor_snapshot_free(struct screen *);
void	 pane_actor_retire_grid(struct grid *);
void	 pane_actor_drain_pending_se(struct window_pane *);
int	 pane_actor_copy_pending(struct window_pane *, u_char **, size_t *);
int	 pane_actor_clear_history(struct window_pane *, int);
int	 pane_actor_reset(struct window_pane *);
int	 pane_actor_trim_history(struct window_pane *);
int	 pane_actor_set_history_limit(struct window_pane *, u_int, u_int *,
	     u_int *);
int	 pane_actor_set_default_cursor(struct window_pane *, int, int, int);
int	 pane_actor_resize_sync(struct window_pane *, u_int, u_int, u_int);

/* Visibility, options & lock-free telemetry helpers (Main thread only). */
void	 pane_actor_refresh_visibility(void);
void	 pane_actor_refresh_config(struct window_pane *);
void	 pane_actor_refresh_all_configs(void);
u_int	 pane_actor_history_size(const struct window_pane *);
void	 pane_actor_history_stats(const struct window_pane *, u_int *,
	     uint64_t *, uint64_t *);
int	 pane_actor_is_alternate(const struct window_pane *);
int	 pane_actor_screen_mode(const struct window_pane *);
int	 pane_actor_base_mode(const struct window_pane *);
void	 pane_actor_cursor_pos(const struct window_pane *, u_int *, u_int *);
void	 pane_actor_base_cursor_pos(const struct window_pane *, u_int *,
	     u_int *);
void	 pane_actor_saved_cursor(const struct window_pane *, u_int *, u_int *);
int	 pane_actor_cursor_style(const struct window_pane *);
int	 pane_actor_cursor_colour(const struct window_pane *);
void	 pane_actor_scroll_region(const struct window_pane *, u_int *, u_int *);
void	 pane_actor_scroll_stats(const struct window_pane *, u_int *, u_int *,
	     u_int *);

/* Async resize & copy-mode reflow (serialized on Background Pool P4). */
int	 pane_actor_resize(struct window_pane *);
int	 pane_actor_resize_pending(struct window_pane *);
void	 pane_actor_pty_resize_flushed(struct window_pane *);
int	 pane_actor_submit_copy_job(struct window_pane *, struct screen *,
	     u_int, u_int, u_int, u_int, u_int, u_int, uint64_t);
void	 pane_actor_apply_copy_job(struct pane_copy_job *, struct screen *,
	     u_int *, u_int *, u_int *, u_int *);
uint64_t pane_actor_copy_job_token(const struct pane_copy_job *);
void	 pane_actor_copy_job_free(struct pane_copy_job *);
int	 pane_actor_submit_search_job(struct window_pane *,
	     struct pane_search_job *);
void	 pane_actor_cancel_search_jobs(struct window_pane *, uint32_t);
void	 pane_actor_search_job_free(struct pane_search_job *);
int	 pane_actor_submit_capture_job(struct pane_capture_job *);
int	 pane_actor_has_pending_captures(void);
void	 pane_actor_capture_job_free(struct pane_capture_job *);

/* Copy-mode & async capture callbacks implemented in window-copy.c / cmd-capture-pane.c. */
int	 window_copy_actor_finish(struct window_pane *, struct pane_copy_job *);
void	 window_copy_actor_rollback(struct window_pane *);
void	 window_copy_search_actor_run(struct pane_search_job *, const int *);
void	 window_copy_search_actor_finish(struct window_pane *,
	     struct pane_search_job *);
void	 cmd_capture_pane_actor_run(struct pane_capture_job *, const int *);
void	 cmd_capture_pane_actor_finish(struct pane_capture_job *, int);

/* Worker-side hooks called from input.c / image.c during headless parsing. */
int	 pane_actor_push_se(struct pane_actor *, enum pane_side_effect_type,
	     uint32_t, int, time_t, const void *, size_t);
void	 pane_actor_get_config(struct pane_actor *, struct pane_actor_config *);
void	 pane_actor_note_sync_mode(struct pane_actor *, int);
void	 pane_actor_mark_full_redraw(struct pane_actor *);
void	 pane_actor_note_alt_transition(struct pane_actor *, int, int);
void	 pane_actor_reply_barrier_inc(struct pane_actor *);
int	 pane_actor_must_queue_reply(struct pane_actor *);
void	 pane_actor_write_pty_direct(struct pane_actor *, const void *, size_t);
#ifdef ENABLE_IMAGES
void	 pane_actor_notify_image_evict(void);
void	 pane_actor_poll_image_evict(void);
void	 input_prune_evicted_images(struct input_ctx *);
int	 input_has_kitty_images(const struct input_ctx *);
#endif

/* Input parser actor entry points implemented in input.c. */
size_t	 input_actor_parse(struct input_ctx *, struct pane_actor *,
	     struct screen *, const u_char *, size_t);
int	 input_actor_did_yield(const struct input_ctx *);
uint64_t input_actor_ground_deadline(const struct input_ctx *);
void	 input_actor_apply_se(struct window_pane *,
	     const struct pane_side_effect *);
void	 input_actor_prepare_handover(struct input_ctx *, struct pane_actor *);
void	 input_actor_restore_main(struct input_ctx *);
void	 input_actor_reset(struct input_ctx *, struct screen *, int);
void	 input_actor_check_ground_timeout(struct input_ctx *, uint64_t);

/* Live Upgrade quiescence hooks called by pane-runtime.c (pane-actor-v2). */
void	 pane_actor_quiesce_pane(struct window_pane *);
void	 pane_actor_quiesce_pool(int);
void	 pane_actor_export_pending(struct window_pane *,
	     struct pane_pending_io *);
void	 pane_actor_resume_pool(void);
void	 pane_actor_resume_pane(struct window_pane *);
u_int	 pane_actor_active_threads(void);

#endif /* TMUX_PANE_ACTOR_H */
