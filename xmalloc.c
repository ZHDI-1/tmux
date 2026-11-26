/* $OpenBSD: xmalloc.c,v 1.15 2026/07/12 20:16:20 nicm Exp $ */

/*
 * Author: Tatu Ylonen <ylo@cs.hut.fi>
 * Copyright (c) 1995 Tatu Ylonen <ylo@cs.hut.fi>, Espoo, Finland
 *                    All rights reserved
 * Versions of malloc and friends that check their results, and never return
 * failure (they call fatalx if they encounter an error).
 *
 * As far as I am concerned, the code I have written for this software
 * can be used freely for any purpose.  Any derived versions of this
 * software must be clearly marked as such, and if the derived work is
 * incompatible with the protocol description in the RFC file, it must be
 * called by a name other than "ssh" or "Secure Shell".
 */

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "tmux.h"

#ifdef HAVE_MALLOC_TRIM
#include <malloc.h>
#endif

void *
xmalloc(size_t size)
{
	void *ptr;

	if (size == 0)
		fatalx("xmalloc: zero size");
	ptr = malloc(size);
	if (ptr == NULL)
		fatal("xmalloc: allocating %zu bytes", size);
	return ptr;
}

void *
xcalloc(size_t nmemb, size_t size)
{
	void *ptr;

	if (size == 0 || nmemb == 0)
		fatalx("xcalloc: zero size");
	if (SIZE_MAX / nmemb < size)
		fatalx("xcalloc: nmemb * size > SIZE_MAX");
	ptr = calloc(nmemb, size);
	if (ptr == NULL)
		fatal("xcalloc: allocating %zu bytes", size * nmemb);
	return ptr;
}

void *
xrealloc(void *ptr, size_t size)
{
	return xreallocarray(ptr, 1, size);
}

void *
xreallocarray(void *ptr, size_t nmemb, size_t size)
{
	void *new_ptr;

	if (nmemb == 0 || size == 0)
		fatalx("xreallocarray: zero size");
	new_ptr = reallocarray(ptr, nmemb, size);
	if (new_ptr == NULL)
		fatal("xreallocarray: allocating %zu bytes", size * nmemb);
	return new_ptr;
}

void *
xrecallocarray(void *ptr, size_t oldnmemb, size_t nmemb, size_t size)
{
	void *new_ptr;

	if (nmemb == 0 || size == 0)
		fatalx("xrecallocarray: zero size");
	new_ptr = recallocarray(ptr, oldnmemb, nmemb, size);
	if (new_ptr == NULL)
		fatal("xrecallocarray: allocating %zu bytes", size * nmemb);
	return new_ptr;
}

char *
xstrdup(const char *str)
{
	char *cp;

	if ((cp = strdup(str)) == NULL)
		fatal("xstrdup");
	return cp;
}

char *
xstrndup(const char *str, size_t maxlen)
{
	char *cp;

	if ((cp = strndup(str, maxlen)) == NULL)
		fatal("xstrndup");
	return cp;
}

char *
xmemdup(const void *ptr, size_t len)
{
	char *cp;

	cp = xmalloc(len + 1);
	if (len != 0)
		memcpy(cp, ptr, len);
	cp[len] = '\0';
	return cp;
}

int
xasprintf(char **ret, const char *fmt, ...)
{
	va_list ap;
	int i;

	va_start(ap, fmt);
	i = xvasprintf(ret, fmt, ap);
	va_end(ap);
	return i;
}

int
xvasprintf(char **ret, const char *fmt, va_list ap)
{
	int i;

	i = vasprintf(ret, fmt, ap);
	if (i == -1 || *ret == NULL)
		fatal("xvasprintf");
	return i;
}

int
xsnprintf(char *str, size_t len, const char *fmt, ...)
{
	va_list ap;
	int i;

	va_start(ap, fmt);
	i = xvsnprintf(str, len, fmt, ap);
	va_end(ap);
	return i;
}

int
xvsnprintf(char *str, size_t len, const char *fmt, va_list ap)
{
	int i;

	if (len > INT_MAX)
		fatalx("xsnprintf: len > INT_MAX");
	i = vsnprintf(str, len, fmt, ap);
	if (i < 0 || i >= (int)len)
		fatalx("xsnprintf: overflow");
	return i;
}

/*
 * Private size-class slabs. Four classes per doubling bound internal waste
 * to 25%; keep at most one entirely empty slab per class.
 * Shared grid rows retain payload allocations. A writer first makes them
 * private. The slab lock only covers the free lists and slab bookkeeping.
 */
struct xpool_slab;
union xpool_header {
	struct {
		struct xpool_slab *slab;
		union {
			union xpool_header *next;
			size_t capacity;
		} u;
		u_int refs;
	} h;
	long double align;
};
struct xpool_class {
	struct xpool_slab *available, *empty;
};
struct xpool_slab {
	struct xpool_slab *prev, *next;
	struct xpool_class *bucket;
	union xpool_header *first;
	size_t capacity;
	u_int count, remaining;
	long double align;
};
static struct xpool_class xpool_classes[44];
static pthread_mutex_t xpool_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t slab_bytes, cached_bytes, slot_bytes, live_slots, large_bytes;

#ifdef HAVE_MALLOC_TRIM
/* Batch allocator maintenance after substantial slab turnover. */
static uint64_t xpool_returned, xpool_activity;
static int xpool_bulk_retired;

int
xpool_should_trim(void)
{
	return (__atomic_load_n(&xpool_bulk_retired, __ATOMIC_RELAXED) &&
	    __atomic_load_n(&xpool_returned, __ATOMIC_RELAXED) >=
	    64 * UINT64_C(1024) * 1024);
}

void
xpool_note_bulk_retirement(u_int rows)
{
	/* Small rebuilds benefit from keeping free arena pages warm. */
	if (rows >= 65536)
		__atomic_store_n(&xpool_bulk_retired, 1, __ATOMIC_RELAXED);
}

uint64_t
xpool_trim_activity(void)
{
	return (__atomic_load_n(&xpool_activity, __ATOMIC_RELAXED));
}

void
xpool_trim(void)
{
	__atomic_store_n(&xpool_bulk_retired, 0, __ATOMIC_RELAXED);
	__atomic_exchange_n(&xpool_returned, 0, __ATOMIC_RELAXED);
	malloc_trim(0);
}
#endif

static size_t
xpool_slab_bytes(const struct xpool_slab *s)
{
	return (sizeof *s + s->count * (sizeof(union xpool_header) +
	    s->capacity));
}

void
xpool_memory(struct grid_memory *memory)
{
	if (pane_workers_enabled)
		pthread_mutex_lock(&xpool_mutex);
	memory->slab_bytes = slab_bytes;
	memory->cached_bytes = cached_bytes;
	memory->slot_bytes = slot_bytes;
	memory->live_slots = live_slots;
	memory->large_bytes = __atomic_load_n(&large_bytes, __ATOMIC_RELAXED);
	if (pane_workers_enabled)
		pthread_mutex_unlock(&xpool_mutex);
}

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define XPOOL_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(XPOOL_ASAN)
#include <sanitizer/asan_interface.h>
#define XPOOL_POISON(p, n) __asan_poison_memory_region(p, n)
#define XPOOL_UNPOISON(p, n) __asan_unpoison_memory_region(p, n)
#else
#define XPOOL_POISON(p, n) ((void)0)
#define XPOOL_UNPOISON(p, n) ((void)0)
#endif
static void
xpool_unlink(struct xpool_slab *s)
{
	if (s->prev != NULL)
		s->prev->next = s->next;
	else
		s->bucket->available = s->next;
	if (s->next != NULL)
		s->next->prev = s->prev;
}
static void
xpool_link(struct xpool_slab *s)
{
	s->prev = NULL;
	s->next = s->bucket->available;
	if (s->next != NULL)
		s->next->prev = s;
	s->bucket->available = s;
}
static void *
xpool_alloc(size_t size)
{
	struct xpool_class *bucket;
	struct xpool_slab *s;
	union xpool_header *h;
	size_t capacity, stride;
	u_int bits, index, count, i;

	if (grid_job_metrics != NULL)
		grid_job_metrics->allocations++;
	if (size > 65536) {
		if (size > SIZE_MAX - sizeof *h)
			fatalx("xpool_alloc: overflow");
		h = xmalloc(sizeof *h + size);
		h->h.slab = NULL;
		h->h.u.capacity = size;
		h->h.refs = 1;
		if (grid_memory_enabled)
			__atomic_add_fetch(&large_bytes, size + sizeof *h,
			    __ATOMIC_RELAXED);
		return h + 1;
	}
	if (size <= 64) {
		index = (size - 1) / 16;
		capacity = (index + 1) * 16;
	} else {
		bits = sizeof(u_int) * CHAR_BIT - 1 -
		    __builtin_clz((u_int)size - 1);
		index = 4 + (bits - 6) * 4 + ((size - 1) >> (bits - 2)) - 4;
		capacity = (((size - 1) >> (bits - 2)) + 1) << (bits - 2);
	}
	if (pane_workers_enabled)
		pthread_mutex_lock(&xpool_mutex);
	bucket = &xpool_classes[index];
	s = bucket->available;
	if (s == NULL) {
		stride = sizeof *h + capacity;
		count = 65536 / stride;
		if (count == 0)
			count = 1;
		if (count > 64)
			count = 64;
		s = xmalloc(sizeof *s + count * stride);
#ifdef HAVE_MALLOC_TRIM
		__atomic_add_fetch(&xpool_activity, 1, __ATOMIC_RELAXED);
#endif
		s->bucket = bucket;
		s->capacity = capacity;
		s->count = s->remaining = count;
		if (grid_memory_enabled)
			slab_bytes += xpool_slab_bytes(s);
		s->first = NULL;
		for (i = 0; i < count; i++) {
			h = (void *)((char *)(s + 1) + i * stride);
			h->h.slab = s;
			h->h.u.next = s->first;
			s->first = h;
			XPOOL_POISON(h + 1, capacity);
		}
		xpool_link(s);
	}
	if (bucket->empty == s) {
		if (grid_memory_enabled)
			cached_bytes -= xpool_slab_bytes(s);
		bucket->empty = NULL;
	}
	if (grid_memory_enabled) {
		slot_bytes += s->capacity + sizeof *h;
		live_slots++;
	}
	h = s->first;
	s->first = h->h.u.next;
	if (--s->remaining == 0)
		xpool_unlink(s);
	h->h.u.capacity = size;
	h->h.refs = 1;
	XPOOL_UNPOISON(h + 1, size);
	if (pane_workers_enabled)
		pthread_mutex_unlock(&xpool_mutex);
	return h + 1;
}
void
xpool_free_private(void *ptr)
{
	union xpool_header *h;
	struct xpool_slab *s;
	if (ptr == NULL)
		return;
	h = (union xpool_header *)ptr - 1;
	s = h->h.slab;
	if (s == NULL) {
		if (grid_memory_enabled)
			__atomic_sub_fetch(&large_bytes, h->h.u.capacity + sizeof *h,
			    __ATOMIC_RELAXED);
		free(h);
		return;
	}
	if (pane_workers_enabled)
		pthread_mutex_lock(&xpool_mutex);
	if (grid_memory_enabled) {
		slot_bytes -= s->capacity + sizeof *h;
		live_slots--;
	}
	XPOOL_POISON(ptr, s->capacity);
	h->h.u.next = s->first;
	s->first = h;
	if (s->remaining++ == 0)
		xpool_link(s);
	if (s->remaining == s->count) {
		if (s->bucket->empty != NULL) {
			xpool_unlink(s);
			if (grid_memory_enabled)
				slab_bytes -= xpool_slab_bytes(s);
#ifdef HAVE_MALLOC_TRIM
			__atomic_add_fetch(&xpool_returned, xpool_slab_bytes(s),
			    __ATOMIC_RELAXED);
#endif
			free(s);
		} else {
			s->bucket->empty = s;
			if (grid_memory_enabled)
				cached_bytes += xpool_slab_bytes(s);
		}
	}
	if (pane_workers_enabled)
		pthread_mutex_unlock(&xpool_mutex);
}
void
xpool_retain(void *ptr)
{
	union xpool_header *h;

	if (ptr == NULL)
		return;
	h = (union xpool_header *)ptr - 1;
	__atomic_add_fetch(&h->h.refs, 1, __ATOMIC_RELAXED);
}

int
xpool_unique(void *ptr)
{
	union xpool_header *h = (union xpool_header *)ptr - 1;

	return (__atomic_load_n(&h->h.refs, __ATOMIC_ACQUIRE) == 1);
}

void
xpool_release(void *ptr)
{
	union xpool_header *h;

	if (ptr == NULL)
		return;
	h = (union xpool_header *)ptr - 1;
	/* A new retainer must already own a reference or borrow from an
	 * owner that remains pinned. The last owner can free directly. */
	if (__atomic_load_n(&h->h.refs, __ATOMIC_ACQUIRE) == 1 ||
	    __atomic_sub_fetch(&h->h.refs, 1, __ATOMIC_ACQ_REL) == 0)
		xpool_free_private(ptr);
}

void *
xpool_reallocarray_private(void *ptr, size_t nmemb, size_t size)
{
	union xpool_header *h;
	size_t capacity, previous;
	void *next;
	if (nmemb == 0 || size == 0 || nmemb > SIZE_MAX / size)
		fatalx("xpool_reallocarray: invalid size");
	size *= nmemb;
	if (ptr != NULL) {
		h = (union xpool_header *)ptr - 1;
		previous = h->h.u.capacity;
		capacity = h->h.slab != NULL ? h->h.slab->capacity : previous;
		if (size <= capacity && size >= capacity / 4) {
			XPOOL_UNPOISON(ptr, capacity);
			XPOOL_POISON((char *)ptr + size, capacity - size);
			h->h.u.capacity = size;
			return ptr;
		}
		if (h->h.slab == NULL && size > 65536) {
			if (size > SIZE_MAX - sizeof *h)
				fatalx("xpool_reallocarray: overflow");
			h = xrealloc(h, sizeof *h + size);
			if (grid_memory_enabled) {
				if (size >= previous)
					__atomic_add_fetch(&large_bytes,
					    size - previous, __ATOMIC_RELAXED);
				else
					__atomic_sub_fetch(&large_bytes,
					    previous - size, __ATOMIC_RELAXED);
			}
			h->h.u.capacity = size;
			return h + 1;
		}
	} else
		previous = 0;
	next = xpool_alloc(size);
	if (previous != 0) {
		if (size > previous)
			size = previous;
		if (grid_job_metrics != NULL)
			grid_job_metrics->growth_bytes += size;
		memcpy(next, ptr, size);
	}
	xpool_free_private(ptr);
	return next;
}
