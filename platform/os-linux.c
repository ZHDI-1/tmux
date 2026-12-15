/* $OpenBSD$ */

/*
 * Linux platform backend (platform/os-linux.c).
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#if defined(HAVE_MEMFD_CREATE) || defined(SYS_memfd_create)
#include <linux/memfd.h>
#endif
#if defined(HAVE_PRCTL)
#include <sys/prctl.h>
#endif
#if defined(HAVE_SPAWN_H)
#include <spawn.h>
#endif

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "platform/internal.h"

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

char *
os_get_proc_name(int fd, __unused char *tty)
{
	FILE	*f;
	char	*path, *buf;
	size_t	 len;
	int	 ch;
	pid_t	 pgrp;

	if ((pgrp = tcgetpgrp(fd)) == -1)
		return (NULL);

	xasprintf(&path, "/proc/%lld/cmdline", (long long)pgrp);
	if ((f = fopen(path, "r")) == NULL) {
		free(path);
		return (NULL);
	}
	free(path);

	len = 0;
	buf = NULL;
	while ((ch = fgetc(f)) != EOF) {
		if (ch == '\0')
			break;
		buf = xrealloc(buf, len + 2);
		buf[len++] = ch;
	}
	if (buf != NULL)
		buf[len] = '\0';

	fclose(f);
	return (buf);
}

char *
os_get_proc_cwd(int fd)
{
	static char	 target[MAXPATHLEN + 1];
	char		*path;
	pid_t		 pgrp, sid;
	ssize_t		 n;

	if ((pgrp = tcgetpgrp(fd)) == -1)
		return (NULL);

	xasprintf(&path, "/proc/%lld/cwd", (long long)pgrp);
	n = readlink(path, target, MAXPATHLEN);
	free(path);

	if (n == -1 && ioctl(fd, TIOCGSID, &sid) != -1) {
		xasprintf(&path, "/proc/%lld/cwd", (long long)sid);
		n = readlink(path, target, MAXPATHLEN);
		free(path);
	}

	if (n > 0) {
		target[n] = '\0';
		return (target);
	}
	return (NULL);
}

struct event_base *
os_event_init(void)
{
	struct event_base	*base;

	/* On Linux, epoll doesn't work on /dev/null (yes, really). */
	setenv("EVENT_NOEPOLL", "1", 1);

	base = event_init();
	unsetenv("EVENT_NOEPOLL");
	return (base);
}

void
os_set_thread_name(const char *name)
{
#if defined(HAVE_PRCTL) && defined(PR_SET_NAME)
	(void)prctl(PR_SET_NAME, name, 0, 0, 0);
#else
	(void)name;
#endif
}

void *
os_mmap_dontfork(size_t len)
{
#if defined(MADV_DONTFORK)
	void	*mem;

	mem = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	if (mem == MAP_FAILED)
		return (NULL);
	(void)madvise(mem, len, MADV_DONTFORK);
	return (mem);
#else
	(void)len;
	errno = ENOSYS;
	return (NULL);
#endif
}

int
os_get_self_exe(char *buf, size_t bufsz)
{
	return (os_posix_readlink_exe("/proc/self/exe", buf, bufsz, 1));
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
#if defined(TIOCGPTN)
	unsigned int	ptn = 0;

	/*
	 * TIOCGPTN succeeds strictly on PTY master (/dev/ptmx) FDs and fails
	 * with ENOTTY/EINVAL on PTY slaves (/dev/pts/N) or other TTYs.
	 */
	if (!isatty(fd) || ioctl(fd, TIOCGPTN, &ptn) != 0)
		return (0);
	return (1);
#else
	return (isatty(fd) ? 1 : 0);
#endif
}

int
os_backend_create_anon_file(const char *name)
{
#if defined(HAVE_MEMFD_CREATE) && defined(MFD_CLOEXEC)
	return (memfd_create(name != NULL ? name : "tmux-anon",
	    (unsigned int)MFD_CLOEXEC));
#elif defined(SYS_memfd_create) && defined(MFD_CLOEXEC)
	return ((int)syscall(SYS_memfd_create,
	    name != NULL ? name : "tmux-anon", (unsigned int)MFD_CLOEXEC));
#else
	(void)name;
	errno = ENOSYS;
	return (-1);
#endif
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
#if defined(HAVE_FEXECVE)
	(void)resolved_path;
	(void)expected_sb;
	fexecve(bin_fd, argv, envp);
	return (-1);
#else
	return (os_posix_exec_verified(bin_fd, resolved_path, expected_sb,
	    argv, envp));
#endif
}

int
os_backend_spawn_pinned(pid_t *out_pid, int bin_fd,
    const char *resolved_path, const struct stat *expected_sb,
    int stdin_fd, int stdout_fd, int stderr_fd,
    char *const argv[], char *const envp[])
{
#if defined(HAVE_SPAWN_H) && defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP)
	char				fdpath[64];
	posix_spawn_file_actions_t	actions;
	posix_spawnattr_t		attr;
	sigset_t			empty;
	int				err;

	/*
	 * Execute the exact pinned inode via /proc/self/fd/3 when /proc is
	 * accessible so the probed image matches final fexecve(), while still
	 * closing all extra server FDs (>= 4) via addclosefrom_np(4).
	 */
	xsnprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", bin_fd);
	if (bin_fd >= 4 && access(fdpath, X_OK) == 0) {
		if ((err = posix_spawn_file_actions_init(&actions)) != 0)
			return (err);
		if ((err = posix_spawnattr_init(&attr)) != 0) {
			posix_spawn_file_actions_destroy(&actions);
			return (err);
		}
		sigemptyset(&empty);
		err = posix_spawnattr_setsigmask(&attr, &empty);
		if (err == 0)
			err = posix_spawnattr_setflags(&attr,
			    POSIX_SPAWN_SETSIGMASK);
		if (err == 0)
			err = posix_spawn_file_actions_adddup2(&actions,
			    stdin_fd, STDIN_FILENO);
		if (err == 0)
			err = posix_spawn_file_actions_adddup2(&actions,
			    stdout_fd, STDOUT_FILENO);
		if (err == 0)
			err = posix_spawn_file_actions_adddup2(&actions,
			    stderr_fd, STDERR_FILENO);
		if (err == 0)
			err = posix_spawn_file_actions_adddup2(&actions,
			    bin_fd, 3);
		if (err == 0)
			err = posix_spawn_file_actions_addclosefrom_np(&actions,
			    4);
		if (err == 0)
			err = posix_spawn(out_pid, "/proc/self/fd/3", &actions,
			    &attr, argv, envp);
		posix_spawn_file_actions_destroy(&actions);
		posix_spawnattr_destroy(&attr);
		return (err);
	}
#endif
	return (os_posix_spawn_pinned(out_pid, bin_fd, resolved_path,
	    expected_sb, stdin_fd, stdout_fd, stderr_fd, argv, envp));
}
