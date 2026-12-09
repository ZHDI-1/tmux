/* $OpenBSD$ */

/*
 * Default v1 Thread Orchestrator adapter implementing struct pane_runtime_ops
 * over pane-io.c + pane-worker.c + server_trim_thread.
 */

#include <sys/types.h>
#include <sys/ioctl.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "pane-runtime.h"
#include "restart-staging.h"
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

static void	 pane_runtime_v1_resume_all(struct pane_runtime_quiesce_ctx *);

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
		pane_runtime_v1_resume_all(ctx);
		return (-1);
	}

	*out = ctx;
	return (0);
}

/*
 * Non-destructively copy all bytes from an evbuffer via evbuffer_peek().
 * Unlike evbuffer_copyout(), evbuffer_peek() succeeds even when libevent has
 * frozen the front of a socket bufferevent's output buffer.
 */
static int
evbuffer_copy_all(struct evbuffer *evb, u_char **dst, size_t *dst_len,
    char **cause)
{
	size_t			 total, copied = 0;
	int			 nvecs, got, i;
	struct evbuffer_iovec	 stack_vecs[8];
	struct evbuffer_iovec	*vecs = stack_vecs;
	u_char			*buf;

	total = EVBUFFER_LENGTH(evb);
	if (total == 0)
		return (0);

	nvecs = evbuffer_peek(evb, -1, NULL, NULL, 0);
	if (nvecs <= 0) {
		xasprintf(cause, "evbuffer_peek failed on %zu pending bytes",
		    total);
		return (-1);
	}
	if ((size_t)nvecs > nitems(stack_vecs))
		vecs = xcalloc((size_t)nvecs, sizeof *vecs);

	got = evbuffer_peek(evb, -1, NULL, vecs, nvecs);
	if (got <= 0) {
		if (vecs != stack_vecs)
			free(vecs);
		xasprintf(cause, "evbuffer_peek read failed on %zu bytes",
		    total);
		return (-1);
	}

	buf = xrealloc(*dst, *dst_len + total);
	for (i = 0; i < got && copied < total; i++) {
		size_t	take = vecs[i].iov_len;

		if (take > total - copied)
			take = total - copied;
		if (take != 0) {
			memcpy(buf + *dst_len + copied, vecs[i].iov_base, take);
			copied += take;
		}
	}
	if (vecs != stack_vecs)
		free(vecs);
	*dst = buf;
	if (copied != total) {
		xasprintf(cause, "short evbuffer peek (%zu of %zu bytes)",
		    copied, total);
		return (-1);
	}
	*dst_len += copied;
	return (0);
}

static int
pane_runtime_v1_export_pending_io(struct window_pane *wp,
    struct pane_pending_io *out, char **cause)
{
	void	*data;
	size_t	 n;

	memset(out, 0, sizeof *out);

	/* 1. Retained but unparsed bytes in wp->input (oldest). */
	if (wp->input != NULL && EVBUFFER_LENGTH(wp->input) != 0) {
		data = window_pane_get_new_data(wp, &wp->offset, &n);
		if (n != 0)
			pane_pending_io_append(&out->in_data, &out->in_len,
			    data, n);
	}

	/* 2. Bufferevent input bytes (when TMUX_IO_MODE=off). */
	if (wp->event != NULL &&
	    evbuffer_copy_all(wp->event->input, &out->in_data, &out->in_len,
	    cause) != 0) {
		pane_pending_io_free(out);
		return (-1);
	}

	/* 3. Unparsed bytes and pending EOF inside pane_io slots/ring. */
	if (wp->io != NULL)
		pane_io_export_pending(wp, out);

	/*
	 * 4. Pending outbound writes queued toward the PTY master, followed by
	 * any already-generated terminal query replies queued in input_ctx.
	 */
	if (wp->event != NULL &&
	    evbuffer_copy_all(wp->event->output, &out->out_data, &out->out_len,
	    cause) != 0) {
		pane_pending_io_free(out);
		return (-1);
	}
	if (wp->ictx != NULL)
		input_export_queued_replies(wp->ictx, &out->out_data,
		    &out->out_len);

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
    const struct pane_pending_io *pending, char **cause)
{
	struct winsize	cur_ws, want_ws;

	if (wp->fd == -1)
		return (0);

	/*
	 * Build wp->input and wp->event while preserving the already-restored
	 * wp->ictx. Do not enable EV_READ or start pane_io yet!
	 */
	window_pane_attach_restored_io(wp);

	/*
	 * Strict ordering:
	 * 1. Re-queue older outbound PTY write bytes FIRST so any query reply
	 *    emitted while replaying pending input queues AFTER prior user I/O.
	 */
	if (pending != NULL && pending->out_len != 0) {
		if (bufferevent_write(wp->event, pending->out_data,
		    pending->out_len) != 0) {
			xasprintf(cause,
			    "failed to restore %zu outbound bytes for %%%u",
			    pending->out_len, wp->id);
			return (-1);
		}
	}

	/*
	 * 2. Replay any bytes already read from the PTY before exec strictly
	 * ahead of any new PTY reads so byte order is exact-once.
	 */
	if (pending != NULL && pending->in_len != 0)
		window_pane_io_data(wp, pending->in_data, pending->in_len,
		    NULL, 0);

	/*
	 * 3. Reconcile kernel PTY winsize if a debounced/queued TIOCSWINSZ had
	 * not yet been delivered before quiesce.
	 */
	memset(&cur_ws, 0, sizeof cur_ws);
	memset(&want_ws, 0, sizeof want_ws);
	want_ws.ws_col = wp->sx;
	want_ws.ws_row = wp->sy;
	if (wp->window != NULL) {
		want_ws.ws_xpixel = wp->window->xpixel * want_ws.ws_col;
		want_ws.ws_ypixel = wp->window->ypixel * want_ws.ws_row;
	}
	if (ioctl(wp->fd, TIOCGWINSZ, &cur_ws) == 0 &&
	    (cur_ws.ws_col != want_ws.ws_col ||
	    cur_ws.ws_row != want_ws.ws_row ||
	    cur_ws.ws_xpixel != want_ws.ws_xpixel ||
	    cur_ws.ws_ypixel != want_ws.ws_ypixel))
		ioctl(wp->fd, TIOCSWINSZ, &want_ws);

	if (pending != NULL && pending->eof_pending) {
		if (EVBUFFER_LENGTH(wp->event->output) != 0)
			bufferevent_enable(wp->event, EV_WRITE);
		wp->flags |= PANE_EXITED;
		return (0);
	}

	/* 4. Attach the new binary's reader/worker orchestrator. */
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
