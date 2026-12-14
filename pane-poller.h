/* $OpenBSD$ */

/*
 * Compile-time selected I/O poller and cross-thread Main wakeup channel
 * for PaneActor (pane-actor.c).
 *
 * Backends:
 *   - PANE_POLLER_EPOLL  (pane-poller-epoll.c)  : Linux epoll + eventfd
 *   - PANE_POLLER_KQUEUE (pane-poller-kqueue.c) : macOS/BSD kqueue + EVFILT_USER/pipe
 *   - PANE_POLLER_POLL   (pane-poller-poll.c)   : Portable POSIX poll + pipe
 */

#ifndef PANE_POLLER_H
#define PANE_POLLER_H

#include <pthread.h>
#include <stddef.h>

#if defined(PANE_POLLER_EPOLL)
struct pollfd;
struct pane_poller_ovslot {
	int		 fd;
	void		*udata;
	int		 armed;
};

struct pane_poller {
	int				 epoll_fd;
	int				 wake_efd;
	int				 lock_init;
	pthread_mutex_t			 ov_lock;
	struct pane_poller_ovslot	*ov_slots;
	size_t				 ov_count; /* atomic acquire/release */
	size_t				 ov_cap;
	struct pollfd			*ov_pfds;
	void				**ov_udata;
	size_t				 ov_pcap;
};

struct pane_notify {
	int		 efd;
};
#elif defined(PANE_POLLER_KQUEUE)
struct pane_poller {
	int		 kq_fd;
};

struct pane_notify {
	int		 pipe_fd[2];
};
#else
#ifndef PANE_POLLER_POLL
#define PANE_POLLER_POLL 1
#endif
struct pollfd;
struct pane_poller_slot {
	int		 fd;
	void		*udata;
	int		 armed;
};

struct pane_poller {
	int			 wake_pipe[2];
	int			 lock_init;
	pthread_mutex_t		 lock;
	struct pane_poller_slot	*slots;
	size_t			 nslots;
	size_t			 cap;
	struct pollfd		*pfds;
	void			**puserdata;
	size_t			 pcap;
};

struct pane_notify {
	int		 pipe_fd[2];
};
#endif

/* Poller API (dispatcher thread + thread-safe rearm/wake). */
void		 pane_poller_init_empty(struct pane_poller *);
int		 pane_poller_open(struct pane_poller *);
void		 pane_poller_close(struct pane_poller *);
int		 pane_poller_add_disabled(struct pane_poller *, int, void *);
void		 pane_poller_del(struct pane_poller *, int);
int		 pane_poller_rearm_oneshot(struct pane_poller *, int, void *);
void		 pane_poller_wake(struct pane_poller *);
int		 pane_poller_wait(struct pane_poller *, void **, int, int);
const char	*pane_poller_thread_name(void);
int		 pane_poller_probe(char **);

/* Cross-thread coalesced wakeup channel into Main libevent loop. */
void		 pane_notify_init_empty(struct pane_notify *);
int		 pane_notify_open(struct pane_notify *);
int		 pane_notify_read_fd(const struct pane_notify *);
void		 pane_notify_poke(struct pane_notify *);
void		 pane_notify_drain(struct pane_notify *);
void		 pane_notify_close(struct pane_notify *);

#endif /* PANE_POLLER_H */
