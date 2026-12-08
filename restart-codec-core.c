/* $OpenBSD$ */

/*
 * Core checkpoint codecs (FDMN, GLOB, KEYS, PAST, SESS, WIND, LAYT, TERM,
 * PANE, PDIO) and staging object graph lifecycle.
 */

#include <sys/types.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "restart-staging.h"

#define MAX_OPT_ENTRIES		4096
#define MAX_ENV_ENTRIES		4096
#define MAX_LAYOUT_DEPTH	128
#define MAX_ENTITIES		65536

/* Durable pane flags preserved across live upgrade. */
#define RESTART_PANE_DURABLE_FLAGS \
	(PANE_ZOOMED|PANE_INPUTOFF|PANE_EXITED|PANE_STATUSREADY| \
	 PANE_STATUSDRAWN|PANE_EMPTY|PANE_UNSEENCHANGES|PANE_CMDRUNNING| \
	 PANE_ACTIVITY|PANE_CLOSEONCLICK|PANE_CAPTUREALLKEYS| \
	 PANE_FLOATOVERZOOM|PANE_CLOSEONCANCEL)

/* Durable window flags preserved across live upgrade. */
#define RESTART_WINDOW_DURABLE_FLAGS \
	(WINDOW_BELL|WINDOW_ACTIVITY|WINDOW_SILENCE|WINDOW_ZOOMED| \
	 WINDOW_WASZOOMED)

/* Staging cleanup helpers. */
static void
stg_options_free(struct stg_options *o)
{
	size_t	i, j;

	for (i = 0; i < o->count; i++) {
		free(o->entries[i].name);
		free(o->entries[i].value);
		for (j = 0; j < o->entries[i].item_count; j++) {
			free(o->entries[i].items[j].key);
			free(o->entries[i].items[j].value);
		}
		free(o->entries[i].items);
	}
	free(o->entries);
	memset(o, 0, sizeof *o);
}

static void
stg_environ_free(struct stg_environ *e)
{
	size_t	i;

	for (i = 0; i < e->count; i++) {
		free(e->entries[i].name);
		free(e->entries[i].value);
	}
	free(e->entries);
	memset(e, 0, sizeof *e);
}

static void
stg_layout_free(struct stg_layout_node *n)
{
	size_t	i;

	if (n == NULL)
		return;
	for (i = 0; i < n->child_count; i++)
		stg_layout_free(&n->children[i]);
	free(n->children);
}

struct restart_staging *
restart_staging_create(void)
{
	return (xcalloc(1, sizeof(struct restart_staging)));
}

void
restart_staging_free(struct restart_staging *st)
{
	size_t	i, j;

	if (st == NULL)
		return;

	free(st->fds);
	stg_options_free(&st->global_options);
	stg_options_free(&st->global_s_options);
	stg_options_free(&st->global_w_options);
	stg_environ_free(&st->global_environ);
	free(st->acl_entries);

	for (i = 0; i < st->key_table_count; i++) {
		free(st->key_tables[i].name);
		for (j = 0; j < st->key_tables[i].count; j++) {
			free(st->key_tables[i].bindings[j].note);
			free(st->key_tables[i].bindings[j].cmd_str);
		}
		free(st->key_tables[i].bindings);
	}
	free(st->key_tables);

	for (i = 0; i < st->paste_count; i++) {
		free(st->paste_bufs[i].name);
		free(st->paste_bufs[i].data);
	}
	free(st->paste_bufs);

	for (i = 0; i < st->session_count; i++) {
		free(st->sessions[i].name);
		free(st->sessions[i].cwd);
		free(st->sessions[i].group_name);
		free(st->sessions[i].lastw_idxs);
		free(st->sessions[i].winlinks);
		stg_options_free(&st->sessions[i].options);
		stg_environ_free(&st->sessions[i].env);
	}
	free(st->sessions);

	for (i = 0; i < st->window_count; i++) {
		free(st->windows[i].name);
		free(st->windows[i].old_layout);
		free(st->windows[i].pane_order);
		free(st->windows[i].last_panes);
		free(st->windows[i].z_index);
		stg_options_free(&st->windows[i].options);
		if (st->windows[i].layout_root != NULL) {
			stg_layout_free(st->windows[i].layout_root);
			free(st->windows[i].layout_root);
		}
		if (st->windows[i].saved_layout_root != NULL) {
			stg_layout_free(st->windows[i].saved_layout_root);
			free(st->windows[i].saved_layout_root);
		}
	}
	free(st->windows);

	for (i = 0; i < st->term_count; i++) {
		struct stg_term	*t = &st->terms[i];

		for (j = 0; j < (size_t)t->argc; j++)
			free(t->argv[j]);
		free(t->argv);
		free(t->shell);
		free(t->cwd);
		free(t->cmd_line);
		free(t->title);
		free(t->path);
		for (j = 0; j < t->title_count; j++)
			free(t->titles[j]);
		free(t->titles);
		free(t->tabs);
		if (t->primary_grid != NULL)
			grid_destroy(t->primary_grid);
		if (t->alt_grid != NULL)
			grid_destroy(t->alt_grid);
		if (t->hyperlinks != NULL)
			hyperlinks_free(t->hyperlinks);
		free(t->input_blob);
		pane_pending_io_free(&t->pending_io);
	}
	free(st->terms);

	for (i = 0; i < st->pane_count; i++) {
		stg_options_free(&st->panes[i].options);
		free(st->panes[i].searchstr);
	}
	free(st->panes);

	for (i = 0; i < st->osc66_count; i++)
		free(st->osc66_blocks[i].text);
	free(st->osc66_blocks);

	for (i = 0; i < st->image_count; i++)
		free(st->images[i].pixels);
	free(st->images);

	for (i = 0; i < st->img_placement_count; i++)
		free(st->img_placements[i].spans);
	free(st->img_placements);

	free(st);
}

struct stg_term *
restart_staging_find_term(struct restart_staging *st, u_int term_id)
{
	size_t	i;

	for (i = 0; i < st->term_count; i++) {
		if (st->terms[i].term_id == term_id)
			return (&st->terms[i]);
	}
	return (NULL);
}

struct stg_window *
restart_staging_find_window(struct restart_staging *st, u_int window_id)
{
	size_t	i;

	for (i = 0; i < st->window_count; i++) {
		if (st->windows[i].id == window_id)
			return (&st->windows[i]);
	}
	return (NULL);
}

/* Shared grid_cell wire helpers. */
int
restart_put_grid_cell(struct ckpt_writer *w, const struct grid_cell *gc,
    char **cause)
{
	uint8_t	sz = gc->data.size;

	if (sz > UTF8_SIZE)
		sz = UTF8_SIZE;
	if (ckpt_put_u8(w, sz, cause) != 0 ||
	    ckpt_put_u8(w, gc->data.width, cause) != 0 ||
	    ckpt_put_bytes(w, gc->data.data, sz, cause) != 0 ||
	    ckpt_put_u16(w, gc->attr, cause) != 0 ||
	    ckpt_put_u8(w, gc->flags, cause) != 0 ||
	    ckpt_put_i32(w, gc->fg, cause) != 0 ||
	    ckpt_put_i32(w, gc->bg, cause) != 0 ||
	    ckpt_put_i32(w, gc->us, cause) != 0 ||
	    ckpt_put_u32(w, gc->link, cause) != 0)
		return (-1);
	return (0);
}

int
restart_get_grid_cell(struct ckpt_reader *r, struct grid_cell *gc, char **cause)
{
	uint8_t		sz, width, flags;
	uint16_t	attr;
	int32_t		fg, bg, us;
	uint32_t	link;

	memset(gc, 0, sizeof *gc);
	if (ckpt_get_u8(r, &sz, cause) != 0 ||
	    ckpt_get_u8(r, &width, cause) != 0)
		return (-1);
	if (sz > UTF8_SIZE) {
		xasprintf(cause, "grid_cell utf8 size %u > %u", sz, UTF8_SIZE);
		return (-1);
	}
	if (sz != 0 && ckpt_get_bytes(r, gc->data.data, sz, cause) != 0)
		return (-1);
	if (ckpt_get_u16(r, &attr, cause) != 0 ||
	    ckpt_get_u8(r, &flags, cause) != 0 ||
	    ckpt_get_i32(r, &fg, cause) != 0 ||
	    ckpt_get_i32(r, &bg, cause) != 0 ||
	    ckpt_get_i32(r, &us, cause) != 0 ||
	    ckpt_get_u32(r, &link, cause) != 0)
		return (-1);
	gc->data.size = sz;
	gc->data.have = sz;
	gc->data.width = width;
	gc->attr = attr;
	gc->flags = flags;
	gc->fg = fg;
	gc->bg = bg;
	gc->us = us;
	gc->link = link;
	return (0);
}

/* Shared options encode/decode (name-addressed, decoupled from table index). */
static int
encode_options(struct ckpt_writer *w, struct options *oo, char **cause)
{
	struct options_entry		*o;
	struct options_array_item	*a;
	uint64_t			 count = 0, icount;
	char				*val;

	if (oo != NULL) {
		for (o = options_first(oo); o != NULL; o = options_next(o))
			count++;
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);
	if (oo == NULL)
		return (0);

	for (o = options_first(oo); o != NULL; o = options_next(o)) {
		if (ckpt_put_str(w, options_name(o), cause) != 0)
			return (-1);
		if (options_is_array(o)) {
			icount = 0;
			for (a = options_array_first(o); a != NULL;
			    a = options_array_next(a))
				icount++;
			if (ckpt_put_u8(w, 1, cause) != 0 ||
			    ckpt_put_varint(w, icount, cause) != 0)
				return (-1);
			for (a = options_array_first(o); a != NULL;
			    a = options_array_next(a)) {
				const char *k = options_array_item_key(a);

				val = options_to_string(o, k, 0);
				if (ckpt_put_str(w, k, cause) != 0 ||
				    ckpt_put_str(w, val, cause) != 0) {
					free(val);
					return (-1);
				}
				free(val);
			}
		} else {
			val = options_to_string(o, NULL, 0);
			if (ckpt_put_u8(w, 0, cause) != 0 ||
			    ckpt_put_str(w, val, cause) != 0) {
				free(val);
				return (-1);
			}
			free(val);
		}
	}
	return (0);
}

static int
decode_options(struct ckpt_reader *r, struct stg_options *out, char **cause)
{
	uint64_t	 count, icount, i, j;
	uint8_t		 is_arr;

	memset(out, 0, sizeof *out);
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_OPT_ENTRIES) {
		xasprintf(cause, "too many options (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	out->entries = xcalloc((size_t)count, sizeof *out->entries);
	out->count = (size_t)count;
	for (i = 0; i < count; i++) {
		struct stg_option	*e = &out->entries[i];

		if (ckpt_get_str(r, &e->name, 4096, cause) != 0 ||
		    ckpt_get_u8(r, &is_arr, cause) != 0)
			return (-1);
		e->is_array = is_arr;
		if (is_arr == 1) {
			if (ckpt_get_varint(r, &icount, cause) != 0)
				return (-1);
			if (icount > MAX_OPT_ENTRIES) {
				xasprintf(cause, "too many array items (%llu)",
				    (unsigned long long)icount);
				return (-1);
			}
			if (icount != 0) {
				e->items = xcalloc((size_t)icount,
				    sizeof *e->items);
				e->item_count = (size_t)icount;
				for (j = 0; j < icount; j++) {
					if (ckpt_get_str(r, &e->items[j].key,
					    4096, cause) != 0 ||
					    ckpt_get_str(r, &e->items[j].value,
					    0, cause) != 0)
						return (-1);
				}
			}
		} else if (is_arr == 0) {
			if (ckpt_get_str(r, &e->value, 0, cause) != 0)
				return (-1);
		} else {
			xasprintf(cause, "bad option array flag %u", is_arr);
			return (-1);
		}
	}
	return (0);
}

/* Shared environ encode/decode. */
static int
encode_environ(struct ckpt_writer *w, struct environ *env, char **cause)
{
	struct environ_entry	*en;
	uint64_t		 count = 0;

	if (env != NULL) {
		for (en = environ_first(env); en != NULL; en = environ_next(en))
			count++;
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);
	if (env == NULL)
		return (0);

	for (en = environ_first(env); en != NULL; en = environ_next(en)) {
		if (ckpt_put_str(w, en->name, cause) != 0 ||
		    ckpt_put_optstr(w, en->value, cause) != 0 ||
		    ckpt_put_i32(w, en->flags, cause) != 0)
			return (-1);
	}
	return (0);
}

static int
decode_environ(struct ckpt_reader *r, struct stg_environ *out, char **cause)
{
	uint64_t	count, i;
	int32_t		flags;

	memset(out, 0, sizeof *out);
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENV_ENTRIES) {
		xasprintf(cause, "too many environment entries (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	out->entries = xcalloc((size_t)count, sizeof *out->entries);
	out->count = (size_t)count;
	for (i = 0; i < count; i++) {
		if (ckpt_get_str(r, &out->entries[i].name, 4096, cause) != 0 ||
		    ckpt_get_optstr(r, &out->entries[i].value, 0, cause) != 0 ||
		    ckpt_get_i32(r, &flags, cause) != 0)
			return (-1);
		out->entries[i].flags = flags;
	}
	return (0);
}

static int
put_timeval(struct ckpt_writer *w, const struct timeval *tv, char **cause)
{
	if (ckpt_put_i64(w, (int64_t)tv->tv_sec, cause) != 0 ||
	    ckpt_put_i64(w, (int64_t)tv->tv_usec, cause) != 0)
		return (-1);
	return (0);
}

static int
get_timeval(struct ckpt_reader *r, struct timeval *tv, char **cause)
{
	int64_t	sec, usec;

	if (ckpt_get_i64(r, &sec, cause) != 0 ||
	    ckpt_get_i64(r, &usec, cause) != 0)
		return (-1);
	tv->tv_sec = (time_t)sec;
	tv->tv_usec = (suseconds_t)usec;
	return (0);
}

/* =========================================================================
 * Section 1: FDMN (FD Manifest for LOCAL_PTY handoff)
 * ========================================================================= */
static int
encode_fdmn(struct ckpt_writer *w, const struct restart_encode_ctx *ctx,
    char **cause)
{
	size_t	i;

	if (ckpt_put_varint(w, ctx->fd_count, cause) != 0)
		return (-1);
	for (i = 0; i < ctx->fd_count; i++) {
		if (ckpt_put_u32(w, ctx->fds[i].term_id, cause) != 0 ||
		    ckpt_put_i64(w, (int64_t)ctx->fds[i].pid, cause) != 0 ||
		    ckpt_put_i32(w, ctx->fds[i].fd, cause) != 0 ||
		    ckpt_put_u32(w, ctx->fds[i].flags, cause) != 0)
			return (-1);
	}
	return (0);
}

static int
decode_fdmn(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint64_t	count, i;
	int64_t		pid;
	int32_t		fd;

	if (st->has_fdmn) {
		xasprintf(cause, "duplicate FDMN chunk");
		return (-1);
	}
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "FDMN count too large (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count != 0) {
		st->fds = xcalloc((size_t)count, sizeof *st->fds);
		st->fd_count = (size_t)count;
		for (i = 0; i < count; i++) {
			if (ckpt_get_u32(r, &st->fds[i].term_id, cause) != 0 ||
			    ckpt_get_i64(r, &pid, cause) != 0 ||
			    ckpt_get_i32(r, &fd, cause) != 0 ||
			    ckpt_get_u32(r, &st->fds[i].flags, cause) != 0)
				return (-1);
			if (fd < 3) {
				xasprintf(cause, "invalid FDMN fd %d", fd);
				return (-1);
			}
			st->fds[i].pid = (pid_t)pid;
			st->fds[i].fd = fd;
		}
	}
	st->has_fdmn = 1;
	return (0);
}

/* =========================================================================
 * Section 2: GLOB (Global counters, options, environ, marked pane, ACLs)
 * ========================================================================= */
struct acl_collect_ctx {
	struct stg_acl_entry	*entries;
	size_t			 count;
	size_t			 cap;
};

static void
acl_collect_cb(uint64_t id, int flags, void *arg)
{
	struct acl_collect_ctx	*ac = arg;

	if (ac->count == ac->cap) {
		ac->cap = ac->cap == 0 ? 8 : ac->cap * 2;
		ac->entries = xreallocarray(ac->entries, ac->cap,
		    sizeof *ac->entries);
	}
	ac->entries[ac->count].id = id;
	ac->entries[ac->count].flags = flags;
	ac->count++;
}

static int
encode_glob(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	u_int			 next_win, next_pane;
	uint8_t			 has_marked;
	struct acl_collect_ctx	 acl;
	size_t			 i;

	window_get_next_ids(&next_win, &next_pane);
	if (ckpt_put_u32(w, next_session_id, cause) != 0 ||
	    ckpt_put_u32(w, next_win, cause) != 0 ||
	    ckpt_put_u32(w, next_pane, cause) != 0 ||
	    put_timeval(w, &start_time, cause) != 0)
		return (-1);

	has_marked = server_check_marked() ? 1 : 0;
	if (ckpt_put_u8(w, has_marked, cause) != 0)
		return (-1);
	if (has_marked) {
		if (ckpt_put_u32(w, marked_pane.s->id, cause) != 0 ||
		    ckpt_put_i32(w, marked_pane.wl->idx, cause) != 0 ||
		    ckpt_put_u32(w, marked_pane.wp->id, cause) != 0)
			return (-1);
	}

	if (encode_options(w, global_options, cause) != 0 ||
	    encode_options(w, global_s_options, cause) != 0 ||
	    encode_options(w, global_w_options, cause) != 0 ||
	    encode_environ(w, global_environ, cause) != 0)
		return (-1);

	memset(&acl, 0, sizeof acl);
	server_acl_foreach(acl_collect_cb, &acl);
	if (ckpt_put_varint(w, acl.count, cause) != 0) {
		free(acl.entries);
		return (-1);
	}
	for (i = 0; i < acl.count; i++) {
		if (ckpt_put_u64(w, acl.entries[i].id, cause) != 0 ||
		    ckpt_put_i32(w, acl.entries[i].flags, cause) != 0) {
			free(acl.entries);
			return (-1);
		}
	}
	free(acl.entries);
	return (0);
}

static int
decode_glob(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint8_t		has_marked;
	uint64_t	acount, i;
	int32_t		wl_idx, aflags;

	if (st->has_glob) {
		xasprintf(cause, "duplicate GLOB chunk");
		return (-1);
	}
	if (ckpt_get_u32(r, &st->next_session_id, cause) != 0 ||
	    ckpt_get_u32(r, &st->next_window_id, cause) != 0 ||
	    ckpt_get_u32(r, &st->next_window_pane_id, cause) != 0 ||
	    get_timeval(r, &st->start_time, cause) != 0 ||
	    ckpt_get_u8(r, &has_marked, cause) != 0)
		return (-1);
	if (has_marked > 1) {
		xasprintf(cause, "bad marked flag %u", has_marked);
		return (-1);
	}
	st->has_marked = has_marked;
	if (has_marked) {
		if (ckpt_get_u32(r, &st->marked_session_id, cause) != 0 ||
		    ckpt_get_i32(r, &wl_idx, cause) != 0 ||
		    ckpt_get_u32(r, &st->marked_pane_id, cause) != 0)
			return (-1);
		st->marked_winlink_idx = wl_idx;
	}

	if (decode_options(r, &st->global_options, cause) != 0 ||
	    decode_options(r, &st->global_s_options, cause) != 0 ||
	    decode_options(r, &st->global_w_options, cause) != 0 ||
	    decode_environ(r, &st->global_environ, cause) != 0)
		return (-1);

	if (ckpt_get_varint(r, &acount, cause) != 0)
		return (-1);
	if (acount > MAX_OPT_ENTRIES) {
		xasprintf(cause, "too many ACL entries (%llu)",
		    (unsigned long long)acount);
		return (-1);
	}
	if (acount != 0) {
		st->acl_entries = xcalloc((size_t)acount,
		    sizeof *st->acl_entries);
		st->acl_count = (size_t)acount;
		for (i = 0; i < acount; i++) {
			if (ckpt_get_u64(r, &st->acl_entries[i].id, cause) != 0 ||
			    ckpt_get_i32(r, &aflags, cause) != 0)
				return (-1);
			st->acl_entries[i].flags = aflags;
		}
	}
	st->has_glob = 1;
	return (0);
}

/* =========================================================================
 * Section 3: KEYS (Key tables and bindings)
 * ========================================================================= */
static int
encode_keys(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct key_table	*table;
	struct key_binding	*bd;
	uint64_t		 tcount = 0, bcount;
	char			*cmdstr;

	for (table = key_bindings_first_table(); table != NULL;
	    table = key_bindings_next_table(table))
		tcount++;
	if (ckpt_put_varint(w, tcount, cause) != 0)
		return (-1);

	for (table = key_bindings_first_table(); table != NULL;
	    table = key_bindings_next_table(table)) {
		bcount = 0;
		for (bd = key_bindings_first(table); bd != NULL;
		    bd = key_bindings_next(table, bd))
			bcount++;
		if (ckpt_put_str(w, table->name, cause) != 0 ||
		    ckpt_put_varint(w, bcount, cause) != 0)
			return (-1);
		for (bd = key_bindings_first(table); bd != NULL;
		    bd = key_bindings_next(table, bd)) {
			cmdstr = cmd_list_print(bd->cmdlist, 0);
			if (ckpt_put_u64(w, (uint64_t)bd->key, cause) != 0 ||
			    ckpt_put_u8(w, !!(bd->flags & KEY_BINDING_REPEAT),
			    cause) != 0 ||
			    ckpt_put_optstr(w, bd->note, cause) != 0 ||
			    ckpt_put_str(w, cmdstr, cause) != 0) {
				free(cmdstr);
				return (-1);
			}
			free(cmdstr);
		}
	}
	return (0);
}

static int
decode_keys(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint64_t	tcount, bcount, i, j;
	uint8_t		rep;

	if (ckpt_get_varint(r, &tcount, cause) != 0)
		return (-1);
	if (tcount > 1024) {
		xasprintf(cause, "too many key tables (%llu)",
		    (unsigned long long)tcount);
		return (-1);
	}
	if (tcount != 0) {
		st->key_tables = xcalloc((size_t)tcount,
		    sizeof *st->key_tables);
		st->key_table_count = (size_t)tcount;
		for (i = 0; i < tcount; i++) {
			struct stg_key_table	*kt = &st->key_tables[i];

			if (ckpt_get_str(r, &kt->name, 4096, cause) != 0 ||
			    ckpt_get_varint(r, &bcount, cause) != 0)
				return (-1);
			if (bcount > 16384) {
				xasprintf(cause,
				    "too many key bindings (%llu)",
				    (unsigned long long)bcount);
				return (-1);
			}
			if (bcount != 0) {
				kt->bindings = xcalloc((size_t)bcount,
				    sizeof *kt->bindings);
				kt->count = (size_t)bcount;
				for (j = 0; j < bcount; j++) {
					struct stg_key_binding *kb =
					    &kt->bindings[j];

					if (ckpt_get_u64(r, &kb->key,
					    cause) != 0 ||
					    ckpt_get_u8(r, &rep, cause) != 0 ||
					    ckpt_get_optstr(r, &kb->note,
					    4096, cause) != 0 ||
					    ckpt_get_str(r, &kb->cmd_str, 0,
					    cause) != 0)
						return (-1);
					kb->repeat = rep ? 1 : 0;
				}
			}
		}
	}
	st->has_keys = 1;
	return (0);
}

/* =========================================================================
 * Section 4: PAST (Paste buffers)
 * ========================================================================= */
static int
encode_past(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct paste_buffer	*pb;
	u_int			 next_idx, next_ord;
	uint64_t		 count = 0;
	const char		*data;
	size_t			 sz;

	paste_get_counters(&next_idx, &next_ord);
	for (pb = paste_walk(NULL); pb != NULL; pb = paste_walk(pb))
		count++;

	if (ckpt_put_u32(w, next_idx, cause) != 0 ||
	    ckpt_put_u32(w, next_ord, cause) != 0 ||
	    ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	for (pb = paste_walk(NULL); pb != NULL; pb = paste_walk(pb)) {
		data = paste_buffer_data(pb, &sz);
		if (ckpt_put_str(w, paste_buffer_name(pb), cause) != 0 ||
		    ckpt_put_u8(w, pb->automatic ? 1 : 0, cause) != 0 ||
		    ckpt_put_u32(w, paste_buffer_order(pb), cause) != 0 ||
		    ckpt_put_i64(w, (int64_t)paste_buffer_created(pb),
		    cause) != 0 ||
		    ckpt_put_blob(w, data, sz, cause) != 0)
			return (-1);
	}
	return (0);
}

static int
decode_past(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, int validate_only, char **cause)
{
	uint64_t	count, i;
	uint8_t		automatic;
	int64_t		created;
	u_char		*blob;
	size_t		 blen;

	if (ckpt_get_u32(r, &st->paste_next_index, cause) != 0 ||
	    ckpt_get_u32(r, &st->paste_next_order, cause) != 0 ||
	    ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "too many paste buffers (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	if (!validate_only) {
		st->paste_bufs = xcalloc((size_t)count,
		    sizeof *st->paste_bufs);
		st->paste_count = (size_t)count;
	}
	for (i = 0; i < count; i++) {
		char		*name = NULL;
		uint32_t	 ord;

		if (ckpt_get_str(r, &name, 4096, cause) != 0 ||
		    ckpt_get_u8(r, &automatic, cause) != 0 ||
		    ckpt_get_u32(r, &ord, cause) != 0 ||
		    ckpt_get_i64(r, &created, cause) != 0 ||
		    ckpt_get_blob(r, &blob, &blen, 0, cause) != 0) {
			free(name);
			return (-1);
		}
		if (validate_only) {
			free(name);
			free(blob);
		} else {
			st->paste_bufs[i].name = name;
			st->paste_bufs[i].automatic = automatic ? 1 : 0;
			st->paste_bufs[i].order = ord;
			st->paste_bufs[i].created = (time_t)created;
			st->paste_bufs[i].data = blob;
			st->paste_bufs[i].size = blen;
		}
	}
	return (0);
}

/* =========================================================================
 * Section 5: SESS (Sessions, winlinks, groups)
 * ========================================================================= */
static int
encode_sess(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct session		*s;
	struct session_group	*sg;
	struct winlink		*wl;
	uint64_t		 count = 0, wcount, lcount;

	RB_FOREACH(s, sessions, &sessions)
		count++;
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(s, sessions, &sessions) {
		sg = session_group_contains(s);
		if (ckpt_put_u32(w, s->id, cause) != 0 ||
		    ckpt_put_str(w, s->name, cause) != 0 ||
		    ckpt_put_optstr(w, s->cwd, cause) != 0 ||
		    put_timeval(w, &s->creation_time, cause) != 0 ||
		    put_timeval(w, &s->last_attached_time, cause) != 0 ||
		    put_timeval(w, &s->activity_time, cause) != 0 ||
		    put_timeval(w, &s->last_activity_time, cause) != 0 ||
		    ckpt_put_i32(w, s->flags, cause) != 0 ||
		    ckpt_put_optstr(w, sg != NULL ? sg->name : NULL,
		    cause) != 0)
			return (-1);

		if (s->tio != NULL) {
			if (ckpt_put_u8(w, 1, cause) != 0 ||
			    ckpt_put_blob(w, s->tio, sizeof *s->tio,
			    cause) != 0)
				return (-1);
		} else if (ckpt_put_u8(w, 0, cause) != 0)
			return (-1);

		if (encode_options(w, s->options, cause) != 0 ||
		    encode_environ(w, s->environ, cause) != 0)
			return (-1);

		if (ckpt_put_i32(w, s->curw != NULL ? s->curw->idx : -1,
		    cause) != 0)
			return (-1);

		lcount = 0;
		TAILQ_FOREACH(wl, &s->lastw, sentry)
			lcount++;
		if (ckpt_put_varint(w, lcount, cause) != 0)
			return (-1);
		TAILQ_FOREACH(wl, &s->lastw, sentry) {
			if (ckpt_put_i32(w, wl->idx, cause) != 0)
				return (-1);
		}

		wcount = 0;
		RB_FOREACH(wl, winlinks, &s->windows)
			wcount++;
		if (ckpt_put_varint(w, wcount, cause) != 0)
			return (-1);
		RB_FOREACH(wl, winlinks, &s->windows) {
			if (ckpt_put_i32(w, wl->idx, cause) != 0 ||
			    ckpt_put_u32(w, wl->window->id, cause) != 0 ||
			    ckpt_put_i32(w, wl->flags & ~WINLINK_VISITED,
			    cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
decode_sess(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint64_t	count, lcount, wcount, i, j;
	uint8_t		has_tio;
	int32_t		flags, curw, idx;
	u_char		*tiobuf;
	size_t		 tiolen;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "too many sessions (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	st->sessions = xcalloc((size_t)count, sizeof *st->sessions);
	st->session_count = (size_t)count;
	for (i = 0; i < count; i++) {
		struct stg_session	*ss = &st->sessions[i];

		if (ckpt_get_u32(r, &ss->id, cause) != 0 ||
		    ckpt_get_str(r, &ss->name, 4096, cause) != 0 ||
		    ckpt_get_optstr(r, &ss->cwd, PATH_MAX, cause) != 0 ||
		    get_timeval(r, &ss->creation_time, cause) != 0 ||
		    get_timeval(r, &ss->last_attached_time, cause) != 0 ||
		    get_timeval(r, &ss->activity_time, cause) != 0 ||
		    get_timeval(r, &ss->last_activity_time, cause) != 0 ||
		    ckpt_get_i32(r, &flags, cause) != 0 ||
		    ckpt_get_optstr(r, &ss->group_name, 4096, cause) != 0 ||
		    ckpt_get_u8(r, &has_tio, cause) != 0)
			return (-1);
		ss->flags = flags;
		if (has_tio == 1) {
			if (ckpt_get_blob(r, &tiobuf, &tiolen,
			    sizeof(struct termios) + 64, cause) != 0)
				return (-1);
			if (tiolen == sizeof ss->tio) {
				memcpy(&ss->tio, tiobuf, sizeof ss->tio);
				ss->has_tio = 1;
			}
			free(tiobuf);
		} else if (has_tio != 0) {
			xasprintf(cause, "bad termios flag %u", has_tio);
			return (-1);
		}

		if (decode_options(r, &ss->options, cause) != 0 ||
		    decode_environ(r, &ss->env, cause) != 0 ||
		    ckpt_get_i32(r, &curw, cause) != 0 ||
		    ckpt_get_varint(r, &lcount, cause) != 0)
			return (-1);
		ss->curw_idx = curw;
		if (lcount > MAX_ENTITIES) {
			xasprintf(cause, "too many lastw entries");
			return (-1);
		}
		if (lcount != 0) {
			ss->lastw_idxs = xcalloc((size_t)lcount,
			    sizeof *ss->lastw_idxs);
			ss->lastw_count = (size_t)lcount;
			for (j = 0; j < lcount; j++) {
				if (ckpt_get_i32(r, &idx, cause) != 0)
					return (-1);
				ss->lastw_idxs[j] = idx;
			}
		}

		if (ckpt_get_varint(r, &wcount, cause) != 0)
			return (-1);
		if (wcount > MAX_ENTITIES) {
			xasprintf(cause, "too many winlinks");
			return (-1);
		}
		if (wcount != 0) {
			ss->winlinks = xcalloc((size_t)wcount,
			    sizeof *ss->winlinks);
			ss->winlink_count = (size_t)wcount;
			for (j = 0; j < wcount; j++) {
				int32_t	widx, wfl;

				if (ckpt_get_i32(r, &widx, cause) != 0 ||
				    ckpt_get_u32(r, &ss->winlinks[j].window_id,
				    cause) != 0 ||
				    ckpt_get_i32(r, &wfl, cause) != 0)
					return (-1);
				if (widx < 0) {
					xasprintf(cause,
					    "negative winlink index %d", widx);
					return (-1);
				}
				ss->winlinks[j].idx = widx;
				ss->winlinks[j].flags = wfl;
			}
		}
	}
	return (0);
}

/* =========================================================================
 * Section 6: WIND (Windows, pane ordering, floating/modal/z-index metadata)
 * ========================================================================= */
static int
encode_wind(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	uint64_t		 count = 0, pcount, lcount, zcount;

	RB_FOREACH(win, windows, &windows)
		count++;
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(win, windows, &windows) {
		if (ckpt_put_u32(w, win->id, cause) != 0 ||
		    ckpt_put_str(w, win->name, cause) != 0 ||
		    put_timeval(w, &win->name_time, cause) != 0 ||
		    put_timeval(w, &win->activity_time, cause) != 0 ||
		    put_timeval(w, &win->creation_time, cause) != 0 ||
		    ckpt_put_u32(w, win->sx, cause) != 0 ||
		    ckpt_put_u32(w, win->sy, cause) != 0 ||
		    ckpt_put_u32(w, win->manual_sx, cause) != 0 ||
		    ckpt_put_u32(w, win->manual_sy, cause) != 0 ||
		    ckpt_put_u32(w, win->xpixel, cause) != 0 ||
		    ckpt_put_u32(w, win->ypixel, cause) != 0 ||
		    ckpt_put_i32(w, win->lastlayout, cause) != 0 ||
		    ckpt_put_optstr(w, win->old_layout, cause) != 0 ||
		    ckpt_put_i32(w, win->flags & RESTART_WINDOW_DURABLE_FLAGS,
		    cause) != 0 ||
		    encode_options(w, win->options, cause) != 0)
			return (-1);

		if (ckpt_put_u8(w, win->active != NULL ? 1 : 0, cause) != 0 ||
		    (win->active != NULL &&
		    ckpt_put_u32(w, win->active->id, cause) != 0) ||
		    ckpt_put_u8(w, win->modal != NULL ? 1 : 0, cause) != 0 ||
		    (win->modal != NULL &&
		    ckpt_put_u32(w, win->modal->id, cause) != 0) ||
		    ckpt_put_u8(w, win->modal_last != NULL ? 1 : 0,
		    cause) != 0 ||
		    (win->modal_last != NULL &&
		    ckpt_put_u32(w, win->modal_last->id, cause) != 0) ||
		    ckpt_put_u8(w, win->was_zoomed != NULL ? 1 : 0,
		    cause) != 0 ||
		    (win->was_zoomed != NULL &&
		    ckpt_put_u32(w, win->was_zoomed->id, cause) != 0))
			return (-1);

		pcount = 0;
		TAILQ_FOREACH(wp, &win->panes, entry)
			pcount++;
		if (ckpt_put_varint(w, pcount, cause) != 0)
			return (-1);
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (ckpt_put_u32(w, wp->id, cause) != 0)
				return (-1);
		}

		lcount = 0;
		TAILQ_FOREACH(wp, &win->last_panes, sentry)
			lcount++;
		if (ckpt_put_varint(w, lcount, cause) != 0)
			return (-1);
		TAILQ_FOREACH(wp, &win->last_panes, sentry) {
			if (ckpt_put_u32(w, wp->id, cause) != 0)
				return (-1);
		}

		zcount = 0;
		TAILQ_FOREACH(wp, &win->z_index, zentry)
			zcount++;
		if (ckpt_put_varint(w, zcount, cause) != 0)
			return (-1);
		TAILQ_FOREACH(wp, &win->z_index, zentry) {
			if (ckpt_put_u32(w, wp->id, cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
decode_u32_vec(struct ckpt_reader *r, u_int **out, size_t *out_count,
    char **cause)
{
	uint64_t	count, i;

	*out = NULL;
	*out_count = 0;
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "vector too large (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);
	*out = xcalloc((size_t)count, sizeof **out);
	*out_count = (size_t)count;
	for (i = 0; i < count; i++) {
		if (ckpt_get_u32(r, &(*out)[i], cause) != 0)
			return (-1);
	}
	return (0);
}

static int
decode_wind(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint64_t	count, i;
	int32_t		lastlayout, flags;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "too many windows (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	st->windows = xcalloc((size_t)count, sizeof *st->windows);
	st->window_count = (size_t)count;
	for (i = 0; i < count; i++) {
		struct stg_window	*sw = &st->windows[i];

		if (ckpt_get_u32(r, &sw->id, cause) != 0 ||
		    ckpt_get_str(r, &sw->name, 4096, cause) != 0 ||
		    get_timeval(r, &sw->name_time, cause) != 0 ||
		    get_timeval(r, &sw->activity_time, cause) != 0 ||
		    get_timeval(r, &sw->creation_time, cause) != 0 ||
		    ckpt_get_u32(r, &sw->sx, cause) != 0 ||
		    ckpt_get_u32(r, &sw->sy, cause) != 0 ||
		    ckpt_get_u32(r, &sw->manual_sx, cause) != 0 ||
		    ckpt_get_u32(r, &sw->manual_sy, cause) != 0 ||
		    ckpt_get_u32(r, &sw->xpixel, cause) != 0 ||
		    ckpt_get_u32(r, &sw->ypixel, cause) != 0 ||
		    ckpt_get_i32(r, &lastlayout, cause) != 0 ||
		    ckpt_get_optstr(r, &sw->old_layout, 0, cause) != 0 ||
		    ckpt_get_i32(r, &flags, cause) != 0 ||
		    decode_options(r, &sw->options, cause) != 0)
			return (-1);
		if (sw->sx == 0 || sw->sx > CLIENT_MAX_TERM_SIZE ||
		    sw->sy == 0 || sw->sy > CLIENT_MAX_TERM_SIZE) {
			xasprintf(cause, "bad window @%u size %ux%u",
			    sw->id, sw->sx, sw->sy);
			return (-1);
		}
		sw->lastlayout = lastlayout;
		sw->flags = flags;

		if (ckpt_get_u8(r, &sw->has_active, cause) != 0 ||
		    (sw->has_active &&
		    ckpt_get_u32(r, &sw->active_pane_id, cause) != 0) ||
		    ckpt_get_u8(r, &sw->has_modal, cause) != 0 ||
		    (sw->has_modal &&
		    ckpt_get_u32(r, &sw->modal_pane_id, cause) != 0) ||
		    ckpt_get_u8(r, &sw->has_modal_last, cause) != 0 ||
		    (sw->has_modal_last &&
		    ckpt_get_u32(r, &sw->modal_last_id, cause) != 0) ||
		    ckpt_get_u8(r, &sw->has_was_zoomed, cause) != 0 ||
		    (sw->has_was_zoomed &&
		    ckpt_get_u32(r, &sw->was_zoomed_id, cause) != 0))
			return (-1);

		if (decode_u32_vec(r, &sw->pane_order, &sw->pane_order_count,
		    cause) != 0 ||
		    decode_u32_vec(r, &sw->last_panes, &sw->last_panes_count,
		    cause) != 0 ||
		    decode_u32_vec(r, &sw->z_index, &sw->z_index_count,
		    cause) != 0)
			return (-1);
	}
	return (0);
}

/* =========================================================================
 * Section 7: LAYT (Layout trees: layout_root and saved_layout_root)
 * ========================================================================= */
static int
encode_layout_node(struct ckpt_writer *w, const struct layout_cell *lc,
    char **cause)
{
	struct layout_cell	*child;
	uint64_t		 ccount = 0;

	if (ckpt_put_u8(w, (uint8_t)lc->type, cause) != 0 ||
	    ckpt_put_i32(w, lc->flags, cause) != 0 ||
	    ckpt_put_u32(w, lc->g.sx, cause) != 0 ||
	    ckpt_put_u32(w, lc->g.sy, cause) != 0 ||
	    ckpt_put_i32(w, lc->g.xoff, cause) != 0 ||
	    ckpt_put_i32(w, lc->g.yoff, cause) != 0 ||
	    ckpt_put_u32(w, lc->fg.sx, cause) != 0 ||
	    ckpt_put_u32(w, lc->fg.sy, cause) != 0 ||
	    ckpt_put_i32(w, lc->fg.xoff, cause) != 0 ||
	    ckpt_put_i32(w, lc->fg.yoff, cause) != 0)
		return (-1);

	if (lc->type == LAYOUT_WINDOWPANE) {
		if (ckpt_put_u8(w, lc->wp != NULL ? 1 : 0, cause) != 0)
			return (-1);
		if (lc->wp != NULL && ckpt_put_u32(w, lc->wp->id, cause) != 0)
			return (-1);
		return (0);
	}

	TAILQ_FOREACH(child, &lc->cells, entry)
		ccount++;
	if (ckpt_put_varint(w, ccount, cause) != 0)
		return (-1);
	TAILQ_FOREACH(child, &lc->cells, entry) {
		if (encode_layout_node(w, child, cause) != 0)
			return (-1);
	}
	return (0);
}

static int
decode_layout_node(struct ckpt_reader *r, struct stg_layout_node *n,
    u_int depth, char **cause)
{
	uint64_t	ccount, i;
	int32_t		flags, xoff, yoff, fxoff, fyoff;

	if (depth > MAX_LAYOUT_DEPTH) {
		xasprintf(cause, "layout tree exceeds max depth");
		return (-1);
	}
	memset(n, 0, sizeof *n);
	if (ckpt_get_u8(r, &n->type, cause) != 0 ||
	    ckpt_get_i32(r, &flags, cause) != 0 ||
	    ckpt_get_u32(r, &n->g.sx, cause) != 0 ||
	    ckpt_get_u32(r, &n->g.sy, cause) != 0 ||
	    ckpt_get_i32(r, &xoff, cause) != 0 ||
	    ckpt_get_i32(r, &yoff, cause) != 0 ||
	    ckpt_get_u32(r, &n->fg.sx, cause) != 0 ||
	    ckpt_get_u32(r, &n->fg.sy, cause) != 0 ||
	    ckpt_get_i32(r, &fxoff, cause) != 0 ||
	    ckpt_get_i32(r, &fyoff, cause) != 0)
		return (-1);
	n->flags = flags;
	n->g.xoff = xoff;
	n->g.yoff = yoff;
	n->fg.xoff = fxoff;
	n->fg.yoff = fyoff;

	if (n->type == LAYOUT_WINDOWPANE) {
		if (ckpt_get_u8(r, &n->has_pane, cause) != 0)
			return (-1);
		if (n->has_pane && ckpt_get_u32(r, &n->pane_id, cause) != 0)
			return (-1);
		return (0);
	}
	if (n->type != LAYOUT_LEFTRIGHT && n->type != LAYOUT_TOPBOTTOM) {
		xasprintf(cause, "invalid layout cell type %u", n->type);
		return (-1);
	}

	if (ckpt_get_varint(r, &ccount, cause) != 0)
		return (-1);
	if (ccount > MAX_ENTITIES) {
		xasprintf(cause, "too many layout children");
		return (-1);
	}
	if (ccount != 0) {
		n->children = xcalloc((size_t)ccount, sizeof *n->children);
		n->child_count = (size_t)ccount;
		for (i = 0; i < ccount; i++) {
			if (decode_layout_node(r, &n->children[i], depth + 1,
			    cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
encode_layt(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window	*win;
	uint64_t	 count = 0;

	RB_FOREACH(win, windows, &windows)
		count++;
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(win, windows, &windows) {
		if (ckpt_put_u32(w, win->id, cause) != 0 ||
		    ckpt_put_u8(w, win->layout_root != NULL ? 1 : 0,
		    cause) != 0)
			return (-1);
		if (win->layout_root != NULL &&
		    encode_layout_node(w, win->layout_root, cause) != 0)
			return (-1);
		if (ckpt_put_u8(w, win->saved_layout_root != NULL ? 1 : 0,
		    cause) != 0)
			return (-1);
		if (win->saved_layout_root != NULL &&
		    encode_layout_node(w, win->saved_layout_root, cause) != 0)
			return (-1);
	}
	return (0);
}

static int
decode_layt(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint64_t	count, i;
	uint32_t	wid;
	uint8_t		has_root, has_saved;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "too many layout trees");
		return (-1);
	}
	for (i = 0; i < count; i++) {
		struct stg_window	*sw;

		if (ckpt_get_u32(r, &wid, cause) != 0)
			return (-1);
		sw = restart_staging_find_window(st, wid);
		if (sw == NULL) {
			xasprintf(cause, "LAYT references unknown window @%u",
			    wid);
			return (-1);
		}
		if (ckpt_get_u8(r, &has_root, cause) != 0)
			return (-1);
		if (has_root == 1) {
			sw->layout_root = xcalloc(1, sizeof *sw->layout_root);
			if (decode_layout_node(r, sw->layout_root, 0,
			    cause) != 0)
				return (-1);
		} else if (has_root != 0) {
			xasprintf(cause, "bad layout root flag %u", has_root);
			return (-1);
		}
		if (ckpt_get_u8(r, &has_saved, cause) != 0)
			return (-1);
		if (has_saved == 1) {
			sw->saved_layout_root = xcalloc(1,
			    sizeof *sw->saved_layout_root);
			if (decode_layout_node(r, sw->saved_layout_root, 0,
			    cause) != 0)
				return (-1);
		} else if (has_saved != 0) {
			xasprintf(cause, "bad saved layout flag %u", has_saved);
			return (-1);
		}
	}
	return (0);
}

/* =========================================================================
 * Section 8: TERM (Logical terminals — Firewall 3 decoupled from PANE)
 * ========================================================================= */
static int
encode_term(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	struct screen		*s;
	uint64_t		 count = 0;
	char			**titles;
	size_t			 ntitles, tabs_bytes, j;
	int			 i;

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry)
			count++;
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			s = &wp->base;
			if (ckpt_put_u32(w, wp->id, cause) != 0 ||
			    ckpt_put_u8(w, RESTART_BACKEND_LOCAL_PTY,
			    cause) != 0 ||
			    ckpt_put_u8(w, wp->fd != -1 ? 1 : 0, cause) != 0 ||
			    ckpt_put_i64(w, (int64_t)wp->pid, cause) != 0 ||
			    ckpt_put_str(w, wp->tty, cause) != 0 ||
			    ckpt_put_i32(w, wp->argc, cause) != 0)
				return (-1);
			for (i = 0; i < wp->argc; i++) {
				if (ckpt_put_str(w, wp->argv[i], cause) != 0)
					return (-1);
			}
			if (ckpt_put_optstr(w, wp->shell, cause) != 0 ||
			    ckpt_put_optstr(w, wp->cwd, cause) != 0 ||
			    ckpt_put_i32(w, wp->status, cause) != 0 ||
			    put_timeval(w, &wp->dead_time, cause) != 0 ||
			    ckpt_put_u64(w, wp->output_generation,
			    cause) != 0 ||
			    ckpt_put_i64(w, (int64_t)wp->last_output_time,
			    cause) != 0 ||
			    ckpt_put_i64(w, (int64_t)wp->last_prompt_time,
			    cause) != 0 ||
			    ckpt_put_i64(w, (int64_t)wp->cmd_start_time,
			    cause) != 0 ||
			    ckpt_put_i64(w, (int64_t)wp->cmd_end_time,
			    cause) != 0 ||
			    ckpt_put_i32(w, wp->cmd_status, cause) != 0 ||
			    ckpt_put_optstr(w, wp->cmd_line, cause) != 0 ||
			    ckpt_put_i32(w, (int32_t)wp->last_theme,
			    cause) != 0)
				return (-1);

			/* Palette overrides. */
			if (ckpt_put_i32(w, wp->palette.fg, cause) != 0 ||
			    ckpt_put_i32(w, wp->palette.bg, cause) != 0 ||
			    ckpt_put_u8(w, wp->palette.palette != NULL ? 1 : 0,
			    cause) != 0)
				return (-1);
			if (wp->palette.palette != NULL) {
				for (i = 0; i < 256; i++) {
					if (ckpt_put_i32(w,
					    wp->palette.palette[i], cause) != 0)
						return (-1);
				}
			}

			/* Screen metadata (grids live in GRID section). */
			screen_titles_copy_out(s, &titles, &ntitles);
			if (ckpt_put_optstr(w, s->title, cause) != 0 ||
			    ckpt_put_optstr(w, s->path, cause) != 0 ||
			    ckpt_put_varint(w, ntitles, cause) != 0) {
				for (j = 0; j < ntitles; j++)
					free(titles[j]);
				free(titles);
				return (-1);
			}
			for (j = 0; j < ntitles; j++) {
				if (ckpt_put_str(w, titles[j], cause) != 0) {
					for (; j < ntitles; j++)
						free(titles[j]);
					free(titles);
					return (-1);
				}
				free(titles[j]);
			}
			free(titles);

			tabs_bytes = s->tabs != NULL ?
			    bitstr_size(screen_size_x(s)) : 0;
			if (ckpt_put_u32(w, s->cx, cause) != 0 ||
			    ckpt_put_u32(w, s->cy, cause) != 0 ||
			    ckpt_put_i32(w, (int32_t)s->cstyle, cause) != 0 ||
			    ckpt_put_i32(w, (int32_t)s->default_cstyle,
			    cause) != 0 ||
			    ckpt_put_i32(w, s->ccolour, cause) != 0 ||
			    ckpt_put_i32(w, s->default_ccolour, cause) != 0 ||
			    ckpt_put_u32(w, s->rupper, cause) != 0 ||
			    ckpt_put_u32(w, s->rlower, cause) != 0 ||
			    ckpt_put_i32(w, s->mode, cause) != 0 ||
			    ckpt_put_i32(w, s->default_mode, cause) != 0 ||
			    ckpt_put_u32(w, s->saved_cx, cause) != 0 ||
			    ckpt_put_u32(w, s->saved_cy, cause) != 0 ||
			    restart_put_grid_cell(w, &s->saved_cell,
			    cause) != 0 ||
			    ckpt_put_i32(w, s->saved_flags, cause) != 0 ||
			    ckpt_put_blob(w, s->tabs, tabs_bytes, cause) != 0 ||
			    ckpt_put_i32(w, (int32_t)s->progress_bar.state,
			    cause) != 0 ||
			    ckpt_put_i32(w, s->progress_bar.progress,
			    cause) != 0 ||
			    ckpt_put_u8(w, s->saved_grid != NULL ? 1 : 0,
			    cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
decode_term(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint64_t	count, i, ntitles, j;
	int64_t		v64;
	int32_t		v32;
	char		*tty = NULL;
	int		 k;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "too many terms (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	st->terms = xcalloc((size_t)count, sizeof *st->terms);
	st->term_count = (size_t)count;

	for (i = 0; i < count; i++) {
		struct stg_term	*t = &st->terms[i];

		if (ckpt_get_u32(r, &t->term_id, cause) != 0 ||
		    ckpt_get_u8(r, &t->backend_kind, cause) != 0 ||
		    ckpt_get_u8(r, &t->is_live, cause) != 0 ||
		    ckpt_get_i64(r, &v64, cause) != 0 ||
		    ckpt_get_str(r, &tty, TTY_NAME_MAX, cause) != 0 ||
		    ckpt_get_i32(r, &v32, cause) != 0) {
			free(tty);
			return (-1);
		}
		if (t->backend_kind != RESTART_BACKEND_LOCAL_PTY) {
			free(tty);
			xasprintf(cause, "unsupported terminal backend %u",
			    t->backend_kind);
			return (-1);
		}
		t->pid = (pid_t)v64;
		strlcpy(t->tty, tty, sizeof t->tty);
		free(tty);
		tty = NULL;

		if (v32 < 0 || v32 > 4096) {
			xasprintf(cause, "bad pane argc %d", v32);
			return (-1);
		}
		t->argc = v32;
		if (t->argc != 0) {
			t->argv = xcalloc((size_t)t->argc, sizeof *t->argv);
			for (k = 0; k < t->argc; k++) {
				if (ckpt_get_str(r, &t->argv[k], 0,
				    cause) != 0)
					return (-1);
			}
		}

		if (ckpt_get_optstr(r, &t->shell, PATH_MAX, cause) != 0 ||
		    ckpt_get_optstr(r, &t->cwd, PATH_MAX, cause) != 0 ||
		    ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->status = v32;
		if (get_timeval(r, &t->dead_time, cause) != 0 ||
		    ckpt_get_u64(r, &t->output_generation, cause) != 0 ||
		    ckpt_get_i64(r, &v64, cause) != 0)
			return (-1);
		t->last_output_time = (time_t)v64;
		if (ckpt_get_i64(r, &v64, cause) != 0)
			return (-1);
		t->last_prompt_time = (time_t)v64;
		if (ckpt_get_i64(r, &v64, cause) != 0)
			return (-1);
		t->cmd_start_time = (time_t)v64;
		if (ckpt_get_i64(r, &v64, cause) != 0)
			return (-1);
		t->cmd_end_time = (time_t)v64;
		if (ckpt_get_i32(r, &v32, cause) != 0 ||
		    ckpt_get_optstr(r, &t->cmd_line, 0, cause) != 0)
			return (-1);
		t->cmd_status = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->last_theme = v32;

		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->pal_fg = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->pal_bg = v32;
		if (ckpt_get_u8(r, &t->has_palette, cause) != 0)
			return (-1);
		if (t->has_palette == 1) {
			for (k = 0; k < 256; k++) {
				if (ckpt_get_i32(r, &v32, cause) != 0)
					return (-1);
				t->pal_entries[k] = v32;
			}
		} else if (t->has_palette != 0) {
			xasprintf(cause, "bad palette flag %u", t->has_palette);
			return (-1);
		}

		if (ckpt_get_optstr(r, &t->title, 0, cause) != 0 ||
		    ckpt_get_optstr(r, &t->path, 0, cause) != 0 ||
		    ckpt_get_varint(r, &ntitles, cause) != 0)
			return (-1);
		if (ntitles > 1024) {
			xasprintf(cause, "too many stacked titles (%llu)",
			    (unsigned long long)ntitles);
			return (-1);
		}
		if (ntitles != 0) {
			t->titles = xcalloc((size_t)ntitles, sizeof *t->titles);
			t->title_count = (size_t)ntitles;
			for (j = 0; j < ntitles; j++) {
				if (ckpt_get_str(r, &t->titles[j], 0,
				    cause) != 0)
					return (-1);
			}
		}

		if (ckpt_get_u32(r, &t->cx, cause) != 0 ||
		    ckpt_get_u32(r, &t->cy, cause) != 0 ||
		    ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->cstyle = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->default_cstyle = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->ccolour = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->default_ccolour = v32;
		if (ckpt_get_u32(r, &t->rupper, cause) != 0 ||
		    ckpt_get_u32(r, &t->rlower, cause) != 0 ||
		    ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->mode = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->default_mode = v32;
		if (ckpt_get_u32(r, &t->saved_cx, cause) != 0 ||
		    ckpt_get_u32(r, &t->saved_cy, cause) != 0 ||
		    restart_get_grid_cell(r, &t->saved_cell, cause) != 0 ||
		    ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->saved_flags = v32;
		if (ckpt_get_blob(r, &t->tabs, &t->tabs_bytes, 4096,
		    cause) != 0 ||
		    ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->pb_state = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		t->pb_progress = v32;
		if (ckpt_get_u8(r, &t->has_alt_screen, cause) != 0)
			return (-1);
		if (t->has_alt_screen > 1) {
			xasprintf(cause, "bad alt_screen flag %u",
			    t->has_alt_screen);
			return (-1);
		}
	}
	return (0);
}

/* =========================================================================
 * Section 9: PANE (Layout slots referencing term_id)
 * ========================================================================= */
static int
encode_pane(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	uint64_t		 count = 0;

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry)
			count++;
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (ckpt_put_u32(w, wp->id, cause) != 0 ||
			    ckpt_put_u32(w, win->id, cause) != 0 ||
			    ckpt_put_u32(w, wp->id, cause) != 0 || /* term_id */
			    ckpt_put_u32(w, wp->active_point, cause) != 0 ||
			    ckpt_put_u32(w, wp->sx, cause) != 0 ||
			    ckpt_put_u32(w, wp->sy, cause) != 0 ||
			    ckpt_put_i32(w, wp->xoff, cause) != 0 ||
			    ckpt_put_i32(w, wp->yoff, cause) != 0 ||
			    ckpt_put_i32(w,
			    wp->flags & RESTART_PANE_DURABLE_FLAGS,
			    cause) != 0 ||
			    encode_options(w, wp->options, cause) != 0 ||
			    ckpt_put_u8(w, wp->border_gc_set ? 1 : 0,
			    cause) != 0 ||
			    (wp->border_gc_set &&
			    restart_put_grid_cell(w, &wp->border_gc,
			    cause) != 0) ||
			    ckpt_put_u8(w, wp->active_border_gc_set ? 1 : 0,
			    cause) != 0 ||
			    (wp->active_border_gc_set &&
			    restart_put_grid_cell(w, &wp->active_border_gc,
			    cause) != 0) ||
			    ckpt_put_i32(w, wp->control_bg, cause) != 0 ||
			    ckpt_put_i32(w, wp->control_fg, cause) != 0 ||
			    ckpt_put_optstr(w, wp->searchstr, cause) != 0 ||
			    ckpt_put_i32(w, wp->searchregex, cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
decode_pane(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint64_t	count, i;
	int32_t		v32;
	uint8_t		bflag;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "too many panes (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	st->panes = xcalloc((size_t)count, sizeof *st->panes);
	st->pane_count = (size_t)count;
	for (i = 0; i < count; i++) {
		struct stg_pane	*sp = &st->panes[i];

		if (ckpt_get_u32(r, &sp->pane_id, cause) != 0 ||
		    ckpt_get_u32(r, &sp->window_id, cause) != 0 ||
		    ckpt_get_u32(r, &sp->term_id, cause) != 0 ||
		    ckpt_get_u32(r, &sp->active_point, cause) != 0 ||
		    ckpt_get_u32(r, &sp->sx, cause) != 0 ||
		    ckpt_get_u32(r, &sp->sy, cause) != 0 ||
		    ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		sp->xoff = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		sp->yoff = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		sp->flags = v32;
		if (sp->sx == 0 || sp->sx > CLIENT_MAX_TERM_SIZE ||
		    sp->sy == 0 || sp->sy > CLIENT_MAX_TERM_SIZE) {
			xasprintf(cause, "bad pane %%%u size %ux%u",
			    sp->pane_id, sp->sx, sp->sy);
			return (-1);
		}
		if (decode_options(r, &sp->options, cause) != 0 ||
		    ckpt_get_u8(r, &bflag, cause) != 0)
			return (-1);
		sp->border_gc_set = bflag ? 1 : 0;
		if (sp->border_gc_set &&
		    restart_get_grid_cell(r, &sp->border_gc, cause) != 0)
			return (-1);
		if (ckpt_get_u8(r, &bflag, cause) != 0)
			return (-1);
		sp->active_border_gc_set = bflag ? 1 : 0;
		if (sp->active_border_gc_set &&
		    restart_get_grid_cell(r, &sp->active_border_gc, cause) != 0)
			return (-1);
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		sp->control_bg = v32;
		if (ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		sp->control_fg = v32;
		if (ckpt_get_optstr(r, &sp->searchstr, 0, cause) != 0 ||
		    ckpt_get_i32(r, &v32, cause) != 0)
			return (-1);
		sp->searchregex = v32;
	}
	return (0);
}

/* =========================================================================
 * Section 10: PDIO (Architecture-independent pending I/O via Firewall 1)
 * ========================================================================= */
static int
encode_pdio(struct ckpt_writer *w, const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	struct pane_pending_io	 pio;
	uint64_t		 count = 0;

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (wp->fd != -1)
				count++;
		}
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (wp->fd == -1)
				continue;
			if (ctx->runtime->export_pending_io(wp, &pio,
			    cause) != 0)
				return (-1);
			if (ckpt_put_u32(w, wp->id, cause) != 0 ||
			    ckpt_put_blob(w, pio.in_data, pio.in_len,
			    cause) != 0 ||
			    ckpt_put_blob(w, pio.out_data, pio.out_len,
			    cause) != 0 ||
			    ckpt_put_u8(w, pio.eof_pending ? 1 : 0,
			    cause) != 0 ||
			    ckpt_put_i32(w, pio.io_errno, cause) != 0) {
				pane_pending_io_free(&pio);
				return (-1);
			}
			pane_pending_io_free(&pio);
		}
	}
	return (0);
}

static int
decode_pdio(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, int validate_only, char **cause)
{
	uint64_t	count, i;
	uint32_t	tid;
	u_char		*in_data, *out_data;
	size_t		 in_len, out_len;
	uint8_t		 eof;
	int32_t		 err;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_ENTITIES) {
		xasprintf(cause, "too many PDIO entries");
		return (-1);
	}
	for (i = 0; i < count; i++) {
		struct stg_term	*t;

		if (ckpt_get_u32(r, &tid, cause) != 0 ||
		    ckpt_get_blob(r, &in_data, &in_len, 0, cause) != 0 ||
		    ckpt_get_blob(r, &out_data, &out_len, 0, cause) != 0 ||
		    ckpt_get_u8(r, &eof, cause) != 0 ||
		    ckpt_get_i32(r, &err, cause) != 0)
			return (-1);
		t = restart_staging_find_term(st, tid);
		if (t == NULL) {
			free(in_data);
			free(out_data);
			xasprintf(cause, "PDIO references unknown term %u",
			    tid);
			return (-1);
		}
		if (validate_only) {
			free(in_data);
			free(out_data);
		} else {
			pane_pending_io_free(&t->pending_io);
			t->pending_io.in_data = in_data;
			t->pending_io.in_len = in_len;
			t->pending_io.out_data = out_data;
			t->pending_io.out_len = out_len;
			t->pending_io.eof_pending = eof ? 1 : 0;
			t->pending_io.io_errno = err;
		}
	}
	return (0);
}

/* Section descriptors (ordered by dependency). */
static const struct restart_section_ops sec_fdmn = {
	.fourcc = "FDMN", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 10,
	.encode = encode_fdmn, .decode = decode_fdmn
};
static const struct restart_section_ops sec_glob = {
	.fourcc = "GLOB", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 20,
	.encode = encode_glob, .decode = decode_glob
};
static const struct restart_section_ops sec_keys = {
	.fourcc = "KEYS", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 30,
	.encode = encode_keys, .decode = decode_keys
};
static const struct restart_section_ops sec_past = {
	.fourcc = "PAST", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 40,
	.encode = encode_past, .decode = decode_past
};
static const struct restart_section_ops sec_sess = {
	.fourcc = "SESS", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 50,
	.encode = encode_sess, .decode = decode_sess
};
static const struct restart_section_ops sec_wind = {
	.fourcc = "WIND", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 60,
	.encode = encode_wind, .decode = decode_wind
};
static const struct restart_section_ops sec_layt = {
	.fourcc = "LAYT", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 70,
	.encode = encode_layt, .decode = decode_layt
};
static const struct restart_section_ops sec_term = {
	.fourcc = "TERM", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 80,
	.encode = encode_term, .decode = decode_term
};
static const struct restart_section_ops sec_pane = {
	.fourcc = "PANE", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 90,
	.encode = encode_pane, .decode = decode_pane
};
static const struct restart_section_ops sec_pdio = {
	.fourcc = "PDIO", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 120,
	.encode = encode_pdio, .decode = decode_pdio
};

void
restart_codec_core_register(void)
{
	restart_register_section(&sec_fdmn);
	restart_register_section(&sec_glob);
	restart_register_section(&sec_keys);
	restart_register_section(&sec_past);
	restart_register_section(&sec_sess);
	restart_register_section(&sec_wind);
	restart_register_section(&sec_layt);
	restart_register_section(&sec_term);
	restart_register_section(&sec_pane);
	restart_register_section(&sec_pdio);
}
