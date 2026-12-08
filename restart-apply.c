/* $OpenBSD$ */

/*
 * Firewall 5: Private staging validation, FD cross-check, and atomic
 * single-step publish into tmux globals.
 */

#include <sys/types.h>

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "pane-runtime.h"
#include "restart-exec.h"
#include "restart-staging.h"

/* Optional ancillary apply hooks implemented in Phase 2 (weak/no-op if empty). */
void	 restart_apply_osc66(struct restart_staging *);
void	 restart_apply_images(struct restart_staging *);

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

		if (en->value == NULL)
			environ_clear(env, en->name);
		else
			environ_set(env, en->name, en->flags, "%s", en->value);
	}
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
	size_t	 i, j, live_terms = 0;
	uint8_t	*win_linked = NULL;
	uint8_t	*fd_matched = NULL;

	if (!st->has_fdmn || !st->has_glob) {
		xasprintf(cause, "checkpoint missing required FDMN or GLOB");
		return (-1);
	}

	/* Check duplicate session IDs and names. */
	for (i = 0; i < st->session_count; i++) {
		for (j = i + 1; j < st->session_count; j++) {
			if (st->sessions[i].id == st->sessions[j].id ||
			    strcmp(st->sessions[i].name,
			    st->sessions[j].name) == 0) {
				xasprintf(cause, "duplicate session in ckpt");
				return (-1);
			}
		}
	}

	/* Check duplicate window IDs. */
	for (i = 0; i < st->window_count; i++) {
		for (j = i + 1; j < st->window_count; j++) {
			if (st->windows[i].id == st->windows[j].id) {
				xasprintf(cause, "duplicate window @%u",
				    st->windows[i].id);
				return (-1);
			}
		}
	}

	/* Check every winlink references an existing window; no orphan wins. */
	if (st->window_count != 0)
		win_linked = xcalloc(st->window_count, 1);
	for (i = 0; i < st->session_count; i++) {
		struct stg_session		*ss = &st->sessions[i];

		for (j = 0; j < ss->winlink_count; j++) {
			size_t	k;
			int	found = 0;

			for (k = 0; k < st->window_count; k++) {
				if (st->windows[k].id ==
				    ss->winlinks[j].window_id) {
					win_linked[k] = 1;
					found = 1;
					break;
				}
			}
			if (!found) {
				free(win_linked);
				xasprintf(cause,
				    "session %s references unknown window @%u",
				    ss->name, ss->winlinks[j].window_id);
				return (-1);
			}
		}
	}
	for (i = 0; i < st->window_count; i++) {
		if (!win_linked[i]) {
			free(win_linked);
			xasprintf(cause, "orphan window @%u in checkpoint",
			    st->windows[i].id);
			return (-1);
		}
	}
	free(win_linked);

	/* Check duplicate term IDs & count live LOCAL_PTY terms. */
	for (i = 0; i < st->term_count; i++) {
		for (j = i + 1; j < st->term_count; j++) {
			if (st->terms[i].term_id == st->terms[j].term_id) {
				xasprintf(cause, "duplicate term %u",
				    st->terms[i].term_id);
				return (-1);
			}
		}
		if (!validate_only && st->terms[i].primary_grid == NULL) {
			xasprintf(cause, "term %u missing primary GRID",
			    st->terms[i].term_id);
			return (-1);
		}
		if (!validate_only && st->terms[i].has_alt_screen &&
		    st->terms[i].alt_grid == NULL) {
			xasprintf(cause, "term %u missing alternate GRID",
			    st->terms[i].term_id);
			return (-1);
		}
		if (st->terms[i].backend_kind == RESTART_BACKEND_LOCAL_PTY &&
		    st->terms[i].is_live)
			live_terms++;
	}

	/* Check every pane references valid window + term, unique pane IDs. */
	for (i = 0; i < st->pane_count; i++) {
		for (j = i + 1; j < st->pane_count; j++) {
			if (st->panes[i].pane_id == st->panes[j].pane_id) {
				xasprintf(cause, "duplicate pane %%%u",
				    st->panes[i].pane_id);
				return (-1);
			}
		}
		if (restart_staging_find_window(st,
		    st->panes[i].window_id) == NULL) {
			xasprintf(cause, "pane %%%u references unknown @%u",
			    st->panes[i].pane_id, st->panes[i].window_id);
			return (-1);
		}
		if (restart_staging_find_term(st,
		    st->panes[i].term_id) == NULL) {
			xasprintf(cause, "pane %%%u references unknown term %u",
			    st->panes[i].pane_id, st->panes[i].term_id);
			return (-1);
		}
	}

	/* Verify exact 1:1 (term_id, pid) match between live TERMs and FDMN. */
	if (live_terms != st->fd_count) {
		xasprintf(cause,
		    "FDMN count (%zu) != live terminal count (%zu)",
		    st->fd_count, live_terms);
		return (-1);
	}
	if (st->fd_count != 0)
		fd_matched = xcalloc(st->fd_count, 1);
	for (i = 0; i < st->term_count; i++) {
		const struct stg_term	*t = &st->terms[i];
		int			 matched = 0;

		if (t->backend_kind != RESTART_BACKEND_LOCAL_PTY || !t->is_live)
			continue;
		for (j = 0; j < st->fd_count; j++) {
			if (!fd_matched[j] &&
			    st->fds[j].term_id == t->term_id &&
			    st->fds[j].pid == t->pid) {
				if (!validate_only &&
				    fcntl(st->fds[j].fd, F_GETFD) == -1) {
					free(fd_matched);
					xasprintf(cause,
					    "inherited fd %d for term %u "
					    "is not open", st->fds[j].fd,
					    t->term_id);
					return (-1);
				}
				fd_matched[j] = 1;
				matched = 1;
				break;
			}
		}
		if (!matched) {
			free(fd_matched);
			xasprintf(cause,
			    "live term %u (pid %lld) missing from FDMN",
			    t->term_id, (long long)t->pid);
			return (-1);
		}
	}
	free(fd_matched);

	/* Attach validated FD manifest to activation for claim_fd(). */
	if (!validate_only && act != NULL && st->fd_count != 0) {
		struct restart_fd_entry	*copy;

		copy = xcalloc(st->fd_count, sizeof *copy);
		memcpy(copy, st->fds, st->fd_count * sizeof *copy);
		restart_activation_set_fds(act, copy, st->fd_count);
	}
	return (0);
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

int
restart_staging_publish(struct restart_staging *st,
    struct restart_activation *act, char **cause)
{
	const struct restart_transport_ops	*tr = restart_exec_get_ops();
	const struct pane_runtime_ops		*rt = pane_runtime_get_ops();
	size_t					 i, j;
	int					 k;
	struct window				*w, *w1;
	struct window_pane			*wp, *wp1;

	if (!RB_EMPTY(&sessions) || !RB_EMPTY(&windows) ||
	    !RB_EMPTY(&all_window_panes)) {
		xasprintf(cause, "restart restore requires an empty server");
		return (-1);
	}

	/* 1. Globals: options, environ, ACLs, start_time, paste, keys. */
	start_time = st->start_time;
	apply_stg_options(global_options, &st->global_options);
	apply_stg_options(global_s_options, &st->global_s_options);
	apply_stg_options(global_w_options, &st->global_w_options);
	apply_stg_environ(global_environ, &st->global_environ);

	if (st->acl_count != 0) {
		server_acl_clear();
		for (i = 0; i < st->acl_count; i++)
			server_acl_restore_entry(st->acl_entries[i].id,
			    st->acl_entries[i].flags);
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
		key_bindings_clear_all();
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

		/* Create panes in exact preserved w->panes order. */
		for (j = 0; j < sw->pane_order_count; j++) {
			struct stg_pane	*sp;
			struct stg_term	*t;
			struct screen	*s;
			int		 fd = -1;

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
			wp->xoff = sp->xoff;
			wp->yoff = sp->yoff;
			wp->flags = sp->flags | PANE_REDRAW | PANE_STYLECHANGED;
			apply_stg_options(wp->options, &sp->options);
			style_set_scrollbar_style_from_option(
			    &wp->scrollbar_style, wp->options);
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
			s->default_mode = t->default_mode;
			s->saved_cx = t->saved_cx;
			s->saved_cy = t->saved_cy;
			s->saved_cell = t->saved_cell;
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

			/* Claim inherited PTY fd for live terminals. */
			if (t->is_live) {
				if (tr->claim_fd(act, t->term_id, t->pid,
				    &fd) != 0) {
					xasprintf(cause,
					    "failed to claim fd for %%%u",
					    wp->id);
					return (-1);
				}
				wp->fd = fd;
				wp->ictx = input_init(wp, &wp->palette);
				if (t->input_blob != NULL &&
				    input_checkpoint_decode(wp->ictx,
				    t->input_blob, t->input_blob_len,
				    cause) != 0)
					return (-1);
			}
		}

		/* Restore window z_index, last_panes, active, modal, zoom. */
		for (j = 0; j < sw->z_index_count; j++) {
			wp = window_pane_find_by_id(sw->z_index[j]);
			if (wp != NULL && wp->window == w)
				TAILQ_INSERT_TAIL(&w->z_index, wp, zentry);
		}
		/* Safety: ensure any pane missing from z_index is linked. */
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

	/* 3. Apply ancillary OSC 66 and images onto restored grids. */
	restart_apply_osc66(st);
	restart_apply_images(st);

	/* 4. Sessions, winlinks, session groups, curw, lastw. */
	for (i = 0; i < st->session_count; i++) {
		struct stg_session		*ss = &st->sessions[i];
		struct session			*s;
		struct session_group		*sg;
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
			sg = session_group_find(ss->group_name);
			if (sg == NULL)
				sg = session_group_new(ss->group_name);
			session_group_restore_add(sg, s);
		}
	}

	/* 5. Restore ID allocators, marked pane, and hooks. */
	next_session_id = st->next_session_id;
	window_set_next_ids(st->next_window_id, st->next_window_pane_id);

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

	/* 6. Attach new binary's Thread Orchestrator and replay PDIO. */
	for (i = 0; i < st->term_count; i++) {
		struct stg_term	*t = &st->terms[i];

		if (!t->is_live)
			continue;
		wp = window_pane_find_by_id(t->term_id);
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
