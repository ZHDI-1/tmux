/* $OpenBSD$ */

/*
 * Compile-time selected I/O poller and cross-thread Main wakeup channel
 * (platform/poller.h).
 *
 * Backends:
 *   - PANE_POLLER_EPOLL  (platform/poller-epoll.c)  : Linux epoll + eventfd
 *   - PANE_POLLER_KQUEUE (platform/poller-kqueue.c) : macOS/BSD kqueue + EVFILT_USER/pipe
 *   - PANE_POLLER_POLL   (platform/poller-poll.c)   : Portable POSIX poll + pipe
 */

#ifndef TMUX_PLATFORM_POLLER_H
#define TMUX_PLATFORM_POLLER_H

#include <pthread.h>
#include <stddef.h>

#if defined(PANE_POLLER_EPOLL)
struct pollfd;
struct os_poller_ovslot {
	int		 fd;
	void		*udata;
	int		 armed;
};

struct os_poller {
	int				 epoll_fd;
	int				 wake_efd;
	int				 lock_init;
	pthread_mutex_t			 ov_lock;
	struct os_poller_ovslot		*ov_slots;
	size_t				 ov_count; /* atomic acquire/release */
	size_t				 ov_cap;
	struct pollfd			*ov_pfds;
	void				**ov_udata;
	size_t				 ov_pcap;
};

struct os_notify {
	int		 efd;
};
#elif defined(PANE_POLLER_KQUEUE)
struct os_poller {
	int		 kq_fd;
};

struct os_notify {
	int		 pipe_fd[2];
};
#else
#ifndef PANE_POLLER_POLL
#define PANE_POLLER_POLL 1
#endif
struct pollfd;
struct os_poller_slot {
	int		 fd;
	void		*udata;
	int		 armed;
};

struct os_poller {
	int			 wake_pipe[2];
	int			 lock_init;
	pthread_mutex_t		 lock;
	struct os_poller_slot	*slots;
	size_t			 nslots;
	size_t			 cap;
	struct pollfd		*pfds;
	void			**puserdata;
	size_t			 pcap;
};

struct os_notify {
	int		 pipe_fd[2];
};
#endif

/* Poller API (dispatcher thread + thread-safe rearm/wake). */
void		 os_poller_init_empty(struct os_poller *);
int		 os_poller_open(struct os_poller *);
void		 os_poller_close(struct os_poller *);
int		 os_poller_add_disabled(struct os_poller *, int, void *);
void		 os_poller_del(struct os_poller *, int);
int		 os_poller_rearm_oneshot(struct os_poller *, int, void *);
void		 os_poller_wake(struct os_poller *);
int		 os_poller_wait(struct os_poller *, void **, int, int);
const char	*os_poller_thread_name(void);
int		 os_poller_probe(char **);

/* Cross-thread coalesced wakeup channel into Main libevent loop. */
void		 os_notify_init_empty(struct os_notify *);
int		 os_notify_open(struct os_notify *);
int		 os_notify_read_fd(const struct os_notify *);
void		 os_notify_poke(struct os_notify *);
void		 os_notify_drain(struct os_notify *);
void		 os_notify_close(struct os_notify *);

#endif /* TMUX_PLATFORM_POLLER_H */
