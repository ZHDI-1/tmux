/* $OpenBSD$ */

/*
 * Thin compile-time OS abstraction layer for io256 runtime primitives.
 * Zero vtable overhead and zero conflicts with upstream osdep-*.c files.
 */

#ifndef IO256_PLATFORM_H
#define IO256_PLATFORM_H

#include <sys/types.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/mman.h>
#ifdef HAVE_PRCTL
#include <sys/prctl.h>
#endif
#elif defined(__APPLE__)
#include <sys/mman.h>
#include <mach/vm_inherit.h>
#elif defined(__OpenBSD__)
#include <sys/mman.h>
#endif

static inline int
io256_set_cloexec(int fd)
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

static inline int
io256_set_nonblock(int fd)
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

static inline void
io256_set_thread_name(const char *name)
{
#if defined(__linux__) && defined(HAVE_PRCTL) && defined(PR_SET_NAME)
	(void)prctl(PR_SET_NAME, name, 0, 0, 0);
#elif defined(__APPLE__)
	(void)pthread_setname_np(name);
#else
	(void)name;
#endif
}

/*
 * Fork-excluded anonymous mmap chunks (2 MiB xpool slab backing).
 * Prevents fork()/forkpty() children from duplicating scrollback page tables.
 */
#if (defined(__linux__) && defined(MADV_DONTFORK)) || \
    (defined(__APPLE__) && defined(VM_INHERIT_NONE)) || \
    (defined(__OpenBSD__) && defined(MAP_INHERIT_NONE))
#define IO256_HAVE_DONTFORK_MMAP 1

#ifndef MAP_ANON
#define MAP_ANON MAP_ANONYMOUS
#endif

static inline void *
io256_mmap_dontfork(size_t len)
{
	void	*mem;

	mem = mmap(NULL, len, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANON, -1, 0);
	if (mem == MAP_FAILED)
		return (NULL);
#if defined(__linux__) && defined(MADV_DONTFORK)
	(void)madvise(mem, len, MADV_DONTFORK);
#elif defined(__APPLE__) && defined(VM_INHERIT_NONE)
	(void)minherit(mem, len, VM_INHERIT_NONE);
#elif defined(__OpenBSD__) && defined(MAP_INHERIT_NONE)
	(void)minherit(mem, len, MAP_INHERIT_NONE);
#endif
	return (mem);
}
#endif

#endif /* IO256_PLATFORM_H */
