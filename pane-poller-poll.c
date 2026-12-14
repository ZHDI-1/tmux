/* $OpenBSD$ */

/* Portable POSIX poll + pipe backend for pane-poller.h. */

#include <sys/types.h>

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "io256-platform.h"
#include "pane-poller.h"

static int
open_nb_cloexec_pipe(int fds[2])
{
	if (pipe(fds) != 0)
		return (-1);
	if (io256_set_cloexec(fds[0]) != 0 ||
	    io256_set_cloexec(fds[1]) != 0 ||
	    io256_set_nonblock(fds[0]) != 0 ||
	    io256_set_nonblock(fds[1]) != 0) {
		close(fds[0]);
		close(fds[1]);
		fds[0] = fds[1] = -1;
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
	memset(p, 0, sizeof *p);
	p->wake_pipe[0] = p->wake_pipe[1] = -1;
}

int
pane_poller_open(struct pane_poller *p)
{
	pane_poller_init_empty(p);
	if (open_nb_cloexec_pipe(p->wake_pipe) != 0) {
		log_debug("%s: wake pipe open failed: %s", __func__,
		    strerror(errno));
		return (-1);
	}
	pthread_mutex_init(&p->lock, NULL);
	p->lock_init = 1;
	return (0);
}

void
pane_poller_close(struct pane_poller *p)
{
	if (p->wake_pipe[0] >= 0) {
		close(p->wake_pipe[0]);
		p->wake_pipe[0] = -1;
	}
	if (p->wake_pipe[1] >= 0) {
		close(p->wake_pipe[1]);
		p->wake_pipe[1] = -1;
	}
	free(p->slots);
	p->slots = NULL;
	p->nslots = p->cap = 0;
	free(p->pfds);
	p->pfds = NULL;
	free(p->puserdata);
	p->puserdata = NULL;
	p->pcap = 0;
	if (p->lock_init) {
		pthread_mutex_destroy(&p->lock);
		p->lock_init = 0;
	}
}

int
pane_poller_add_disabled(struct pane_poller *p, int fd, void *udata)
{
	size_t	i;

	if (p->wake_pipe[0] < 0 || fd < 0) {
		errno = EBADF;
		return (-1);
	}
	pthread_mutex_lock(&p->lock);
	for (i = 0; i < p->nslots; i++) {
		if (p->slots[i].fd == fd) {
			p->slots[i].udata = udata;
			p->slots[i].armed = 0;
			pthread_mutex_unlock(&p->lock);
			return (0);
		}
	}
	if (p->nslots == p->cap) {
		size_t ncap = p->cap != 0 ? p->cap * 2 : 32;
		p->slots = xreallocarray(p->slots, ncap, sizeof *p->slots);
		p->cap = ncap;
	}
	p->slots[p->nslots].fd = fd;
	p->slots[p->nslots].udata = udata;
	p->slots[p->nslots].armed = 0;
	p->nslots++;
	pthread_mutex_unlock(&p->lock);
	return (0);
}

void
pane_poller_del(struct pane_poller *p, int fd)
{
	size_t	i;

	if (p->wake_pipe[0] < 0 || fd < 0)
		return;
	pthread_mutex_lock(&p->lock);
	for (i = 0; i < p->nslots; i++) {
		if (p->slots[i].fd == fd) {
			p->slots[i] = p->slots[p->nslots - 1];
			p->nslots--;
			break;
		}
	}
	pthread_mutex_unlock(&p->lock);
}

int
pane_poller_rearm_oneshot(struct pane_poller *p, int fd, void *udata)
{
	size_t	i;
	int	found = 0, need_wake = 0;

	if (p->wake_pipe[0] < 0 || fd < 0) {
		errno = EBADF;
		return (-1);
	}
	pthread_mutex_lock(&p->lock);
	for (i = 0; i < p->nslots; i++) {
		if (p->slots[i].fd == fd) {
			p->slots[i].udata = udata;
			if (!p->slots[i].armed) {
				p->slots[i].armed = 1;
				need_wake = 1;
			}
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&p->lock);
	if (need_wake)
		pipe_poke(p->wake_pipe[1]);
	if (!found) {
		errno = ENOENT;
		return (-1);
	}
	return (0);
}

void
pane_poller_wake(struct pane_poller *p)
{
	pipe_poke(p->wake_pipe[1]);
}

int
pane_poller_wait(struct pane_poller *p, void **out_udata, int max_events,
    int timeout_ms)
{
	size_t	nfds, i, j;
	int	rc, out = 0;

	pthread_mutex_lock(&p->lock);
	if (p->nslots + 1 > p->pcap) {
		size_t ncap = p->nslots + 16;
		p->pfds = xreallocarray(p->pfds, ncap, sizeof *p->pfds);
		p->puserdata = xreallocarray(p->puserdata, ncap,
		    sizeof *p->puserdata);
		p->pcap = ncap;
	}
	p->pfds[0].fd = p->wake_pipe[0];
	p->pfds[0].events = POLLIN;
	p->pfds[0].revents = 0;
	p->puserdata[0] = NULL;
	nfds = 1;
	for (i = 0; i < p->nslots; i++) {
		if (!p->slots[i].armed)
			continue;
		p->pfds[nfds].fd = p->slots[i].fd;
		p->pfds[nfds].events = POLLIN;
		p->pfds[nfds].revents = 0;
		p->puserdata[nfds] = p->slots[i].udata;
		nfds++;
	}
	pthread_mutex_unlock(&p->lock);

	rc = poll(p->pfds, (nfds_t)nfds, timeout_ms);
	if (rc < 0) {
		if (errno == EINTR)
			return (0);
		return (-1);
	}
	if (rc == 0)
		return (0);

	if (p->pfds[0].revents & POLLIN)
		pipe_drain(p->wake_pipe[0]);

	/* Disarm fired FDs (one-shot semantics) and collect ready udata. */
	pthread_mutex_lock(&p->lock);
	for (i = 1; i < nfds && out < max_events; i++) {
		if (p->pfds[i].revents == 0)
			continue;
		for (j = 0; j < p->nslots; j++) {
			if (p->slots[j].fd == p->pfds[i].fd &&
			    p->slots[j].udata == p->puserdata[i]) {
				if (p->slots[j].armed) {
					p->slots[j].armed = 0;
					if (!(p->pfds[i].revents & POLLNVAL))
						out_udata[out++] =
						    p->puserdata[i];
				}
				break;
			}
		}
	}
	pthread_mutex_unlock(&p->lock);
	return (out);
}

const char *
pane_poller_thread_name(void)
{
	return ("tmux-poll");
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
