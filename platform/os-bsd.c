/* $OpenBSD$ */

/*
 * Unified BSD platform backend (FreeBSD, OpenBSD, NetBSD, DragonFly).
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#if defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/user.h>
#endif
#if defined(__OpenBSD__)
#include <sys/signal.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "platform/internal.h"

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

#if defined(__FreeBSD__)

#define is_runnable(p)	((p)->ki_stat == SRUN || (p)->ki_stat == SIDL)
#define is_stopped(p)	((p)->ki_stat == SSTOP || (p)->ki_stat == SZOMB)

static struct kinfo_proc *
cmp_procs(struct kinfo_proc *p1, struct kinfo_proc *p2)
{
	if (is_runnable(p1) && !is_runnable(p2))
		return (p1);
	if (!is_runnable(p1) && is_runnable(p2))
		return (p2);
	if (is_stopped(p1) && !is_stopped(p2))
		return (p1);
	if (!is_stopped(p1) && is_stopped(p2))
		return (p2);
	if (p1->ki_estcpu > p2->ki_estcpu)
		return (p1);
	if (p1->ki_estcpu < p2->ki_estcpu)
		return (p2);
	if (p1->ki_slptime < p2->ki_slptime)
		return (p1);
	if (p1->ki_slptime > p2->ki_slptime)
		return (p2);
	if (strcmp(p1->ki_comm, p2->ki_comm) < 0)
		return (p1);
	if (strcmp(p1->ki_comm, p2->ki_comm) > 0)
		return (p2);
	if (p1->ki_pid > p2->ki_pid)
		return (p1);
	return (p2);
}

char *
os_get_proc_name(int fd, char *tty)
{
	int			 mib[4] = { CTL_KERN, KERN_PROC,
				     KERN_PROC_PGRP, 0 };
	struct stat		 sb;
	size_t			 len;
	struct kinfo_proc	*buf = NULL, *newbuf, *bestp;
	u_int			 i;
	char			*name;

	if (stat(tty, &sb) == -1)
		return (NULL);
	if ((mib[3] = tcgetpgrp(fd)) == -1)
		return (NULL);

retry:
	if (sysctl(mib, nitems(mib), NULL, &len, NULL, 0) == -1)
		goto error;
	len = (len * 5) / 4;
	if ((newbuf = realloc(buf, len)) == NULL)
		goto error;
	buf = newbuf;

	if (sysctl(mib, nitems(mib), buf, &len, NULL, 0) == -1) {
		if (errno == ENOMEM)
			goto retry;
		goto error;
	}

	bestp = NULL;
	for (i = 0; i < len / sizeof(struct kinfo_proc); i++) {
		if (buf[i].ki_tdev != sb.st_rdev)
			continue;
		bestp = (bestp == NULL) ? &buf[i] : cmp_procs(&buf[i], bestp);
	}

	name = (bestp != NULL) ? strdup(bestp->ki_comm) : NULL;
	free(buf);
	return (name);

error:
	free(buf);
	return (NULL);
}

static char *
freebsd_get_cwd_fallback(int fd)
{
	static char		 wd[PATH_MAX];
	struct kinfo_file	*info;
	pid_t			 pgrp;
	int			 nrecords, i;

	if ((pgrp = tcgetpgrp(fd)) == -1)
		return (NULL);
	if ((info = kinfo_getfile(pgrp, &nrecords)) == NULL)
		return (NULL);
	for (i = 0; i < nrecords; i++) {
		if (info[i].kf_fd == KF_FD_TYPE_CWD) {
			strlcpy(wd, info[i].kf_path, sizeof wd);
			free(info);
			return (wd);
		}
	}
	free(info);
	return (NULL);
}

char *
os_get_proc_cwd(int fd)
{
#if defined(KERN_PROC_CWD)
	static struct kinfo_file	info;
	static int			fallback;
	int				name[] = { CTL_KERN, KERN_PROC,
					    KERN_PROC_CWD, 0 };
	size_t				len = sizeof info;

	if (fallback)
		return (freebsd_get_cwd_fallback(fd));
	if ((name[3] = tcgetpgrp(fd)) == -1)
		return (NULL);
	if (sysctl(name, 4, &info, &len, NULL, 0) == -1) {
		if (errno == ENOENT) {
			fallback = 1;
			return (freebsd_get_cwd_fallback(fd));
		}
		return (NULL);
	}
	return (info.kf_path);
#else
	return (freebsd_get_cwd_fallback(fd));
#endif
}

struct event_base *
os_event_init(void)
{
	struct event_base	*base;

	setenv("EVENT_NOKQUEUE", "1", 1);
	base = event_init();
	unsetenv("EVENT_NOKQUEUE");
	return (base);
}

#elif defined(__OpenBSD__)

#define is_runnable(p) \
	((p)->p_stat == SRUN || (p)->p_stat == SIDL || (p)->p_stat == SONPROC)
#define is_stopped(p) \
	((p)->p_stat == SSTOP || (p)->p_stat == SDEAD)

static struct kinfo_proc *
cmp_procs(struct kinfo_proc *p1, struct kinfo_proc *p2)
{
	if (is_runnable(p1) && !is_runnable(p2))
		return (p1);
	if (!is_runnable(p1) && is_runnable(p2))
		return (p2);
	if (is_stopped(p1) && !is_stopped(p2))
		return (p1);
	if (!is_stopped(p1) && is_stopped(p2))
		return (p2);
	if (p1->p_estcpu > p2->p_estcpu)
		return (p1);
	if (p1->p_estcpu < p2->p_estcpu)
		return (p2);
	if (p1->p_slptime < p2->p_slptime)
		return (p1);
	if (p1->p_slptime > p2->p_slptime)
		return (p2);
	if ((p1->p_flag & P_SINTR) && !(p2->p_flag & P_SINTR))
		return (p1);
	if (!(p1->p_flag & P_SINTR) && (p2->p_flag & P_SINTR))
		return (p2);
	if (strcmp(p1->p_comm, p2->p_comm) < 0)
		return (p1);
	if (strcmp(p1->p_comm, p2->p_comm) > 0)
		return (p2);
	if (p1->p_pid > p2->p_pid)
		return (p1);
	return (p2);
}

char *
os_get_proc_name(int fd, char *tty)
{
	int			 mib[6] = { CTL_KERN, KERN_PROC,
				     KERN_PROC_PGRP, 0,
				     sizeof(struct kinfo_proc), 0 };
	struct stat		 sb;
	size_t			 len;
	struct kinfo_proc	*buf = NULL, *newbuf, *bestp;
	u_int			 i;
	char			*name;

	if (stat(tty, &sb) == -1)
		return (NULL);
	if ((mib[3] = tcgetpgrp(fd)) == -1)
		return (NULL);

retry:
	if (sysctl(mib, nitems(mib), NULL, &len, NULL, 0) == -1)
		goto error;
	len = (len * 5) / 4;
	if ((newbuf = realloc(buf, len)) == NULL)
		goto error;
	buf = newbuf;

	mib[5] = (int)(len / sizeof(struct kinfo_proc));
	if (sysctl(mib, nitems(mib), buf, &len, NULL, 0) == -1) {
		if (errno == ENOMEM)
			goto retry;
		goto error;
	}

	bestp = NULL;
	for (i = 0; i < len / sizeof(struct kinfo_proc); i++) {
		if ((dev_t)buf[i].p_tdev != sb.st_rdev)
			continue;
		bestp = (bestp == NULL) ? &buf[i] : cmp_procs(&buf[i], bestp);
	}

	name = (bestp != NULL) ? strdup(bestp->p_comm) : NULL;
	free(buf);
	return (name);

error:
	free(buf);
	return (NULL);
}

char *
os_get_proc_cwd(int fd)
{
	int		name[] = { CTL_KERN, KERN_PROC_CWD, 0 };
	static char	path[PATH_MAX];
	size_t		pathlen = sizeof path;

	if ((name[2] = tcgetpgrp(fd)) == -1)
		return (NULL);
	if (sysctl(name, 3, path, &pathlen, NULL, 0) != 0)
		return (NULL);
	return (path);
}

struct event_base *
os_event_init(void)
{
	return (event_init());
}

#elif defined(__NetBSD__)

#define is_runnable(p)	((p)->p_stat == LSRUN || (p)->p_stat == SIDL)
#define is_stopped(p)	((p)->p_stat == SSTOP || (p)->p_stat == SZOMB)

static struct kinfo_proc2 *
cmp_procs(struct kinfo_proc2 *p1, struct kinfo_proc2 *p2)
{
	if (is_runnable(p1) && !is_runnable(p2))
		return (p1);
	if (!is_runnable(p1) && is_runnable(p2))
		return (p2);
	if (is_stopped(p1) && !is_stopped(p2))
		return (p1);
	if (!is_stopped(p1) && is_stopped(p2))
		return (p2);
	if (p1->p_estcpu > p2->p_estcpu)
		return (p1);
	if (p1->p_estcpu < p2->p_estcpu)
		return (p2);
	if (p1->p_slptime < p2->p_slptime)
		return (p1);
	if (p1->p_slptime > p2->p_slptime)
		return (p2);
	if (p1->p_pid > p2->p_pid)
		return (p1);
	return (p2);
}

char *
os_get_proc_name(int fd, char *tty)
{
	int			 mib[6];
	struct stat		 sb;
	size_t			 len, i;
	struct kinfo_proc2	*buf = NULL, *newbuf, *bestp;
	char			*name;

	if (stat(tty, &sb) == -1)
		return (NULL);
	if ((mib[3] = tcgetpgrp(fd)) == -1)
		return (NULL);

	mib[0] = CTL_KERN;
	mib[1] = KERN_PROC2;
	mib[2] = KERN_PROC_PGRP;
	mib[4] = sizeof *buf;

retry:
	mib[5] = 0;
	if (sysctl(mib, nitems(mib), NULL, &len, NULL, 0) == -1)
		goto error;
	if ((newbuf = realloc(buf, len)) == NULL)
		goto error;
	buf = newbuf;

	mib[5] = (int)(len / sizeof *buf);
	if (sysctl(mib, nitems(mib), buf, &len, NULL, 0) == -1) {
		if (errno == ENOMEM)
			goto retry;
		goto error;
	}

	bestp = NULL;
	for (i = 0; i < len / sizeof *buf; i++) {
		if (buf[i].p_tdev != sb.st_rdev)
			continue;
		bestp = (bestp == NULL) ? &buf[i] : cmp_procs(&buf[i], bestp);
	}

	name = (bestp != NULL) ? strdup(bestp->p_comm) : NULL;
	free(buf);
	return (name);

error:
	free(buf);
	return (NULL);
}

char *
os_get_proc_cwd(int fd)
{
	static char	target[PATH_MAX + 1];
	pid_t		pgrp;
#if defined(KERN_PROC_CWD)
	int		mib[4];
	size_t		len;
#else
	char		*path;
	ssize_t		n;
#endif

	if ((pgrp = tcgetpgrp(fd)) == -1)
		return (NULL);

#if defined(KERN_PROC_CWD)
	mib[0] = CTL_KERN;
	mib[1] = KERN_PROC_ARGS;
	mib[2] = pgrp;
	mib[3] = KERN_PROC_CWD;
	len = sizeof target;
	if (sysctl(mib, nitems(mib), target, &len, NULL, 0) == 0)
		return (target);
#else
	xasprintf(&path, "/proc/%lld/cwd", (long long)pgrp);
	n = readlink(path, target, sizeof target - 1);
	free(path);
	if (n > 0) {
		target[n] = '\0';
		return (target);
	}
#endif
	return (NULL);
}

struct event_base *
os_event_init(void)
{
	return (event_init());
}

#else /* DragonFly / other BSD */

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

#endif

void
os_set_thread_name(__unused const char *name)
{
}

void *
os_mmap_dontfork(size_t len)
{
#if defined(MAP_INHERIT_NONE) || defined(INHERIT_NONE)
	void	*mem;

	mem = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	if (mem == MAP_FAILED)
		return (NULL);
#if defined(MAP_INHERIT_NONE)
	(void)minherit(mem, len, MAP_INHERIT_NONE);
#else
	(void)minherit(mem, len, INHERIT_NONE);
#endif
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
	if (buf == NULL || bufsz < 2) {
		errno = EINVAL;
		return (-1);
	}
	buf[0] = '\0';

#if (defined(__FreeBSD__) || defined(__DragonFly__)) && \
    defined(KERN_PROC_PATHNAME)
	{
		int	mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
		size_t	len = bufsz;

		if (sysctl(mib, 4, buf, &len, NULL, 0) != 0)
			return (-1);
		if (len < 2 || len > bufsz || buf[0] != '/' ||
		    buf[len - 1] != '\0') {
			errno = EINVAL;
			return (-1);
		}
		return (0);
	}
#elif defined(__NetBSD__)
#if defined(KERN_PROC_PATHNAME)
	{
		int	mib[4] = { CTL_KERN, KERN_PROC_ARGS, -1,
		    KERN_PROC_PATHNAME };
		size_t	len = bufsz;

		if (sysctl(mib, 4, buf, &len, NULL, 0) == 0 &&
		    len >= 2 && len <= bufsz && buf[0] == '/' &&
		    buf[len - 1] == '\0')
			return (0);
	}
#endif
	return (os_posix_readlink_exe("/proc/curproc/exe", buf, bufsz, 0));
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
#if defined(TIOCPTMASTER)
	if (ioctl(fd, TIOCPTMASTER, 0) != 0)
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
#else
	(void)name;
	errno = ENOSYS;
	return (-1);
#endif
}

int
os_backend_reopen_exec(const char *resolved_path, int ro_fd,
    const struct stat *sb, char **err_reason)
{
#if defined(HAVE_FEXECVE) && defined(O_EXEC)
	struct stat	esb;
	int		exec_fd, saved_errno;

	exec_fd = open(resolved_path, O_EXEC | O_NONBLOCK | O_CLOEXEC);
	if (exec_fd == -1) {
		saved_errno = errno;
		if (err_reason != NULL)
			xasprintf(err_reason, "cannot open %s for exec: %s",
			    resolved_path, strerror(saved_errno));
		close(ro_fd);
		errno = saved_errno;
		return (-1);
	}
	if (fstat(exec_fd, &esb) != 0 || !os_stat_unchanged(&esb, sb)) {
		if (err_reason != NULL)
			xasprintf(err_reason,
			    "%s changed while opening for exec", resolved_path);
		close(exec_fd);
		close(ro_fd);
		errno = ETXTBSY;
		return (-1);
	}
	close(ro_fd);
	return (exec_fd);
#else
	(void)resolved_path;
	(void)sb;
	(void)err_reason;
	return (ro_fd);
#endif
}

int
os_backend_exec_pinned(int bin_fd, const char *resolved_path,
    const struct stat *expected_sb, char *const argv[], char *const envp[])
{
#if defined(HAVE_FEXECVE) && defined(O_EXEC)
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
	return (os_posix_spawn_pinned(out_pid, bin_fd, resolved_path,
	    expected_sb, stdin_fd, stdout_fd, stderr_fd, argv, envp));
}
