/* $OpenBSD$ */

/*
 * Thread orchestrator / runtime quiescence boundary for live upgrade.
 *
 * The live-upgrade transaction coordinator interacts with pane I/O readers,
 * parse/reflow workers, and background memory reclamation solely through
 * struct pane_runtime_ops. Replacing the underlying orchestrator (for example
 * persistent workers, direct reader->worker channels, or worker pools) only
 * requires updating the implementation behind this interface.
 */

#ifndef TMUX_PANE_RUNTIME_H
#define TMUX_PANE_RUNTIME_H

#include <sys/types.h>
#include <stdint.h>

struct window_pane;
struct pane_runtime_quiesce_ctx;

/*
 * Architecture-independent snapshot of in-flight PTY bytes for a single pane.
 * Exported non-destructively after quiesce_all() so rollbacks remain lossless.
 */
struct pane_pending_io {
	u_char	*in_data;	/* Read from PTY but not yet applied to wp->base */
	size_t	 in_len;
	u_char	*out_data;	/* Queued for write to PTY master */
	size_t	 out_len;
	int	 eof_pending;	/* Reader observed EOF/error before quiesce */
	int	 io_errno;	/* Reader error errno, if any */
};

struct pane_runtime_ops {
	const char *name;

	/*
	 * Quiesce all background I/O readers, pane workers, and reclaim/trim
	 * threads. Commits or cancels in-flight work so wp->base and wp->ictx
	 * hold canonical state and active_bg_threads() == 0 on success.
	 */
	int (*quiesce_all)(struct pane_runtime_quiesce_ctx **, char **);

	/*
	 * Non-destructively export in-flight input/output bytes and pending
	 * EOF state for one live pane after quiesce_all().
	 */
	int (*export_pending_io)(struct window_pane *, struct pane_pending_io *,
	    char **);

	/*
	 * Resume all readers, timers, and bufferevents after a failed/aborted
	 * upgrade without losing any buffered bytes.
	 */
	void (*resume_all)(struct pane_runtime_quiesce_ctx *);

	/*
	 * Verify every internal orchestrator FD (notify/wake pipes, traces,
	 * worker pipes) carries FD_CLOEXEC before execve().
	 */
	void (*prepare_exec_fds)(struct pane_runtime_quiesce_ctx *);

	/*
	 * Free the quiesce context on the commit/exec path (or when discarding
	 * without resuming).
	 */
	void (*quiesce_ctx_free)(struct pane_runtime_quiesce_ctx *);

	/*
	 * Attach a freshly restored live pane (with inherited wp->fd and
	 * restored wp->base/wp->ictx) to the new binary's runtime, applying
	 * pending->in_data strictly ahead of any new PTY reads.
	 */
	int (*attach_restored_pane)(struct window_pane *,
	    const struct pane_pending_io *, char **);

	/* Number of live background threads managed by this runtime. */
	u_int (*active_bg_threads)(void);
};

const struct pane_runtime_ops	*pane_runtime_get_ops(void);
void				 pane_pending_io_free(struct pane_pending_io *);

/* Internal hooks implemented by pane-io.c, pane-worker.c, server.c, window.c */
struct pane_work	*pane_worker_wait_complete(struct pane_worker *);
void			 pane_worker_quiesce_join(struct pane_worker *);
void			 pane_worker_wait_all_zero(void);
u_int			 pane_worker_active_threads(void);

void			 pane_io_quiesce_pane(struct window_pane *);
void			 pane_io_export_pending(struct window_pane *,
			     struct pane_pending_io *);
void			 pane_io_resume_pane(struct window_pane *);
void			 pane_io_verify_cloexec(struct window_pane *);
u_int			 pane_io_active_threads(void);

void			 server_reclaim_quiesce(void);
void			 server_reclaim_resume(void);
u_int			 server_reclaim_active_threads(void);

void			 window_pane_attach_restored_io(struct window_pane *);

#endif /* TMUX_PANE_RUNTIME_H */
