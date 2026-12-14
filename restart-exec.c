/* $OpenBSD$ */

/*
 * In-place execve() handoff transport for tmux live upgrade.
 *
 * Security & reliability invariants:
 * - Startup control env vars (TMUX_RESTART_CHECK / TMUX_RESTART_HANDOFF) are
 *   captured and unsetenv()'d BEFORE global_environ is constructed.
 * - Target binary is canonicalized with realpath() and pinned via an
 *   O_RDONLY|O_CLOEXEC file descriptor used for both preflight and fexecve()
 *   on Linux (eliminating probe-to-exec TOCTOU).
 * - Preflight probe bounds BOTH pipe draining (continuing to drain excess
 *   output without deadlocking) AND waitpid() under a single monotonic deadline.
 * - All inherited FDs (listen_fd, checkpoint_fd, PTY masters) are normalized
 *   to >= 3, checked for uniqueness/roles, and verified on restore.
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/syscall.h>
#include <linux/memfd.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tmux.h"
#include "pane-actor.h"
#include "restart-exec.h"
#include "restart-format.h"
#include "restart-staging.h"

#define RESTART_PROBE_TIMEOUT_MS	15000
#define RESTART_EXEC_MAXARGV		32

static char			*restart_default_path;
static uint64_t			 restart_server_flags;

/* Captured & removed from libc environ at process startup before global_environ. */
static char			*restart_startup_check_nonce;
static char			*restart_startup_handoff;

/* Pinned target binary FD opened during preflight, moved into armed state. */
static int			 restart_probed_bin_fd = -1;
static char			*restart_probed_path;
static struct stat		 restart_probed_sb;

static int			 restart_armed;
static char			*restart_armed_path;
static int			 restart_armed_bin_fd = -1;
static struct stat		 restart_armed_sb;
static int			 restart_armed_ckpt_fd = -1;
static struct restart_fd_entry	*restart_armed_fds;
static size_t			 restart_armed_fd_count;
static uint32_t			 restart_armed_generation;

void
restart_exec_set_binary_path(const char *argv0)
{
	char	 resolved[PATH_MAX];
#ifdef __linux__
	ssize_t	 n;
	size_t	 len;
	static const char deleted[] = " (deleted)";
#endif

	free(restart_default_path);
	restart_default_path = NULL;

	if (argv0 != NULL && strchr(argv0, '/') != NULL &&
	    realpath(argv0, resolved) != NULL) {
		restart_default_path = xstrdup(resolved);
		return;
	}
#ifdef __linux__
	n = readlink("/proc/self/exe", resolved, sizeof resolved - 1);
	if (n > 0) {
		resolved[n] = '\0';
		len = strlen(resolved);
		if (len > sizeof deleted - 1 &&
		    strcmp(resolved + len - (sizeof deleted - 1),
		    deleted) == 0)
			resolved[len - (sizeof deleted - 1)] = '\0';
		restart_default_path = xstrdup(resolved);
		return;
	}
#endif
	if (argv0 != NULL)
		restart_default_path = xstrdup(argv0);
}

const char *
restart_exec_default_binary_path(void)
{
	return (restart_default_path);
}

void
restart_exec_set_server_flags(uint64_t flags)
{
	restart_server_flags = flags;
}

void
restart_exec_consume_startup_env(int argc, char **argv)
{
	const char	*v;
	int		 is_probe_argv = 0;

	free(restart_startup_check_nonce);
	restart_startup_check_nonce = NULL;
	free(restart_startup_handoff);
	restart_startup_handoff = NULL;

	/*
	 * Extract and remove internal live-upgrade control variables before
	 * tmux copies environ into global_environ, so no post-upgrade pane or
	 * job can ever inherit them. Restrict activation strictly to their
	 * explicit internal invocation roles (never plain 0-arg `tmux`).
	 */
	if (argc == 4 && strcmp(argv[1], "-S") == 0 &&
	    strcmp(argv[2], "/dev/null") == 0 &&
	    strcmp(argv[3], "has-session") == 0)
		is_probe_argv = 1;

	v = getenv(RESTART_ENV_CHECK);
	if (v != NULL && *v != '\0' && is_probe_argv && !isatty(STDIN_FILENO))
		restart_startup_check_nonce = xstrdup(v);
	if (v != NULL)
		unsetenv(RESTART_ENV_CHECK);

	v = getenv(RESTART_ENV_HANDOFF);
	if (v != NULL && strncmp(v, "v1:", 3) == 0 && argc >= 3) {
		int	i, saw_f_devnull = 0, bad_arg = 0;

		for (i = 1; i < argc; i++) {
			if (strcmp(argv[i], "-D") == 0 ||
			    strcmp(argv[i], "-v") == 0)
				continue;
			if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
				if (strcmp(argv[i + 1], "/dev/null") == 0)
					saw_f_devnull = 1;
				i++;
				continue;
			}
			if (strcmp(argv[i], "-S") == 0 && i + 1 < argc) {
				i++;
				continue;
			}
			bad_arg = 1;
			break;
		}
		if (saw_f_devnull && !bad_arg)
			restart_startup_handoff = xstrdup(v);
	}
	if (v != NULL)
		unsetenv(RESTART_ENV_HANDOFF);
}

int
restart_exec_checking(void)
{
	return (restart_startup_check_nonce != NULL);
}

int
restart_exec_activated(void)
{
	return (restart_startup_handoff != NULL);
}

void
restart_activation_set_fds(struct restart_activation *act,
    struct restart_fd_entry *fds, size_t count)
{
	if (act == NULL)
		return;
	free(act->fds);
	act->fds = fds;
	act->fd_count = count;
}

void
restart_activation_free(struct restart_activation *act)
{
	if (act == NULL)
		return;
	if (act->state_fd != -1) {
		close(act->state_fd);
		act->state_fd = -1;
	}
	free(act->fds);
	free(act);
}

static int
restart_parse_fd(const char *s, int *out)
{
	const char	*errstr;
	long long	 v;

	v = strtonum(s, 3, INT_MAX, &errstr);
	if (errstr != NULL)
		return (-1);
	*out = (int)v;
	return (0);
}

static void
restart_close_probed(void)
{
	if (restart_probed_bin_fd != -1) {
		close(restart_probed_bin_fd);
		restart_probed_bin_fd = -1;
	}
	free(restart_probed_path);
	restart_probed_path = NULL;
	memset(&restart_probed_sb, 0, sizeof restart_probed_sb);
}

static int
restart_stat_unchanged(const struct stat *a, const struct stat *b)
{
	if (a->st_dev != b->st_dev || a->st_ino != b->st_ino ||
	    a->st_size != b->st_size)
		return (0);
#if defined(__linux__) || defined(__OpenBSD__) || defined(__FreeBSD__) || \
    defined(__NetBSD__)
	if (a->st_mtim.tv_sec != b->st_mtim.tv_sec ||
	    a->st_mtim.tv_nsec != b->st_mtim.tv_nsec ||
	    a->st_ctim.tv_sec != b->st_ctim.tv_sec ||
	    a->st_ctim.tv_nsec != b->st_ctim.tv_nsec)
		return (0);
#else
	if (a->st_mtime != b->st_mtime || a->st_ctime != b->st_ctime)
		return (0);
#endif
	return (1);
}

static int
restart_open_verified_binary(const char *target_path, int *out_fd,
    char **out_resolved, struct stat *out_sb, char **cause)
{
	char		 resolved[PATH_MAX];
	struct stat	 sb;
	int		 fd, dupfd;

	*out_fd = -1;
	if (out_resolved != NULL)
		*out_resolved = NULL;
	if (out_sb != NULL)
		memset(out_sb, 0, sizeof *out_sb);

	if (target_path == NULL || *target_path == '\0') {
		xasprintf(cause, "no target binary path for restart");
		return (-1);
	}
	if (realpath(target_path, resolved) == NULL) {
		xasprintf(cause, "cannot resolve restart target %s: %s",
		    target_path, strerror(errno));
		return (-1);
	}
	/*
	 * Open non-blocking so a FIFO without a writer can NEVER stall the
	 * server main thread before fstat() rejects non-regular files.
	 */
	fd = open(resolved, O_RDONLY|O_NONBLOCK|O_CLOEXEC);
	if (fd == -1) {
		xasprintf(cause, "cannot open restart target %s: %s",
		    resolved, strerror(errno));
		return (-1);
	}
	if (fstat(fd, &sb) != 0) {
		xasprintf(cause, "cannot stat restart target %s: %s",
		    resolved, strerror(errno));
		close(fd);
		return (-1);
	}
	if (!S_ISREG(sb.st_mode)) {
		xasprintf(cause, "restart target %s is not a regular file",
		    resolved);
		close(fd);
		return (-1);
	}
#ifdef __linux__
	{
		unsigned char	magic[2];
		ssize_t		nr;

		/*
		 * Linux fexecve() on an O_CLOEXEC FD fails with ENOENT for #!
		 * scripts (fs/binfmt_script.c), whereas probe dup2(bin_fd, 3)
		 * clears CLOEXEC. Reject scripts or unreadable targets upfront
		 * so probe and handoff agree identically.
		 */
		nr = pread(fd, magic, sizeof magic, 0);
		if (nr < (ssize_t)sizeof magic) {
			xasprintf(cause,
			    "cannot read restart target %s header: %s",
			    resolved, nr < 0 ? strerror(errno) : "too short");
			close(fd);
			return (-1);
		}
		if (magic[0] == '#' && magic[1] == '!') {
			xasprintf(cause,
			    "restart target %s is a script; native executable "
			    "required", resolved);
			close(fd);
			return (-1);
		}
	}
#endif
	if ((sb.st_mode & (S_IXUSR|S_IXGRP|S_IXOTH)) == 0 ||
	    access(resolved, X_OK) != 0) {
		xasprintf(cause, "restart target %s is not executable: %s",
		    resolved, strerror(errno != 0 ? errno : EACCES));
		close(fd);
		return (-1);
	}
	/* Keep pinned binary FD >= 4 so probe can dup2(bin_fd, 3) + closefrom(4). */
	if (fd < 4) {
		dupfd = fcntl(fd, F_DUPFD_CLOEXEC, 4);
		if (dupfd == -1) {
			xasprintf(cause, "cannot dup restart target fd: %s",
			    strerror(errno));
			close(fd);
			return (-1);
		}
		close(fd);
		fd = dupfd;
	}
	*out_fd = fd;
	if (out_resolved != NULL)
		*out_resolved = xstrdup(resolved);
	if (out_sb != NULL)
		*out_sb = sb;
	return (0);
}

static int
restart_exec_detect_activation(uint64_t client_flags,
    struct restart_activation **out, int *listen_fd, char **cause)
{
	struct restart_activation	*act;
	char				*copy, *p, *tok_ver, *tok_l, *tok_s;
	char				*tok_g;
	const char			*errstr;
	long long			 gen;
	int				 lfd, sfd, sock_listen = 0;
	socklen_t			 optlen = sizeof sock_listen;
	struct stat			 sb;

	*out = NULL;
	*listen_fd = -1;

	act = xcalloc(1, sizeof *act);
	act->kind = RESTART_ACT_NONE;
	act->listen_fd = -1;
	act->state_fd = -1;

	if (restart_startup_handoff == NULL) {
		lfd = server_create_socket(client_flags, cause);
		if (lfd == -1) {
			free(act);
			return (-1);
		}
		act->listen_fd = lfd;
		*out = act;
		*listen_fd = lfd;
		return (0);
	}

	copy = restart_startup_handoff;
	restart_startup_handoff = NULL;

	p = copy;
	tok_ver = strsep(&p, ":");
	tok_l = strsep(&p, ":");
	tok_s = strsep(&p, ":");
	tok_g = strsep(&p, ":");
	if (tok_ver == NULL || tok_l == NULL || tok_s == NULL ||
	    tok_g == NULL || p != NULL || strcmp(tok_ver, "v1") != 0 ||
	    restart_parse_fd(tok_l, &lfd) != 0 ||
	    restart_parse_fd(tok_s, &sfd) != 0) {
		free(copy);
		free(act);
		xasprintf(cause, "malformed %s handoff descriptor",
		    RESTART_ENV_HANDOFF);
		return (-1);
	}
	gen = strtonum(tok_g, 0, UINT_MAX, &errstr);
	free(copy);
	if (errstr != NULL) {
		free(act);
		xasprintf(cause, "bad generation in %s", RESTART_ENV_HANDOFF);
		return (-1);
	}
	if (lfd == sfd) {
		free(act);
		xasprintf(cause, "listen and state descriptors collide (%d)",
		    lfd);
		return (-1);
	}
	if (fcntl(lfd, F_GETFD) == -1 || fstat(lfd, &sb) != 0 ||
	    !S_ISSOCK(sb.st_mode) ||
	    getsockopt(lfd, SOL_SOCKET, SO_ACCEPTCONN, &sock_listen,
	    &optlen) != 0 || !sock_listen) {
		free(act);
		xasprintf(cause, "inherited listen descriptor %d is not a "
		    "listening socket", lfd);
		return (-1);
	}
	if (fcntl(sfd, F_GETFD) == -1 || fstat(sfd, &sb) != 0 ||
	    !S_ISREG(sb.st_mode) || lseek(sfd, 0, SEEK_SET) == -1) {
		free(act);
		xasprintf(cause, "inherited state descriptor %d is not a "
		    "seekable regular file", sfd);
		return (-1);
	}
	if (fcntl(sfd, F_SETFD, FD_CLOEXEC) == -1 ||
	    fcntl(lfd, F_SETFD, FD_CLOEXEC) == -1) {
		free(act);
		xasprintf(cause, "cannot set CLOEXEC on inherited descriptors");
		return (-1);
	}
	setblocking(lfd, 0);

	act->kind = RESTART_ACT_RESTORE;
	act->listen_fd = lfd;
	act->state_fd = sfd;
	act->generation = (uint32_t)gen;

	log_debug("%s: inherited listen=%d state=%d generation=%u", __func__,
	    lfd, sfd, act->generation);

	*out = act;
	*listen_fd = lfd;
	return (0);
}

static int
restart_exec_check_target(const char *target_path, char **cause)
{
	int	fd = -1;

	if (restart_open_verified_binary(target_path, &fd, NULL, NULL,
	    cause) != 0)
		return (-1);
	close(fd);
	return (0);
}

static int
restart_exec_checkpoint_create(int *out_fd, char **cause)
{
	char		*path;
	struct stat	 sb;
	int		 fd, dupfd, saved_errno = EINVAL;

	*out_fd = -1;

	/* Decision 3-A: 0600 unlinked temp file beside socket, memfd fallback. */
	if (socket_path != NULL && *socket_path != '\0') {
		xasprintf(&path, "%s.restart.XXXXXX", socket_path);
		fd = mkstemp(path);
		if (fd != -1) {
			if (fchmod(fd, 0600) != 0 ||
			    unlink(path) != 0 ||
			    fstat(fd, &sb) != 0 || sb.st_nlink != 0 ||
			    fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) {
				saved_errno = errno != 0 ? errno : EPERM;
				unlink(path);
				close(fd);
				free(path);
				goto try_memfd;
			}
			free(path);
			if (fd < 3) {
				dupfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
				saved_errno = errno;
				close(fd);
				if (dupfd == -1)
					goto try_memfd;
				fd = dupfd;
			}
			*out_fd = fd;
			return (0);
		}
		saved_errno = errno;
		free(path);
	}

try_memfd:
#if defined(__linux__) && defined(SYS_memfd_create)
	fd = (int)syscall(SYS_memfd_create, "tmux-restart",
	    (unsigned int)MFD_CLOEXEC);
	if (fd != -1) {
		if (fd < 3) {
			dupfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
			saved_errno = errno;
			close(fd);
			if (dupfd == -1)
				goto fail;
			fd = dupfd;
		}
		*out_fd = fd;
		return (0);
	}
	saved_errno = errno;
fail:
#endif
	xasprintf(cause, "cannot create restart checkpoint: %s",
	    strerror(saved_errno));
	return (-1);
}

static char **
restart_build_probe_env(const char *nonce)
{
	extern char	**environ;
	size_t		  count = 0, i, j = 0;
	char		**envp;

	for (i = 0; environ[i] != NULL; i++)
		count++;
	envp = xcalloc(count + 2, sizeof *envp);
	for (i = 0; i < count; i++) {
		if (strncmp(environ[i], RESTART_ENV_HANDOFF "=",
		    strlen(RESTART_ENV_HANDOFF) + 1) == 0 ||
		    strncmp(environ[i], RESTART_ENV_CHECK "=",
		    strlen(RESTART_ENV_CHECK) + 1) == 0)
			continue;
		envp[j++] = xstrdup(environ[i]);
	}
	xasprintf(&envp[j++], "%s=%s", RESTART_ENV_CHECK, nonce);
	envp[j] = NULL;
	return (envp);
}

static void
restart_free_strv(char **v)
{
	size_t	i;

	if (v == NULL)
		return;
	for (i = 0; v[i] != NULL; i++)
		free(v[i]);
	free(v);
}

static int
restart_waitpid_bounded(pid_t pid, int *status, uint64_t deadline)
{
	struct timespec	ts;
	pid_t		got;

	for (;;) {
		got = waitpid(pid, status, WNOHANG);
		if (got == pid)
			return (0);
		if (got == -1) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (get_timer() >= deadline)
			return (1); /* timed out */
		ts.tv_sec = 0;
		ts.tv_nsec = 5 * 1000 * 1000; /* 5 ms */
		nanosleep(&ts, NULL);
	}
}

static int
restart_exec_probe_target(const char *target_path, int checkpoint_fd,
    char **cause)
{
	int				 outpipe[2] = { -1, -1 };
	int				 errpipe[2] = { -1, -1 };
	int				 bin_fd = -1;
	struct stat			 bin_sb;
	char				*resolved_path = NULL;
	const char			*spawn_path;
#ifdef __linux__
	char				 fdpath[64];
#endif
	posix_spawn_file_actions_t	 actions;
	posix_spawnattr_t		 attr;
	sigset_t			 empty;
	pid_t				 pid = -1;
	char				*argv[5];
	char				**envp = NULL;
	char				 nonce[64], want_out[128];
	char				 outbuf[256], errbuf[1024], discard[512];
	size_t				 outlen = 0, errlen = 0;
	uint64_t			 deadline, now;
	int				 err, status = 0, rc = -1, wrc;
	struct pollfd			 pfds[2];
	ssize_t				 n;
	int				 timeout, out_eof = 0, err_eof = 0;

	restart_close_probed();

	if (lseek(checkpoint_fd, 0, SEEK_SET) == -1) {
		xasprintf(cause, "cannot rewind checkpoint for preflight: %s",
		    strerror(errno));
		return (-1);
	}
	if (restart_open_verified_binary(target_path, &bin_fd, &resolved_path,
	    &bin_sb, cause) != 0)
		return (-1);

	if (pipe(outpipe) != 0 || pipe(errpipe) != 0) {
		xasprintf(cause, "cannot create preflight pipes: %s",
		    strerror(errno));
		goto out_pipe;
	}
	if (fcntl(outpipe[0], F_SETFD, FD_CLOEXEC) == -1 ||
	    fcntl(outpipe[1], F_SETFD, FD_CLOEXEC) == -1 ||
	    fcntl(errpipe[0], F_SETFD, FD_CLOEXEC) == -1 ||
	    fcntl(errpipe[1], F_SETFD, FD_CLOEXEC) == -1) {
		xasprintf(cause, "cannot set CLOEXEC on preflight pipes: %s",
		    strerror(errno));
		goto out_pipe;
	}
	setblocking(outpipe[0], 0);
	setblocking(errpipe[0], 0);

	xsnprintf(nonce, sizeof nonce, "%lu-%llu", (unsigned long)getpid(),
	    (unsigned long long)get_timer());
	xsnprintf(want_out, sizeof want_out, "TMUX_RESTART_OK %s\n", nonce);

	argv[0] = resolved_path;
	argv[1] = (char *)"-S";
	argv[2] = (char *)"/dev/null";
	argv[3] = (char *)"has-session";
	argv[4] = NULL;

	envp = restart_build_probe_env(nonce);

	if ((err = posix_spawn_file_actions_init(&actions)) != 0) {
		xasprintf(cause, "preflight spawn init failed: %s",
		    strerror(err));
		goto out_pipe;
	}
	if ((err = posix_spawnattr_init(&attr)) != 0) {
		posix_spawn_file_actions_destroy(&actions);
		xasprintf(cause, "preflight spawnattr init failed: %s",
		    strerror(err));
		goto out_pipe;
	}

	sigemptyset(&empty);
	posix_spawnattr_setsigmask(&attr, &empty);
#if !defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP) && \
    defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
	posix_spawnattr_setflags(&attr,
	    POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT);
#else
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
#endif

	err = posix_spawn_file_actions_adddup2(&actions, checkpoint_fd,
	    STDIN_FILENO);
	if (err == 0)
		err = posix_spawn_file_actions_adddup2(&actions, outpipe[1],
		    STDOUT_FILENO);
	if (err == 0)
		err = posix_spawn_file_actions_adddup2(&actions, errpipe[1],
		    STDERR_FILENO);
#ifdef HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP
	if (err == 0)
		err = posix_spawn_file_actions_addclosefrom_np(&actions,
		    STDERR_FILENO + 1);
#endif
	/*
	 * Execute the exact pinned inode via /proc/self/fd/3 when available so
	 * the probed image matches final fexecve(), while STILL closing all
	 * other server FDs (>= 4) via addclosefrom_np(4).
	 */
	spawn_path = resolved_path;
#ifdef __linux__
	if (err == 0) {
		xsnprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", bin_fd);
		if (access(fdpath, X_OK) == 0) {
			posix_spawn_file_actions_destroy(&actions);
			err = posix_spawn_file_actions_init(&actions);
			if (err == 0)
				err = posix_spawn_file_actions_adddup2(&actions,
				    checkpoint_fd, STDIN_FILENO);
			if (err == 0)
				err = posix_spawn_file_actions_adddup2(&actions,
				    outpipe[1], STDOUT_FILENO);
			if (err == 0)
				err = posix_spawn_file_actions_adddup2(&actions,
				    errpipe[1], STDERR_FILENO);
			if (err == 0)
				err = posix_spawn_file_actions_adddup2(&actions,
				    bin_fd, 3);
#ifdef HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCLOSEFROM_NP
			if (err == 0)
				err = posix_spawn_file_actions_addclosefrom_np(
				    &actions, 4);
#endif
			xsnprintf(fdpath, sizeof fdpath, "/proc/self/fd/3");
			spawn_path = fdpath;
		}
	}
#endif
	if (err == 0)
		err = posix_spawn(&pid, spawn_path, &actions, &attr, argv,
		    envp);

	posix_spawn_file_actions_destroy(&actions);
	posix_spawnattr_destroy(&attr);
	close(outpipe[1]);
	outpipe[1] = -1;
	close(errpipe[1]);
	errpipe[1] = -1;

	if (err != 0) {
		xasprintf(cause, "cannot execute restart target %s: %s",
		    resolved_path, strerror(err));
		goto out_pipe;
	}

	/*
	 * Collect stdout/stderr until true EOF (draining excess bytes after
	 * capture buffers fill so child never blocks on a full pipe), all
	 * under a single monotonic deadline.
	 */
	deadline = get_timer() + RESTART_PROBE_TIMEOUT_MS;
	while (!out_eof || !err_eof) {
		now = get_timer();
		if (now >= deadline) {
			kill(pid, SIGKILL);
			restart_waitpid_bounded(pid, &status,
			    get_timer() + 2000);
			xasprintf(cause,
			    "restart preflight of %s timed out", resolved_path);
			goto out_pipe;
		}
		timeout = (int)(deadline - now);
		pfds[0].fd = out_eof ? -1 : outpipe[0];
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		pfds[1].fd = err_eof ? -1 : errpipe[0];
		pfds[1].events = POLLIN;
		pfds[1].revents = 0;
		err = poll(pfds, 2, timeout);
		if (err == -1) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (err == 0)
			continue;
		if (!out_eof && (pfds[0].revents & (POLLIN|POLLHUP|POLLERR))) {
			if (outlen < sizeof outbuf - 1)
				n = read(outpipe[0], outbuf + outlen,
				    sizeof outbuf - 1 - outlen);
			else
				n = read(outpipe[0], discard, sizeof discard);
			if (n > 0) {
				if (outlen < sizeof outbuf - 1) {
					size_t add = (size_t)n;
					if (add > sizeof outbuf - 1 - outlen)
						add = sizeof outbuf - 1 - outlen;
					outlen += add;
				}
			} else if (n == 0 || (errno != EINTR &&
			    errno != EAGAIN))
				out_eof = 1;
		}
		if (!err_eof && (pfds[1].revents & (POLLIN|POLLHUP|POLLERR))) {
			if (errlen < sizeof errbuf - 1)
				n = read(errpipe[0], errbuf + errlen,
				    sizeof errbuf - 1 - errlen);
			else
				n = read(errpipe[0], discard, sizeof discard);
			if (n > 0) {
				if (errlen < sizeof errbuf - 1) {
					size_t add = (size_t)n;
					if (add > sizeof errbuf - 1 - errlen)
						add = sizeof errbuf - 1 - errlen;
					errlen += add;
				}
			} else if (n == 0 || (errno != EINTR &&
			    errno != EAGAIN))
				err_eof = 1;
		}
	}
	outbuf[outlen] = '\0';
	errbuf[errlen] = '\0';
	while (errlen > 0 && (errbuf[errlen - 1] == '\n' ||
	    errbuf[errlen - 1] == '\r'))
		errbuf[--errlen] = '\0';

	/* Bounded waitpid under the same deadline (never block indefinitely). */
	wrc = restart_waitpid_bounded(pid, &status, deadline);
	if (wrc == 1) {
		kill(pid, SIGKILL);
		restart_waitpid_bounded(pid, &status, get_timer() + 2000);
		xasprintf(cause, "restart preflight of %s timed out waiting "
		    "for exit", resolved_path);
		goto out_pipe;
	}
	if (wrc == -1) {
		xasprintf(cause, "preflight waitpid failed: %s",
		    strerror(errno));
		goto out_pipe;
	}

	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		if (strcmp(outbuf, want_out) == 0) {
			if (lseek(checkpoint_fd, 0, SEEK_SET) == -1) {
				xasprintf(cause,
				    "cannot rewind checkpoint after probe: %s",
				    strerror(errno));
			} else {
				/* Pin verified image FD & stat for arm()/fexecve(). */
				restart_probed_bin_fd = bin_fd;
				bin_fd = -1;
				restart_probed_path = resolved_path;
				resolved_path = NULL;
				restart_probed_sb = bin_sb;
				rc = 0;
			}
		} else {
			xasprintf(cause,
			    "preflight rejected %s: target does not support "
			    "live upgrade protocol", resolved_path);
		}
	} else if (errlen != 0) {
		xasprintf(cause, "preflight rejected %s: %s", resolved_path,
		    errbuf);
	} else if (WIFSIGNALED(status)) {
		xasprintf(cause, "preflight target %s killed by signal %d",
		    resolved_path, WTERMSIG(status));
	} else {
		xasprintf(cause, "preflight target %s exited with status %d",
		    resolved_path, WEXITSTATUS(status));
	}

out_pipe:
	if (bin_fd != -1)
		close(bin_fd);
	free(resolved_path);
	if (outpipe[0] != -1)
		close(outpipe[0]);
	if (outpipe[1] != -1)
		close(outpipe[1]);
	if (errpipe[0] != -1)
		close(errpipe[0]);
	if (errpipe[1] != -1)
		close(errpipe[1]);
	restart_free_strv(envp);
	return (rc);
}

static int	 restart_armed_listen_fd = -1;
static int	 restart_armed_listen_dup;

static int
restart_int_cmp(const void *a, const void *b)
{
	int	ia = *(const int *)a;
	int	ib = *(const int *)b;

	return ((ia > ib) - (ia < ib));
}

static void
restart_exec_disarm(void)
{
	restart_close_probed();
	restart_armed = 0;
	free(restart_armed_path);
	restart_armed_path = NULL;
	if (restart_armed_bin_fd != -1) {
		close(restart_armed_bin_fd);
		restart_armed_bin_fd = -1;
	}
	memset(&restart_armed_sb, 0, sizeof restart_armed_sb);
	if (restart_armed_ckpt_fd != -1) {
		close(restart_armed_ckpt_fd);
		restart_armed_ckpt_fd = -1;
	}
	if (restart_armed_listen_dup && restart_armed_listen_fd != -1)
		close(restart_armed_listen_fd);
	restart_armed_listen_fd = -1;
	restart_armed_listen_dup = 0;
	free(restart_armed_fds);
	restart_armed_fds = NULL;
	restart_armed_fd_count = 0;
	restart_armed_generation = 0;
}

static int
restart_is_pty_master(int fd)
{
	struct stat	sb;
#ifdef TIOCGPTN
	unsigned int	ptn = 0;
#endif

	if (fcntl(fd, F_GETFD) == -1 || fstat(fd, &sb) != 0 ||
	    !S_ISCHR(sb.st_mode) || !isatty(fd))
		return (0);
#ifdef TIOCGPTN
	/*
	 * On Linux, TIOCGPTN succeeds only on PTY master (/dev/ptmx) FDs and
	 * returns ENOTTY/EINVAL on PTY slaves (/dev/pts/N) or other TTYs.
	 */
	if (ioctl(fd, TIOCGPTN, &ptn) != 0)
		return (0);
#endif
	return (1);
}

static int
restart_exec_arm(int listen_fd, int checkpoint_fd,
    const struct restart_fd_entry *fds, size_t count, uint32_t generation,
    char **cause)
{
	int		 dupfd = -1, bin_fd = -1, use_lfd = listen_fd;
	int		 ldup = 0, sock_listen = 0;
	int		*fd_sorted = NULL;
	char		*rpath = NULL;
	struct stat	 bin_sb, sb;
	socklen_t	 optlen = sizeof sock_listen;
	size_t		 i;

	/* Consume pinned binary FD & stat from probe_target before disarming. */
	bin_fd = restart_probed_bin_fd;
	restart_probed_bin_fd = -1;
	rpath = restart_probed_path;
	restart_probed_path = NULL;
	bin_sb = restart_probed_sb;
	memset(&restart_probed_sb, 0, sizeof restart_probed_sb);

	restart_exec_disarm();

	if (bin_fd == -1 || rpath == NULL) {
		xasprintf(cause,
		    "restart arm called without verified probed target");
		goto fail;
	}

	/* Verify and normalize listening socket >= 3 BEFORE commit! */
	if (listen_fd < 0 || fcntl(listen_fd, F_GETFD) == -1 ||
	    fstat(listen_fd, &sb) != 0 || !S_ISSOCK(sb.st_mode) ||
	    getsockopt(listen_fd, SOL_SOCKET, SO_ACCEPTCONN, &sock_listen,
	    &optlen) != 0 || !sock_listen) {
		xasprintf(cause, "server listen fd %d is not a listening socket",
		    listen_fd);
		goto fail;
	}
	if (use_lfd < 3) {
		use_lfd = fcntl(listen_fd, F_DUPFD_CLOEXEC, 3);
		if (use_lfd == -1) {
			xasprintf(cause, "cannot normalize listen fd >= 3: %s",
			    strerror(errno));
			goto fail;
		}
		ldup = 1;
	}

	/* Normalize checkpoint FD strictly >= 3 with CLOEXEC. */
	dupfd = fcntl(checkpoint_fd, F_DUPFD_CLOEXEC, 3);
	if (dupfd == -1) {
		xasprintf(cause, "cannot dup checkpoint fd >= 3: %s",
		    strerror(errno));
		goto fail;
	}
	if (dupfd == use_lfd) {
		xasprintf(cause, "checkpoint fd collides with listen fd %d",
		    use_lfd);
		goto fail;
	}

	/*
	 * Verify every PTY FD is >= 3, distinct from listen/checkpoint/peers
	 * (in O(N log N)), open, and a real TTY character device BEFORE commit.
	 */
	if (count != 0)
		fd_sorted = xcalloc(count, sizeof *fd_sorted);
	for (i = 0; i < count; i++) {
		if (fds[i].fd < 3 || fds[i].fd == dupfd ||
		    fds[i].fd == use_lfd || !restart_is_pty_master(fds[i].fd)) {
			xasprintf(cause, "invalid pane PTY master fd %d for "
			    "term %%%u", fds[i].fd, fds[i].term_id);
			goto fail;
		}
		fd_sorted[i] = fds[i].fd;
	}
	if (count > 1) {
		qsort(fd_sorted, count, sizeof *fd_sorted, restart_int_cmp);
		for (i = 1; i < count; i++) {
			if (fd_sorted[i] == fd_sorted[i - 1]) {
				xasprintf(cause, "duplicate pane fd %d",
				    fd_sorted[i]);
				goto fail;
			}
		}
	}
	free(fd_sorted);

	restart_armed_path = rpath;
	restart_armed_bin_fd = bin_fd;
	restart_armed_sb = bin_sb;
	restart_armed_ckpt_fd = dupfd;
	restart_armed_listen_fd = use_lfd;
	restart_armed_listen_dup = ldup;
	if (count != 0) {
		restart_armed_fds = xcalloc(count, sizeof *fds);
		memcpy(restart_armed_fds, fds, count * sizeof *fds);
	}
	restart_armed_fd_count = count;
	restart_armed_generation = generation;
	restart_armed = 1;
	return (0);

fail:
	free(fd_sorted);
	if (dupfd != -1)
		close(dupfd);
	if (ldup && use_lfd != -1)
		close(use_lfd);
	if (bin_fd != -1)
		close(bin_fd);
	free(rpath);
	return (-1);
}

static int
restart_clear_cloexec(int fd, int *saved)
{
	int	flags;

	flags = fcntl(fd, F_GETFD);
	if (flags == -1)
		return (-1);
	if (saved != NULL)
		*saved = flags;
	if (flags & FD_CLOEXEC)
		return (fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC));
	return (0);
}

static int
restart_exec_handoff(char **cause)
{
	extern char	**environ;
	char		*handoff = NULL, *argv0 = NULL;
	char		*argv[RESTART_EXEC_MAXARGV];
	int		*saved_flags = NULL;
	int		 listen_saved = 0, use_lfd;
	int		 i, argc = 0, loglvl, saved_errno = 0;
	struct stat	 cur_sb;
	size_t		 k, cleared = 0;

	if (!restart_armed || restart_armed_path == NULL) {
		xasprintf(cause, "no restart is armed");
		restart_exec_disarm();
		return (-1);
	}
	use_lfd = restart_armed_listen_fd;
	if (use_lfd < 3 || restart_armed_ckpt_fd < 3 ||
	    use_lfd == restart_armed_ckpt_fd) {
		xasprintf(cause, "inconsistent armed restart descriptors "
		    "(listen=%d ckpt=%d)", use_lfd, restart_armed_ckpt_fd);
		restart_exec_disarm();
		return (-1);
	}
	if (lseek(restart_armed_ckpt_fd, 0, SEEK_SET) == -1) {
		xasprintf(cause, "cannot rewind checkpoint before exec: %s",
		    strerror(errno));
		restart_exec_disarm();
		return (-1);
	}

	if (restart_armed_fd_count != 0)
		saved_flags = xcalloc(restart_armed_fd_count,
		    sizeof *saved_flags);

	if (restart_clear_cloexec(use_lfd, &listen_saved) != 0) {
		saved_errno = errno;
		goto fail_cloexec;
	}
	if (restart_clear_cloexec(restart_armed_ckpt_fd, NULL) != 0) {
		saved_errno = errno;
		if (fcntl(use_lfd, F_SETFD, listen_saved) == -1)
			log_debug("%s: restore cloexec listen fd %d failed: %s",
			    __func__, use_lfd, strerror(errno));
		goto fail_cloexec;
	}
	for (k = 0; k < restart_armed_fd_count; k++) {
		if (restart_clear_cloexec(restart_armed_fds[k].fd,
		    &saved_flags[k]) != 0) {
			saved_errno = errno;
			cleared = k;
			goto fail_partial;
		}
	}
	cleared = restart_armed_fd_count;

	xasprintf(&handoff, "v1:%d:%d:%u", use_lfd, restart_armed_ckpt_fd,
	    restart_armed_generation);
	if (setenv(RESTART_ENV_HANDOFF, handoff, 1) != 0) {
		saved_errno = errno;
		free(handoff);
		goto fail_partial;
	}
	free(handoff);

	argv0 = xstrdup(restart_armed_path);
	argv[argc++] = argv0;
	if (restart_server_flags & CLIENT_NOFORK)
		argv[argc++] = (char *)"-D";
	argv[argc++] = (char *)"-f";
	argv[argc++] = (char *)"/dev/null";
	if (socket_path != NULL) {
		argv[argc++] = (char *)"-S";
		argv[argc++] = (char *)socket_path;
	}
	loglvl = log_get_level();
	for (i = 0; i < loglvl && argc < RESTART_EXEC_MAXARGV - 1; i++)
		argv[argc++] = (char *)"-v";
	argv[argc] = NULL;

	log_debug("%s: fexecve/execv %s (listen=%d ckpt=%d fds=%zu gen=%u)",
	    __func__, restart_armed_path, use_lfd, restart_armed_ckpt_fd,
	    restart_armed_fd_count, restart_armed_generation);

	/*
	 * Re-verify right before fexecve() that the pinned target binary was
	 * not modified in place between preflight probe and final exec. Doing
	 * this immediately before exec shrinks the TOCTOU window and routes
	 * mismatch through the full fail_partial FD/env restoration path.
	 */
	if (restart_armed_bin_fd < 0) {
		saved_errno = EBADF;
		goto fail_exec_env;
	}
	if (fstat(restart_armed_bin_fd, &cur_sb) != 0 ||
	    !restart_stat_unchanged(&cur_sb, &restart_armed_sb)) {
		saved_errno = ETXTBSY;
		goto fail_exec_env;
	}

	log_close();
#ifdef __linux__
	fexecve(restart_armed_bin_fd, argv, environ);
	saved_errno = errno;
#else
	execv(restart_armed_path, argv);
	saved_errno = errno;
#endif

	/* exec failed: restore old server cleanly! */
	log_open("server");
fail_exec_env:
	log_debug("%s: exec %s failed: %s", __func__, restart_armed_path,
	    strerror(saved_errno));

	unsetenv(RESTART_ENV_HANDOFF);
fail_partial:
	if (fcntl(use_lfd, F_SETFD, listen_saved) == -1)
		log_debug("%s: restore cloexec listen fd %d failed: %s",
		    __func__, use_lfd, strerror(errno));
	if (fcntl(restart_armed_ckpt_fd, F_SETFD, FD_CLOEXEC) == -1)
		log_debug("%s: restore cloexec ckpt fd %d failed: %s",
		    __func__, restart_armed_ckpt_fd, strerror(errno));
	for (k = 0; k < cleared; k++) {
		if (fcntl(restart_armed_fds[k].fd, F_SETFD,
		    saved_flags[k]) == -1)
			log_debug("%s: restore cloexec pane fd %d failed: %s",
			    __func__, restart_armed_fds[k].fd, strerror(errno));
	}
fail_cloexec:
	free(saved_flags);
	xasprintf(cause, "exec %s failed: %s", argv0 != NULL ? argv0 :
	    (restart_armed_path != NULL ? restart_armed_path : ""),
	    strerror(saved_errno));
	free(argv0);
	restart_exec_disarm();
	return (-1);
}

static int
restart_exec_claim_fd(struct restart_activation *act, uint32_t term_id,
    pid_t pid, int *out_fd)
{
	size_t	i;
	int	fd;

	if (act == NULL || out_fd == NULL)
		return (-1);
	for (i = 0; i < act->fd_count; i++) {
		if (act->fds[i].term_id == term_id &&
		    act->fds[i].pid == pid && !act->fds[i].claimed) {
			fd = act->fds[i].fd;
			if (fd < 3 || fd == act->listen_fd ||
			    fd == act->state_fd ||
			    !restart_is_pty_master(fd) ||
			    fcntl(fd, F_SETFD, FD_CLOEXEC) == -1)
				return (-1);
			act->fds[i].claimed = 1;
			*out_fd = fd;
			return (0);
		}
	}
	return (-1);
}

static void
restart_exec_finish_activation(struct restart_activation *act)
{
	size_t	i;

	if (act == NULL)
		return;
	for (i = 0; i < act->fd_count; i++) {
		if (!act->fds[i].claimed) {
			log_debug("%s: closing unclaimed restart fd %d "
			    "(term=%u pid=%lld)", __func__, act->fds[i].fd,
			    act->fds[i].term_id, (long long)act->fds[i].pid);
			close(act->fds[i].fd);
		}
	}
	restart_activation_free(act);
}

static const struct restart_transport_ops restart_exec_ops = {
	.name = "execve-v1",
	.detect_activation = restart_exec_detect_activation,
	.check_target = restart_exec_check_target,
	.checkpoint_create = restart_exec_checkpoint_create,
	.probe_target = restart_exec_probe_target,
	.arm = restart_exec_arm,
	.disarm = restart_exec_disarm,
	.exec_handoff = restart_exec_handoff,
	.claim_fd = restart_exec_claim_fd,
	.finish_activation = restart_exec_finish_activation,
};

const struct restart_transport_ops *
restart_exec_get_ops(void)
{
	return (&restart_exec_ops);
}

int
restart_exec_check_mode(void)
{
	struct restart_staging	*st;
	char			*cause = NULL;
	const char		*nonce = restart_startup_check_nonce;
	uint32_t		 gen = 0;
	size_t			 i;
	int			 has_live_pty = 0;

	st = restart_staging_create();
	if (restart_format_decode_all(STDIN_FILENO, st, 1, &gen, &cause) != 0 ||
	    restart_staging_validate(st, NULL, 1, &cause) != 0) {
		fprintf(stderr, "%s\n",
		    cause != NULL ? cause : "checkpoint validation failed");
		free(cause);
		restart_staging_free(st);
		return (1);
	}
	for (i = 0; i < st->term_count; i++) {
		if (st->terms[i].is_live) {
			has_live_pty = 1;
			break;
		}
	}
	if (has_live_pty && pane_actor_probe_runtime(&cause) != 0) {
		fprintf(stderr, "%s\n",
		    cause != NULL ? cause : "pane runtime probe failed");
		free(cause);
		restart_staging_free(st);
		return (1);
	}
	restart_staging_free(st);
	if (nonce != NULL && *nonce != '\0')
		printf("TMUX_RESTART_OK %s\n", nonce);
	fflush(stdout);
	return (0);
}
