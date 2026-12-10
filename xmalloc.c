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
#if defined(__linux__)
#include <sys/mman.h>
#endif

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
 * Per-thread owned size-class slabs with lock-free MPSC remote-free stacks.
 * Four classes per doubling bound internal waste to 25%; keep at most one
 * entirely empty slab per class per thread. Shared grid rows retain payload
 * allocations. A writer first makes them private.
 */
#define XPOOL_NCLASSES 44
#define XPOOL_REMOTE_ORPHAN ((union xpool_header *)(uintptr_t)1)

struct xpool_slab;
struct xpool_thread;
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
struct xpool_chunk;
struct xpool_slab {
	struct xpool_slab *prev, *next;
	struct xpool_class *bucket;
	struct xpool_thread *owner;
	struct xpool_chunk *chunk;
	union xpool_header *first;
	size_t capacity;
	u_int count, remaining, chunk_slot;
} __attribute__((aligned(__alignof__(long double))));
#if defined(__linux__) && defined(MADV_DONTFORK)
#define XPOOL_THREAD_SLAB_CACHE 16
#endif
struct xpool_thread {
	struct xpool_class classes[XPOOL_NCLASSES];
#if defined(__linux__) && defined(MADV_DONTFORK)
	struct xpool_slab *slab_cache[XPOOL_THREAD_SLAB_CACHE];
	u_int slab_cache_n;
#endif
	u_int local_ops;
	u_int stat_ops;
	u_int slab_activity_ops;
	int64_t slot_bytes_delta;
	int64_t live_slots_delta;
	char pad[64];
	union xpool_header *remote;
	u_int refs;
};
static struct xpool_thread xpool_main_thread = { .refs = 1 };
static __thread struct xpool_thread *xpool_tls;
static pthread_mutex_t xpool_orphan_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t slab_bytes __attribute__((aligned(64)));
static uint64_t cached_bytes __attribute__((aligned(64)));
static uint64_t slot_bytes __attribute__((aligned(64)));
static uint64_t live_slots __attribute__((aligned(64)));
static uint64_t large_bytes __attribute__((aligned(64)));

static void
xpool_flush_stats(struct xpool_thread *t)
{
	if (t->slot_bytes_delta != 0) {
		__atomic_add_fetch(&slot_bytes, (uint64_t)t->slot_bytes_delta,
		    __ATOMIC_RELAXED);
		t->slot_bytes_delta = 0;
	}
	if (t->live_slots_delta != 0) {
		__atomic_add_fetch(&live_slots, (uint64_t)t->live_slots_delta,
		    __ATOMIC_RELAXED);
		t->live_slots_delta = 0;
	}
	t->stat_ops = 0;
}

#ifdef HAVE_MALLOC_TRIM
/* Batch allocator maintenance after substantial slab turnover. */
static uint64_t xpool_returned __attribute__((aligned(64)));
static uint64_t xpool_activity __attribute__((aligned(64)));
static int xpool_bulk_retired __attribute__((aligned(64)));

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

static struct xpool_thread *
xpool_thread_get(void)
{
	struct xpool_thread *t = xpool_tls;

	if (t != NULL)
		return (t);
	if (!pane_worker_thread) {
		xpool_tls = &xpool_main_thread;
		return (&xpool_main_thread);
	}
	t = xcalloc(1, sizeof *t);
	t->refs = 1;
	xpool_tls = t;
	return (t);
}

static void
xpool_thread_unref(struct xpool_thread *t)
{
	if (t == &xpool_main_thread)
		return;
	if (__atomic_sub_fetch(&t->refs, 1, __ATOMIC_ACQ_REL) == 0)
		free(t);
}

#if defined(__linux__) && defined(MADV_DONTFORK)
#define XPOOL_SLAB_SLOT_BYTES 65536
#define XPOOL_CHUNK_SLOTS 32
#define XPOOL_CHUNK_BYTES ((size_t)XPOOL_SLAB_SLOT_BYTES * XPOOL_CHUNK_SLOTS)
#define XPOOL_CHUNK_WARM_MAX 8

struct xpool_chunk {
	char			*base;
	uint32_t		 free_mask;
	struct xpool_chunk	*prev, *next;
};

static pthread_mutex_t xpool_chunk_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct xpool_chunk *xpool_chunks_avail;
static struct xpool_chunk *xpool_chunks_empty;
static u_int xpool_chunks_empty_count;

static void
xpool_chunk_unlink(struct xpool_chunk **head, struct xpool_chunk *c)
{
	if (c->prev != NULL)
		c->prev->next = c->next;
	else
		*head = c->next;
	if (c->next != NULL)
		c->next->prev = c->prev;
	c->prev = c->next = NULL;
}

static void
xpool_chunk_link(struct xpool_chunk **head, struct xpool_chunk *c)
{
	c->prev = NULL;
	c->next = *head;
	if (*head != NULL)
		(*head)->prev = c;
	*head = c;
}

static struct xpool_slab *
xpool_chunk_alloc_slab(struct xpool_chunk **chunk_out, u_int *slot_out)
{
	struct xpool_chunk *c;
	void *mem;
	u_int slot;

	pthread_mutex_lock(&xpool_chunk_mutex);
	c = xpool_chunks_avail;
	if (c == NULL && xpool_chunks_empty != NULL) {
		c = xpool_chunks_empty;
		xpool_chunk_unlink(&xpool_chunks_empty, c);
		xpool_chunks_empty_count--;
		xpool_chunk_link(&xpool_chunks_avail, c);
	}
	if (c == NULL) {
		pthread_mutex_unlock(&xpool_chunk_mutex);
		mem = mmap(NULL, XPOOL_CHUNK_BYTES, PROT_READ|PROT_WRITE,
		    MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
		if (mem == MAP_FAILED)
			return (NULL);
		(void)madvise(mem, XPOOL_CHUNK_BYTES, MADV_DONTFORK);
		c = xcalloc(1, sizeof *c);
		c->base = mem;
		c->free_mask = UINT32_MAX;
		pthread_mutex_lock(&xpool_chunk_mutex);
		xpool_chunk_link(&xpool_chunks_avail, c);
	}
	slot = (u_int)__builtin_ctz(c->free_mask);
	c->free_mask &= ~(UINT32_C(1) << slot);
	if (c->free_mask == 0)
		xpool_chunk_unlink(&xpool_chunks_avail, c);
	pthread_mutex_unlock(&xpool_chunk_mutex);

	*chunk_out = c;
	*slot_out = slot;
	return ((struct xpool_slab *)(c->base + (size_t)slot * XPOOL_SLAB_SLOT_BYTES));
}

static void
xpool_chunk_free_slab(struct xpool_chunk *c, u_int slot)
{
	void *unmap_base = NULL;
	uint32_t prev_mask;

	pthread_mutex_lock(&xpool_chunk_mutex);
	prev_mask = c->free_mask;
	c->free_mask |= (UINT32_C(1) << slot);
	if (c->free_mask == UINT32_MAX) {
		if (prev_mask != 0)
			xpool_chunk_unlink(&xpool_chunks_avail, c);
		if (xpool_chunks_empty_count < XPOOL_CHUNK_WARM_MAX) {
			xpool_chunk_link(&xpool_chunks_empty, c);
			xpool_chunks_empty_count++;
		} else {
			unmap_base = c->base;
			free(c);
		}
	} else if (prev_mask == 0)
		xpool_chunk_link(&xpool_chunks_avail, c);
	pthread_mutex_unlock(&xpool_chunk_mutex);

	if (unmap_base != NULL)
		munmap(unmap_base, XPOOL_CHUNK_BYTES);
}
#endif

static void
xpool_free_slab(struct xpool_slab *s, struct xpool_thread *owner,
    int allow_cache)
{
	size_t bytes = xpool_slab_bytes(s);
#if defined(__linux__) && defined(MADV_DONTFORK)
	struct xpool_chunk *chunk = s->chunk;
	u_int slot = s->chunk_slot;
#endif

	if (grid_memory_enabled)
		__atomic_sub_fetch(&slab_bytes, bytes, __ATOMIC_RELAXED);
#ifdef HAVE_MALLOC_TRIM
	__atomic_add_fetch(&xpool_returned, bytes, __ATOMIC_RELAXED);
#endif
#if defined(__linux__) && defined(MADV_DONTFORK)
	if (chunk != NULL) {
		XPOOL_UNPOISON(s, XPOOL_SLAB_SLOT_BYTES);
		if (allow_cache && owner->slab_cache_n < XPOOL_THREAD_SLAB_CACHE) {
			s->chunk = chunk;
			s->chunk_slot = slot;
			owner->slab_cache[owner->slab_cache_n++] = s;
		} else
			xpool_chunk_free_slab(chunk, slot);
	} else
#else
	(void)allow_cache;
#endif
		free(s);
	xpool_thread_unref(owner);
}

static void
xpool_return_local(struct xpool_thread *t, union xpool_header *h,
    struct xpool_slab *s, int free_empty)
{
	struct xpool_class *bucket = s->bucket;

	h->h.u.next = s->first;
	s->first = h;
	if (s->remaining++ == 0)
		xpool_link(s);
	if (s->remaining == s->count) {
		if (free_empty || bucket->empty != NULL) {
			xpool_unlink(s);
			xpool_free_slab(s, t, !free_empty);
		} else {
			bucket->empty = s;
			if (grid_memory_enabled)
				__atomic_add_fetch(&cached_bytes,
				    xpool_slab_bytes(s), __ATOMIC_RELAXED);
		}
	}
}

static void
xpool_drain_list(struct xpool_thread *t, union xpool_header *list,
    int free_empty)
{
	union xpool_header *h, *next;

	for (h = list; h != NULL; h = next) {
		next = h->h.u.next;
		xpool_return_local(t, h, h->h.slab, free_empty);
	}
}

static void
xpool_thread_drain(struct xpool_thread *t)
{
	union xpool_header *list;

	xpool_flush_stats(t);
	if (__atomic_load_n(&t->remote, __ATOMIC_RELAXED) == NULL)
		return;
	list = __atomic_exchange_n(&t->remote, NULL, __ATOMIC_ACQ_REL);
	if (list != NULL)
		xpool_drain_list(t, list, 0);
}

static void
xpool_free_orphan(union xpool_header *h, struct xpool_slab *s,
    struct xpool_thread *owner)
{
	int destroy_slab;

	pthread_mutex_lock(&xpool_orphan_mutex);
	h->h.u.next = s->first;
	s->first = h;
	s->remaining++;
	destroy_slab = (s->remaining == s->count);
	pthread_mutex_unlock(&xpool_orphan_mutex);

	if (destroy_slab)
		xpool_free_slab(s, owner, 0);
}

void
xpool_worker_drain(void)
{
	struct xpool_thread *t;

	t = pane_worker_thread ? xpool_tls : &xpool_main_thread;
	if (t != NULL)
		xpool_thread_drain(t);
}

void
xpool_worker_cleanup(void)
{
	struct xpool_thread *t = xpool_tls;
	struct xpool_class *bucket;
	struct xpool_slab *s, *next;
	union xpool_header *list;
	u_int i;

	if (t == NULL || t == &xpool_main_thread)
		return;
	xpool_flush_stats(t);
	xpool_tls = NULL;

	pthread_mutex_lock(&xpool_orphan_mutex);
	list = __atomic_exchange_n(&t->remote, XPOOL_REMOTE_ORPHAN,
	    __ATOMIC_ACQ_REL);
	if (list != NULL)
		xpool_drain_list(t, list, 1);
	for (i = 0; i < XPOOL_NCLASSES; i++) {
		bucket = &t->classes[i];
		if (bucket->empty != NULL) {
			s = bucket->empty;
			bucket->empty = NULL;
			if (grid_memory_enabled)
				__atomic_sub_fetch(&cached_bytes,
				    xpool_slab_bytes(s), __ATOMIC_RELAXED);
			xpool_unlink(s);
			xpool_free_slab(s, t, 0);
		}
		for (s = bucket->available; s != NULL; s = next) {
			next = s->next;
			s->prev = s->next = NULL;
			s->bucket = NULL;
		}
		bucket->available = NULL;
	}
	pthread_mutex_unlock(&xpool_orphan_mutex);

#if defined(__linux__) && defined(MADV_DONTFORK)
	while (t->slab_cache_n > 0) {
		s = t->slab_cache[--t->slab_cache_n];
		xpool_chunk_free_slab(s->chunk, s->chunk_slot);
	}
#endif
	xpool_thread_unref(t);
}

void
xpool_memory(struct grid_memory *memory)
{
	if (!pane_worker_thread)
		xpool_thread_drain(&xpool_main_thread);
	memory->slab_bytes = __atomic_load_n(&slab_bytes, __ATOMIC_RELAXED);
	memory->cached_bytes = __atomic_load_n(&cached_bytes, __ATOMIC_RELAXED);
	memory->slot_bytes = __atomic_load_n(&slot_bytes, __ATOMIC_RELAXED);
	memory->live_slots = __atomic_load_n(&live_slots, __ATOMIC_RELAXED);
	memory->large_bytes = __atomic_load_n(&large_bytes, __ATOMIC_RELAXED);
}

static void *
xpool_alloc(size_t size)
{
	struct xpool_thread *t;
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
	t = xpool_thread_get();
	bucket = &t->classes[index];
	s = bucket->available;
	if (s == NULL) {
		xpool_thread_drain(t);
		s = bucket->available;
	}
	if (s == NULL) {
		size_t slab_total;
#if defined(__linux__) && defined(MADV_DONTFORK)
		struct xpool_chunk *chunk = NULL;
		u_int chunk_slot = 0;
#endif

		stride = sizeof *h + capacity;
		count = (65536 - sizeof *s) / stride;
		if (count == 0)
			count = 1;
		if (count > 64)
			count = 64;
		slab_total = sizeof *s + count * stride;
#if defined(__linux__) && defined(MADV_DONTFORK)
		if (slab_total >= 16384 && slab_total <= XPOOL_SLAB_SLOT_BYTES) {
			if (t->slab_cache_n > 0) {
				s = t->slab_cache[--t->slab_cache_n];
				chunk = s->chunk;
				chunk_slot = s->chunk_slot;
			} else
				s = xpool_chunk_alloc_slab(&chunk, &chunk_slot);
		} else
			s = NULL;
		if (s == NULL) {
			chunk = NULL;
			s = xmalloc(slab_total);
		}
		s->chunk = chunk;
		s->chunk_slot = chunk_slot;
#else
		s = xmalloc(slab_total);
		s->chunk = NULL;
		s->chunk_slot = 0;
#endif
#ifdef HAVE_MALLOC_TRIM
		if (++t->slab_activity_ops >= 16) {
			__atomic_add_fetch(&xpool_activity,
			    t->slab_activity_ops, __ATOMIC_RELAXED);
			t->slab_activity_ops = 0;
		}
#endif
		s->bucket = bucket;
		s->owner = t;
		if (t != &xpool_main_thread)
			__atomic_add_fetch(&t->refs, 1, __ATOMIC_RELAXED);
		s->capacity = capacity;
		s->count = s->remaining = count;
		if (grid_memory_enabled)
			__atomic_add_fetch(&slab_bytes, xpool_slab_bytes(s),
			    __ATOMIC_RELAXED);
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
			__atomic_sub_fetch(&cached_bytes, xpool_slab_bytes(s),
			    __ATOMIC_RELAXED);
		bucket->empty = NULL;
	}
	if (grid_memory_enabled) {
		t->slot_bytes_delta += (int64_t)(s->capacity + sizeof *h);
		t->live_slots_delta++;
		if (++t->stat_ops >= 1024)
			xpool_flush_stats(t);
	}
	h = s->first;
	s->first = h->h.u.next;
	if (--s->remaining == 0)
		xpool_unlink(s);
	h->h.u.capacity = size;
	h->h.refs = 1;
	XPOOL_UNPOISON(h + 1, size);
	return h + 1;
}

void
xpool_free_private(void *ptr)
{
	union xpool_header *h, *head;
	struct xpool_slab *s;
	struct xpool_thread *owner, *self;
	size_t capacity;

	if (ptr == NULL)
		return;
	h = (union xpool_header *)ptr - 1;
	s = h->h.slab;
	if (s == NULL) {
		if (grid_memory_enabled)
			__atomic_sub_fetch(&large_bytes,
			    h->h.u.capacity + sizeof *h, __ATOMIC_RELAXED);
		free(h);
		return;
	}
	capacity = s->capacity;
	XPOOL_POISON(ptr, capacity);
	owner = s->owner;
	self = pane_worker_thread ? xpool_tls : &xpool_main_thread;
	if (grid_memory_enabled) {
		if (self != NULL) {
			self->slot_bytes_delta -= (int64_t)(capacity + sizeof *h);
			self->live_slots_delta--;
			if (++self->stat_ops >= 1024)
				xpool_flush_stats(self);
		} else {
			__atomic_sub_fetch(&slot_bytes, capacity + sizeof *h,
			    __ATOMIC_RELAXED);
			__atomic_sub_fetch(&live_slots, 1, __ATOMIC_RELAXED);
		}
	}
	if (owner == self) {
		xpool_return_local(self, h, s, 0);
		if (++self->local_ops >= 256) {
			self->local_ops = 0;
			xpool_thread_drain(self);
		}
		return;
	}
	head = __atomic_load_n(&owner->remote, __ATOMIC_ACQUIRE);
	for (;;) {
		if (head == XPOOL_REMOTE_ORPHAN) {
			xpool_free_orphan(h, s, owner);
			return;
		}
		h->h.u.next = head;
		if (__atomic_compare_exchange_n(&owner->remote, &head, h, 1,
		    __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
			return;
	}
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
