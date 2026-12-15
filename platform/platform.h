/* $OpenBSD$ */

/*
 * Unified cross-platform OS abstraction layer (platform/).
 *
 * Public header: completely free of OS #ifdefs and platform-specific headers.
 * Shared POSIX logic lives in platform/posix.c; OS-specific implementations
 * live in platform/os-{linux,darwin,bsd,posix}.c (selected at configure time).
 */

#ifndef TMUX_PLATFORM_H
#define TMUX_PLATFORM_H

#include <sys/types.h>
#include <sys/stat.h>

#include <signal.h>
#include <stddef.h>

struct event_base;

/* Process inspection & event-loop initialization (formerly osdep-*.c). */
char			*os_get_proc_name(int, char *);
char			*os_get_proc_cwd(int);
struct event_base	*os_event_init(void);

/* Descriptor, thread, and memory primitives. */
int	os_set_cloexec(int);
int	os_set_nonblock(int);
int	os_dupfd_cloexec(int, int);
void	os_set_thread_name(const char *);
void	*os_mmap_dontfork(size_t);
void	 os_munmap_dontfork(void *, size_t);

/* Security, executable pinning, and live-upgrade primitives. */
int	os_has_peer_cred(void);
int	os_get_self_exe(char *, size_t);
int	os_is_listening_unix_socket(int);
int	os_is_pty_master(int);
int	os_stat_unchanged(const struct stat *, const struct stat *);
int	os_create_anon_file(const char *);
int	os_open_exec_binary(const char *, int, struct stat *, char **);
int	os_exec_pinned(int, const char *, const struct stat *,
	    char *const *, char *const *);
int	os_spawn_pinned_binary(pid_t *, int, const char *,
	    const struct stat *, int, int, int, char *const *, char *const *);

/* Fast shell spawning without fork() page-table duplication. */
int	os_spawn_shell_supported(void);
int	os_spawn_shell_at(pid_t *, const char *, char *, const char *,
	    const char *, char *const *, int, int, const sigset_t *);

#endif /* TMUX_PLATFORM_H */
