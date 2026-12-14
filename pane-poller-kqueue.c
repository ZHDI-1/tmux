/* $OpenBSD$ */

/* macOS/BSD kqueue + EVFILT_USER / pipe backend for pane-poller.h. */

#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "io256-platform.h"
#include "pane-poller.h"

#define PANE_KQUEUE_WAKE_IDENT	((uintptr_t)1)

static int
open_nb_cloexec_pipe(int fds[2])
{
	if (pipe(fds) != 0)
		return (-1);
	if (io256_set_cloexec(fds[0]) != 0 ||
	    io256_set_cloexec(fds[1]) != 0 ||
	    io256_set_nonblock(fds[0]) != 0 ||
	    io256_set_nonblock(fds[1]) != 0) {
		int saved = errno;

		close(fds[0]);
		close(fds[1]);
		fds[0] = fds[1] = -1;
		errno = saved;
		return (-1);
	}
	return (0);
}

static void
pipe_poke(int wfd)
{
	char	b = 1;
	ssize_t	n;

	if (wfd < 0)
		return;
	do
		n = write(wfd, &b, 1);
	while (n == -1 && errno == EINTR);
}

static void
pipe_drain(int rfd)
{
	char	buf[64];
	ssize_t	n;

	if (rfd < 0)
		return;
	for (;;) {
		n = read(rfd, buf, sizeof buf);
		if (n > 0)
			continue;
		if (n == -1 && errno == EINTR)
			continue;
		break;
	}
}

void
pane_poller_init_empty(struct pane_poller *p)
{
	p->kq_fd = -1;
}

int
pane_poller_open(struct pane_poller *p)
{
	struct kevent	kev;
	int		rc, saved;

	pane_poller_init_empty(p);
	p->kq_fd = kqueue();
	if (p->kq_fd < 0) {
		saved = errno;
		log_debug("%s: kqueue() failed: %s", __func__, strerror(saved));
		errno = saved;
		return (-1);
	}
	if (io256_set_cloexec(p->kq_fd) != 0) {
		saved = errno;
		log_debug("%s: cloexec on kq_fd failed: %s", __func__,
		    strerror(saved));
		close(p->kq_fd);
		p->kq_fd = -1;
		errno = saved;
		return (-1);
	}

	EV_SET(&kev, PANE_KQUEUE_WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR,
	    0, 0, NULL);
	do
		rc = kevent(p->kq_fd, &kev, 1, NULL, 0, NULL);
	while (rc == -1 && errno == EINTR);
	if (rc == -1) {
		saved = errno;
		log_debug("%s: register EVFILT_USER failed: %s", __func__,
		    strerror(saved));
		close(p->kq_fd);
		p->kq_fd = -1;
		errno = saved;
		return (-1);
	}
	return (0);
}

void
pane_poller_close(struct pane_poller *p)
{
	if (p->kq_fd >= 0) {
		close(p->kq_fd);
		p->kq_fd = -1;
	}
}

int
pane_poller_add_disabled(struct pane_poller *p, int fd, void *udata)
{
	struct kevent	kev;
	int		rc;

	if (p->kq_fd < 0 || fd < 0) {
		errno = EBADF;
		return (-1);
	}
	EV_SET(&kev, (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_DISABLE, 0, 0,
	    udata);
	do
		rc = kevent(p->kq_fd, &kev, 1, NULL, 0, NULL);
	while (rc == -1 && errno == EINTR);
	return (rc == -1 ? -1 : 0);
}

void
pane_poller_del(struct pane_poller *p, int fd)
{
	struct kevent	kev;
	int		rc;

	if (p->kq_fd < 0 || fd < 0)
		return;
	EV_SET(&kev, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
	do
		rc = kevent(p->kq_fd, &kev, 1, NULL, 0, NULL);
	while (rc == -1 && errno == EINTR);
	/* ENOENT is normal when a prior EV_ONESHOT already fired and removed it. */
}

int
pane_poller_rearm_oneshot(struct pane_poller *p, int fd, void *udata)
{
	struct kevent	kev;
	int		rc;

	if (p->kq_fd < 0 || fd < 0) {
		errno = EBADF;
		return (-1);
	}
	/*
	 * EV_ONESHOT auto-deletes the filter upon delivery on XNU/BSD, so
	 * EV_ADD | EV_ENABLE | EV_ONESHOT is idempotent whether the filter is
	 * currently disabled or already auto-deleted.
	 */
	EV_SET(&kev, (uintptr_t)fd, EVFILT_READ,
	    EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0, udata);
	do
		rc = kevent(p->kq_fd, &kev, 1, NULL, 0, NULL);
	while (rc == -1 && errno == EINTR);
	return (rc == -1 ? -1 : 0);
}

void
pane_poller_wake(struct pane_poller *p)
{
	struct kevent	kev;
	int		rc;

	if (p->kq_fd < 0)
		return;
	EV_SET(&kev, PANE_KQUEUE_WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0,
	    NULL);
	do
		rc = kevent(p->kq_fd, &kev, 1, NULL, 0, NULL);
	while (rc == -1 && errno == EINTR);
}

int
pane_poller_wait(struct pane_poller *p, void **out_udata, int max_events,
    int timeout_ms)
{
	struct kevent	 evs[128];
	struct timespec	 ts, *tsp = NULL;
	int		 n, nfds, i, out = 0;

	if (p->kq_fd < 0 || max_events <= 0)
		return (0);
	n = max_events > 128 ? 128 : max_events;
	if (timeout_ms >= 0) {
		ts.tv_sec = timeout_ms / 1000;
		ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
		tsp = &ts;
	}

	nfds = kevent(p->kq_fd, NULL, 0, evs, n, tsp);
	if (nfds < 0) {
		if (errno == EINTR)
			return (0);
		return (-1);
	}
	for (i = 0; i < nfds; i++) {
		if (evs[i].filter == EVFILT_USER)
			continue;
		if (evs[i].flags & EV_ERROR)
			continue;
		if (evs[i].udata != NULL)
			out_udata[out++] = evs[i].udata;
	}
	return (out);
}

const char *
pane_poller_thread_name(void)
{
	return ("tmux-kqueue");
}

int
pane_poller_probe(char **cause)
{
	struct pane_poller	p;
	struct pane_notify	n;
	int			saved;

	pane_poller_init_empty(&p);
	pane_notify_init_empty(&n);
	if (pane_poller_open(&p) != 0) {
		saved = errno;
		if (cause != NULL)
			xasprintf(cause, "pane poller open failed: %s",
			    strerror(saved));
		errno = saved;
		return (-1);
	}
	if (pane_notify_open(&n) != 0) {
		saved = errno;
		pane_poller_close(&p);
		if (cause != NULL)
			xasprintf(cause, "pane notify open failed: %s",
			    strerror(saved));
		errno = saved;
		return (-1);
	}
	pane_notify_close(&n);
	pane_poller_close(&p);
	return (0);
}

void
pane_notify_init_empty(struct pane_notify *n)
{
	n->pipe_fd[0] = n->pipe_fd[1] = -1;
}

int
pane_notify_open(struct pane_notify *n)
{
	return (open_nb_cloexec_pipe(n->pipe_fd));
}

int
pane_notify_read_fd(const struct pane_notify *n)
{
	return (n->pipe_fd[0]);
}

void
pane_notify_poke(struct pane_notify *n)
{
	pipe_poke(n->pipe_fd[1]);
}

void
pane_notify_drain(struct pane_notify *n)
{
	pipe_drain(n->pipe_fd[0]);
}

void
pane_notify_close(struct pane_notify *n)
{
	if (n->pipe_fd[0] >= 0) {
		close(n->pipe_fd[0]);
		n->pipe_fd[0] = -1;
	}
	if (n->pipe_fd[1] >= 0) {
		close(n->pipe_fd[1]);
		n->pipe_fd[1] = -1;
	}
}
