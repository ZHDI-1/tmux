/* $OpenBSD$ */

/* Linux epoll + eventfd backend for pane-poller.h. */

#include <sys/types.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "io256-platform.h"
#include "pane-poller.h"

static void
efd_poke(int efd)
{
	uint64_t	one = 1;
	ssize_t		n;

	if (efd < 0)
		return;
	do
		n = write(efd, &one, sizeof one);
	while (n == -1 && errno == EINTR);
}

static void
efd_drain(int efd)
{
	uint64_t	val;
	ssize_t		n;

	if (efd < 0)
		return;
	do
		n = read(efd, &val, sizeof val);
	while (n == -1 && errno == EINTR);
}

void
pane_poller_init_empty(struct pane_poller *p)
{
	p->epoll_fd = -1;
	p->wake_efd = -1;
}

int
pane_poller_open(struct pane_poller *p)
{
	struct epoll_event	ev;

	p->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if (p->epoll_fd == -1) {
		log_debug("%s: epoll_create1 failed: %s", __func__,
		    strerror(errno));
		return (-1);
	}
	p->wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (p->wake_efd == -1) {
		log_debug("%s: eventfd failed: %s", __func__, strerror(errno));
		close(p->epoll_fd);
		p->epoll_fd = -1;
		return (-1);
	}
	memset(&ev, 0, sizeof ev);
	ev.events = EPOLLIN;
	ev.data.ptr = NULL;
	if (epoll_ctl(p->epoll_fd, EPOLL_CTL_ADD, p->wake_efd, &ev) != 0) {
		log_debug("%s: epoll_ctl ADD wake_efd failed: %s", __func__,
		    strerror(errno));
		close(p->wake_efd);
		close(p->epoll_fd);
		p->epoll_fd = p->wake_efd = -1;
		return (-1);
	}
	return (0);
}

void
pane_poller_close(struct pane_poller *p)
{
	if (p->epoll_fd >= 0) {
		close(p->epoll_fd);
		p->epoll_fd = -1;
	}
	if (p->wake_efd >= 0) {
		close(p->wake_efd);
		p->wake_efd = -1;
	}
}

int
pane_poller_add_disabled(struct pane_poller *p, int fd, void *udata)
{
	struct epoll_event	ev;

	if (p->epoll_fd < 0 || fd < 0) {
		errno = EBADF;
		return (-1);
	}
	memset(&ev, 0, sizeof ev);
	ev.events = 0;
	ev.data.ptr = udata;
	return (epoll_ctl(p->epoll_fd, EPOLL_CTL_ADD, fd, &ev));
}

void
pane_poller_del(struct pane_poller *p, int fd)
{
	if (p->epoll_fd < 0 || fd < 0)
		return;
	(void)epoll_ctl(p->epoll_fd, EPOLL_CTL_DEL, fd, NULL);
}

int
pane_poller_rearm_oneshot(struct pane_poller *p, int fd, void *udata)
{
	struct epoll_event	ev;

	if (p->epoll_fd < 0 || fd < 0) {
		errno = EBADF;
		return (-1);
	}
	memset(&ev, 0, sizeof ev);
	ev.events = EPOLLIN | EPOLLONESHOT;
	ev.data.ptr = udata;
	return (epoll_ctl(p->epoll_fd, EPOLL_CTL_MOD, fd, &ev));
}

void
pane_poller_wake(struct pane_poller *p)
{
	efd_poke(p->wake_efd);
}

int
pane_poller_wait(struct pane_poller *p, void **out_udata, int max_events,
    int timeout_ms)
{
	struct epoll_event	events[128];
	int			cap, n, i, out = 0;

	cap = max_events < (int)nitems(events) ? max_events : (int)nitems(events);
	n = epoll_wait(p->epoll_fd, events, cap, timeout_ms);
	if (n < 0) {
		if (errno == EINTR)
			return (0);
		return (-1);
	}
	for (i = 0; i < n; i++) {
		if (events[i].data.ptr == NULL) {
			efd_drain(p->wake_efd);
			continue;
		}
		out_udata[out++] = events[i].data.ptr;
	}
	return (out);
}

const char *
pane_poller_thread_name(void)
{
	return ("tmux-epoll");
}

void
pane_notify_init_empty(struct pane_notify *n)
{
	n->efd = -1;
}

int
pane_notify_open(struct pane_notify *n)
{
	n->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	return (n->efd == -1 ? -1 : 0);
}

int
pane_notify_read_fd(const struct pane_notify *n)
{
	return (n->efd);
}

void
pane_notify_poke(struct pane_notify *n)
{
	efd_poke(n->efd);
}

void
pane_notify_drain(struct pane_notify *n)
{
	efd_drain(n->efd);
}

void
pane_notify_close(struct pane_notify *n)
{
	if (n->efd >= 0) {
		close(n->efd);
		n->efd = -1;
	}
}
