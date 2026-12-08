/* $OpenBSD$ */

/*
 * Default v1 Thread Orchestrator adapter implementing struct pane_runtime_ops
 * over pane-io.c + pane-worker.c + server_trim_thread.
 */

#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "pane-runtime.h"
#include <event2/buffer.h>
#include <event2/bufferevent.h>

struct pane_runtime_saved {
	struct window_pane	*wp;
	short			 ev_enabled;
	int			 had_io;
};

struct pane_runtime_quiesce_ctx {
	struct pane_runtime_saved	*panes;
	size_t				 count;
};

void
pane_pending_io_free(struct pane_pending_io *pio)
{
	if (pio == NULL)
		return;
	free(pio->in_data);
	free(pio->out_data);
	memset(pio, 0, sizeof *pio);
}

static void
pane_pending_io_append(u_char **buf, size_t *len, const void *src, size_t n)
{
	u_char	*nbuf;

	if (n == 0)
		return;
	nbuf = xrealloc(*buf, *len + n);
	memcpy(nbuf + *len, src, n);
	*buf = nbuf;
	*len += n;
}

static u_int
pane_runtime_v1_active_bg_threads(void)
{
	return (pane_io_active_threads() + pane_worker_active_threads() +
	    server_reclaim_active_threads());
}

static int
pane_runtime_v1_quiesce_all(struct pane_runtime_quiesce_ctx **out, char **cause)
{
	struct pane_runtime_quiesce_ctx	*ctx;
	struct window			*w;
	struct window_pane		*wp;
	size_t				 count = 0, idx = 0;
	u_int				 bg;

	*out = NULL;

	RB_FOREACH(w, windows, &windows) {
		TAILQ_FOREACH(wp, &w->panes, entry)
			count++;
	}

	ctx = xcalloc(1, sizeof *ctx);
	if (count != 0)
		ctx->panes = xcalloc(count, sizeof *ctx->panes);
	ctx->count = count;

	/*
	 * Disable pane bufferevents (both EV_READ and EV_WRITE so queued
	 * output bytes cannot drain mid-checkpoint) and stop every reader +
	 * worker thread cleanly.
	 */
	RB_FOREACH(w, windows, &windows) {
		TAILQ_FOREACH(wp, &w->panes, entry) {
			ctx->panes[idx].wp = wp;
			ctx->panes[idx].had_io = (wp->io != NULL);
			if (wp->event != NULL) {
				ctx->panes[idx].ev_enabled =
				    bufferevent_get_enabled(wp->event);
				bufferevent_disable(wp->event,
				    EV_READ|EV_WRITE);
			}
			pane_io_quiesce_pane(wp);
			idx++;
		}
	}

	/*
	 * Wait for any previously detached workers (from panes closed just
	 * before restart) and any background trim thread to finish completely.
	 */
	pane_worker_wait_all_zero();
	server_reclaim_quiesce();

	bg = pane_runtime_v1_active_bg_threads();
	if (bg != 0) {
		xasprintf(cause, "runtime quiesce left %u background thread(s)",
		    bg);
		free(ctx->panes);
		free(ctx);
		return (-1);
	}

	*out = ctx;
	return (0);
}

static int
pane_runtime_v1_export_pending_io(struct window_pane *wp,
    struct pane_pending_io *out, __unused char **cause)
{
	void	*data;
	size_t	 n;
	u_char	*tmp;

	memset(out, 0, sizeof *out);

	/* 1. Retained but unparsed bytes in wp->input (oldest). */
	if (wp->input != NULL && EVBUFFER_LENGTH(wp->input) != 0) {
		data = window_pane_get_new_data(wp, &wp->offset, &n);
		if (n != 0)
			pane_pending_io_append(&out->in_data, &out->in_len,
			    data, n);
	}

	/* 2. Bufferevent input bytes (when TMUX_IO_MODE=off). */
	if (wp->event != NULL) {
		n = EVBUFFER_LENGTH(wp->event->input);
		if (n != 0) {
			tmp = xmalloc(n);
			if (evbuffer_copyout(wp->event->input, tmp, n) ==
			    (ev_ssize_t)n)
				pane_pending_io_append(&out->in_data,
				    &out->in_len, tmp, n);
			free(tmp);
		}
	}

	/* 3. Unparsed bytes and pending EOF inside pane_io slots/ring. */
	if (wp->io != NULL)
		pane_io_export_pending(wp, out);

	/* 4. Pending outbound writes queued toward the PTY master. */
	if (wp->event != NULL) {
		n = EVBUFFER_LENGTH(wp->event->output);
		if (n != 0) {
			out->out_data = xmalloc(n);
			if (evbuffer_copyout(wp->event->output, out->out_data,
			    n) == (ev_ssize_t)n)
				out->out_len = n;
			else {
				free(out->out_data);
				out->out_data = NULL;
				out->out_len = 0;
			}
		}
	}

	return (0);
}

static void
pane_runtime_v1_resume_all(struct pane_runtime_quiesce_ctx *ctx)
{
	size_t				 i;
	struct pane_runtime_saved	*sp;

	server_reclaim_resume();
	if (ctx == NULL)
		return;

	for (i = 0; i < ctx->count; i++) {
		sp = &ctx->panes[i];
		if (sp->wp->event != NULL && sp->ev_enabled != 0)
			bufferevent_enable(sp->wp->event, sp->ev_enabled);
		if (sp->had_io && sp->wp->io != NULL)
			pane_io_resume_pane(sp->wp);
	}

	free(ctx->panes);
	free(ctx);
}

static void
pane_runtime_v1_prepare_exec_fds(struct pane_runtime_quiesce_ctx *ctx)
{
	size_t	i;

	if (ctx == NULL)
		return;
	for (i = 0; i < ctx->count; i++)
		pane_io_verify_cloexec(ctx->panes[i].wp);
}

static void
pane_runtime_v1_quiesce_ctx_free(struct pane_runtime_quiesce_ctx *ctx)
{
	if (ctx == NULL)
		return;
	free(ctx->panes);
	free(ctx);
}

static int
pane_runtime_v1_attach_restored_pane(struct window_pane *wp,
    const struct pane_pending_io *pending, __unused char **cause)
{
	if (wp->fd == -1)
		return (0);

	/*
	 * Build wp->input and wp->event while preserving the already-restored
	 * wp->ictx. Do not enable EV_READ or start pane_io yet!
	 */
	window_pane_attach_restored_io(wp);

	/*
	 * Replay any bytes that were already read from the PTY before exec
	 * strictly ahead of any new PTY reads so byte order is exact-once.
	 */
	if (pending != NULL && pending->in_len != 0)
		window_pane_io_data(wp, pending->in_data, pending->in_len,
		    NULL, 0);

	/* Re-queue any outbound PTY write bytes. */
	if (pending != NULL && pending->out_len != 0)
		bufferevent_write(wp->event, pending->out_data,
		    pending->out_len);

	if (pending != NULL && pending->eof_pending) {
		if (pending->out_len != 0)
			bufferevent_enable(wp->event, EV_WRITE);
		wp->flags |= PANE_EXITED;
		return (0);
	}

	/* Now attach the new binary's reader/worker orchestrator. */
	if (pane_io_start(wp))
		bufferevent_enable(wp->event, EV_WRITE);
	else
		bufferevent_enable(wp->event, EV_READ|EV_WRITE);
	return (0);
}

static const struct pane_runtime_ops pane_runtime_v1_ops = {
	.name = "pane-io-v1",
	.quiesce_all = pane_runtime_v1_quiesce_all,
	.export_pending_io = pane_runtime_v1_export_pending_io,
	.resume_all = pane_runtime_v1_resume_all,
	.prepare_exec_fds = pane_runtime_v1_prepare_exec_fds,
	.quiesce_ctx_free = pane_runtime_v1_quiesce_ctx_free,
	.attach_restored_pane = pane_runtime_v1_attach_restored_pane,
	.active_bg_threads = pane_runtime_v1_active_bg_threads,
};

const struct pane_runtime_ops *
pane_runtime_get_ops(void)
{
	return (&pane_runtime_v1_ops);
}
