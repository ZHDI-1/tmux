/* $OpenBSD$ */

/*
 * Generic POSIX fallback platform backend (platform/os-posix.c).
 */

#include <sys/types.h>
#include <sys/stat.h>

#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

#include "tmux.h"
#include "platform/internal.h"

char *
os_get_proc_name(__unused int fd, __unused char *tty)
{
	return (NULL);
}

char *
os_get_proc_cwd(__unused int fd)
{
	return (NULL);
}

struct event_base *
os_event_init(void)
{
	return (event_init());
}

void
os_set_thread_name(__unused const char *name)
{
}

void *
os_mmap_dontfork(__unused size_t len)
{
	errno = ENOSYS;
	return (NULL);
}

int
os_get_self_exe(char *buf, size_t bufsz)
{
	if (buf == NULL || bufsz < 2) {
		errno = EINVAL;
		return (-1);
	}
	buf[0] = '\0';
#if defined(__sun)
	return (os_posix_readlink_exe("/proc/self/path/a.out", buf, bufsz, 0));
#else
	errno = ENOSYS;
	return (-1);
#endif
}

int
os_backend_socket_is_listening(int fd)
{
	int	rc;

	rc = os_posix_socket_is_listening_sockopt(fd);
	if (rc >= 0)
		return (rc);
	return (os_posix_socket_is_unconnected(fd));
}

int
os_backend_is_pty_master(int fd)
{
	return (isatty(fd) ? 1 : 0);
}

int
os_backend_create_anon_file(__unused const char *name)
{
	errno = ENOSYS;
	return (-1);
}

int
os_backend_reopen_exec(__unused const char *resolved_path, int ro_fd,
    __unused const struct stat *sb, __unused char **err_reason)
{
	return (ro_fd);
}

int
os_backend_exec_pinned(int bin_fd, const char *resolved_path,
    const struct stat *expected_sb, char *const argv[], char *const envp[])
{
	return (os_posix_exec_verified(bin_fd, resolved_path, expected_sb,
	    argv, envp));
}

int
os_backend_spawn_pinned(pid_t *out_pid, int bin_fd,
    const char *resolved_path, const struct stat *expected_sb,
    int stdin_fd, int stdout_fd, int stderr_fd,
    char *const argv[], char *const envp[])
{
	return (os_posix_spawn_pinned(out_pid, bin_fd, resolved_path,
	    expected_sb, stdin_fd, stdout_fd, stderr_fd, argv, envp));
}
