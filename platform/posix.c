/* $OpenBSD$ */

/*
 * Shared POSIX orchestration layer for platform/platform.h.
 *
 * Implements all OS-independent validation, stat comparison, binary header
 * checks, $TMPDIR anonymous file fallback, and feature-driven posix_spawn
 * helpers, delegating truly OS-divergent kernel hooks to
 * platform/os-{linux,darwin,bsd,posix}.c via platform/internal.h.
 */

#include <sys/types.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>

#if defined(HAVE_SPAWN_H)
#include <spawn.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "platform/internal.h"

int
os_set_cloexec(int fd)
{
	int	flags;

	if (fd < 0)
		return (0);
	flags = fcntl(fd, F_GETFD);
	if (flags == -1)
		return (-1);
	if (!(flags & FD_CLOEXEC) &&
	    fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == -1)
		return (-1);
	return (0);
}

int
os_set_nonblock(int fd)
{
	int	flags;

	if (fd < 0)
		return (0);
	flags = fcntl(fd, F_GETFL);
	if (flags == -1)
		return (-1);
	if (!(flags & O_NONBLOCK) &&
	    fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1)
		return (-1);
	return (0);
}

int
os_dupfd_cloexec(int fd, int min_fd)
{
	if (fd < 0 || min_fd < 0) {
		errno = EBADF;
		return (-1);
	}
#if defined(F_DUPFD_CLOEXEC)
	return (fcntl(fd, F_DUPFD_CLOEXEC, min_fd));
#else
	{
		int	dupfd, saved_errno;

		dupfd = fcntl(fd, F_DUPFD, min_fd);
		if (dupfd == -1)
			return (-1);
		if (os_set_cloexec(dupfd) != 0) {
			saved_errno = errno;
			close(dupfd);
			errno = saved_errno;
			return (-1);
		}
		return (dupfd);
	}
#endif
}

void
os_munmap_dontfork(void *addr, size_t len)
{
	if (addr != NULL && len > 0)
		(void)munmap(addr, len);
}

int
os_has_peer_cred(void)
{
#if defined(HAVE_GETPEEREID) || defined(HAVE_SO_PEERCRED) || \
    defined(HAVE_GETPEERUCRED)
	return (1);
#else
	return (0);
#endif
}

int
os_posix_readlink_exe(const char *linkpath, char *buf, size_t bufsz,
    int strip_deleted)
{
	static const char	deleted[] = " (deleted)";
	ssize_t			n;
	size_t			len;

	if (buf == NULL || bufsz < 2) {
		errno = EINVAL;
		return (-1);
	}
	n = readlink(linkpath, buf, bufsz - 1);
	if (n <= 0)
		return (-1);
	if ((size_t)n >= bufsz - 1) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	buf[n] = '\0';
	if (strip_deleted) {
		len = (size_t)n;
		if (len > sizeof deleted - 1 &&
		    strcmp(buf + len - (sizeof deleted - 1), deleted) == 0)
			buf[len - (sizeof deleted - 1)] = '\0';
	}
	if (buf[0] != '/') {
		errno = EINVAL;
		return (-1);
	}
	return (0);
}

/*
 * Try getsockopt(SO_ACCEPTCONN). Returns:
 *   1 if listening, 0 if definitely not listening, -1 if option unsupported.
 */
int
os_posix_socket_is_listening_sockopt(int fd)
{
#if defined(SO_ACCEPTCONN)
	int		sock_listen = 0;
	socklen_t	optlen = sizeof sock_listen;

	if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &sock_listen,
	    &optlen) == 0)
		return (sock_listen != 0 ? 1 : 0);
	if (errno == ENOPROTOOPT || errno == EOPNOTSUPP)
		return (-1);
	return (0);
#else
	(void)fd;
	return (-1);
#endif
}

int
os_posix_socket_is_unconnected(int fd)
{
	struct sockaddr_storage	peer;
	socklen_t		plen = sizeof peer;

	memset(&peer, 0, sizeof peer);
	if (getpeername(fd, (struct sockaddr *)&peer, &plen) == -1 &&
	    errno == ENOTCONN)
		return (1);
	return (0);
}

int
os_is_listening_unix_socket(int fd)
{
	struct stat		sb;
	struct sockaddr_storage	ss;
	socklen_t		slen = sizeof ss;
	int			sock_type = 0;
	socklen_t		optlen = sizeof sock_type;

	if (fd < 0 || fcntl(fd, F_GETFD) == -1)
		return (0);
	if (fstat(fd, &sb) != 0 || !S_ISSOCK(sb.st_mode))
		return (0);
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &sock_type, &optlen) != 0 ||
	    sock_type != SOCK_STREAM)
		return (0);
	memset(&ss, 0, sizeof ss);
	if (getsockname(fd, (struct sockaddr *)&ss, &slen) != 0 ||
	    ss.ss_family != AF_UNIX)
		return (0);

	return (os_backend_socket_is_listening(fd));
}

int
os_is_pty_master(int fd)
{
	struct stat	sb;

	if (fd < 0 || fcntl(fd, F_GETFD) == -1)
		return (0);
	if (fstat(fd, &sb) != 0 || !S_ISCHR(sb.st_mode))
		return (0);

	return (os_backend_is_pty_master(fd));
}

int
os_stat_unchanged(const struct stat *a, const struct stat *b)
{
	if (a == NULL || b == NULL)
		return (0);
	if (a->st_dev != b->st_dev || a->st_ino != b->st_ino ||
	    a->st_size != b->st_size || a->st_mode != b->st_mode ||
	    a->st_uid != b->st_uid || a->st_gid != b->st_gid)
		return (0);
#if defined(HAVE_STRUCT_STAT_ST_MTIM)
	if (a->st_mtim.tv_sec != b->st_mtim.tv_sec ||
	    a->st_mtim.tv_nsec != b->st_mtim.tv_nsec ||
	    a->st_ctim.tv_sec != b->st_ctim.tv_sec ||
	    a->st_ctim.tv_nsec != b->st_ctim.tv_nsec)
		return (0);
#elif defined(HAVE_STRUCT_STAT_ST_MTIMESPEC)
	if (a->st_mtimespec.tv_sec != b->st_mtimespec.tv_sec ||
	    a->st_mtimespec.tv_nsec != b->st_mtimespec.tv_nsec ||
	    a->st_ctimespec.tv_sec != b->st_ctimespec.tv_sec ||
	    a->st_ctimespec.tv_nsec != b->st_ctimespec.tv_nsec)
		return (0);
#else
	if (a->st_mtime != b->st_mtime || a->st_ctime != b->st_ctime)
		return (0);
#endif
	return (1);
}

int
os_create_anon_file(const char *name)
{
	int		fd, saved_errno;
	const char	*tmpdir;
	char		*path;
	struct stat	sb;
	size_t		tlen;

	fd = os_backend_create_anon_file(name);
	if (fd != -1)
		return (fd);

	/* Portable fallback: 0600 unlinked temp file in $TMPDIR or /tmp. */
	tmpdir = getenv("TMPDIR");
	if (tmpdir == NULL || tmpdir[0] != '/')
		tmpdir = _PATH_TMP;
	tlen = strlen(tmpdir);
	while (tlen > 1 && tmpdir[tlen - 1] == '/')
		tlen--;
	xasprintf(&path, "%.*s/%s.XXXXXX", (int)tlen, tmpdir,
	    name != NULL && *name != '\0' ? name : "tmux-anon");

	fd = mkstemp(path);
	if (fd == -1) {
		saved_errno = errno;
		free(path);
		errno = saved_errno;
		return (-1);
	}
	if (fchmod(fd, 0600) != 0 ||
	    unlink(path) != 0 ||
	    fstat(fd, &sb) != 0 || sb.st_nlink != 0 ||
	    os_set_cloexec(fd) != 0) {
		saved_errno = errno != 0 ? errno : EPERM;
		unlink(path);
		close(fd);
		free(path);
		errno = saved_errno;
		return (-1);
	}
	free(path);
	return (fd);
}

int
os_open_exec_binary(const char *resolved_path, int min_fd,
    struct stat *out_sb, char **err_reason)
{
	struct stat	sb;
	unsigned char	magic[2];
	ssize_t		nr;
	int		fd, dupfd, saved_errno;

	if (err_reason != NULL)
		*err_reason = NULL;
	if (out_sb != NULL)
		memset(out_sb, 0, sizeof *out_sb);

	if (resolved_path == NULL || resolved_path[0] != '/') {
		if (err_reason != NULL)
			xasprintf(err_reason, "invalid executable path");
		errno = EINVAL;
		return (-1);
	}

	/*
	 * Open non-blocking so a FIFO without a writer can NEVER stall the
	 * caller before fstat() rejects non-regular files.
	 */
	fd = open(resolved_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd == -1) {
		saved_errno = errno;
		if (err_reason != NULL)
			xasprintf(err_reason, "cannot open %s: %s",
			    resolved_path, strerror(saved_errno));
		errno = saved_errno;
		return (-1);
	}
	if (fstat(fd, &sb) != 0) {
		saved_errno = errno;
		if (err_reason != NULL)
			xasprintf(err_reason, "cannot stat %s: %s",
			    resolved_path, strerror(saved_errno));
		close(fd);
		errno = saved_errno;
		return (-1);
	}
	if (!S_ISREG(sb.st_mode)) {
		if (err_reason != NULL)
			xasprintf(err_reason, "%s is not a regular file",
			    resolved_path);
		close(fd);
		errno = EACCES;
		return (-1);
	}

	/*
	 * Reject shebang scripts and unreadable/truncated files uniformly on
	 * every platform so native executable guarantees and fexecve()
	 * semantics match across Linux, macOS, and BSDs.
	 */
	nr = pread(fd, magic, sizeof magic, 0);
	if (nr < (ssize_t)sizeof magic) {
		saved_errno = nr < 0 ? errno : ENOEXEC;
		if (err_reason != NULL)
			xasprintf(err_reason, "cannot read %s header: %s",
			    resolved_path,
			    nr < 0 ? strerror(saved_errno) : "too short");
		close(fd);
		errno = saved_errno;
		return (-1);
	}
	if (magic[0] == '#' && magic[1] == '!') {
		if (err_reason != NULL)
			xasprintf(err_reason,
			    "%s is a script; native executable required",
			    resolved_path);
		close(fd);
		errno = ENOEXEC;
		return (-1);
	}

	if ((sb.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0 ||
	    access(resolved_path, X_OK) != 0) {
		saved_errno = errno != 0 ? errno : EACCES;
		if (err_reason != NULL)
			xasprintf(err_reason, "%s is not executable: %s",
			    resolved_path, strerror(saved_errno));
		close(fd);
		errno = saved_errno;
		return (-1);
	}

	fd = os_backend_reopen_exec(resolved_path, fd, &sb, err_reason);
	if (fd == -1)
		return (-1);

	if (min_fd > 0 && fd < min_fd) {
		dupfd = os_dupfd_cloexec(fd, min_fd);
		if (dupfd == -1) {
			saved_errno = errno;
			if (err_reason != NULL)
				xasprintf(err_reason,
				    "cannot dup executable fd: %s",
				    strerror(saved_errno));
			close(fd);
			errno = saved_errno;
			return (-1);
		}
		close(fd);
		fd = dupfd;
	}

	if (out_sb != NULL)
		*out_sb = sb;
	return (fd);
}

int
os_posix_exec_verified(int bin_fd, const char *resolved_path,
    const struct stat *expected_sb, char *const argv[], char *const envp[])
{
	struct stat	path_sb;

	(void)bin_fd;
	if (resolved_path == NULL || resolved_path[0] != '/') {
		errno = EINVAL;
		return (-1);
	}
	if (stat(resolved_path, &path_sb) != 0)
		return (-1);
	if (!os_stat_unchanged(&path_sb, expected_sb)) {
		errno = ETXTBSY;
		return (-1);
	}
	execve(resolved_path, argv, envp);
	return (-1);
}

int
os_exec_pinned(int bin_fd, const char *resolved_path,
    const struct stat *expected_sb, char *const argv[], char *const envp[])
{
	struct stat	cur_sb;

	if (bin_fd < 0 || expected_sb == NULL || argv == NULL || envp == NULL) {
		errno = EINVAL;
		return (-1);
	}
	if (fstat(bin_fd, &cur_sb) != 0)
		return (-1);
	if (!os_stat_unchanged(&cur_sb, expected_sb)) {
		errno = ETXTBSY;
		return (-1);
	}

	return (os_backend_exec_pinned(bin_fd, resolved_path, expected_sb,
	    argv, envp));
}

int
os_posix_spawn_pinned(pid_t *out_pid, int bin_fd,
    const char *resolved_path, const struct stat *expected_sb,
    int stdin_fd, int stdout_fd, int stderr_fd,
    char *const argv[], char *const envp[])
{
#if defined(HAVE_SPAWN_H) && \
    (defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP) || \
     defined(POSIX_SPAWN_CLOEXEC_DEFAULT))
	posix_spawn_file_actions_t	actions;
	posix_spawnattr_t		attr;
	sigset_t			empty;
	struct stat			path_sb;
	short				spawn_flags;
	int				err;

	(void)bin_fd;
	if (stat(resolved_path, &path_sb) != 0)
		return (errno);
	if (!os_stat_unchanged(&path_sb, expected_sb))
		return (ETXTBSY);

	if ((err = posix_spawn_file_actions_init(&actions)) != 0)
		return (err);
	if ((err = posix_spawnattr_init(&attr)) != 0) {
		posix_spawn_file_actions_destroy(&actions);
		return (err);
	}

	sigemptyset(&empty);
	spawn_flags = POSIX_SPAWN_SETSIGMASK;
#if !defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP) && \
    defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
	spawn_flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
	err = posix_spawnattr_setsigmask(&attr, &empty);
	if (err == 0)
		err = posix_spawnattr_setflags(&attr, spawn_flags);
	if (err == 0)
		err = posix_spawn_file_actions_adddup2(&actions, stdin_fd,
		    STDIN_FILENO);
	if (err == 0)
		err = posix_spawn_file_actions_adddup2(&actions, stdout_fd,
		    STDOUT_FILENO);
	if (err == 0)
		err = posix_spawn_file_actions_adddup2(&actions, stderr_fd,
		    STDERR_FILENO);
#if defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP)
	if (err == 0)
		err = posix_spawn_file_actions_addclosefrom_np(&actions,
		    STDERR_FILENO + 1);
#endif
	if (err == 0)
		err = posix_spawn(out_pid, resolved_path, &actions, &attr,
		    argv, envp);

	posix_spawn_file_actions_destroy(&actions);
	posix_spawnattr_destroy(&attr);
	return (err);
#else
	/*
	 * Portable fork() fallback for OSes lacking both addclosefrom_np and
	 * POSIX_SPAWN_CLOEXEC_DEFAULT (e.g. OpenBSD, NetBSD, older glibc).
	 * Called only in quiescent single-threaded preflight mode.
	 */
	pid_t		pid;
	sigset_t	empty;
	int		use_in = stdin_fd, use_out = stdout_fd;
	int		use_err = stderr_fd, use_bin = bin_fd;

	pid = fork();
	if (pid == -1)
		return (errno);
	if (pid != 0) {
		*out_pid = pid;
		return (0);
	}

	sigemptyset(&empty);
	sigprocmask(SIG_SETMASK, &empty, NULL);

	if (use_in < 4 && (use_in = fcntl(use_in, F_DUPFD, 4)) == -1)
		_exit(127);
	if (use_out < 4 && (use_out = fcntl(use_out, F_DUPFD, 4)) == -1)
		_exit(127);
	if (use_err < 4 && (use_err = fcntl(use_err, F_DUPFD, 4)) == -1)
		_exit(127);
	if (use_bin < 4 && (use_bin = fcntl(use_bin, F_DUPFD, 4)) == -1)
		_exit(127);

	if (dup2(use_in, STDIN_FILENO) == -1 ||
	    dup2(use_out, STDOUT_FILENO) == -1 ||
	    dup2(use_err, STDERR_FILENO) == -1)
		_exit(127);
	if (dup2(use_bin, 3) == -1 || os_set_cloexec(3) != 0)
		_exit(127);
	closefrom(4);

	os_backend_exec_pinned(3, resolved_path, expected_sb, argv, envp);
	_exit(127);
#endif
}

int
os_spawn_pinned_binary(pid_t *out_pid, int bin_fd,
    const char *resolved_path, const struct stat *expected_sb,
    int stdin_fd, int stdout_fd, int stderr_fd,
    char *const argv[], char *const envp[])
{
	struct stat	cur_sb;

	if (out_pid == NULL || bin_fd < 0 || resolved_path == NULL ||
	    expected_sb == NULL || stdin_fd < 0 || stdout_fd < 0 ||
	    stderr_fd < 0 || argv == NULL || envp == NULL)
		return (EINVAL);

	if (fstat(bin_fd, &cur_sb) != 0)
		return (errno);
	if (!os_stat_unchanged(&cur_sb, expected_sb))
		return (ETXTBSY);

	return (os_backend_spawn_pinned(out_pid, bin_fd, resolved_path,
	    expected_sb, stdin_fd, stdout_fd, stderr_fd, argv, envp));
}

int
os_spawn_shell_supported(void)
{
#if defined(HAVE_SPAWN_H) && \
    (defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR) || \
     defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR_NP)) && \
    (defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP) || \
     defined(POSIX_SPAWN_CLOEXEC_DEFAULT))
	return (1);
#else
	return (0);
#endif
}

int
os_spawn_shell_at(pid_t *out_pid, const char *shell, char *argv0,
    const char *cmd, const char *chdir_path, char *const envp[], int io_fd,
    int show_stderr, const sigset_t *sigmask)
{
#if defined(HAVE_SPAWN_H) && \
    (defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR) || \
     defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR_NP)) && \
    (defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP) || \
     defined(POSIX_SPAWN_CLOEXEC_DEFAULT))
	static const int		signals[] = {
		SIGPIPE, SIGTSTP, SIGINT, SIGQUIT, SIGHUP, SIGCHLD,
		SIGCONT, SIGTERM, SIGUSR1, SIGUSR2, SIGWINCH
	};
	posix_spawn_file_actions_t	actions;
	posix_spawnattr_t		attr;
	sigset_t			defaults;
	char				*argv[4];
	short				spawn_flags;
	size_t				i;
	int				err;

	argv[0] = argv0;
	argv[1] = (char *)"-c";
	argv[2] = (char *)cmd;
	argv[3] = NULL;

	sigemptyset(&defaults);
	for (i = 0; i < nitems(signals); i++)
		sigaddset(&defaults, signals[i]);

	if ((err = posix_spawnattr_init(&attr)) != 0)
		return (err);
	err = posix_spawnattr_setsigdefault(&attr, &defaults);
	if (err == 0 && sigmask != NULL)
		err = posix_spawnattr_setsigmask(&attr, sigmask);
	if (err == 0) {
		spawn_flags = POSIX_SPAWN_SETSIGDEF;
		if (sigmask != NULL)
			spawn_flags |= POSIX_SPAWN_SETSIGMASK;
#if !defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP) && \
    defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
		spawn_flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
		err = posix_spawnattr_setflags(&attr, spawn_flags);
	}
	if (err != 0) {
		posix_spawnattr_destroy(&attr);
		return (err);
	}

	if ((err = posix_spawn_file_actions_init(&actions)) != 0) {
		posix_spawnattr_destroy(&attr);
		return (err);
	}
	if (chdir_path != NULL) {
#if defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR)
		err = posix_spawn_file_actions_addchdir(&actions, chdir_path);
#else
		err = posix_spawn_file_actions_addchdir_np(&actions,
		    chdir_path);
#endif
	}
	if (err == 0)
		err = posix_spawn_file_actions_adddup2(&actions, io_fd,
		    STDIN_FILENO);
	if (err == 0)
		err = posix_spawn_file_actions_adddup2(&actions, io_fd,
		    STDOUT_FILENO);
	if (err == 0 && show_stderr)
		err = posix_spawn_file_actions_adddup2(&actions, io_fd,
		    STDERR_FILENO);
	else if (err == 0)
		err = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO,
		    _PATH_DEVNULL, O_RDWR, 0);
#if defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP)
	if (err == 0)
		err = posix_spawn_file_actions_addclosefrom_np(&actions,
		    STDERR_FILENO + 1);
#endif
	if (err == 0)
		err = posix_spawn(out_pid, shell, &actions, &attr, argv, envp);

	posix_spawn_file_actions_destroy(&actions);
	posix_spawnattr_destroy(&attr);
	return (err);
#else
	(void)out_pid;
	(void)shell;
	(void)argv0;
	(void)cmd;
	(void)chdir_path;
	(void)envp;
	(void)io_fd;
	(void)show_stderr;
	(void)sigmask;
	return (ENOSYS);
#endif
}
