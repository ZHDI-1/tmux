/* $OpenBSD$ */

/*
 * Firewall 5: Private staging validation, FD cross-check, and atomic
 * single-step publish into tmux globals.
 */

#include <sys/types.h>
#include <sys/stat.h>

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tmux.h"
#include "pane-runtime.h"
#include "restart-exec.h"
#include "restart-staging.h"

/* Optional ancillary apply hooks implemented in Phase 2 (weak/no-op if empty). */
void	 restart_apply_osc66(struct restart_staging *);
void	 restart_apply_images(struct restart_staging *);

/* Small O(1) open-addressed u_int -> size_t index map for O(N) validation. */
struct u32_idx_slot {
	u_int	 key;
	size_t	 val;
	u_char	 used;
};

struct u32_idx_map {
	struct u32_idx_slot	*slots;
	size_t			 cap;
	size_t			 count;
};

static void
u32_idx_init(struct u32_idx_map *m, size_t expected)
{
	size_t	cap = 16;

	while (cap < expected * 2 + 8)
		cap *= 2;
	m->slots = xcalloc(cap, sizeof *m->slots);
	m->cap = cap;
	m->count = 0;
}

static void
u32_idx_free(struct u32_idx_map *m)
{
	free(m->slots);
	m->slots = NULL;
	m->cap = m->count = 0;
}

/* Returns 0 on insert, -1 on duplicate key. */
static int
u32_idx_insert(struct u32_idx_map *m, u_int key, size_t val)
{
	size_t	idx;

	if (m->cap == 0)
		u32_idx_init(m, 8);
	idx = (key * 2654435761U) & (m->cap - 1);
	while (m->slots[idx].used) {
		if (m->slots[idx].key == key)
			return (-1);
		idx = (idx + 1) & (m->cap - 1);
	}
	m->slots[idx].used = 1;
	m->slots[idx].key = key;
	m->slots[idx].val = val;
	m->count++;
	return (0);
}

static int
u32_idx_find(const struct u32_idx_map *m, u_int key, size_t *out)
{
	size_t	idx;

	if (m->cap == 0)
		return (0);
	idx = (key * 2654435761U) & (m->cap - 1);
	while (m->slots[idx].used) {
		if (m->slots[idx].key == key) {
			if (out != NULL)
				*out = m->slots[idx].val;
			return (1);
		}
		idx = (idx + 1) & (m->cap - 1);
	}
	return (0);
}

static int
str_ptr_cmp(const void *a, const void *b)
{
	const char *const *sa = a;
	const char *const *sb = b;

	return (strcmp(*sa, *sb));
}

/* Open-addressed string set for validate-only style-link accounting. */
struct str_set {
	char	**slots;
	size_t	  cap;
	size_t	  count;
};

static uint64_t
str_set_hash(const char *s)
{
	uint64_t h = 1469598103934665603ULL;

	while (*s != '\0') {
		h ^= (u_char)*s++;
		h *= 1099511628211ULL;
	}
	return (h);
}

static void
str_set_free(struct str_set *ss)
{
	size_t i;

	for (i = 0; i < ss->cap; i++)
		free(ss->slots[i]);
	free(ss->slots);
	ss->slots = NULL;
	ss->cap = ss->count = 0;
}

static void
str_set_insert(struct str_set *ss, const char *s)
{
	size_t	idx, ncap, i;
	char	**nslots;

	if (s == NULL || *s == '\0')
		return;
	if (ss->cap == 0 || (ss->count + 1) * 2 >= ss->cap) {
		ncap = ss->cap == 0 ? 32 : ss->cap * 2;
		nslots = xcalloc(ncap, sizeof *nslots);
		for (i = 0; i < ss->cap; i++) {
			if (ss->slots[i] == NULL)
				continue;
			idx = (size_t)(str_set_hash(ss->slots[i]) & (ncap - 1));
			while (nslots[idx] != NULL)
				idx = (idx + 1) & (ncap - 1);
			nslots[idx] = ss->slots[i];
		}
		free(ss->slots);
		ss->slots = nslots;
		ss->cap = ncap;
	}
	idx = (size_t)(str_set_hash(s) & (ss->cap - 1));
	while (ss->slots[idx] != NULL) {
		if (strcmp(ss->slots[idx], s) == 0)
			return;
		idx = (idx + 1) & (ss->cap - 1);
	}
	ss->slots[idx] = xstrdup(s);
	ss->count++;
}

static void
probe_style_link_cb(const char *uri, void *arg)
{
	str_set_insert(arg, uri);
}

static void
probe_style_value(const char *val, struct str_set *ss)
{
	struct format_tree	*ft;
	char			*expanded;

	if (val == NULL || *val == '\0')
		return;
	if (strchr(val, '#') != NULL) {
		ft = format_create(NULL, NULL, FORMAT_NONE, FORMAT_NOJOBS);
		format_defaults(ft, NULL, NULL, NULL, NULL);
		expanded = format_expand(ft, val);
		format_free(ft);
		style_visit_links(expanded, probe_style_link_cb, ss);
		free(expanded);
	} else {
		style_visit_links(val, probe_style_link_cb, ss);
	}
}

/* Account for one incoming hyperlink insertion during validate_only preflight. */
void
restart_staging_account_link(struct restart_staging *st, struct stg_term *t,
    const char *id_str, const char *uri_str)
{
	if (st == NULL || t == NULL || uri_str == NULL || *uri_str == '\0')
		return;
	if (id_str != NULL && *id_str != '\0') {
		if (t->hyperlinks == NULL)
			t->hyperlinks = hyperlinks_init();
		if (hyperlinks_has_named(t->hyperlinks, uri_str, id_str))
			return;
		st->replay_link_demand++;
		if (st->replay_link_demand <= 5000)
			(void)hyperlinks_put(t->hyperlinks, uri_str, id_str);
	} else {
		st->replay_link_demand++;
	}
}

/* Apply serialized name-addressed options onto a target struct options. */
static void
apply_stg_options(struct options *oo, const struct stg_options *src)
{
	size_t				 i, j;
	const struct options_table_entry *oe;
	struct options_entry		*o;
	char				*cause;

	for (i = 0; i < src->count; i++) {
		const struct stg_option	*opt = &src->entries[i];

		if (opt->name[0] == '@') {
			options_set_string(oo, opt->name, 0, "%s",
			    opt->value != NULL ? opt->value : "");
			continue;
		}
		oe = options_search(opt->name);
		if (oe == NULL) {
			log_debug("%s: skipping unknown option '%s'",
			    __func__, opt->name);
			continue;
		}
		if (opt->is_array) {
			if (!(oe->flags & OPTIONS_TABLE_IS_ARRAY))
				continue;
			o = options_get_only(oo, opt->name);
			if (o == NULL)
				o = options_empty(oo, oe);
			else
				options_array_clear(o);
			for (j = 0; j < opt->item_count; j++) {
				cause = NULL;
				if (options_array_set(o, opt->items[j].key,
				    opt->items[j].value, 0, &cause) != 0) {
					log_debug("%s: array option %s[%s]: %s",
					    __func__, opt->name,
					    opt->items[j].key,
					    cause != NULL ? cause : "error");
					free(cause);
				}
			}
		} else {
			if (oe->type == OPTIONS_TABLE_STRING) {
				options_set_string(oo, opt->name, 0, "%s",
				    opt->value != NULL ? opt->value : "");
			} else {
				cause = NULL;
				if (options_from_string(oo, oe, opt->name,
				    opt->value, 0, &cause) != 0) {
					log_debug("%s: option %s=%s: %s",
					    __func__, opt->name,
					    opt->value != NULL ? opt->value : "",
					    cause != NULL ? cause : "error");
					free(cause);
				}
			}
		}
	}
}

static void
apply_stg_environ(struct environ *env, const struct stg_environ *src)
{
	size_t	i;

	for (i = 0; i < src->count; i++) {
		const struct stg_env_entry	*en = &src->entries[i];

		if (strcmp(en->name, RESTART_ENV_HANDOFF) == 0 ||
		    strcmp(en->name, RESTART_ENV_CHECK) == 0)
			continue;
		if (en->value == NULL)
			environ_clear(env, en->name);
		else
			environ_set(env, en->name, en->flags, "%s", en->value);
	}
}

static int
validate_layout_node(const struct stg_layout_node *node, u_int win_id,
    const struct restart_staging *st, const struct u32_idx_map *pane_map,
    struct u32_idx_map *seen_map, char **cause)
{
	size_t	i, pidx;

	if (node == NULL)
		return (0);
	if (node->type == LAYOUT_WINDOWPANE) {
		if (!node->has_pane) {
			xasprintf(cause,
			    "layout leaf missing pane for window @%u", win_id);
			return (-1);
		}
		if (!u32_idx_find(pane_map, node->pane_id, &pidx) ||
		    st->panes[pidx].window_id != win_id) {
			xasprintf(cause,
			    "layout leaf references invalid pane %%%u "
			    "for window @%u", node->pane_id, win_id);
			return (-1);
		}
		if (seen_map != NULL &&
		    u32_idx_insert(seen_map, node->pane_id, pidx) != 0) {
			xasprintf(cause,
			    "layout duplicates pane %%%u for window @%u",
			    node->pane_id, win_id);
			return (-1);
		}
		return (0);
	}
	if (node->child_count == 0) {
		xasprintf(cause,
		    "layout internal node has zero children for window @%u",
		    win_id);
		return (-1);
	}
	for (i = 0; i < node->child_count; i++) {
		if (validate_layout_node(&node->children[i], win_id, st,
		    pane_map, seen_map, cause) != 0)
			return (-1);
	}
	return (0);
}

static int
validate_key_bindings_parse(const struct restart_staging *st, char **cause)
{
	const struct options_table_entry	*oe;
	struct options				*saved_opts, *tmp_opts;
	struct environ				*saved_env, *tmp_env = NULL;
	size_t					 i, j;
	int					 rc = 0;

	if (!st->has_keys || st->key_table_count == 0)
		return (0);

	/*
	 * Parse every persisted key binding against a private staging copy of
	 * global_options (so user-defined command-alias entries resolve
	 * identically in probe and restore without mutating live globals).
	 */
	tmp_opts = options_create(NULL);
	saved_opts = global_options;
	global_options = tmp_opts;

	saved_env = global_environ;
	if (global_environ == NULL) {
		tmp_env = environ_create();
		apply_stg_environ(tmp_env, &st->global_environ);
		global_environ = tmp_env;
	}

	for (oe = options_table; oe->name != NULL; oe++) {
		if (oe->scope & OPTIONS_TABLE_SERVER)
			options_default(tmp_opts, oe);
	}
	apply_stg_options(tmp_opts, &st->global_options);

	for (i = 0; i < st->key_table_count && rc == 0; i++) {
		const struct stg_key_table	*kt = &st->key_tables[i];

		for (j = 0; j < kt->count; j++) {
			const struct stg_key_binding	*kb = &kt->bindings[j];
			struct cmd_parse_result		*pr;

			pr = cmd_parse_from_string(kb->cmd_str, NULL);
			if (pr->status != CMD_PARSE_SUCCESS) {
				xasprintf(cause,
				    "invalid key binding in table '%s': %s",
				    kt->name,
				    pr->error != NULL ? pr->error : "parse error");
				free(pr->error);
				rc = -1;
				break;
			}
			cmd_list_free(pr->cmdlist);
		}
	}

	global_options = saved_opts;
	options_free(tmp_opts);
	if (tmp_env != NULL) {
		global_environ = saved_env;
		environ_free(tmp_env);
	}
	return (rc);
}

static struct layout_cell *
build_layout_tree(const struct stg_layout_node *node,
    struct layout_cell *parent, int is_saved)
{
	struct layout_cell	*lc, *child;
	struct window_pane	*wp;
	size_t			 i;

	lc = layout_create_cell(parent);
	lc->type = (enum layout_type)node->type;
	lc->flags = node->flags;
	lc->g = node->g;
	lc->fg = node->fg;

	if (lc->type == LAYOUT_WINDOWPANE) {
		if (node->has_pane) {
			wp = window_pane_find_by_id(node->pane_id);
			lc->wp = wp;
			if (wp != NULL) {
				if (is_saved)
					wp->saved_layout_cell = lc;
				else
					wp->layout_cell = lc;
			}
		}
		return (lc);
	}

	for (i = 0; i < node->child_count; i++) {
		child = build_layout_tree(&node->children[i], lc, is_saved);
		TAILQ_INSERT_TAIL(&lc->cells, child, entry);
	}
	return (lc);
}

int
restart_staging_validate(struct restart_staging *st,
    struct restart_activation *act, int validate_only, char **cause)
{
	struct u32_idx_map	 sess_map, win_map, term_map, pane_map;
	struct u32_idx_map	 fd_term_map, fd_num_map;
#ifdef ENABLE_IMAGES
	struct u32_idx_map	 img_map;
#endif
	size_t			 i, j, idx, live_terms = 0;
	uint8_t			*win_linked = NULL;
	u_int			*term_refs = NULL;
	size_t			*win_pane_counts = NULL;
	const char		**snames = NULL;
	int			 rc = -1;

	memset(&sess_map, 0, sizeof sess_map);
	memset(&win_map, 0, sizeof win_map);
	memset(&term_map, 0, sizeof term_map);
	memset(&pane_map, 0, sizeof pane_map);
	memset(&fd_term_map, 0, sizeof fd_term_map);
	memset(&fd_num_map, 0, sizeof fd_num_map);
#ifdef ENABLE_IMAGES
	memset(&img_map, 0, sizeof img_map);
#endif

	if (!st->has_fdmn || !st->has_glob || !st->has_wait || !st->has_keys ||
	    !st->has_hook || !st->has_past || !st->has_sess || !st->has_wind ||
	    !st->has_layt || !st->has_term || !st->has_pane || !st->has_grid ||
	    !st->has_pdio || !st->has_inpt) {
		xasprintf(cause, "checkpoint missing required V1 CRITICAL section");
		goto out;
	}

	/* 0. WAIT channels: reject duplicate channel names (empty name is legal). */
	if (st->wait_channel_count > 1) {
		const char	**wnames;

		wnames = xcalloc(st->wait_channel_count, sizeof *wnames);
		for (i = 0; i < st->wait_channel_count; i++)
			wnames[i] = st->wait_channels[i].name != NULL ?
			    st->wait_channels[i].name : "";
		qsort(wnames, st->wait_channel_count, sizeof *wnames,
		    str_ptr_cmp);
		for (i = 1; i < st->wait_channel_count; i++) {
			if (strcmp(wnames[i - 1], wnames[i]) == 0) {
				xasprintf(cause,
				    "duplicate WAIT channel '%s' in ckpt",
				    wnames[i]);
				free(wnames);
				goto out;
			}
		}
		free(wnames);
	}

	/* 1. Sessions: unique IDs and unique names in O(N log N). */
	u32_idx_init(&sess_map, st->session_count);
	if (st->session_count != 0)
		snames = xcalloc(st->session_count, sizeof *snames);
	for (i = 0; i < st->session_count; i++) {
		if (u32_idx_insert(&sess_map, st->sessions[i].id, i) != 0) {
			xasprintf(cause, "duplicate session $%u in ckpt",
			    st->sessions[i].id);
			goto out;
		}
		snames[i] = st->sessions[i].name;
	}
	if (st->session_count > 1) {
		qsort(snames, st->session_count, sizeof *snames, str_ptr_cmp);
		for (i = 1; i < st->session_count; i++) {
			if (strcmp(snames[i - 1], snames[i]) == 0) {
				xasprintf(cause,
				    "duplicate session name '%s' in ckpt",
				    snames[i]);
				goto out;
			}
		}
	}

	/* 2. Windows: unique IDs. */
	u32_idx_init(&win_map, st->window_count);
	for (i = 0; i < st->window_count; i++) {
		if (u32_idx_insert(&win_map, st->windows[i].id, i) != 0) {
			xasprintf(cause, "duplicate window @%u",
			    st->windows[i].id);
			goto out;
		}
	}

	/* 3. Winlinks: valid windows, unique indices per session, no orphans. */
	if (st->window_count != 0)
		win_linked = xcalloc(st->window_count, 1);
	for (i = 0; i < st->session_count; i++) {
		struct stg_session	*ss = &st->sessions[i];
		struct u32_idx_map	 wl_idx_map;

		memset(&wl_idx_map, 0, sizeof wl_idx_map);
		u32_idx_init(&wl_idx_map, ss->winlink_count);
		for (j = 0; j < ss->winlink_count; j++) {
			if (u32_idx_insert(&wl_idx_map,
			    (u_int)ss->winlinks[j].idx, j) != 0) {
				u32_idx_free(&wl_idx_map);
				xasprintf(cause,
				    "session %s has duplicate winlink %d",
				    ss->name, ss->winlinks[j].idx);
				goto out;
			}
			if (!u32_idx_find(&win_map, ss->winlinks[j].window_id,
			    &idx)) {
				u32_idx_free(&wl_idx_map);
				xasprintf(cause,
				    "session %s references unknown window @%u",
				    ss->name, ss->winlinks[j].window_id);
				goto out;
			}
			win_linked[idx] = 1;
		}
		u32_idx_free(&wl_idx_map);
	}
	for (i = 0; i < st->window_count; i++) {
		if (!win_linked[i]) {
			xasprintf(cause, "orphan window @%u in checkpoint",
			    st->windows[i].id);
			goto out;
		}
	}

	/* 4. Terms: unique IDs & required GRIDs (identical in probe & restore). */
	u32_idx_init(&term_map, st->term_count);
	if (st->term_count != 0)
		term_refs = xcalloc(st->term_count, sizeof *term_refs);
	for (i = 0; i < st->term_count; i++) {
		const struct stg_term	*t = &st->terms[i];

		if (u32_idx_insert(&term_map, t->term_id, i) != 0) {
			xasprintf(cause, "duplicate term %u", t->term_id);
			goto out;
		}
		if (!t->has_primary_grid ||
		    (!validate_only && t->primary_grid == NULL)) {
			xasprintf(cause, "term %u missing primary GRID",
			    t->term_id);
			goto out;
		}
		if (t->primary_sy != 0 &&
		    (t->rupper > t->rlower || t->rlower >= t->primary_sy ||
		    t->cy >= t->primary_sy)) {
			xasprintf(cause,
			    "term %u cursor/scroll region out of primary GRID "
			    "bounds (%u..%u, cy=%u, sy=%u)",
			    t->term_id, t->rupper, t->rlower, t->cy,
			    t->primary_sy);
			goto out;
		}
		if (t->has_alt_screen && (!t->has_alt_grid ||
		    (!validate_only && t->alt_grid == NULL))) {
			xasprintf(cause, "term %u missing alternate GRID",
			    t->term_id);
			goto out;
		}
		if (t->backend_kind == RESTART_BACKEND_LOCAL_PTY && t->is_live)
			live_terms++;
	}

	/* 5. Panes: unique IDs, valid window + term, strict 1:1 TERM<->PANE. */
	u32_idx_init(&pane_map, st->pane_count);
	if (st->window_count != 0)
		win_pane_counts = xcalloc(st->window_count,
		    sizeof *win_pane_counts);
	for (i = 0; i < st->pane_count; i++) {
		const struct stg_pane	*sp = &st->panes[i];
		size_t			 widx, tidx;

		if (u32_idx_insert(&pane_map, sp->pane_id, i) != 0) {
			xasprintf(cause, "duplicate pane %%%u", sp->pane_id);
			goto out;
		}
		if (!u32_idx_find(&win_map, sp->window_id, &widx)) {
			xasprintf(cause, "pane %%%u references unknown @%u",
			    sp->pane_id, sp->window_id);
			goto out;
		}
		if (!u32_idx_find(&term_map, sp->term_id, &tidx)) {
			xasprintf(cause, "pane %%%u references unknown term %u",
			    sp->pane_id, sp->term_id);
			goto out;
		}
		win_pane_counts[widx]++;
		term_refs[tidx]++;
	}
	for (i = 0; i < st->term_count; i++) {
		if (term_refs[i] != 1) {
			xasprintf(cause,
			    "V1 requires 1:1 TERM-to-PANE mapping "
			    "(term %u has %u pane refs)",
			    st->terms[i].term_id, term_refs[i]);
			goto out;
		}
	}

	/* 6. Window pane_order, pointers, and layout tree consistency. */
	for (i = 0; i < st->window_count; i++) {
		const struct stg_window	*sw = &st->windows[i];
		struct u32_idx_map	 ord_map;
		size_t			 pidx;

		if (sw->pane_order_count != win_pane_counts[i]) {
			xasprintf(cause,
			    "window @%u pane_order count %zu != pane count %zu",
			    sw->id, sw->pane_order_count, win_pane_counts[i]);
			goto out;
		}
		memset(&ord_map, 0, sizeof ord_map);
		u32_idx_init(&ord_map, sw->pane_order_count);
		for (j = 0; j < sw->pane_order_count; j++) {
			u_int	pid = sw->pane_order[j];

			if (u32_idx_insert(&ord_map, pid, j) != 0) {
				u32_idx_free(&ord_map);
				xasprintf(cause,
				    "window @%u has duplicate pane %%%u in "
				    "pane_order", sw->id, pid);
				goto out;
			}
			if (!u32_idx_find(&pane_map, pid, &pidx) ||
			    st->panes[pidx].window_id != sw->id) {
				u32_idx_free(&ord_map);
				xasprintf(cause,
				    "window @%u pane_order references invalid "
				    "pane %%%u", sw->id, pid);
				goto out;
			}
		}
		u32_idx_free(&ord_map);

		/* Validate z_index has no duplicates and belongs to this window. */
		memset(&ord_map, 0, sizeof ord_map);
		u32_idx_init(&ord_map, sw->z_index_count);
		for (j = 0; j < sw->z_index_count; j++) {
			u_int	pid = sw->z_index[j];

			if (u32_idx_insert(&ord_map, pid, j) != 0) {
				u32_idx_free(&ord_map);
				xasprintf(cause,
				    "window @%u has duplicate pane %%%u in "
				    "z_index", sw->id, pid);
				goto out;
			}
			if (!u32_idx_find(&pane_map, pid, &pidx) ||
			    st->panes[pidx].window_id != sw->id) {
				u32_idx_free(&ord_map);
				xasprintf(cause,
				    "window @%u z_index references invalid "
				    "pane %%%u", sw->id, pid);
				goto out;
			}
		}
		u32_idx_free(&ord_map);

		for (j = 0; j < sw->last_panes_count; j++) {
			u_int	pid = sw->last_panes[j];

			if (!u32_idx_find(&pane_map, pid, &pidx) ||
			    st->panes[pidx].window_id != sw->id) {
				xasprintf(cause,
				    "window @%u last_panes references invalid "
				    "pane %%%u", sw->id, pid);
				goto out;
			}
		}

		if (sw->has_active && (!u32_idx_find(&pane_map,
		    sw->active_pane_id, &pidx) ||
		    st->panes[pidx].window_id != sw->id)) {
			xasprintf(cause, "window @%u invalid active pane %%%u",
			    sw->id, sw->active_pane_id);
			goto out;
		}
		if (sw->has_modal && (!u32_idx_find(&pane_map,
		    sw->modal_pane_id, &pidx) ||
		    st->panes[pidx].window_id != sw->id)) {
			xasprintf(cause, "window @%u invalid modal pane %%%u",
			    sw->id, sw->modal_pane_id);
			goto out;
		}
		if (sw->has_modal_last && (!u32_idx_find(&pane_map,
		    sw->modal_last_id, &pidx) ||
		    st->panes[pidx].window_id != sw->id)) {
			xasprintf(cause,
			    "window @%u invalid modal_last pane %%%u",
			    sw->id, sw->modal_last_id);
			goto out;
		}
		if (sw->has_was_zoomed && (!u32_idx_find(&pane_map,
		    sw->was_zoomed_id, &pidx) ||
		    st->panes[pidx].window_id != sw->id)) {
			xasprintf(cause,
			    "window @%u invalid was_zoomed pane %%%u",
			    sw->id, sw->was_zoomed_id);
			goto out;
		}
		{
			struct u32_idx_map	lr_map, slr_map;

			memset(&lr_map, 0, sizeof lr_map);
			memset(&slr_map, 0, sizeof slr_map);
			if (sw->pane_order_count != 0 && !sw->has_active) {
				xasprintf(cause,
				    "window @%u with panes is missing active "
				    "pane", sw->id);
				goto out;
			}
			if (sw->pane_order_count != 0 &&
			    sw->layout_root == NULL) {
				xasprintf(cause,
				    "window @%u with panes is missing "
				    "layout_root", sw->id);
				goto out;
			}
			if ((sw->flags & WINDOW_ZOOMED) &&
			    sw->saved_layout_root == NULL) {
				xasprintf(cause,
				    "zoomed window @%u is missing "
				    "saved_layout_root", sw->id);
				goto out;
			}
			if (!(sw->flags & WINDOW_ZOOMED) &&
			    sw->saved_layout_root != NULL) {
				xasprintf(cause,
				    "unzoomed window @%u must not carry "
				    "saved_layout_root", sw->id);
				goto out;
			}
			u32_idx_init(&lr_map, sw->pane_order_count);
			u32_idx_init(&slr_map, sw->pane_order_count);
			if (validate_layout_node(sw->layout_root, sw->id, st,
			    &pane_map, &lr_map, cause) != 0 ||
			    validate_layout_node(sw->saved_layout_root, sw->id,
			    st, &pane_map, &slr_map, cause) != 0) {
				u32_idx_free(&lr_map);
				u32_idx_free(&slr_map);
				goto out;
			}
			if (sw->flags & WINDOW_ZOOMED) {
				for (j = 0; j < sw->pane_order_count; j++) {
					if (!u32_idx_find(&slr_map,
					    sw->pane_order[j], NULL)) {
						u32_idx_free(&lr_map);
						u32_idx_free(&slr_map);
						xasprintf(cause,
						    "zoomed window @%u pane "
						    "%%%u missing from "
						    "saved_layout_root",
						    sw->id, sw->pane_order[j]);
						goto out;
					}
				}
				if (sw->has_active && !u32_idx_find(&lr_map,
				    sw->active_pane_id, NULL)) {
					u32_idx_free(&lr_map);
					u32_idx_free(&slr_map);
					xasprintf(cause,
					    "zoomed window @%u active pane "
					    "%%%u missing from layout_root",
					    sw->id, sw->active_pane_id);
					goto out;
				}
			} else {
				for (j = 0; j < sw->pane_order_count; j++) {
					if (!u32_idx_find(&lr_map,
					    sw->pane_order[j], NULL)) {
						u32_idx_free(&lr_map);
						u32_idx_free(&slr_map);
						xasprintf(cause,
						    "window @%u pane %%%u "
						    "missing from layout_root",
						    sw->id, sw->pane_order[j]);
						goto out;
					}
				}
			}
			u32_idx_free(&lr_map);
			u32_idx_free(&slr_map);
		}
	}

	/* 7. Exact 1:1 (term_id, pid) + unique valid FD check for FDMN. */
	if (live_terms != st->fd_count) {
		xasprintf(cause,
		    "FDMN count (%zu) != live terminal count (%zu)",
		    st->fd_count, live_terms);
		goto out;
	}
	u32_idx_init(&fd_term_map, st->fd_count);
	u32_idx_init(&fd_num_map, st->fd_count);
	for (i = 0; i < st->fd_count; i++) {
		if (st->fds[i].fd < 3) {
			xasprintf(cause, "FDMN entry %zu has low fd %d",
			    i, st->fds[i].fd);
			goto out;
		}
		if (u32_idx_insert(&fd_term_map, st->fds[i].term_id, i) != 0) {
			xasprintf(cause, "duplicate FDMN term %u",
			    st->fds[i].term_id);
			goto out;
		}
		if (u32_idx_insert(&fd_num_map, (u_int)st->fds[i].fd, i) != 0) {
			xasprintf(cause, "duplicate FDMN fd %d",
			    st->fds[i].fd);
			goto out;
		}
		if (!validate_only && act != NULL) {
			struct stat	sb;

			if (st->fds[i].fd == act->listen_fd ||
			    st->fds[i].fd == act->state_fd) {
				xasprintf(cause,
				    "FDMN fd %d collides with control fd",
				    st->fds[i].fd);
				goto out;
			}
			if (fcntl(st->fds[i].fd, F_GETFD) == -1) {
				xasprintf(cause,
				    "inherited fd %d for term %u is not open",
				    st->fds[i].fd, st->fds[i].term_id);
				goto out;
			}
			if (fstat(st->fds[i].fd, &sb) != 0 ||
			    !S_ISCHR(sb.st_mode) || !isatty(st->fds[i].fd)) {
				xasprintf(cause,
				    "inherited fd %d for term %u is not a TTY",
				    st->fds[i].fd, st->fds[i].term_id);
				goto out;
			}
		}
	}
	for (i = 0; i < st->term_count; i++) {
		const struct stg_term	*t = &st->terms[i];

		if (t->backend_kind != RESTART_BACKEND_LOCAL_PTY || !t->is_live)
			continue;
		if (!u32_idx_find(&fd_term_map, t->term_id, &idx) ||
		    st->fds[idx].pid != t->pid) {
			xasprintf(cause,
			    "live term %u (pid %lld) missing/mismatched in FDMN",
			    t->term_id, (long long)t->pid);
			goto out;
		}
	}

	/* 8. Validate key bindings parse cleanly in target binary. */
	if (validate_key_bindings_parse(st, cause) != 0)
		goto out;

	/* 8b. Validate HOOK monitor owner and target session references. */
	for (i = 0; i < st->hook_monitor_count; i++) {
		const struct stg_hook_monitor	*hm = &st->hook_monitors[i];

		switch (hm->scope) {
		case RESTART_HOOK_SCOPE_GLOBAL:
		case RESTART_HOOK_SCOPE_GLOBAL_S:
		case RESTART_HOOK_SCOPE_GLOBAL_W:
			if (hm->has_target_session) {
				xasprintf(cause,
				    "global HOOK monitor must not bind target "
				    "session $%u", hm->target_session_id);
				goto out;
			}
			break;
		case RESTART_HOOK_SCOPE_SESSION:
			if (!u32_idx_find(&sess_map, hm->owner_id, NULL)) {
				xasprintf(cause,
				    "HOOK monitor references unknown session "
				    "$%u", hm->owner_id);
				goto out;
			}
			break;
		case RESTART_HOOK_SCOPE_WINDOW:
			if (!u32_idx_find(&win_map, hm->owner_id, NULL)) {
				xasprintf(cause,
				    "HOOK monitor references unknown window "
				    "@%u", hm->owner_id);
				goto out;
			}
			break;
		case RESTART_HOOK_SCOPE_PANE:
			if (!u32_idx_find(&pane_map, hm->owner_id, NULL)) {
				xasprintf(cause,
				    "HOOK monitor references unknown pane %%%u",
				    hm->owner_id);
				goto out;
			}
			break;
		default:
			break;
		}
		if (hm->has_target_session &&
		    !u32_idx_find(&sess_map, hm->target_session_id, NULL)) {
			xasprintf(cause,
			    "HOOK monitor references unknown target session $%u",
			    hm->target_session_id);
			goto out;
		}
	}

	/* 9. Validate OS66 references. */
	for (i = 0; i < st->osc66_count; i++) {
		const struct stg_osc66_block	*b = &st->osc66_blocks[i];

		if (!u32_idx_find(&term_map, b->term_id, &idx)) {
			xasprintf(cause, "OS66 references unknown term %u",
			    b->term_id);
			goto out;
		}
		if (b->grid_slot == RESTART_GRID_SLOT_ALT &&
		    !st->terms[idx].has_alt_grid) {
			xasprintf(cause,
			    "OS66 references missing alt grid on term %u",
			    b->term_id);
			goto out;
		}
	}

#ifdef ENABLE_IMAGES
	/* 10. Validate IMGD geometry/parent bounds + IMGP & KITY references. */
	u32_idx_init(&img_map, st->image_count);
	for (i = 0; i < st->image_count; i++) {
		if (u32_idx_insert(&img_map, st->images[i].id, i) != 0) {
			xasprintf(cause, "duplicate IMGD image id %u",
			    st->images[i].id);
			goto out;
		}
	}
	for (i = 0; i < st->image_count; i++) {
		const struct stg_image_data	*d = &st->images[i];
		size_t				 psize = 0;

		if (d->parent_id != 0) {
			if (!u32_idx_find(&img_map, d->parent_id, &idx)) {
				xasprintf(cause,
				    "IMGD %u references unknown parent %u",
				    d->id, d->parent_id);
				goto out;
			}
			if (st->images[idx].parent_id != 0) {
				xasprintf(cause,
				    "IMGD %u parent %u is not a root image",
				    d->id, d->parent_id);
				goto out;
			}
			psize = st->images[idx].size;
		}
		if (image_checkpoint_validate_geom(d, psize, cause) != 0)
			goto out;
	}
	for (i = 0; i < st->img_placement_count; i++) {
		const struct stg_image_placement *p = &st->img_placements[i];

		if (!u32_idx_find(&term_map, p->term_id, &idx)) {
			xasprintf(cause, "IMGP references unknown term %u",
			    p->term_id);
			goto out;
		}
		if (p->grid_slot != RESTART_GRID_SLOT_PRIMARY &&
		    p->grid_slot != RESTART_GRID_SLOT_ALT) {
			xasprintf(cause, "IMGP has invalid grid slot %u",
			    p->grid_slot);
			goto out;
		}
		if (p->grid_slot == RESTART_GRID_SLOT_ALT &&
		    !st->terms[idx].has_alt_grid) {
			xasprintf(cause,
			    "IMGP references missing alt grid on term %u",
			    p->term_id);
			goto out;
		}
		if (!u32_idx_find(&img_map, p->image_id, NULL)) {
			xasprintf(cause, "IMGP references unknown image %u",
			    p->image_id);
			goto out;
		}
	}
	for (i = 0; i < st->kitty_map_count; i++) {
		const struct stg_kitty_map	*km = &st->kitty_maps[i];

		if (km->kitty_id == 0) {
			xasprintf(cause, "KITY entry has invalid kitty_id 0");
			goto out;
		}
		if (!u32_idx_find(&term_map, km->term_id, NULL)) {
			xasprintf(cause, "KITY references unknown term %u",
			    km->term_id);
			goto out;
		}
		if (!u32_idx_find(&img_map, km->image_id, NULL)) {
			xasprintf(cause, "KITY references unknown image %u",
			    km->image_id);
			goto out;
		}
		for (j = i + 1; j < st->kitty_map_count; j++) {
			if (st->kitty_maps[j].term_id == km->term_id &&
			    st->kitty_maps[j].kitty_id == km->kitty_id) {
				xasprintf(cause,
				    "duplicate KITY id %u on term %u",
				    km->kitty_id, km->term_id);
				goto out;
			}
		}
		for (j = 0; j < km->placement_count; j++) {
			/* Note: placement kitty_id == 0 is valid (anonymous). */
			if (!u32_idx_find(&img_map, km->placements[j].image_id,
			    NULL)) {
				xasprintf(cause,
				    "KITY placement references unknown image %u",
				    km->placements[j].image_id);
				goto out;
			}
		}
	}
#endif

	/* Validate ancillary PRGS (OSC 7501) references against pane_map. */
	if (st->prgs_count != 0) {
		struct u32_idx_map	prgs_seen;

		u32_idx_init(&prgs_seen, st->prgs_count);
		for (i = 0; i < st->prgs_count; i++) {
			u_int	pid = st->prgs[i].pane_id;

			if (!u32_idx_find(&pane_map, pid, NULL)) {
				u32_idx_free(&prgs_seen);
				xasprintf(cause,
				    "PRGS references unknown pane %u", pid);
				goto out;
			}
			if (u32_idx_insert(&prgs_seen, pid, i) != 0) {
				u32_idx_free(&prgs_seen);
				xasprintf(cause,
				    "duplicate PRGS entry for pane %u", pid);
				goto out;
			}
		}
		u32_idx_free(&prgs_seen);
	}

	/* Attach validated FD manifest to activation for claim_fd(). */
	if (!validate_only && act != NULL && st->fd_count != 0) {
		struct restart_fd_entry	*copy;

		copy = xcalloc(st->fd_count, sizeof *copy);
		memcpy(copy, st->fds, st->fd_count * sizeof *copy);
		restart_activation_set_fds(act, copy, st->fd_count);
	}
	/* 11. Validate incoming hyperlink replay demand during preflight probe. */
	if (validate_only) {
		struct str_set			 style_links;
		struct options			*saved_go = global_options;
		struct options			*saved_gso = global_s_options;
		struct options			*saved_gwo = global_w_options;
		struct environ			*saved_ge = global_environ;
		struct timeval			 saved_st = start_time;
		const char			*saved_sp = socket_path;
		const struct options_table_entry *oe;
		int				 created_opts = 0;

		memset(&style_links, 0, sizeof style_links);
		/*
		 * Populate temporary global option/environ/timestamp context
		 * in the ephemeral preflight child so effective per-pane
		 * pane-scrollbars-style formats expand identically to publish
		 * without launching #() shell jobs.
		 */
		if (global_options == NULL) {
			global_options = options_create(NULL);
			global_s_options = options_create(NULL);
			global_w_options = options_create(NULL);
			global_environ = environ_create();
			for (oe = options_table; oe->name != NULL; oe++) {
				if (oe->scope & OPTIONS_TABLE_SERVER)
					options_default(global_options, oe);
				if (oe->scope & OPTIONS_TABLE_SESSION)
					options_default(global_s_options, oe);
				if (oe->scope & OPTIONS_TABLE_WINDOW)
					options_default(global_w_options, oe);
			}
			apply_stg_options(global_options, &st->global_options);
			apply_stg_options(global_s_options,
			    &st->global_s_options);
			apply_stg_options(global_w_options,
			    &st->global_w_options);
			apply_stg_environ(global_environ, &st->global_environ);
			start_time = st->start_time;
			if (socket_path == NULL)
				socket_path = "/tmp/tmux-preflight";
			format_set_probe_sessions((ssize_t)st->session_count);
			created_opts = 1;
		}
		for (i = 0; i < st->term_count; i++) {
			struct stg_term *t = &st->terms[i];

			if (t->saved_cell_link_uri != NULL)
				restart_staging_account_link(st, t,
				    t->saved_cell_link_id,
				    t->saved_cell_link_uri);
		}
		for (i = 0; i < st->osc66_count; i++) {
			const struct stg_osc66_block *b = &st->osc66_blocks[i];

			if (b->style_link_uri != NULL &&
			    u32_idx_find(&term_map, b->term_id, &idx))
				restart_staging_account_link(st,
				    &st->terms[idx], b->style_link_id,
				    b->style_link_uri);
		}
		/*
		 * Count ONLY the effective per-pane pane-scrollbars-style
		 * materialized by restart_staging_publish().
		 */
		for (i = 0; i < st->window_count; i++) {
			const struct stg_window	*sw = &st->windows[i];
			struct options		*w_oo;

			w_oo = options_create(global_w_options);
			apply_stg_options(w_oo, &sw->options);
			for (j = 0; j < sw->pane_order_count; j++) {
				struct options		*p_oo;
				const struct stg_pane	*sp;
				const char		*sval;

				if (!u32_idx_find(&pane_map, sw->pane_order[j],
				    &idx))
					continue;
				sp = &st->panes[idx];
				p_oo = options_create(w_oo);
				apply_stg_options(p_oo, &sp->options);
				sval = options_get_string(p_oo,
				    "pane-scrollbars-style");
				probe_style_value(sval, &style_links);
				options_free(p_oo);
			}
			options_free(w_oo);
		}
		if (created_opts) {
			options_free(global_options);
			options_free(global_s_options);
			options_free(global_w_options);
			environ_free(global_environ);
			global_options = saved_go;
			global_s_options = saved_gso;
			global_w_options = saved_gwo;
			global_environ = saved_ge;
			start_time = saved_st;
			socket_path = saved_sp;
			format_set_probe_sessions(-1);
		}
		if (st->replay_link_demand + style_links.count > 5000) {
			uint64_t demand = st->replay_link_demand +
			    style_links.count;

			str_set_free(&style_links);
			xasprintf(cause, "checkpoint hyperlink replay demand "
			    "(%llu) exceeds 5000 compatibility limit",
			    (unsigned long long)demand);
			goto out;
		}
		str_set_free(&style_links);
	}

	rc = 0;

out:
	free(snames);
	free(win_linked);
	free(term_refs);
	free(win_pane_counts);
	u32_idx_free(&sess_map);
	u32_idx_free(&win_map);
	u32_idx_free(&term_map);
	u32_idx_free(&pane_map);
	u32_idx_free(&fd_term_map);
	u32_idx_free(&fd_num_map);
#ifdef ENABLE_IMAGES
	u32_idx_free(&img_map);
#endif
	return (rc);
}

static struct stg_pane *
find_stg_pane(struct restart_staging *st, u_int pane_id)
{
	size_t	i;

	for (i = 0; i < st->pane_count; i++) {
		if (st->panes[i].pane_id == pane_id)
			return (&st->panes[i]);
	}
	return (NULL);
}

struct stg_sess_order {
	const struct stg_session	*ss;
	struct session			*s;
};

static int
stg_sess_order_cmp(const void *a, const void *b)
{
	const struct stg_sess_order	*sa = a;
	const struct stg_sess_order	*sb = b;
	int				 c;

	c = strcmp(sa->ss->group_name, sb->ss->group_name);
	if (c != 0)
		return (c);
	if (sa->ss->group_order < sb->ss->group_order)
		return (-1);
	if (sa->ss->group_order > sb->ss->group_order)
		return (1);
	return (sa->ss->id < sb->ss->id ? -1 : sa->ss->id > sb->ss->id);
}

static void
restore_hook_monitors(const struct restart_staging *st)
{
	size_t	i;

	for (i = 0; i < st->custom_hook_count; i++) {
		if (st->custom_hooks[i] != NULL && st->custom_hooks[i][0] == '@')
			hooks_add_event(st->custom_hooks[i]);
	}
	for (i = 0; i < st->hook_monitor_count; i++) {
		const struct stg_hook_monitor	*hm = &st->hook_monitors[i];
		struct options			*oo = NULL;
		struct session			*s = NULL;
		struct window			*w = NULL;
		struct window_pane		*wp = NULL;
		struct cmd_find_state		 fs;

		cmd_find_clear_state(&fs, 0);
		switch (hm->scope) {
		case RESTART_HOOK_SCOPE_GLOBAL:
			oo = global_options;
			break;
		case RESTART_HOOK_SCOPE_GLOBAL_S:
			oo = global_s_options;
			break;
		case RESTART_HOOK_SCOPE_GLOBAL_W:
			oo = global_w_options;
			break;
		case RESTART_HOOK_SCOPE_SESSION:
			s = session_find_by_id(hm->owner_id);
			if (s != NULL) {
				oo = s->options;
				cmd_find_from_session(&fs, s, 0);
			}
			break;
		case RESTART_HOOK_SCOPE_WINDOW:
			w = window_find_by_id(hm->owner_id);
			if (w != NULL) {
				oo = w->options;
				cmd_find_from_window(&fs, w, 0);
			}
			break;
		case RESTART_HOOK_SCOPE_PANE:
			wp = window_pane_find_by_id(hm->owner_id);
			if (wp != NULL) {
				oo = wp->options;
				cmd_find_from_pane(&fs, wp, 0);
			}
			break;
		}
		if (oo == NULL)
			continue;
		/*
		 * Window/pane monitors created by tmux are always bound to a
		 * session. An unbound window/pane record can only come from an
		 * older writer (e.g. 6697aefd) exporting a permanently dormant
		 * monitor whose bound session was already destroyed; skip it
		 * rather than reviving it with s=NULL on another session.
		 */
		if ((hm->scope == RESTART_HOOK_SCOPE_WINDOW ||
		    hm->scope == RESTART_HOOK_SCOPE_PANE) &&
		    !hm->has_target_session)
			continue;
		if (s == NULL && hm->has_target_session)
			s = session_find_by_id(hm->target_session_id);
		if (s != NULL && fs.s == NULL)
			fs.s = s;
		hooks_monitor_add(NULL, oo, hm->name,
		    (enum monitor_type)hm->type, hm->id, hm->format, hm->flags,
		    &fs, s);
	}
}

int
restart_staging_publish(struct restart_staging *st,
    struct restart_activation *act, char **cause)
{
	const struct restart_transport_ops	*tr = restart_exec_get_ops();
	const struct pane_runtime_ops		*rt = pane_runtime_get_ops();
	size_t					 i, j, grouped_count = 0;
	int					 k;
	u_int					 max_ap = 0, next_ap;
	struct window				*w, *w1;
	struct window_pane			*wp, *wp1;
	struct stg_sess_order			*grouped = NULL;

	if (!RB_EMPTY(&sessions) || !RB_EMPTY(&windows) ||
	    !RB_EMPTY(&all_window_panes)) {
		xasprintf(cause, "restart restore requires an empty server");
		return (-1);
	}

	/*
	 * Pre-claim all inherited PTY FDs BEFORE mutating any global server
	 * tables so publish never partially mutates globals on FD claim failure.
	 */
	for (i = 0; i < st->term_count; i++) {
		struct stg_term	*t = &st->terms[i];

		t->claimed_fd = -1;
		t->restored_wp = NULL;
		if (!t->is_live)
			continue;
		if (tr->claim_fd(act, t->term_id, t->pid, &t->claimed_fd) != 0) {
			xasprintf(cause,
			    "failed to claim fd for term %u (pid %lld)",
			    t->term_id, (long long)t->pid);
			return (-1);
		}
	}

	/* 1. Globals: instance ID, options + derived caches, clean environ. */
	server_restart_set_instance_id(st->instance_id);
	start_time = st->start_time;
	apply_stg_options(global_options, &st->global_options);
	apply_stg_options(global_s_options, &st->global_s_options);
	apply_stg_options(global_w_options, &st->global_w_options);
	utf8_update_width_cache();
	utf8_set_variation_selector_always_wide(options_get_number(
	    global_options, "variation-selector-always-wide"));
	input_set_buffer_size(options_get_number(global_options,
	    "input-buffer-size"));

	environ_free(global_environ);
	global_environ = environ_create();
	apply_stg_environ(global_environ, &st->global_environ);

	if (st->acl_count != 0) {
		server_acl_clear();
		for (i = 0; i < st->acl_count; i++)
			server_acl_restore_entry(st->acl_entries[i].id,
			    st->acl_entries[i].flags);
	}

	for (i = 0; i < st->wait_channel_count; i++) {
		cmd_wait_for_restore_state(st->wait_channels[i].name,
		    st->wait_channels[i].locked, st->wait_channels[i].woken);
	}

	paste_restore_state(st->paste_next_index, st->paste_next_order);
	for (i = 0; i < st->paste_count; i++) {
		struct stg_paste_buf	*pb = &st->paste_bufs[i];
		u_char			*data = pb->data;

		pb->data = NULL; /* Ownership transferred to paste tree. */
		paste_restore_buffer(pb->name, data, pb->size, pb->automatic,
		    pb->order, pb->created);
	}

	if (st->has_keys) {
		key_bindings_clear_active();
		for (i = 0; i < st->key_table_count; i++) {
			const struct stg_key_table *kt = &st->key_tables[i];

			for (j = 0; j < kt->count; j++) {
				const struct stg_key_binding *kb =
				    &kt->bindings[j];
				struct cmd_parse_result *pr;

				pr = cmd_parse_from_string(kb->cmd_str, NULL);
				if (pr->status == CMD_PARSE_SUCCESS) {
					key_bindings_add(kt->name,
					    (key_code)kb->key, kb->note,
					    kb->repeat, pr->cmdlist);
				} else {
					log_debug("%s: key binding '%s': %s",
					    __func__, kb->cmd_str,
					    pr->error != NULL ? pr->error : "");
					free(pr->error);
				}
			}
		}
	}

	/* 2. Windows, Panes, and Terminals. */
	for (i = 0; i < st->window_count; i++) {
		const struct stg_window	*sw = &st->windows[i];

		w = window_create_restored(sw->id, sw->sx, sw->sy,
		    sw->xpixel, sw->ypixel);
		free(w->name);
		w->name = xstrdup(sw->name);
		w->name_time = sw->name_time;
		w->activity_time = sw->activity_time;
		w->creation_time = sw->creation_time;
		w->manual_sx = sw->manual_sx;
		w->manual_sy = sw->manual_sy;
		w->lastlayout = sw->lastlayout;
		free(w->old_layout);
		w->old_layout = sw->old_layout != NULL ?
		    xstrdup(sw->old_layout) : NULL;
		w->flags = sw->flags;
		apply_stg_options(w->options, &sw->options);
		w->sb = options_get_number(w->options, "pane-scrollbars");
		w->sb_pos = options_get_number(w->options,
		    "pane-scrollbars-position");
		window_set_fill_cells(w);

		/* Create panes in exact preserved w->panes order. */
		for (j = 0; j < sw->pane_order_count; j++) {
			struct stg_pane	*sp;
			struct stg_term	*t;
			struct screen	*s;

			sp = find_stg_pane(st, sw->pane_order[j]);
			if (sp == NULL)
				continue;
			t = restart_staging_find_term(st, sp->term_id);
			if (t == NULL)
				continue;

			wp = window_pane_create_restored(w, sp->pane_id,
			    sp->sx, sp->sy, t->primary_grid->hlimit);
			TAILQ_INSERT_TAIL(&w->panes, wp, entry);

			wp->active_point = sp->active_point;
			if (sp->active_point > max_ap)
				max_ap = sp->active_point;
			wp->xoff = sp->xoff;
			wp->yoff = sp->yoff;
			wp->flags = sp->flags | PANE_REDRAW | PANE_STYLECHANGED;
			apply_stg_options(wp->options, &sp->options);
			colour_palette_from_option(&wp->palette, wp->options);
			if (sp->border_gc_set) {
				wp->border_gc_set = 1;
				wp->border_gc = sp->border_gc;
			}
			if (sp->active_border_gc_set) {
				wp->active_border_gc_set = 1;
				wp->active_border_gc = sp->active_border_gc;
			}
			wp->control_bg = sp->control_bg;
			wp->control_fg = sp->control_fg;
			free(wp->searchstr);
			wp->searchstr = sp->searchstr != NULL ?
			    xstrdup(sp->searchstr) : NULL;
			wp->searchregex = sp->searchregex;

			/* Populate terminal state. */
			wp->pid = t->pid;
			strlcpy(wp->tty, t->tty, sizeof wp->tty);
			wp->argc = t->argc;
			if (t->argc != 0) {
				wp->argv = xcalloc((size_t)t->argc,
				    sizeof *wp->argv);
				for (k = 0; k < t->argc; k++)
					wp->argv[k] = xstrdup(t->argv[k]);
			}
			wp->shell = t->shell != NULL ? xstrdup(t->shell) : NULL;
			wp->cwd = t->cwd != NULL ? xstrdup(t->cwd) : NULL;
			wp->status = t->status;
			wp->dead_time = t->dead_time;
			wp->output_generation = t->output_generation;
			wp->last_output_time = t->last_output_time;
			wp->last_prompt_time = t->last_prompt_time;
			wp->cmd_start_time = t->cmd_start_time;
			wp->cmd_end_time = t->cmd_end_time;
			wp->cmd_status = t->cmd_status;
			wp->cmd_line = t->cmd_line != NULL ?
			    xstrdup(t->cmd_line) : NULL;
			wp->last_theme = (enum client_theme)t->last_theme;

			wp->palette.fg = t->pal_fg;
			wp->palette.bg = t->pal_bg;
			if (t->has_palette) {
				for (k = 0; k < 256; k++)
					colour_palette_set(&wp->palette, k,
					    t->pal_entries[k]);
			}

			/* Transfer restored grids & hyperlinks into wp->base. */
			s = &wp->base;
			grid_destroy(s->grid);
			s->grid = t->primary_grid;
			t->primary_grid = NULL;
			if (t->alt_grid != NULL) {
				s->saved_grid = t->alt_grid;
				t->alt_grid = NULL;
			}
			if (t->hyperlinks != NULL) {
				if (s->hyperlinks != NULL)
					hyperlinks_free(s->hyperlinks);
				s->hyperlinks = t->hyperlinks;
				t->hyperlinks = NULL;
			}

			free(s->title);
			s->title = xstrdup(t->title != NULL ? t->title : "");
			free(s->path);
			s->path = t->path != NULL ? xstrdup(t->path) : NULL;
			screen_titles_restore(s, t->titles, t->title_count);

			s->cx = t->cx;
			s->cy = t->cy;
			s->cstyle = (enum screen_cursor_style)t->cstyle;
			s->default_cstyle =
			    (enum screen_cursor_style)t->default_cstyle;
			s->ccolour = t->ccolour;
			s->default_ccolour = t->default_ccolour;
			s->rupper = t->rupper;
			s->rlower = t->rlower;
			s->mode = t->mode;
			if (s->mode & MODE_SYNC)
				screen_write_start_sync(wp);
			s->default_mode = t->default_mode;
			s->saved_cx = t->saved_cx;
			s->saved_cy = t->saved_cy;
			s->saved_cell = t->saved_cell;
			if (t->saved_cell_link_uri != NULL) {
				if (s->hyperlinks == NULL)
					s->hyperlinks = hyperlinks_init();
				s->saved_cell.link = hyperlinks_put(
				    s->hyperlinks, t->saved_cell_link_uri,
				    t->saved_cell_link_id != NULL ?
				    t->saved_cell_link_id : "");
			}
			s->saved_flags = t->saved_flags;
			s->progress_bar.state =
			    (enum progress_bar_state)t->pb_state;
			s->progress_bar.progress = t->pb_progress;

			if (t->tabs != NULL &&
			    t->tabs_bytes == (size_t)bitstr_size(s->grid->sx)) {
				free(s->tabs);
				s->tabs = xmalloc(t->tabs_bytes);
				memcpy(s->tabs, t->tabs, t->tabs_bytes);
			} else
				screen_reset_tabs(s);

			/*
			 * Initialize parser for ALL panes (live, dead, empty)
			 * so capture-pane -P and post-restore input never hit
			 * a NULL ictx.
			 */
			wp->ictx = input_init(wp, &wp->palette);
			if (t->input_blob != NULL &&
			    input_checkpoint_decode(wp->ictx,
			    t->input_blob, t->input_blob_len, NULL,
			    cause) != 0)
				return (-1);

			/* Attach pre-claimed inherited PTY fd for live terminals. */
			t->restored_wp = wp;
			if (t->is_live) {
				wp->fd = t->claimed_fd;
				t->claimed_fd = -1;
			}
		}

		/* Restore window z_index, last_panes, active, modal, zoom. */
		for (j = 0; j < sw->z_index_count; j++) {
			wp = window_pane_find_by_id(sw->z_index[j]);
			if (wp != NULL && wp->window == w)
				TAILQ_INSERT_TAIL(&w->z_index, wp, zentry);
		}
		TAILQ_FOREACH(wp, &w->panes, entry) {
			struct window_pane	*z;
			int			 seen = 0;

			TAILQ_FOREACH(z, &w->z_index, zentry) {
				if (z == wp) {
					seen = 1;
					break;
				}
			}
			if (!seen)
				TAILQ_INSERT_TAIL(&w->z_index, wp, zentry);
		}
		for (j = sw->last_panes_count; j > 0; j--) {
			wp = window_pane_find_by_id(sw->last_panes[j - 1]);
			if (wp != NULL && wp->window == w)
				window_pane_stack_push(&w->last_panes, wp);
		}
		if (sw->has_active)
			w->active = window_pane_find_by_id(sw->active_pane_id);
		if (w->active == NULL)
			w->active = TAILQ_FIRST(&w->panes);
		if (sw->has_modal)
			w->modal = window_pane_find_by_id(sw->modal_pane_id);
		if (sw->has_modal_last)
			w->modal_last = window_pane_find_by_id(
			    sw->modal_last_id);
		if (sw->has_was_zoomed)
			w->was_zoomed = window_pane_find_by_id(
			    sw->was_zoomed_id);

		if (sw->layout_root != NULL)
			w->layout_root = build_layout_tree(sw->layout_root,
			    NULL, 0);
		if (sw->saved_layout_root != NULL)
			w->saved_layout_root = build_layout_tree(
			    sw->saved_layout_root, NULL, 1);
		redraw_invalidate_scene(w);
	}

	/* 3. Apply ancillary OSC 66, images (+ Kitty maps), and OSC 7501. */
	restart_apply_osc66(st);
	restart_apply_images(st);
	restart_apply_program_status(st);

	/* 4. Sessions, winlinks, session groups (ordered), curw, lastw. */
	if (st->session_count != 0)
		grouped = xcalloc(st->session_count, sizeof *grouped);
	for (i = 0; i < st->session_count; i++) {
		struct stg_session		*ss = &st->sessions[i];
		struct session			*s;
		struct options			*oo;
		struct environ			*env;
		struct winlink			*wl;

		oo = options_create(global_s_options);
		apply_stg_options(oo, &ss->options);
		env = environ_create();
		apply_stg_environ(env, &ss->env);

		s = session_create(NULL, ss->name,
		    ss->cwd != NULL ? ss->cwd : "/", env, oo,
		    ss->has_tio ? &ss->tio : NULL);
		s->id = ss->id;
		s->creation_time = ss->creation_time;
		s->last_attached_time = ss->last_attached_time;
		s->activity_time = ss->activity_time;
		s->last_activity_time = ss->last_activity_time;
		s->flags = ss->flags;
		status_update_cache(s);

		for (j = 0; j < ss->winlink_count; j++) {
			w = window_find_by_id(ss->winlinks[j].window_id);
			if (w == NULL)
				continue;
			wl = winlink_add(&s->windows, ss->winlinks[j].idx);
			if (wl != NULL) {
				wl->session = s;
				winlink_set_window(wl, w);
				wl->flags = ss->winlinks[j].flags;
			}
		}

		if (ss->curw_idx >= 0)
			s->curw = winlink_find_by_index(&s->windows,
			    ss->curw_idx);
		if (s->curw == NULL)
			s->curw = RB_MIN(winlinks, &s->windows);

		for (j = ss->lastw_count; j > 0; j--) {
			wl = winlink_find_by_index(&s->windows,
			    ss->lastw_idxs[j - 1]);
			if (wl != NULL)
				winlink_stack_push(&s->lastw, wl);
		}

		if (ss->group_name != NULL) {
			grouped[grouped_count].ss = ss;
			grouped[grouped_count].s = s;
			grouped_count++;
		}
	}
	if (grouped_count != 0) {
		qsort(grouped, grouped_count, sizeof *grouped,
		    stg_sess_order_cmp);
		for (i = 0; i < grouped_count; i++) {
			struct session_group	*sg;

			sg = session_group_find(grouped[i].ss->group_name);
			if (sg == NULL)
				sg = session_group_new(
				    grouped[i].ss->group_name);
			session_group_restore_add(sg, grouped[i].s);
		}
	}
	free(grouped);

	/* 5. Restore ID allocators, active_point counter, marked pane, hooks. */
	next_session_id = st->next_session_id;
	window_set_next_ids(st->next_window_id, st->next_window_pane_id);
	next_ap = st->next_active_point;
	if (next_ap <= max_ap)
		next_ap = max_ap + 1;
	window_set_next_active_point(next_ap);

	if (st->has_marked) {
		struct session		*ms;
		struct winlink		*mwl;
		struct window_pane	*mwp;

		ms = session_find_by_id(st->marked_session_id);
		mwl = ms != NULL ? winlink_find_by_index(&ms->windows,
		    st->marked_winlink_idx) : NULL;
		mwp = window_pane_find_by_id(st->marked_pane_id);
		if (ms != NULL && mwl != NULL && mwp != NULL)
			server_set_marked(ms, mwl, mwp);
	}

	hooks_build_events();
	restore_hook_monitors(st);

	/*
	 * Materialize per-pane scrollbar styles AFTER sessions are restored so
	 * format conditions like #{server_sessions} see the live server state
	 * identically to encode and preflight validation.
	 */
	RB_FOREACH(w, windows, &windows) {
		TAILQ_FOREACH(wp, &w->panes, entry)
			style_set_scrollbar_style_from_option(
			    &wp->scrollbar_style, wp->options);
	}

	/* 6. Attach new binary's Thread Orchestrator and replay PDIO. */
	for (i = 0; i < st->term_count; i++) {
		struct stg_term	*t = &st->terms[i];

		if (!t->is_live)
			continue;
		wp = t->restored_wp;
		if (wp == NULL)
			continue;
		if (rt->attach_restored_pane(wp, &t->pending_io, cause) != 0)
			return (-1);
	}

	/* Sweep any panes whose pending EOF already finished them. */
	RB_FOREACH_SAFE(w, windows, &windows, w1) {
		TAILQ_FOREACH_SAFE(wp, &w->panes, entry, wp1) {
			if ((wp->flags & PANE_EXITED) &&
			    window_pane_destroy_ready(wp))
				server_destroy_pane(wp, 1);
		}
	}

	/* 7. Reap any pane children that exited during the quiesce/exec gap. */
	server_child_sweep();
	return (0);
}
