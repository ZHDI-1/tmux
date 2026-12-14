/* $OpenBSD: hyperlinks.c,v 1.8 2026/11/13 09:58:45 nicm Exp $ */

/*
 * Copyright (c) 2021 Will <author@will.party>
 * Copyright (c) 2022 Jeff Chiang <pobomp@gmail.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <sys/types.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "restart-staging.h"

/*
 * OSC 8 hyperlinks, described at:
 *
 *     https://gist.github.com/egmontkob/eb114294efbcd5adb1944c9f3cb5feda
 *
 * Each hyperlink and ID combination is assigned a number ("inner" in this
 * file) which is stored in an extended grid cell and maps into a tree here.
 *
 * Each URI has one inner number and one external ID (which tmux uses to send
 * the hyperlink to the terminal) and one internal ID (which is received from
 * the sending application inside tmux).
 *
 * Anonymous hyperlinks are each unique and are not reused even if they have
 * the same URI (terminals will not want to tie them together).
 */

#define MAX_HYPERLINKS 5000
#define HYPERLINKS_QUOTA_CHUNK 128U
#define HYPERLINKS_EXT_BATCH 1024LL

static long long hyperlinks_next_external_id = 1;
static uint64_t hyperlinks_main_epoch = 1;
static const char hyperlinks_empty_id[] = "";
static __thread long long hyperlinks_tls_ext_next;
static __thread long long hyperlinks_tls_ext_end;

struct hyperlinks;
TAILQ_HEAD(hyperlinks_set_list, hyperlinks);

static pthread_mutex_t global_sets_lock = PTHREAD_MUTEX_INITIALIZER;
static struct hyperlinks_set_list global_sets =
    TAILQ_HEAD_INITIALIZER(global_sets);
static u_int global_reserved;
static u_int global_active_sets;
static u_int global_reserved_atomic;
static u_int global_active_atomic;
static u_int global_count_atomic;
static u_int global_retired_sets;

struct hyperlinks_uri {
	u_int			 inner;
	const char		*internal_id;
	char			 external_id[24];
	const char		*uri;

	TAILQ_ENTRY(hyperlinks_uri) list_entry;
	RB_ENTRY(hyperlinks_uri)    by_inner_entry;
	RB_ENTRY(hyperlinks_uri)    by_uri_entry; /* by internal ID and URI */
};
RB_HEAD(hyperlinks_by_uri_tree, hyperlinks_uri);
RB_HEAD(hyperlinks_by_inner_tree, hyperlinks_uri);

TAILQ_HEAD(hyperlinks_list, hyperlinks_uri);

struct hyperlinks {
	pthread_mutex_t			lock;
	u_int				next_inner;
	u_int				count;
	u_int				quota; /* written under global+hl lock */
	u_int				references; /* atomic */
	int				has_touched;
	int				has_retired;
	uint64_t			touched_epoch;
	TAILQ_ENTRY(hyperlinks)		global_entry;
	struct hyperlinks_list		list;
	struct hyperlinks_list		retired;
	struct hyperlinks_by_inner_tree	by_inner;
	struct hyperlinks_by_uri_tree	by_uri;
};

static long long
hyperlinks_alloc_ext_id(void)
{
	if (hyperlinks_tls_ext_next >= hyperlinks_tls_ext_end) {
		long long base = __atomic_fetch_add(
		    &hyperlinks_next_external_id, HYPERLINKS_EXT_BATCH,
		    __ATOMIC_RELAXED);
		hyperlinks_tls_ext_next = base;
		hyperlinks_tls_ext_end = base + HYPERLINKS_EXT_BATCH;
	}
	return (hyperlinks_tls_ext_next++);
}

static int
hyperlinks_by_uri_cmp(struct hyperlinks_uri *left, struct hyperlinks_uri *right)
{
	int	r;

	if (*left->internal_id == '\0' || *right->internal_id == '\0') {
		/*
		 * If both URIs are anonymous, use the inner for comparison so
		 * that they do not match even if the URI is the same - each
		 * anonymous URI should be unique.
		 */
		if (*left->internal_id != '\0')
			return (-1);
		if (*right->internal_id != '\0')
			return (1);
		if (left->inner < right->inner)
			return (-1);
		if (left->inner > right->inner)
			return (1);
		return (0);
	}

	r = strcmp(left->internal_id, right->internal_id);
	if (r != 0)
		return (r);
	return (strcmp(left->uri, right->uri));
}
RB_PROTOTYPE_STATIC(hyperlinks_by_uri_tree, hyperlinks_uri, by_uri_entry,
    hyperlinks_by_uri_cmp);
RB_GENERATE_STATIC(hyperlinks_by_uri_tree, hyperlinks_uri, by_uri_entry,
    hyperlinks_by_uri_cmp);

static int
hyperlinks_by_inner_cmp(struct hyperlinks_uri *left,
    struct hyperlinks_uri *right)
{
	if (left->inner < right->inner)
		return (-1);
	if (left->inner > right->inner)
		return (1);
	return (0);
}
RB_PROTOTYPE_STATIC(hyperlinks_by_inner_tree, hyperlinks_uri, by_inner_entry,
    hyperlinks_by_inner_cmp);
RB_GENERATE_STATIC(hyperlinks_by_inner_tree, hyperlinks_uri, by_inner_entry,
    hyperlinks_by_inner_cmp);

static void
hyperlinks_unlink_locked(struct hyperlinks *hl, struct hyperlinks_uri *hlu)
{
	TAILQ_REMOVE(&hl->list, hlu, list_entry);
	hl->count--;

	RB_REMOVE(hyperlinks_by_inner_tree, &hl->by_inner, hlu);
	if (*hlu->internal_id != '\0')
		RB_REMOVE(hyperlinks_by_uri_tree, &hl->by_uri, hlu);
}

static void
hyperlinks_free_uri(struct hyperlinks_uri *hlu)
{
	if (hlu->internal_id != hyperlinks_empty_id)
		free((void *)hlu->internal_id);
	free((void *)hlu->uri);
	free(hlu);
}

static void
hyperlinks_free_list(struct hyperlinks_list *list)
{
	struct hyperlinks_uri	*hlu;

	while ((hlu = TAILQ_FIRST(list)) != NULL) {
		TAILQ_REMOVE(list, hlu, list_entry);
		hyperlinks_free_uri(hlu);
	}
}

/* Splice retired list into doomed when Main has passed a quiescent point. */
static void
hyperlinks_mark_retired_locked(struct hyperlinks *hl)
{
	if (!hl->has_retired) {
		hl->has_retired = 1;
		__atomic_add_fetch(&global_retired_sets, 1, __ATOMIC_RELEASE);
	}
}

static void
hyperlinks_drain_retired_locked(struct hyperlinks *hl,
    struct hyperlinks_list *doomed, uint64_t cur_epoch)
{
	struct hyperlinks_uri	*hlu;

	if (hl->has_touched && hl->touched_epoch == cur_epoch)
		return;
	hl->has_touched = 0;
	while ((hlu = TAILQ_FIRST(&hl->retired)) != NULL) {
		TAILQ_REMOVE(&hl->retired, hlu, list_entry);
		TAILQ_INSERT_TAIL(doomed, hlu, list_entry);
	}
	if (hl->has_retired) {
		hl->has_retired = 0;
		__atomic_sub_fetch(&global_retired_sets, 1, __ATOMIC_ACQ_REL);
	}
}

/*
 * Trim donor down to new_quota under global_sets_lock -> donor->lock.
 * Evicted entries are moved to doomed (or donor->retired if Main touched
 * donor in the current epoch) so sum(count) <= global_reserved <= 5000 always.
 */
static void
hyperlinks_trim_donor_locked(struct hyperlinks *donor, u_int take,
    struct hyperlinks_list *doomed)
{
	struct hyperlinks_uri	*evict;
	uint64_t		 cur_epoch;
	u_int			 new_quota, evicted = 0;
	int			 can_free_now;

	pthread_mutex_lock(&donor->lock);
	cur_epoch = __atomic_load_n(&hyperlinks_main_epoch, __ATOMIC_ACQUIRE);
	can_free_now = (!donor->has_touched ||
	    donor->touched_epoch != cur_epoch);
	if (can_free_now)
		hyperlinks_drain_retired_locked(donor, doomed, cur_epoch);
	new_quota = donor->quota - take;
	while (donor->count > new_quota) {
		evict = TAILQ_FIRST(&donor->list);
		hyperlinks_unlink_locked(donor, evict);
		evicted++;
		if (can_free_now)
			TAILQ_INSERT_TAIL(doomed, evict, list_entry);
		else {
			TAILQ_INSERT_TAIL(&donor->retired, evict, list_entry);
			hyperlinks_mark_retired_locked(donor);
		}
	}
	if (evicted > 0)
		__atomic_sub_fetch(&global_count_atomic, evicted,
		    __ATOMIC_RELAXED);
	if (donor->quota > 0 && new_quota == 0 && global_active_sets > 0)
		global_active_sets--;
	donor->quota = new_quota;
	global_reserved -= take;
	pthread_mutex_unlock(&donor->lock);
}

/*
 * Acquire or rebalance quota for hl from the global MAX_HYPERLINKS (5,000)
 * budget. Strict lock order: global_sets_lock -> per-set hl->lock.
 * Pass 0 always reclaims unused donor reservations before any live eviction.
 * Never called on steady-state puts once global_count == MAX_HYPERLINKS and
 * sets are at their fair share.
 */
static void
hyperlinks_grow_quota_locked(struct hyperlinks *hl,
    struct hyperlinks_list *doomed)
{
	struct hyperlinks	*donor, *next;
	u_int			 active, fair, give = 0, reclaimed = 0;
	u_int			 want = 0, stolen = 0;

	active = global_active_sets + (hl->quota == 0 ? 1U : 0U);
	fair = active > 0 ? (MAX_HYPERLINKS / active) : MAX_HYPERLINKS;

	if (global_reserved < MAX_HYPERLINKS) {
		u_int avail = MAX_HYPERLINKS - global_reserved;

		give = avail < HYPERLINKS_QUOTA_CHUNK ?
		    avail : HYPERLINKS_QUOTA_CHUNK;
		pthread_mutex_lock(&hl->lock);
		if (hl->quota == 0)
			global_active_sets++;
		hl->quota += give;
		global_reserved += give;
		pthread_mutex_unlock(&hl->lock);
	}

	/*
	 * Pass 0: Reclaim unused quota slack (donor->quota > donor->count)
	 * from other sets WITHOUT evicting a single live hyperlink!
	 */
	if (give == 0) {
		u_int need = HYPERLINKS_QUOTA_CHUNK;

		TAILQ_FOREACH_SAFE(donor, &global_sets, global_entry, next) {
			u_int slack, take;

			if (donor == hl || donor->quota == 0)
				continue;
			pthread_mutex_lock(&donor->lock);
			if (donor->quota > donor->count) {
				slack = donor->quota - donor->count;
				take = slack < need ? slack : need;
				donor->quota -= take;
				global_reserved -= take;
				if (donor->quota == 0 && global_active_sets > 0)
					global_active_sets--;
				pthread_mutex_unlock(&donor->lock);
				reclaimed += take;
				need -= take;
				if (need == 0)
					break;
			} else {
				pthread_mutex_unlock(&donor->lock);
			}
		}
		if (reclaimed > 0) {
			pthread_mutex_lock(&hl->lock);
			if (hl->quota == 0)
				global_active_sets++;
			hl->quota += reclaimed;
			global_reserved += reclaimed;
			pthread_mutex_unlock(&hl->lock);
		}
	}

	/*
	 * Pass 2 (all MAX_HYPERLINKS slots are live across active sets):
	 * transfer ONLY 1 slot for the pending insertion so 1 new hyperlink
	 * evicts at most 1 live entry (preserving full 5,000 live capacity).
	 */
	if (give == 0 && reclaimed == 0 && (hl->quota == 0 || hl->quota < fair))
		want = 1U;

	if (want > 0) {
		u_int floor = fair > 0 ? fair : 1U;

		TAILQ_FOREACH_SAFE(donor, &global_sets, global_entry, next) {
			u_int take;

			if (donor == hl || donor->quota <= floor)
				continue;
			take = donor->quota - floor;
			if (take > want)
				take = want;
			hyperlinks_trim_donor_locked(donor, take, doomed);
			TAILQ_REMOVE(&global_sets, donor, global_entry);
			TAILQ_INSERT_TAIL(&global_sets, donor, global_entry);
			stolen += take;
			want -= take;
			if (want == 0)
				break;
		}
		/* >5,000 active sets: round-robin steal 1 slot from oldest donor. */
		if (hl->quota == 0 && stolen == 0) {
			TAILQ_FOREACH_SAFE(donor, &global_sets, global_entry,
			    next) {
				if (donor == hl || donor->quota == 0)
					continue;
				hyperlinks_trim_donor_locked(donor, 1U,
				    doomed);
				TAILQ_REMOVE(&global_sets, donor, global_entry);
				TAILQ_INSERT_TAIL(&global_sets, donor,
				    global_entry);
				stolen = 1U;
				break;
			}
		}
		if (stolen > 0) {
			pthread_mutex_lock(&hl->lock);
			if (hl->quota == 0)
				global_active_sets++;
			hl->quota += stolen;
			global_reserved += stolen;
			pthread_mutex_unlock(&hl->lock);
		}
	}

	__atomic_store_n(&global_reserved_atomic, global_reserved,
	    __ATOMIC_RELEASE);
	__atomic_store_n(&global_active_atomic, global_active_sets,
	    __ATOMIC_RELEASE);
}

/* Store a new hyperlink or return if it already exists. */
u_int
hyperlinks_put(struct hyperlinks *hl, const char *uri_in,
    const char *internal_id_in)
{
	struct hyperlinks_uri	 find, *hlu, *evict;
	struct hyperlinks_list	 doomed = TAILQ_HEAD_INITIALIZER(doomed);
	char			*uri;
	const char		*internal_id;
	long long		 ext_id;
	uint64_t		 cur_epoch;
	u_int			 inner, active, fair;
	int			 can_free_now, held_global = 0;

	if (hl == NULL)
		return (0);

	/*
	 * Anonymous URIs are stored with an empty internal ID and are never
	 * deduplicated in by_uri (each anonymous URI gets a fresh inner ID).
	 */
	if (internal_id_in == NULL)
		internal_id_in = "";

	utf8_stravis(&uri, uri_in, VIS_OCTAL|VIS_CSTYLE);
	if (strlen(uri) > MAX_HYPERLINK_URI) {
		free(uri);
		return (0);
	}

	if (*internal_id_in == '\0') {
		internal_id = hyperlinks_empty_id;
	} else {
		char *tmp_id;

		utf8_stravis(&tmp_id, internal_id_in, VIS_OCTAL|VIS_CSTYLE);
		if (*tmp_id == '\0') {
			free(tmp_id);
			internal_id = hyperlinks_empty_id;
		} else {
			internal_id = tmp_id;
		}
	}

	pthread_mutex_lock(&hl->lock);
	cur_epoch = __atomic_load_n(&hyperlinks_main_epoch, __ATOMIC_ACQUIRE);
	if (*internal_id != '\0') {
		find.uri = uri;
		find.internal_id = internal_id;

		evict = RB_FIND(hyperlinks_by_uri_tree, &hl->by_uri, &find);
		if (evict != NULL) {
			inner = evict->inner;
			hyperlinks_drain_retired_locked(hl, &doomed, cur_epoch);
			pthread_mutex_unlock(&hl->lock);
			free(uri);
			if (internal_id != hyperlinks_empty_id)
				free((void *)internal_id);
			hyperlinks_free_list(&doomed);
			return (inner);
		}
	}

	/*
	 * Slow path: if quota growth or rebalancing is needed, complete both
	 * quota acquisition and insertion under global_sets_lock -> hl->lock
	 * so concurrent writers can never steal a granted slot before insert.
	 */
	active = __atomic_load_n(&global_active_atomic, __ATOMIC_RELAXED);
	fair = active > 0 ? (MAX_HYPERLINKS / active) : MAX_HYPERLINKS;
	if (hl->quota == 0 ||
	    (hl->count >= hl->quota &&
	    (__atomic_load_n(&global_reserved_atomic, __ATOMIC_RELAXED) <
	    MAX_HYPERLINKS ||
	    __atomic_load_n(&global_count_atomic, __ATOMIC_RELAXED) <
	    MAX_HYPERLINKS || hl->quota < fair))) {
		int need_grow;

		pthread_mutex_unlock(&hl->lock);
		pthread_mutex_lock(&global_sets_lock);
		held_global = 1;
		/*
		 * Recheck named duplicate and current quota BEFORE trimming
		 * any donor so concurrent writers inserting the same named
		 * hyperlink never evict two donor entries at cap.
		 */
		pthread_mutex_lock(&hl->lock);
		cur_epoch = __atomic_load_n(&hyperlinks_main_epoch,
		    __ATOMIC_ACQUIRE);
		if (*internal_id != '\0') {
			find.uri = uri;
			find.internal_id = internal_id;
			evict = RB_FIND(hyperlinks_by_uri_tree, &hl->by_uri,
			    &find);
			if (evict != NULL) {
				inner = evict->inner;
				hyperlinks_drain_retired_locked(hl, &doomed,
				    cur_epoch);
				pthread_mutex_unlock(&hl->lock);
				pthread_mutex_unlock(&global_sets_lock);
				free(uri);
				if (internal_id != hyperlinks_empty_id)
					free((void *)internal_id);
				hyperlinks_free_list(&doomed);
				return (inner);
			}
		}
		need_grow = (hl->quota == 0 || hl->count >= hl->quota);
		if (need_grow) {
			pthread_mutex_unlock(&hl->lock);
			hyperlinks_grow_quota_locked(hl, &doomed);
			pthread_mutex_lock(&hl->lock);
			cur_epoch = __atomic_load_n(&hyperlinks_main_epoch,
			    __ATOMIC_ACQUIRE);
			if (*internal_id != '\0') {
				find.uri = uri;
				find.internal_id = internal_id;
				evict = RB_FIND(hyperlinks_by_uri_tree,
				    &hl->by_uri, &find);
				if (evict != NULL) {
					inner = evict->inner;
					hyperlinks_drain_retired_locked(hl,
					    &doomed, cur_epoch);
					pthread_mutex_unlock(&hl->lock);
					pthread_mutex_unlock(&global_sets_lock);
					free(uri);
					if (internal_id != hyperlinks_empty_id)
						free((void *)internal_id);
					hyperlinks_free_list(&doomed);
					return (inner);
				}
			}
		}
	}
	if (hl->quota == 0) {
		pthread_mutex_unlock(&hl->lock);
		if (held_global)
			pthread_mutex_unlock(&global_sets_lock);
		free(uri);
		if (internal_id != hyperlinks_empty_id)
			free((void *)internal_id);
		hyperlinks_free_list(&doomed);
		return (0);
	}

	hlu = xcalloc(1, sizeof *hlu);
	ext_id = hyperlinks_alloc_ext_id();
	xsnprintf(hlu->external_id, sizeof hlu->external_id, "tmux%llX",
	    ext_id);

	hlu->inner = hl->next_inner++;
	if (hl->next_inner == 0)
		hl->next_inner = 1;
	hlu->internal_id = internal_id;
	hlu->uri = uri;
	if (*internal_id != '\0')
		RB_INSERT(hyperlinks_by_uri_tree, &hl->by_uri, hlu);
	RB_INSERT(hyperlinks_by_inner_tree, &hl->by_inner, hlu);

	TAILQ_INSERT_TAIL(&hl->list, hlu, list_entry);
	hl->count++;

	/*
	 * Evict per-pane directly on the calling thread under hl->lock to
	 * maintain hl->count <= hl->quota (sum(quota) <= MAX_HYPERLINKS).
	 */
	{
		u_int evicted = 0;

		can_free_now = (!hl->has_touched ||
		    hl->touched_epoch != cur_epoch);
		if (can_free_now)
			hyperlinks_drain_retired_locked(hl, &doomed, cur_epoch);
		while (hl->count > hl->quota) {
			evict = TAILQ_FIRST(&hl->list);
			hyperlinks_unlink_locked(hl, evict);
			evicted++;
			if (can_free_now)
				TAILQ_INSERT_TAIL(&doomed, evict, list_entry);
			else {
				TAILQ_INSERT_TAIL(&hl->retired, evict,
				    list_entry);
				hyperlinks_mark_retired_locked(hl);
			}
		}
		if (evicted == 0)
			__atomic_add_fetch(&global_count_atomic, 1,
			    __ATOMIC_RELAXED);
		else if (evicted > 1)
			__atomic_sub_fetch(&global_count_atomic, evicted - 1,
			    __ATOMIC_RELAXED);
	}
	inner = hlu->inner;
	pthread_mutex_unlock(&hl->lock);
	if (held_global)
		pthread_mutex_unlock(&global_sets_lock);

	hyperlinks_free_list(&doomed);
	return (inner);
}

int
hyperlinks_has_named(struct hyperlinks *hl, const char *uri_in,
    const char *internal_id_in)
{
	struct hyperlinks_uri	 find;
	char			*uri, *tmp_id;
	int			 found;

	if (hl == NULL || uri_in == NULL || internal_id_in == NULL ||
	    *internal_id_in == '\0')
		return (0);
	utf8_stravis(&uri, uri_in, VIS_OCTAL|VIS_CSTYLE);
	if (strlen(uri) > MAX_HYPERLINK_URI) {
		free(uri);
		return (0);
	}
	utf8_stravis(&tmp_id, internal_id_in, VIS_OCTAL|VIS_CSTYLE);
	if (*tmp_id == '\0') {
		free(tmp_id);
		free(uri);
		return (0);
	}
	find.uri = uri;
	find.internal_id = tmp_id;
	pthread_mutex_lock(&hl->lock);
	found = RB_FIND(hyperlinks_by_uri_tree, &hl->by_uri, &find) != NULL;
	pthread_mutex_unlock(&hl->lock);
	free(tmp_id);
	free(uri);
	return (found);
}

/*
 * Advance Main's quiescent epoch and drain any sets that accumulated deferred
 * retired entries while Main held a URI pointer in an earlier epoch.
 * Fast path (global_retired_sets == 0) takes no locks.
 */
void
hyperlinks_gc(void)
{
	struct hyperlinks_list	 doomed = TAILQ_HEAD_INITIALIZER(doomed);
	struct hyperlinks	*hl;
	uint64_t		 cur_epoch;

	cur_epoch = __atomic_add_fetch(&hyperlinks_main_epoch, 1,
	    __ATOMIC_RELEASE);
	if (__atomic_load_n(&global_retired_sets, __ATOMIC_ACQUIRE) == 0)
		return;

	pthread_mutex_lock(&global_sets_lock);
	TAILQ_FOREACH(hl, &global_sets, global_entry) {
		pthread_mutex_lock(&hl->lock);
		if (hl->has_retired)
			hyperlinks_drain_retired_locked(hl, &doomed, cur_epoch);
		pthread_mutex_unlock(&hl->lock);
	}
	pthread_mutex_unlock(&global_sets_lock);

	hyperlinks_free_list(&doomed);
}

/* Shared lookup by inner number (main thread only; preserves epoch tracking). */
static int
hyperlinks_lookup(struct hyperlinks *hl, u_int inner, const char **uri_out,
    const char **internal_id_out, const char **external_id_out)
{
	struct hyperlinks_uri	find, *hlu;
	struct hyperlinks_list	doomed = TAILQ_HEAD_INITIALIZER(doomed);
	uint64_t		cur_epoch;
	int			found = 0;

	if (hl == NULL || inner == 0)
		return (0);
	find.inner = inner;

	pthread_mutex_lock(&hl->lock);
	cur_epoch = __atomic_load_n(&hyperlinks_main_epoch, __ATOMIC_ACQUIRE);
	hyperlinks_drain_retired_locked(hl, &doomed, cur_epoch);
	hlu = RB_FIND(hyperlinks_by_inner_tree, &hl->by_inner, &find);
	if (hlu != NULL) {
		hl->touched_epoch = cur_epoch;
		hl->has_touched = 1;
		if (uri_out != NULL)
			*uri_out = hlu->uri;
		if (internal_id_out != NULL)
			*internal_id_out = hlu->internal_id;
		if (external_id_out != NULL)
			*external_id_out = hlu->external_id;
		found = 1;
	}
	pthread_mutex_unlock(&hl->lock);

	hyperlinks_free_list(&doomed);
	return (found);
}

/* Get hyperlink by inner number (main thread only). */
int
hyperlinks_get(struct hyperlinks *hl, u_int inner, const char **uri_out,
    const char **internal_id_out, const char **external_id_out)
{
	return (hyperlinks_lookup(hl, inner, uri_out, internal_id_out,
	    external_id_out));
}

/* Thread-safe copy-out hyperlink lookup (copies strings under hl->lock). */
int
hyperlinks_copy_str(struct hyperlinks *hl, u_int inner, char **uri_out,
    char **internal_id_out, char **external_id_out)
{
	struct hyperlinks_uri	find, *hlu;
	int			found = 0;

	if (hl == NULL || inner == 0)
		return (0);
	find.inner = inner;

	pthread_mutex_lock(&hl->lock);
	hlu = RB_FIND(hyperlinks_by_inner_tree, &hl->by_inner, &find);
	if (hlu != NULL) {
		if (uri_out != NULL)
			*uri_out = hlu->uri != NULL ? xstrdup(hlu->uri) : NULL;
		if (internal_id_out != NULL)
			*internal_id_out = hlu->internal_id != NULL ?
			    xstrdup(hlu->internal_id) : NULL;
		if (external_id_out != NULL)
			*external_id_out = xstrdup(hlu->external_id);
		found = 1;
	}
	pthread_mutex_unlock(&hl->lock);
	return (found);
}

/* Initialize hyperlink set. */
struct hyperlinks *
hyperlinks_init(void)
{
	struct hyperlinks	*hl;

	hl = xcalloc(1, sizeof *hl);
	pthread_mutex_init(&hl->lock, NULL);
	hl->next_inner = 1;
	TAILQ_INIT(&hl->list);
	TAILQ_INIT(&hl->retired);
	RB_INIT(&hl->by_uri);
	RB_INIT(&hl->by_inner);
	hl->references = 1;

	pthread_mutex_lock(&global_sets_lock);
	TAILQ_INSERT_TAIL(&global_sets, hl, global_entry);
	pthread_mutex_unlock(&global_sets_lock);
	return (hl);
}

/* Copy hyperlink set. */
struct hyperlinks *
hyperlinks_copy(struct hyperlinks *hl)
{
	if (hl == NULL)
		return (NULL);
	__atomic_add_fetch(&hl->references, 1, __ATOMIC_RELAXED);
	return (hl);
}

/* Free all hyperlinks but not the set itself. */
void
hyperlinks_reset(struct hyperlinks *hl)
{
	struct hyperlinks_uri	*hlu, *hlu1;
	struct hyperlinks_list	 doomed = TAILQ_HEAD_INITIALIZER(doomed);
	uint64_t		 cur_epoch;
	u_int			 evicted = 0;
	int			 can_free_now;

	if (hl == NULL)
		return;

	pthread_mutex_lock(&global_sets_lock);
	pthread_mutex_lock(&hl->lock);
	cur_epoch = __atomic_load_n(&hyperlinks_main_epoch, __ATOMIC_ACQUIRE);
	can_free_now = (!hl->has_touched || hl->touched_epoch != cur_epoch);
	if (can_free_now)
		hyperlinks_drain_retired_locked(hl, &doomed, cur_epoch);
	TAILQ_FOREACH_SAFE(hlu, &hl->list, list_entry, hlu1) {
		hyperlinks_unlink_locked(hl, hlu);
		evicted++;
		if (can_free_now)
			TAILQ_INSERT_TAIL(&doomed, hlu, list_entry);
		else {
			TAILQ_INSERT_TAIL(&hl->retired, hlu, list_entry);
			hyperlinks_mark_retired_locked(hl);
		}
	}
	if (evicted > 0)
		__atomic_sub_fetch(&global_count_atomic, evicted,
		    __ATOMIC_RELAXED);
	if (hl->quota > 0) {
		global_reserved -= hl->quota;
		hl->quota = 0;
		if (global_active_sets > 0)
			global_active_sets--;
		__atomic_store_n(&global_reserved_atomic, global_reserved,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&global_active_atomic, global_active_sets,
		    __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&hl->lock);
	pthread_mutex_unlock(&global_sets_lock);

	hyperlinks_free_list(&doomed);
}

/* Free hyperlink set. */
void
hyperlinks_free(struct hyperlinks *hl)
{
	struct hyperlinks_uri	*hlu, *hlu1;
	struct hyperlinks_list	 doomed = TAILQ_HEAD_INITIALIZER(doomed);

	if (hl == NULL)
		return;
	if (__atomic_sub_fetch(&hl->references, 1, __ATOMIC_ACQ_REL) != 0)
		return;

	pthread_mutex_lock(&global_sets_lock);
	TAILQ_REMOVE(&global_sets, hl, global_entry);
	if (hl->count > 0)
		__atomic_sub_fetch(&global_count_atomic, hl->count,
		    __ATOMIC_RELAXED);
	if (hl->has_retired) {
		hl->has_retired = 0;
		__atomic_sub_fetch(&global_retired_sets, 1, __ATOMIC_ACQ_REL);
	}
	if (hl->quota > 0) {
		global_reserved -= hl->quota;
		hl->quota = 0;
		if (global_active_sets > 0)
			global_active_sets--;
		__atomic_store_n(&global_reserved_atomic, global_reserved,
		    __ATOMIC_RELEASE);
		__atomic_store_n(&global_active_atomic, global_active_sets,
		    __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&global_sets_lock);

	TAILQ_FOREACH_SAFE(hlu, &hl->list, list_entry, hlu1) {
		hyperlinks_unlink_locked(hl, hlu);
		TAILQ_INSERT_TAIL(&doomed, hlu, list_entry);
	}
	while ((hlu = TAILQ_FIRST(&hl->retired)) != NULL) {
		TAILQ_REMOVE(&hl->retired, hlu, list_entry);
		TAILQ_INSERT_TAIL(&doomed, hlu, list_entry);
	}
	pthread_mutex_destroy(&hl->lock);
	hyperlinks_free_list(&doomed);
	free(hl);
}

int
hyperlinks_get_entry(struct hyperlinks *hl, u_int inner,
    const char **internal_id, const char **uri)
{
	return (hyperlinks_lookup(hl, inner, uri, internal_id, NULL));
}
