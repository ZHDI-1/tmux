/* $OpenBSD$ */

/*
 * Private contract between platform/posix.c (shared POSIX orchestration) and
 * the compile-time selected OS backend platform/os-{linux,darwin,bsd,posix}.c.
 */

#ifndef TMUX_PLATFORM_INTERNAL_H
#define TMUX_PLATFORM_INTERNAL_H

#include "platform/platform.h"

/*
 * Hooks implemented by each OS backend (platform/os-{linux,darwin,bsd,posix}.c).
 */

/* Called after posix.c verified open AF_UNIX SOCK_STREAM socket. */
int	os_backend_socket_is_listening(int);

/* Called after posix.c verified open S_ISCHR descriptor. */
int	os_backend_is_pty_master(int);

/* Optional in-memory anonymous file (e.g. memfd); return -1 for temp fallback. */
int	os_backend_create_anon_file(const char *);

/* Optional reopen for exec (e.g. FreeBSD O_EXEC); return ro_fd unchanged otherwise. */
int	os_backend_reopen_exec(const char *, int, const struct stat *, char **);

/* Called after posix.c verified bin_fd fstat() == expected_sb. */
int	os_backend_exec_pinned(int, const char *, const struct stat *,
	    char *const *, char *const *);

/* Called after posix.c verified bin_fd fstat() == expected_sb and valid fds. */
int	os_backend_spawn_pinned(pid_t *, int, const char *,
	    const struct stat *, int, int, int, char *const *, char *const *);

/*
 * Reusable shared POSIX helpers implemented in platform/posix.c for backends.
 */
int	os_posix_readlink_exe(const char *, char *, size_t, int);
int	os_posix_socket_is_listening_sockopt(int);
int	os_posix_socket_is_unconnected(int);
int	os_posix_exec_verified(int, const char *, const struct stat *,
	    char *const *, char *const *);
int	os_posix_spawn_pinned(pid_t *, int, const char *,
	    const struct stat *, int, int, int, char *const *, char *const *);

#endif /* TMUX_PLATFORM_INTERNAL_H */
