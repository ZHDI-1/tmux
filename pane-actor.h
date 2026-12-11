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
struct pane_pending_io;

/* Actor QoS tiers (Main -> Pool routing). */
enum pane_qos_tier {
	PANE_QOS_FOCUSED    = 0, /* P1: Active pane on >=1 attached client -> V pool */
	PANE_QOS_VISIBLE    = 1, /* P2: Other visible pane on >=1 attached client -> V pool */
	PANE_QOS_BACKGROUND = 2, /* P3: Hidden window / detached session -> M pool */
	PANE_QOS_REFLOW     = 3, /* P4: Heavy async width reflow / large-grid retire */
};

/* Actor ownership & execution state machine (stored in atomic uint32_t). */
enum pane_actor_state {
	PA_MAIN_OWNED   = 0, /* Authoritative screen + ictx live on wp->base/wp->ictx */
	PA_IDLE         = 1, /* Actor-owned, sleeping (fd armed in epoll or EOF) */
	PA_QUEUED       = 2, /* Actor-owned, sitting in visible or background runqueue */
	PA_RUNNING      = 3, /* Exclusively executing on 1 pool worker thread */
	PA_HANDOFF_MAIN = 4, /* Paused on a Class-(d) barrier sequence waiting for Main */
	PA_QUIESCED     = 5, /* Quiesced for live upgrade or teardown */
};

/* Deferred Class-(d) barrier kinds suspended inside input_ctx until Main runs. */
enum input_barrier_kind {
	INPUT_BARRIER_NONE          = 0,
	INPUT_BARRIER_OSC           = 1, /* OSC 4/10/11/52/104/110/111 */
	INPUT_BARRIER_DCS           = 2, /* DCS tmux passthrough */
	INPUT_BARRIER_RIS           = 3, /* ESC c full reset */
	INPUT_BARRIER_CSI_SM_PRIV   = 4, /* CSI ? 47/1047/1049 h (multi-param from idx) */
	INPUT_BARRIER_CSI_RM_PRIV   = 5, /* CSI ? 47/1047/1049 l (multi-param from idx) */
	INPUT_BARRIER_CSI_DSR_THEME = 6, /* CSI ? 996 n */
};

/* Ordered asynchronous side effects pushed from PaneActor to Main. */
enum pane_side_effect_type {
	SE_ACTIVITY = 0,     /* Throttled activity + bytes/output_generation update */
	SE_BELL,             /* C0 BEL -> events_fire_pane("pane-bell") + WINDOW_BELL */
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
	SE_PTY_REPLY,        /* Class-(c) exact-offset reply (flags: add) */
	SE_PIPE_DATA,        /* Ordered raw pane output for pipe-pane -O (flags: pipe_gen) */
	SE_BARRIER_REQUIRED, /* Class-(d) sequence hit: actor in PA_HANDOFF_MAIN */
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
	uint32_t	gen;
	uint8_t		scroll_on_clear;
	uint8_t		extended_keys;       /* 0 / 1 / 2 */
	uint8_t		set_clipboard;       /* 0 / 1 / 2 */
	uint8_t		cursor_style;        /* 0..6 */
	uint8_t		allow_set_title;
	uint8_t		allow_rename;
	uint8_t		allow_passthrough;
	u_int		xpixel, ypixel;
};

/* Thread-local worker identity & cached wall clock (shared with grid/xpool/log). */
extern __thread int	pane_worker_thread;
extern __thread time_t	pane_worker_time;
extern int		grid_memory_enabled;

/* Lifecycle & global pool initialization. */
void	 pane_actors_init(void);
void	 pane_actors_set_time(time_t);

/* Per-pane actor lifecycle (replaces old pane_io_* API). */
int	 pane_actor_start(struct window_pane *);
void	 pane_actor_destroy(struct window_pane *);
void	 pane_actor_set_pipe_out(struct window_pane *, uint32_t);
int	 pane_actor_finished(struct window_pane *);

/* Ownership & synchronization barriers (Main thread only). */
void	 pane_actor_sync_screen(struct window_pane *, int);
void	 pane_actor_acquire_main(struct window_pane *);
void	 pane_actor_release_main(struct window_pane *);
void	 pane_actor_invalidate(struct window_pane *);
void	 pane_actor_invalidate_for_resize(struct window_pane *);
void	 pane_actor_pin_main(struct window_pane *);
void	 pane_actor_unpin_main(struct window_pane *);

/* Visibility, options & lock-free telemetry helpers (Main thread only). */
void	 pane_actor_refresh_visibility(void);
int	 pane_actor_maybe_promote_visible(struct window_pane *,
	     struct evbuffer *);
void	 pane_actor_refresh_config(struct window_pane *);
void	 pane_actor_refresh_all_configs(void);
u_int	 pane_actor_history_size(const struct window_pane *);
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
int	 pane_actor_resize_copy(struct window_pane *);
void	 pane_actor_apply_copy_job(struct pane_copy_job *, struct screen *,
	     u_int *, u_int *, u_int *, u_int *);
uint64_t pane_actor_copy_job_token(const struct pane_copy_job *);
void	 pane_actor_copy_job_free(struct pane_copy_job *);

/* Copy-mode callbacks implemented in window-copy.c. */
int	 window_copy_actor_submit(struct window_pane *, struct pane_actor *);
int	 window_copy_actor_finish(struct window_pane *, struct pane_copy_job *);
void	 window_copy_actor_rollback(struct window_pane *);
int	 pane_actor_submit_copy_job(struct pane_actor *, struct screen *,
	     u_int, u_int, u_int, u_int, uint64_t);

/* Worker-side hooks called from input.c / image.c during headless parsing. */
int	 pane_actor_push_se(struct pane_actor *, enum pane_side_effect_type,
	     uint32_t, int, time_t, const void *, size_t);
void	 pane_actor_get_config(struct pane_actor *, struct pane_actor_config *);
void	 pane_actor_note_sync_mode(struct pane_actor *, int);
#ifdef ENABLE_IMAGES
void	 pane_actor_notify_image_evict(void);
void	 input_prune_evicted_images(struct input_ctx *);
int	 input_has_kitty_images(const struct input_ctx *);
#endif

/* Input parser actor entry points implemented in input.c. */
size_t	 input_actor_parse(struct input_ctx *, struct pane_actor *,
	     struct screen *, const u_char *, size_t, int);
int	 input_actor_is_paused(const struct input_ctx *);
int	 input_actor_did_yield(const struct input_ctx *);
uint64_t input_actor_ground_deadline(const struct input_ctx *);
void	 input_actor_run_barrier(struct window_pane *);
void	 input_actor_apply_se(struct window_pane *,
	     const struct pane_side_effect *);
void	 input_actor_prepare_handover(struct input_ctx *, struct pane_actor *);
void	 input_actor_restore_main(struct input_ctx *);
void	 input_actor_check_ground_timeout(struct input_ctx *, uint64_t);

/* Live Upgrade quiescence hooks called by pane-runtime.c (pane-actor-v2). */
void	 pane_actor_quiesce_pane(struct window_pane *);
void	 pane_actor_quiesce_pool(void);
void	 pane_actor_export_pending(struct window_pane *,
	     struct pane_pending_io *);
void	 pane_actor_resume_pool(void);
void	 pane_actor_resume_pane(struct window_pane *);
void	 pane_actor_verify_cloexec(void);
u_int	 pane_actor_active_threads(void);

#endif /* TMUX_PANE_ACTOR_H */
