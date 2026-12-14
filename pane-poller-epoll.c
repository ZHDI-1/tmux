/* $OpenBSD$ */

/*
 * Linux epoll + eventfd backend for pane-poller.h.
 *
 * Normal operation uses pure O(1) lock-free epoll_ctl / epoll_wait with zero
 * overhead. If kernel per-user epoll limits (max_user_instances -> EMFILE on
 * epoll_create1, or max_user_watches -> ENOSPC/ENOMEM on epoll_ctl ADD) are
 * reached, affected FDs seamlessly spill into an internal poll() overflow set
 * multiplexed alongside epoll_fd/wake_efd so single-track PaneActors and live
 * upgrades never lose serviceability across the commit boundary.
 */

#include <sys/types.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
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

static int
ov_add_disabled(struct pane_poller *p, int fd, void *udata)
{
	size_t	i;

	pthread_mutex_lock(&p->ov_lock);
	for (i = 0; i < p->ov_count; i++) {
		if (p->ov_slots[i].fd == fd) {
			p->ov_slots[i].udata = udata;
			p->ov_slots[i].armed = 0;
			pthread_mutex_unlock(&p->ov_lock);
			return (0);
		}
	}
	if (p->ov_count == p->ov_cap) {
		size_t ncap = p->ov_cap != 0 ? p->ov_cap * 2 : 32;
		p->ov_slots = xreallocarray(p->ov_slots, ncap,
		    sizeof *p->ov_slots);
		p->ov_cap = ncap;
	}
	p->ov_slots[p->ov_count].fd = fd;
	p->ov_slots[p->ov_count].udata = udata;
	p->ov_slots[p->ov_count].armed = 0;
	__atomic_store_n(&p->ov_count, p->ov_count + 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&p->ov_lock);
	return (0);
}

static void
ov_del(struct pane_poller *p, int fd)
{
	size_t	i;

	pthread_mutex_lock(&p->ov_lock);
	for (i = 0; i < p->ov_count; i++) {
		if (p->ov_slots[i].fd == fd) {
			p->ov_slots[i] = p->ov_slots[p->ov_count - 1];
			__atomic_store_n(&p->ov_count, p->ov_count - 1,
			    __ATOMIC_RELEASE);
			break;
		}
	}
	pthread_mutex_unlock(&p->ov_lock);
}

static int
ov_rearm_oneshot(struct pane_poller *p, int fd, void *udata)
{
	size_t	i;
	int	found = 0, need_wake = 0;

	pthread_mutex_lock(&p->ov_lock);
	for (i = 0; i < p->ov_count; i++) {
		if (p->ov_slots[i].fd == fd) {
			p->ov_slots[i].udata = udata;
			if (!p->ov_slots[i].armed) {
				p->ov_slots[i].armed = 1;
				need_wake = 1;
			}
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&p->ov_lock);
	if (need_wake)
		efd_poke(p->wake_efd);
	if (!found) {
		errno = ENOENT;
		return (-1);
	}
	return (0);
}

void
pane_poller_init_empty(struct pane_poller *p)
{
	memset(p, 0, sizeof *p);
	p->epoll_fd = -1;
	p->wake_efd = -1;
}

int
pane_poller_open(struct pane_poller *p)
{
	struct epoll_event	ev;
	int			saved;

	pane_poller_init_empty(p);
	p->wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (p->wake_efd == -1) {
		saved = errno;
		log_debug("%s: eventfd failed: %s", __func__, strerror(saved));
		errno = saved;
		return (-1);
	}

	p->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if (p->epoll_fd == -1) {
		saved = errno;
		if (saved == EMFILE || saved == ENOSPC || saved == ENOMEM) {
			log_debug("%s: epoll_create1 hit limit (%s); "
			    "using poll overflow fallback", __func__,
			    strerror(saved));
		} else {
			log_debug("%s: epoll_create1 failed: %s", __func__,
			    strerror(saved));
			close(p->wake_efd);
			p->wake_efd = -1;
			errno = saved;
			return (-1);
		}
	} else {
		memset(&ev, 0, sizeof ev);
		ev.events = EPOLLIN;
		ev.data.ptr = NULL;
		if (epoll_ctl(p->epoll_fd, EPOLL_CTL_ADD, p->wake_efd,
		    &ev) != 0) {
			saved = errno;
			close(p->epoll_fd);
			p->epoll_fd = -1;
			if (saved == ENOSPC || saved == ENOMEM) {
				log_debug("%s: epoll_ctl ADD wake_efd hit "
				    "limit (%s); using poll overflow fallback",
				    __func__, strerror(saved));
			} else {
				log_debug("%s: epoll_ctl ADD wake_efd failed: "
				    "%s", __func__, strerror(saved));
				close(p->wake_efd);
				p->wake_efd = -1;
				errno = saved;
				return (-1);
			}
		}
	}

	pthread_mutex_init(&p->ov_lock, NULL);
	p->lock_init = 1;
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
	free(p->ov_slots);
	p->ov_slots = NULL;
	p->ov_count = p->ov_cap = 0;
	free(p->ov_pfds);
	p->ov_pfds = NULL;
	free(p->ov_udata);
	p->ov_udata = NULL;
	p->ov_pcap = 0;
	if (p->lock_init) {
		pthread_mutex_destroy(&p->ov_lock);
		p->lock_init = 0;
	}
}

int
pane_poller_add_disabled(struct pane_poller *p, int fd, void *udata)
{
	struct epoll_event	ev;

	if (p->wake_efd < 0 || fd < 0) {
		errno = EBADF;
		return (-1);
	}
	if (p->epoll_fd >= 0) {
		memset(&ev, 0, sizeof ev);
		ev.events = 0;
		ev.data.ptr = udata;
		if (epoll_ctl(p->epoll_fd, EPOLL_CTL_ADD, fd, &ev) == 0)
			return (0);
		if (errno != ENOSPC && errno != ENOMEM)
			return (-1);
		log_debug("%s: epoll_ctl ADD fd %d hit limit (%s); "
		    "spilling to poll overflow", __func__, fd,
		    strerror(errno));
	}
	return (ov_add_disabled(p, fd, udata));
}

void
pane_poller_del(struct pane_poller *p, int fd)
{
	if (p->wake_efd < 0 || fd < 0)
		return;
	if (p->epoll_fd >= 0)
		(void)epoll_ctl(p->epoll_fd, EPOLL_CTL_DEL, fd, NULL);
	if (__atomic_load_n(&p->ov_count, __ATOMIC_ACQUIRE) != 0)
		ov_del(p, fd);
}

int
pane_poller_rearm_oneshot(struct pane_poller *p, int fd, void *udata)
{
	struct epoll_event	ev;

	if (p->wake_efd < 0 || fd < 0) {
		errno = EBADF;
		return (-1);
	}
	if (p->epoll_fd >= 0) {
		memset(&ev, 0, sizeof ev);
		ev.events = EPOLLIN | EPOLLONESHOT;
		ev.data.ptr = udata;
		if (epoll_ctl(p->epoll_fd, EPOLL_CTL_MOD, fd, &ev) == 0)
			return (0);
		if (errno != ENOENT ||
		    __atomic_load_n(&p->ov_count, __ATOMIC_ACQUIRE) == 0)
			return (-1);
	}
	return (ov_rearm_oneshot(p, fd, udata));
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
	size_t			nfds, i, j;
	int			cap, n, rc, out = 0;

	cap = max_events < (int)nitems(events) ? max_events : (int)nitems(events);

	/* Normal fast path: pure lock-free epoll_wait. */
	if (p->epoll_fd >= 0 &&
	    __atomic_load_n(&p->ov_count, __ATOMIC_ACQUIRE) == 0) {
		n = epoll_wait(p->epoll_fd, events, cap, timeout_ms);
		if (n < 0) {
			if (errno == EINTR)
				return (0);
			return (-1);
		}
		for (i = 0; i < (size_t)n; i++) {
			if (events[i].data.ptr == NULL) {
				efd_drain(p->wake_efd);
				continue;
			}
			out_udata[out++] = events[i].data.ptr;
		}
		return (out);
	}

	/* Hybrid/fallback path: poll(epoll_fd or wake_efd + armed overflow FDs). */
	pthread_mutex_lock(&p->ov_lock);
	if (p->ov_count + 1 > p->ov_pcap) {
		size_t ncap = p->ov_count + 16;
		p->ov_pfds = xreallocarray(p->ov_pfds, ncap,
		    sizeof *p->ov_pfds);
		p->ov_udata = xreallocarray(p->ov_udata, ncap,
		    sizeof *p->ov_udata);
		p->ov_pcap = ncap;
	}
	p->ov_pfds[0].fd = p->epoll_fd >= 0 ? p->epoll_fd : p->wake_efd;
	p->ov_pfds[0].events = POLLIN;
	p->ov_pfds[0].revents = 0;
	p->ov_udata[0] = NULL;
	nfds = 1;
	for (i = 0; i < p->ov_count; i++) {
		if (!p->ov_slots[i].armed)
			continue;
		p->ov_pfds[nfds].fd = p->ov_slots[i].fd;
		p->ov_pfds[nfds].events = POLLIN;
		p->ov_pfds[nfds].revents = 0;
		p->ov_udata[nfds] = p->ov_slots[i].udata;
		nfds++;
	}
	pthread_mutex_unlock(&p->ov_lock);

	rc = poll(p->ov_pfds, (nfds_t)nfds, timeout_ms);
	if (rc < 0) {
		if (errno == EINTR)
			return (0);
		return (-1);
	}
	if (rc == 0)
		return (0);

	if (p->ov_pfds[0].revents & POLLIN) {
		if (p->epoll_fd >= 0) {
			n = epoll_wait(p->epoll_fd, events, cap, 0);
			if (n < 0 && errno != EINTR)
				return (-1);
			for (i = 0; i < (size_t)(n > 0 ? n : 0); i++) {
				if (events[i].data.ptr == NULL) {
					efd_drain(p->wake_efd);
					continue;
				}
				if (out < max_events)
					out_udata[out++] = events[i].data.ptr;
			}
		} else {
			efd_drain(p->wake_efd);
		}
	}

	pthread_mutex_lock(&p->ov_lock);
	for (i = 1; i < nfds && out < max_events; i++) {
		if (p->ov_pfds[i].revents == 0)
			continue;
		for (j = 0; j < p->ov_count; j++) {
			if (p->ov_slots[j].fd == p->ov_pfds[i].fd &&
			    p->ov_slots[j].udata == p->ov_udata[i]) {
				if (p->ov_slots[j].armed) {
					p->ov_slots[j].armed = 0;
					if (!(p->ov_pfds[i].revents & POLLNVAL))
						out_udata[out++] =
						    p->ov_udata[i];
				}
				break;
			}
		}
	}
	pthread_mutex_unlock(&p->ov_lock);
	return (out);
}

const char *
pane_poller_thread_name(void)
{
	return ("tmux-epoll");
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
