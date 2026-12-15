/* $OpenBSD$ */

/*
 * macOS / XNU platform backend (platform/os-darwin.c).
 */

#include <sys/cdefs.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/sysctl.h>

#include <AvailabilityMacros.h>
#include <mach/vm_inherit.h>
#if defined(HAVE_MACH_O_DYLD_H)
#include <mach-o/dyld.h>
#endif
#if defined(HAVE_LIBPROC_H) && MAC_OS_X_VERSION_MIN_REQUIRED >= 1050
#include <libproc.h>
#endif

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "platform/internal.h"

char *
os_get_proc_name(int fd, __unused char *tty)
{
#if defined(HAVE_LIBPROC_H) && MAC_OS_X_VERSION_MIN_REQUIRED >= 1070
	struct proc_bsdshortinfo	bsdinfo;
	pid_t				pgrp;
	int				ret;

	if ((pgrp = tcgetpgrp(fd)) == -1)
		return (NULL);

	ret = proc_pidinfo(pgrp, PROC_PIDT_SHORTBSDINFO, 0,
	    &bsdinfo, sizeof bsdinfo);
	if (ret == sizeof bsdinfo && *bsdinfo.pbsi_comm != '\0')
		return (strdup(bsdinfo.pbsi_comm));
	return (NULL);
#else
	int		mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, 0 };
	size_t		size;
	struct kinfo_proc kp;

	if ((mib[3] = tcgetpgrp(fd)) == -1)
		return (NULL);

	size = sizeof kp;
	if (sysctl(mib, 4, &kp, &size, NULL, 0) == -1)
		return (NULL);
	if (size != sizeof kp || *kp.kp_proc.p_comm == '\0')
		return (NULL);

	return (strdup(kp.kp_proc.p_comm));
#endif
}

char *
os_get_proc_cwd(int fd)
{
#if defined(HAVE_LIBPROC_H) && MAC_OS_X_VERSION_MIN_REQUIRED >= 1050
	static char			wd[PATH_MAX];
	struct proc_vnodepathinfo	pathinfo;
	pid_t				pgrp;
	int				ret;

	if ((pgrp = tcgetpgrp(fd)) == -1)
		return (NULL);

	ret = proc_pidinfo(pgrp, PROC_PIDVNODEPATHINFO, 0,
	    &pathinfo, sizeof pathinfo);
	if (ret == sizeof pathinfo) {
		strlcpy(wd, pathinfo.pvi_cdir.vip_path, sizeof wd);
		return (wd);
	}
#else
	(void)fd;
#endif
	return (NULL);
}

struct event_base *
os_event_init(void)
{
	struct event_base	*base;

	/*
	 * On macOS, libevent's kqueue and poll backends do not work reliably
	 * on non-socket descriptors such as TTYs and /dev/null.
	 */
	setenv("EVENT_NOKQUEUE", "1", 1);
	setenv("EVENT_NOPOLL", "1", 1);

	base = event_init();
	unsetenv("EVENT_NOKQUEUE");
	unsetenv("EVENT_NOPOLL");
	return (base);
}

void
os_set_thread_name(const char *name)
{
	(void)pthread_setname_np(name);
}

void *
os_mmap_dontfork(size_t len)
{
	void	*mem;

	mem = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	if (mem == MAP_FAILED)
		return (NULL);
	(void)minherit(mem, len, VM_INHERIT_NONE);
	return (mem);
}

int
os_get_self_exe(char *buf, size_t bufsz)
{
#if defined(HAVE_MACH_O_DYLD_H)
	uint32_t	sz;

	if (buf == NULL || bufsz < 2) {
		errno = EINVAL;
		return (-1);
	}
	buf[0] = '\0';
	sz = bufsz > UINT32_MAX ? UINT32_MAX : (uint32_t)bufsz;
	if (_NSGetExecutablePath(buf, &sz) != 0) {
		errno = ENAMETOOLONG;
		return (-1);
	}
	if (buf[0] != '/') {
		errno = EINVAL;
		return (-1);
	}
	return (0);
#else
	(void)buf;
	(void)bufsz;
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

#if defined(HAVE_LIBPROC_H) && defined(HAVE_PROC_PIDFDINFO) && \
    defined(PROC_PIDFDSOCKETINFO) && defined(SO_ACCEPTCONN)
	/*
	 * XNU omits SO_ACCEPTCONN from sogetopt() (returning ENOPROTOOPT),
	 * but exposes the exact kernel so_options bit via PROC_PIDFDSOCKETINFO.
	 */
	{
		struct socket_fdinfo	si;
		int			n;

		memset(&si, 0, sizeof si);
		n = proc_pidfdinfo(getpid(), fd, PROC_PIDFDSOCKETINFO, &si,
		    (int)sizeof si);
		if (n == (int)sizeof si) {
			return (si.psi.soi_family == AF_UNIX &&
			    si.psi.soi_type == SOCK_STREAM &&
			    (si.psi.soi_options & SO_ACCEPTCONN) != 0);
		}
	}
#endif

	return (os_posix_socket_is_unconnected(fd));
}

int
os_backend_is_pty_master(int fd)
{
#if defined(TIOCPTYGNAME)
	char	ptyname[128];

	/*
	 * TIOCPTYGNAME succeeds strictly on PTY master FDs and returns ENOTTY
	 * on PTY slaves or non-PTY character devices.
	 */
	if (!isatty(fd) || ioctl(fd, TIOCPTYGNAME, ptyname) != 0)
		return (0);
	return (1);
#else
	return (isatty(fd) ? 1 : 0);
#endif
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
