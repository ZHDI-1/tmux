/* $OpenBSD: cmd-capture-pane.c,v 1.73 2026/11/23 07:39:01 nicm Exp $ */

/*
 * Copyright (c) 2009 Jonathan Alvarado <radobobo@users.sourceforge.net>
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

#include <stdlib.h>
#include <string.h>

#include "tmux.h"

/*
 * Write the entire contents of a pane to a buffer or stdout.
 */

static enum cmd_retval	cmd_capture_pane_exec(struct cmd *, struct cmdq_item *);

static char	*cmd_capture_pane_append(char *, size_t *, size_t *, const char *,
		     size_t);
static char	*cmd_capture_pane_pending(struct args *, struct window_pane *,
		     size_t *);
static char	*cmd_capture_pane_hyperlinks(const struct grid_line *,
		     struct screen *, u_int *, u_int *, u_int, size_t *);

const struct cmd_entry cmd_capture_pane_entry = {
	.name = "capture-pane",
	.description = "Capture pane content.",
	.alias = "capturep",

	.args = { "ab:CeE:FHIJLMNpPqRS:Tt:", 0, 0, NULL },
	.usage = "[-aCeFHIJLMNpPqRT] " CMD_BUFFER_USAGE " [-E end-line] "
		 "[-S start-line] " CMD_TARGET_PANE_USAGE,

	.target = { 't', CMD_FIND_PANE, 0 },

	.flags = CMD_AFTERHOOK,
	.exec = cmd_capture_pane_exec
};

const struct cmd_entry cmd_clear_history_entry = {
	.name = "clear-history",
	.description = "Clear a pane's history.",
	.alias = "clearhist",

	.args = { "Ht:", 0, 0, NULL },
	.usage = "[-H] " CMD_TARGET_PANE_USAGE,

	.target = { 't', CMD_FIND_PANE, 0 },

	.flags = CMD_AFTERHOOK,
	.exec = cmd_capture_pane_exec
};

static char *
cmd_capture_pane_append(char *buf, size_t *len, size_t *capacity,
			const char *line, size_t linelen)
{
	size_t need, space;

	if (*len == SIZE_MAX || linelen > SIZE_MAX - *len - 1)
		fatalx("capture buffer too large");
	need = *len + linelen + 1;
	if (need > *capacity) {
		space = *capacity < 256 ? 256 : *capacity;
		while (space < need) {
			if (space > SIZE_MAX / 2) {
				space = need;
				break;
			}
			space *= 2;
		}
		buf = xrealloc(buf, space);
		*capacity = space;
	}
	if (linelen != 0)
		memcpy(buf + *len, line, linelen);
	*len += linelen;
	return (buf);
}

static char *
cmd_capture_pane_cell(struct screen *s, const struct grid_line *gl,
    u_int xx, u_int yy)
{
	struct hyperlinks *hl = s->hyperlinks;
	struct grid_cell gc;
	char *line, *data, *link, *linkid, *f, *b, *u;
	char			 c[UTF8_SIZE + 1];
	char			*uri = NULL, *iid = NULL;
	u_int			 flags;

	grid_line_get_cell(gl, xx, &gc);

	memcpy(c, gc.data.data, gc.data.size);
	c[gc.data.size] = '\0';
	utf8_stravis(&data, c, VIS_OCTAL|VIS_CSTYLE|VIS_TAB|VIS_NL);

	if (gc.link != 0 && hyperlinks_copy_str(hl, gc.link, &uri, &iid, NULL)) {
		xasprintf(&link, "%s", uri != NULL ? uri : "NONE");
		if (iid != NULL && *iid != '\0')
			xasprintf(&linkid, "%s", iid);
		else
			xasprintf(&linkid, "NONE");
		free(uri);
		free(iid);
	} else {
		xasprintf(&link, "NONE");
		xasprintf(&linkid, "NONE");
	}

	flags = gc.flags;
	if (gc.fg & COLOUR_FLAG_256)
		flags |= GRID_FLAG_FG256;
	if (gc.bg & COLOUR_FLAG_256)
		flags |= GRID_FLAG_BG256;

	xasprintf(&f, "%s[%x]", colour_tostring(gc.fg), gc.fg);
	xasprintf(&b, "%s[%x]", colour_tostring(gc.bg), gc.bg);
	xasprintf(&u, "%s[%x]", colour_tostring(gc.us), gc.us);

	xasprintf(&line, "\t\tC %u,%u data=(%u,%u,%s) flags=%s[%x] "
	    "attr=%s[%x] fg=%s bg=%s us=%s link=%s linkid=%s\n",
	    yy, xx, gc.data.width, gc.data.size, data,
	    grid_cell_flags_string(flags), flags,
	    grid_cell_attr_string(gc.attr), gc.attr, f, b, u, link, linkid);

	free(f);
	free(b);
	free(u);
	free(link);
	free(linkid);
	free(data);
	return (line);
}

static char *
cmd_capture_pane_grid(struct screen *s, size_t *len, const int *cancel_ptr,
    int *cancelled_out)
{
	size_t capacity = 1;
	struct grid		*gd = s->grid;
	const struct grid_line	*gl;
	struct grid_row_cursor	 reader = { 0 };
	const struct osc133_data	*od;
	char			*buf = xstrdup(""), *line;
	char			 p[11];
	u_int			 yy, xx, total = gd->hsize + gd->sy;

	xasprintf(&line, "G %ux%u (%u/%u)\n", gd->sx, gd->sy, gd->hsize,
	    gd->hlimit);
	buf = cmd_capture_pane_append(buf, len, &capacity, line, strlen(line));
	free(line);

	for (yy = 0; yy < total; yy++) {
		if (cancel_ptr != NULL && (yy & 255) == 0 &&
		    __atomic_load_n(cancel_ptr, __ATOMIC_ACQUIRE)) {
			if (cancelled_out != NULL)
				*cancelled_out = 1;
			free(buf);
			*len = 0;
			return (NULL);
		}
		gl = grid_read_line(gd, &reader, yy);
		if (yy < gd->hsize)
			snprintf(p, sizeof p, "-");
		else
			snprintf(p, sizeof p, "%u", yy - gd->hsize);
		od = &gl->osc133_data;
		if (gl->flags & GRID_LINE_OSC133_FLAGS) {
			xasprintf(&line, "\tL %u (%s) flags=%s[%x] "
			    "%u/%u osc133=%u,%u,%u,%u,%u\n", yy, p,
			    grid_line_flags_string(gl->flags), gl->flags,
			    gl->cellused, gl->cellsize, od->prompt_col,
			    od->cmd_col, od->out_start_col,
			    od->out_end_col, od->exit_status);
		} else {
			xasprintf(&line, "\tL %u (%s) flags=%s[%x] "
			    "%u/%u\n", yy, p,
			    grid_line_flags_string(gl->flags), gl->flags,
			    gl->cellused, gl->cellsize);
		}
		buf = cmd_capture_pane_append(buf, len, &capacity, line, strlen(line));
		free(line);

		for (xx = 0; xx < gd->sx; xx++) {
			line = cmd_capture_pane_cell(s, gl, xx, yy);
			buf = cmd_capture_pane_append(buf, len, &capacity, line,
			    strlen(line));
			free(line);
		}
	}
	return (buf);
}

static char *
cmd_capture_pane_pending(struct args *args, struct window_pane *wp,
    size_t *len)
{
	size_t		 capacity = 1;
	struct evbuffer	*pending;
	char		*buf, tmp[5];
	u_char		*copied = NULL;
	const u_char	*line;
	size_t		 linelen = 0, i;

	if (pane_actor_copy_pending(wp, &copied, &linelen)) {
		line = copied;
	} else {
		if (wp->ictx == NULL)
			return (xstrdup(""));
		pending = input_pending(wp->ictx);
		if (pending == NULL)
			return (xstrdup(""));
		line = EVBUFFER_DATA(pending);
		linelen = EVBUFFER_LENGTH(pending);
	}

	buf = xstrdup("");
	if (args_has(args, 'C')) {
		for (i = 0; i < linelen; i++) {
			if (line[i] >= ' ' && line[i] <= '~' && line[i] != '\\') {
				tmp[0] = line[i];
				tmp[1] = '\0';
			} else
				snprintf(tmp, sizeof tmp, "\\%03hho", line[i]);
			buf = cmd_capture_pane_append(buf, len, &capacity, tmp,
			    strlen(tmp));
		}
	} else if (linelen != 0)
		buf = cmd_capture_pane_append(buf, len, &capacity,
		    (const char *)line, linelen);
	free(copied);
	return (buf);
}

static char *
cmd_capture_pane_hyperlinks(const struct grid_line *gl, struct screen *s,
    u_int *links, u_int *nlinks, u_int maxlinks, size_t *len)
{
	size_t capacity = 1;
	struct grid_cell	 gc;
	char			*uri = NULL;
	char			*line = xstrdup("");
	u_int			 i, j;

	*len = 0;

	if (s->hyperlinks == NULL || (~gl->flags & GRID_LINE_HYPERLINK))
		return (line);

	for (i = 0; i < gl->cellused; i++) {
		grid_line_get_cell(gl, i, &gc);
		if (gc.link == 0)
			continue;
		for (j = 0; j < *nlinks; j++) {
			if (links[j] == gc.link)
				break;
		}
		if (j != *nlinks)
			continue;

		if (!hyperlinks_copy_str(s->hyperlinks, gc.link, &uri, NULL,
		    NULL))
			continue;

		if (*nlinks == maxlinks) {
			free(uri);
			break;
		}
		links[(*nlinks)++] = gc.link;

		if (*len != 0)
			line = cmd_capture_pane_append(line, len, &capacity, " ", 1);
		if (uri != NULL)
			line = cmd_capture_pane_append(line, len, &capacity, uri,
			    strlen(uri));
		free(uri);
		uri = NULL;
	}
	return (line);
}

static char *
cmd_capture_pane_format_history(struct screen *s, struct grid *gd, u_int top,
    u_int bottom, int join_lines, int number_lines, int flags, int show_flags,
    int show_time, int hyperlinks, size_t *len, const int *cancel_ptr,
    int *cancelled_out)
{
	size_t			 capacity = 0, linelen;
	const struct grid_line	*gl;
	struct grid_row_cursor	 reader = { 0 };
	struct grid_cell	*gc = NULL;
	u_int			*links = NULL, nlinks = 0, i, sx = gd->sx;
	char			*buf = NULL, *line, b[64], *cp;
	int			 n;

	if (hyperlinks)
		links = xreallocarray(NULL, gd->sx, sizeof *links);

	for (i = top; i <= bottom; i++) {
		if (cancel_ptr != NULL && ((i - top) & 255) == 0 &&
		    __atomic_load_n(cancel_ptr, __ATOMIC_ACQUIRE)) {
			if (cancelled_out != NULL)
				*cancelled_out = 1;
			free(links);
			free(buf);
			*len = 0;
			return (NULL);
		}
		gl = grid_read_line(gd, &reader, i);
		if (hyperlinks) {
			line = cmd_capture_pane_hyperlinks(gl, s, links,
			    &nlinks, sx, &linelen);
		} else {
			if (gd->sized_text != NULL) {
				line = grid_string_line_with_sized_text(gl,
				    text_sizing_line_at(gd, i), 0, sx, &gc,
				    flags, s);
			} else
				line = grid_string_line(gl, 0, sx, &gc, flags, s);
			linelen = strlen(line);
		}
		if (hyperlinks && linelen == 0) {
			free(line);
			continue;
		}

		if (number_lines) {
			if (i >= gd->hsize)
				n = i - gd->hsize;
			else
				n = (int)i - (int)gd->hsize;
			n = snprintf(b, sizeof b, "%d ", n);
			if (n >= 0)
				buf = cmd_capture_pane_append(buf, len,
				    &capacity, b, n);
		}
		if (show_time) {
			n = snprintf(b, sizeof b, "%llu ",
			    (unsigned long long)grid_line_time(gl));
			if (n >= 0)
				buf = cmd_capture_pane_append(buf, len,
				    &capacity, b, n);
		}
		if (show_flags) {
			cp = b;
			*cp = '\0';

			if (gl->flags & GRID_LINE_DEAD)
				*cp++ = 'D';
			if (gl->flags & GRID_LINE_HYPERLINK)
				*cp++ = 'H';
			if (gl->flags & GRID_LINE_START_OUTPUT)
				*cp++ = 'O';
			if (gl->flags & GRID_LINE_START_PROMPT)
				*cp++ = 'P';
			if (gl->flags & GRID_LINE_WRAPPED)
				*cp++ = 'W';
			if (gl->flags & GRID_LINE_EXTENDED)
				*cp++ = 'X';
			if (b == cp)
				*cp++ = '-';
			*cp++ = ' ';
			*cp = '\0';
			buf = cmd_capture_pane_append(buf, len, &capacity, b,
			    strlen(b));
		}
		buf = cmd_capture_pane_append(buf, len, &capacity, line,
		    linelen);

		if (!join_lines || !(gl->flags & GRID_LINE_WRAPPED))
			buf[(*len)++] = '\n';

		free(line);
	}
	free(links);
	if (buf == NULL)
		buf = xstrdup("");
	return (buf);
}

/* Execute large capture-pane formatting off-Main on an M-pool P4 worker. */
void
cmd_capture_pane_actor_run(struct pane_capture_job *job, const int *cancel_ptr)
{
	job->out_len = 0;
	if (job->dump_grid) {
		job->out_buf = cmd_capture_pane_grid(job->snap, &job->out_len,
		    cancel_ptr, &job->cancelled);
	} else {
		job->out_buf = cmd_capture_pane_format_history(job->snap,
		    job->snap->grid, job->top, job->bottom, job->join_lines,
		    job->number_lines, job->flags, job->show_flags,
		    job->show_time, job->hyperlinks, &job->out_len, cancel_ptr,
		    &job->cancelled);
	}
}

/* Complete an async capture-pane job on Main and resume its cmdq_item. */
void
cmd_capture_pane_actor_finish(struct pane_capture_job *job, int cancelled)
{
	struct cmdq_item	*item = job->item;
	struct client		*c = cmdq_get_client(item);
	char			*cause;

	if (!cancelled && !job->cancelled && job->out_buf != NULL) {
		if (job->print_stdout) {
			if (job->out_len > 0 &&
			    job->out_buf[job->out_len - 1] == '\n')
				job->out_len--;
			if (c != NULL && (~c->flags & CLIENT_DEAD) &&
			    file_can_print(c)) {
				file_print_buffer(c, job->out_buf,
				    job->out_len);
				file_print(c, "\n");
			} else if (c == NULL || (~c->flags & CLIENT_DEAD))
				cmdq_error(item, "can't write to client");
		} else {
			if (paste_set(job->out_buf, job->out_len, job->bufname,
			    &cause) != 0) {
				cmdq_error(item, "%s", cause);
				free(cause);
			} else {
				/* Paste buffer took ownership of out_buf. */
				job->out_buf = NULL;
			}
		}
	} else if (cancelled != 2 && (c == NULL || (~c->flags & CLIENT_DEAD))) {
		cmdq_error(item, "capture cancelled");
	}
	cmdq_continue(item);
	pane_actor_capture_job_free(job);
}

static enum cmd_retval
cmd_capture_pane_finish_buf(struct args *args, struct cmdq_item *item,
    char *buf, size_t len)
{
	struct client	*c = cmdq_get_client(item);
	const char	*bufname;
	char		*cause;

	if (args_has(args, 'p')) {
		if (len > 0 && buf[len - 1] == '\n')
			len--;
		if (!file_can_print(c)) {
			cmdq_error(item, "can't write to client");
			free(buf);
			return (CMD_RETURN_ERROR);
		}
		file_print_buffer(c, buf, len);
		file_print(c, "\n");
		free(buf);
	} else {
		bufname = NULL;
		if (args_has(args, 'b'))
			bufname = args_get(args, 'b');

		if (paste_set(buf, len, bufname, &cause) != 0) {
			cmdq_error(item, "%s", cause);
			free(cause);
			free(buf);
			return (CMD_RETURN_ERROR);
		}
	}
	return (CMD_RETURN_NORMAL);
}

static enum cmd_retval
cmd_capture_pane_exec(struct cmd *self, struct cmdq_item *item)
{
	struct args			*args = cmd_get_args(self);
	struct client			*c = cmdq_get_client(item);
	struct window_pane		*wp = cmdq_get_target(item)->wp;
	struct screen			*s, *snap = NULL;
	struct grid			*gd;
	struct window_mode_entry	*wme;
	struct pane_capture_job		*job;
	const char			*Sflag, *Eflag, *bufname;
	char				*buf, *causeS = NULL, *causeE = NULL;
	long long			 nS = 0, nE = 0;
	u_int				 top, bottom, tmp;
	size_t				 len = 0;
	int				 S_dash = 0, E_dash = 0;
	int				 join_lines, number_lines, flags = 0;
	int				 show_flags, show_time, hyperlinks;

	if (cmd_get_entry(self) == &cmd_clear_history_entry) {
		window_pane_reset_mode_all(wp);
		if (!pane_actor_clear_history(wp, args_has(args, 'H'))) {
			grid_clear_history(wp->base.grid);
			if (args_has(args, 'H'))
				screen_reset_hyperlinks(wp->screen);
		}
		server_redraw_window(wp->window);
		return (CMD_RETURN_NORMAL);
	}

	if (args_has(args, 'R')) {
		snap = pane_actor_capture_snapshot(wp, 1);
		s = snap != NULL ? snap : &wp->base;
		if (snap != NULL && s->grid->hsize + s->grid->sy >= 4096) {
			if (args_has(args, 'p') && !file_can_print(c)) {
				pane_actor_snapshot_free(snap);
				cmdq_error(item, "can't write to client");
				return (CMD_RETURN_ERROR);
			}
			job = xcalloc(1, sizeof *job);
			job->item = item;
			job->print_stdout = args_has(args, 'p');
			bufname = args_has(args, 'b') ? args_get(args, 'b') :
			    NULL;
			if (bufname != NULL)
				job->bufname = xstrdup(bufname);
			job->snap = snap;
			job->dump_grid = 1;
			if (pane_actor_submit_capture_job(job))
				return (CMD_RETURN_WAIT);
			job->snap = NULL;
			pane_actor_capture_job_free(job);
		}
		buf = cmd_capture_pane_grid(s, &len, NULL, NULL);
		pane_actor_snapshot_free(snap);
		return (cmd_capture_pane_finish_buf(args, item, buf, len));
	}

	if (args_has(args, 'P') && !args_has(args, 'H')) {
		buf = cmd_capture_pane_pending(args, wp, &len);
		if (buf == NULL)
			return (CMD_RETURN_ERROR);
		return (cmd_capture_pane_finish_buf(args, item, buf, len));
	}

	/*
	 * Expand -S and -E format bounds BEFORE selecting target screen.
	 */
	Sflag = args_get(args, 'S');
	if (Sflag != NULL && strcmp(Sflag, "-") == 0)
		S_dash = 1;
	else
		nS = args_strtonum_and_expand(args, 'S', INT_MIN, SHRT_MAX,
		    item, &causeS);

	Eflag = args_get(args, 'E');
	if (Eflag != NULL && strcmp(Eflag, "-") == 0)
		E_dash = 1;
	else
		nE = args_strtonum_and_expand(args, 'E', INT_MIN, SHRT_MAX,
		    item, &causeE);

	if (args_has(args, 'a')) {
		int had_alt = 0;

		snap = pane_actor_capture_alt_snapshot(wp, &had_alt);
		if (snap != NULL) {
			s = snap;
			gd = s->grid;
		} else if (had_alt == -1) {
			gd = wp->base.saved_grid;
			s = &wp->base;
		} else {
			gd = NULL;
			s = &wp->base;
		}
		if (gd == NULL) {
			free(causeS);
			free(causeE);
			if (!args_has(args, 'q')) {
				cmdq_error(item, "no alternate screen");
				return (CMD_RETURN_ERROR);
			}
			return (cmd_capture_pane_finish_buf(args, item,
			    xstrdup(""), 0));
		}
	} else if (args_has(args, 'M') &&
	    (wme = TAILQ_FIRST(&wp->modes)) != NULL &&
	    wme->mode->get_screen != NULL) {
		s = wme->mode->get_screen(wme);
		gd = s->grid;
	} else {
		int need_hist = S_dash || (causeS == NULL && nS < 0) ||
		    (causeE == NULL && nE < 0) || pane_actor_resize_pending(wp);

		snap = pane_actor_capture_snapshot(wp, need_hist);
		s = snap != NULL ? snap : &wp->base;
		gd = s->grid;
	}

	if (S_dash)
		top = 0;
	else {
		if (causeS != NULL) {
			top = gd->hsize;
			free(causeS);
		} else if (nS < 0 && (u_int)-nS > gd->hsize)
			top = 0;
		else
			top = gd->hsize + nS;
		if (top > gd->hsize + gd->sy - 1)
			top = gd->hsize + gd->sy - 1;
	}

	if (E_dash)
		bottom = gd->hsize + gd->sy - 1;
	else {
		if (causeE != NULL) {
			bottom = gd->hsize + gd->sy - 1;
			free(causeE);
		} else if (nE < 0 && (u_int)-nE > gd->hsize)
			bottom = 0;
		else
			bottom = gd->hsize + nE;
		if (bottom > gd->hsize + gd->sy - 1)
			bottom = gd->hsize + gd->sy - 1;
	}

	if (bottom < top) {
		tmp = bottom;
		bottom = top;
		top = tmp;
	}

	join_lines = args_has(args, 'J');
	if (args_has(args, 'e'))
		flags |= GRID_STRING_WITH_SEQUENCES;
	if (args_has(args, 'C'))
		flags |= GRID_STRING_ESCAPE_SEQUENCES;
	if (!join_lines && !args_has(args, 'T'))
		flags |= GRID_STRING_EMPTY_CELLS;
	if (!join_lines && !args_has(args, 'N'))
		flags |= GRID_STRING_TRIM_SPACES;
	number_lines = args_has(args, 'L');
	show_flags = args_has(args, 'F');
	show_time = args_has(args, 'I');
	hyperlinks = args_has(args, 'H');

	/* Offload large history serialization (>= 4096 rows) to M-pool P4. */
	if (snap != NULL && bottom - top + 1 >= 4096) {
		if (args_has(args, 'p') && !file_can_print(c)) {
			pane_actor_snapshot_free(snap);
			cmdq_error(item, "can't write to client");
			return (CMD_RETURN_ERROR);
		}
		job = xcalloc(1, sizeof *job);
		job->item = item;
		job->print_stdout = args_has(args, 'p');
		bufname = args_has(args, 'b') ? args_get(args, 'b') : NULL;
		if (bufname != NULL)
			job->bufname = xstrdup(bufname);
		job->snap = snap;
		job->dump_grid = 0;
		job->top = top;
		job->bottom = bottom;
		job->join_lines = join_lines;
		job->number_lines = number_lines;
		job->flags = flags;
		job->show_flags = show_flags;
		job->show_time = show_time;
		job->hyperlinks = hyperlinks;
		if (pane_actor_submit_capture_job(job))
			return (CMD_RETURN_WAIT);
		job->snap = NULL;
		pane_actor_capture_job_free(job);
	}

	buf = cmd_capture_pane_format_history(s, gd, top, bottom, join_lines,
	    number_lines, flags, show_flags, show_time, hyperlinks, &len,
	    NULL, NULL);
	pane_actor_snapshot_free(snap);
	return (cmd_capture_pane_finish_buf(args, item, buf, len));
}
