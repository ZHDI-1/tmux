/* $OpenBSD: tty-draw.c,v 1.19 2026/10/13 22:44:53 nicm Exp $ */

/*
 * Copyright (c) 2026 Nicholas Marriott <nicholas.marriott@gmail.com>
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

#include <string.h>

#include "tmux.h"

/* Current state when drawing line. */
enum tty_draw_line_state {
	TTY_DRAW_LINE_FIRST,
	TTY_DRAW_LINE_FLUSH,
	TTY_DRAW_LINE_NEW1,
	TTY_DRAW_LINE_NEW2,
	TTY_DRAW_LINE_EMPTY,
	TTY_DRAW_LINE_SAME,
	TTY_DRAW_LINE_DONE
};
static const char* tty_draw_line_states[] = {
	"FIRST",
	"FLUSH",
	"NEW1",
	"NEW2",
	"EMPTY",
	"SAME",
	"DONE"
};

/* Clear part of the line. */
static void
tty_draw_line_clear(struct tty *tty, u_int px, u_int py, u_int nx,
    const struct grid_cell *defaults, u_int bg, int wrapped)
{
	/* Nothing to clear. */
	if (nx == 0)
		return;

	/* If genuine BCE is available, can try escape sequences. */
	if (!wrapped &&
	    nx >= 10 &&
	    !tty_fake_bce(tty, defaults, bg)) {
		/* Off the end of the line, use EL if available. */
		if (px + nx >= tty->sx && tty_term_has(tty->term, TTYC_EL)) {
			tty_cursor(tty, px, py);
			tty_putcode(tty, TTYC_EL);
			return;
		}

		/* At the start of the line. Use EL1. */
		if (px == 0 && tty_term_has(tty->term, TTYC_EL1)) {
			tty_cursor(tty, px + nx - 1, py);
			tty_putcode(tty, TTYC_EL1);
			return;
		}

		/* Section of line. Use ECH if possible. */
		if (tty_term_has(tty->term, TTYC_ECH)) {
			tty_cursor(tty, px, py);
			tty_putcode_i(tty, TTYC_ECH, nx);
			return;
		}
	}

	/* Couldn't use an escape sequence, use spaces. */
	if (px != 0 || !wrapped)
		tty_cursor(tty, px, py);
	if (nx == 1)
		tty_putc(tty, ' ');
	else if (nx == 2)
		tty_putn(tty, "  ", 2, 2);
	else
		tty_repeat_space(tty, nx);
}

/* Is this cell empty? */
static u_int
tty_draw_line_get_empty(const struct grid_cell *gc,
    const struct grid_cell *last, u_int nx)
{
	u_int	empty = 0;

	if (gc->data.width > nx)
		empty = nx;
	else if (gc->flags & GRID_FLAG_PADDING)
		empty = 1;
	else if (gc->data.width == 0)
		empty = 1;
	else if (gc->flags & GRID_FLAG_SELECTED)
		empty = 0;
	else if (gc->bg == last->bg && gc->attr == 0 && gc->link == 0) {
		if (gc->flags & GRID_FLAG_CLEARED)
			empty = 1;
		else if (gc->flags & GRID_FLAG_TAB)
			empty = gc->data.width;
		else if (gc->data.size == 1 && *gc->data.data == ' ')
			empty = 1;
	}
	return (empty);
}

/* Draw a line from screen to tty. */
static void
tty_draw_text(struct tty *tty, struct screen *s, u_int px, u_int py, u_int nx,
    u_int atx, u_int aty, const struct tty_style_ctx *style_ctx)
{
	struct grid		*gd = s->grid;
	const struct grid_cell	*gcp;
	struct grid_cell	 gc, ngc, last;
	const struct grid_line	*gl;
	const struct grid_cell_entry *gce, *first;
	u_int			 i, j, last_i, cx, ex, width;
	u_int			 run;
	u_int			 cellsize, bg;
	int			 flags, empty, wrapped = 0;
	char			 buf[1000];
	size_t			 len;
	enum tty_draw_line_state current_state, next_state;
	struct tty_style_ctx	 default_style_ctx = { 0 };
	const struct grid_cell	*defaults;
#ifdef ENABLE_IMAGES
	struct image		*im;
	u_int			 x, y;
	image_map_cb		 map_cell;
#endif

	if (style_ctx == NULL) {
		default_style_ctx.defaults = &grid_default_cell;
		default_style_ctx.hyperlinks = s->hyperlinks;
		style_ctx = &default_style_ctx;
	}
	defaults = style_ctx->defaults;

	/*
	 * py is the line in the screen to draw. px is the start x and nx is
	 * the width to draw. atx,aty is the line on the terminal to draw it.
	 */
	log_debug("%s: px=%u py=%u nx=%u atx=%u aty=%u", __func__, px, py, nx,
	    atx, aty);

	/* There is no point in drawing more than the end of the terminal. */
	if (atx >= tty->sx)
		return;
	if (atx + nx >= tty->sx)
		nx = tty->sx - atx;
	if (nx == 0)
		return;

	/*
	 * Clamp the width to cellsize - note this is not cellused, because
	 * there may be empty background cells after it (from BCE).
	 */
	cellsize = grid_get_line(gd, gd->hsize + py)->cellsize;
	if (screen_size_x(s) > cellsize)
		ex = cellsize;
	else
		ex = screen_size_x(s);
	log_debug("%s: drawing %u-%u,%u (end %u) at %u,%u; defaults: fg=%d, "
	    "bg=%d", __func__, px, px + nx, py, ex, atx, aty, defaults->fg,
	    defaults->bg);

	/* Turn off cursor while redrawing and reset region and margins. */
	flags = (tty->flags & TTY_NOCURSOR);
	tty->flags |= TTY_NOCURSOR;
	tty_update_mode(tty, tty->mode, s);
	tty_region_off(tty);
	tty_margin_off(tty);

	/* Start with the default cell as the last cell. */
	memcpy(&last, &grid_default_cell, sizeof last);
	last.bg = defaults->bg;
	tty_default_attributes(tty, 8, style_ctx);

	/*
	 * If there is padding at the start, we must have truncated a wide
	 * character. Clear it.
	 */
	cx = 0;
	for (i = px; i < px + nx; i++) {
		grid_view_get_cell(gd, i, py, &gc);
		if (~gc.flags & GRID_FLAG_PADDING)
			break;
#ifdef ENABLE_IMAGES
		if (image_grid_get_at(gd, i, gd->hsize + py, &im, &x, &y) == 1)
			break;
#endif
		cx++;
	}
	if (cx != 0) {
		/* Find the previous cell for the background colour. */
		for (i = px + 1; i > 0; i--) {
			grid_view_get_cell(gd, i - 1, py, &gc);
			if (~gc.flags & GRID_FLAG_PADDING)
				break;
		}
		if (i == 0)
			bg = defaults->bg;
		else {
			bg = gc.bg;
			if (gc.flags & GRID_FLAG_SELECTED) {
				memcpy(&ngc, &gc, sizeof ngc);
				if (screen_select_cell(s, &ngc, &gc))
					bg = ngc.bg;
			}
		}
		tty_attributes(tty, &last, style_ctx);
		log_debug("%s: clearing %u padding cells", __func__, cx);
		tty_draw_line_clear(tty, atx, aty, cx, defaults, bg, 0);
		if (cx == ex)
			goto out;
		atx += cx;
		px += cx;
		nx -= cx;
	}

	/* Did the previous line wrap on to this one? */
	if (py != 0 &&
	    atx == 0 &&
	    tty->cx >= tty->sx &&
	    tty->cy != UINT_MAX &&
	    tty->cy + 1 == aty &&
	    nx == tty->sx) {
		gl = grid_get_line(gd, gd->hsize + py - 1);
		if (gl->flags & GRID_LINE_WRAPPED)
			wrapped = 1;
	}

	/* Loop over each character in the range. */
	last_i = i = 0;
	len = 0;
	width = 0;
	current_state = TTY_DRAW_LINE_FIRST;
#ifdef ENABLE_IMAGES
	map_cell = image_prepare_map(tty, gd, gd->hsize + py);
#endif
	for (;;) {
		/* Work out the next state. */
		if (i == nx) {
			/*
			 * If this is the last cell, we are done. But we need to
			 * go through the loop again to flush anything in
			 * the buffer.
			 */
			empty = 0;
			next_state = TTY_DRAW_LINE_DONE;
			gcp = &grid_default_cell;
		} else {
			if (i > nx)
				fatalx("position %u > width %u", i, nx);

			if (px >= ex || i >= ex - px) {
				/* Outside the area being drawn. */
				empty = nx - i;
				gcp = &grid_default_cell;

#ifdef ENABLE_IMAGES
				/* Map an image cell if needed. */
				if (map_cell != NULL)
					gcp = map_cell(tty, gd, px + i,
					    gd->hsize + py, gcp, &gc, &empty);
#endif

				/* Flush the background before clearing. */
				if (empty != 0 && gcp->bg != last.bg)
					empty = 0;
			} else {
				/* Get the current cell. */
				grid_view_get_cell(gd, px + i, py, &gc);
				gcp = &gc;

#ifdef ENABLE_IMAGES
				/* Map an image cell if needed. */
				if (map_cell != NULL)
					gcp = map_cell(tty, gd, px + i,
					    gd->hsize + py, gcp, &gc, NULL);
#endif

				/* Work out empty cells. */
				empty = tty_draw_line_get_empty(gcp, &last,
				    nx - i);
				if (empty == 0) {
					/* Update for codeset if needed. */
					gcp = tty_check_codeset(tty, gcp);

					/* And for selection. */
					if (gcp->flags & GRID_FLAG_SELECTED) {
						memcpy(&ngc, gcp, sizeof ngc);
						if (screen_select_cell(s, &ngc,
						    gcp))
							gcp = &ngc;
					}
				}
			}

			/* Work out the next state. */
			if (empty != 0)
				next_state = TTY_DRAW_LINE_EMPTY;
			else if (current_state == TTY_DRAW_LINE_FIRST)
				next_state = TTY_DRAW_LINE_SAME;
			else if (grid_cells_look_equal(gcp, &last)) {
				if (gcp->data.size > (sizeof buf) - len)
					next_state = TTY_DRAW_LINE_FLUSH;
				else
					next_state = TTY_DRAW_LINE_SAME;
			} else if (current_state == TTY_DRAW_LINE_NEW1)
				next_state = TTY_DRAW_LINE_NEW2;
			else
				next_state = TTY_DRAW_LINE_NEW1;
		}
		/* Coalesce identical compact blanks before expanding more
		 * cells. */
		if (next_state == TTY_DRAW_LINE_EMPTY && empty == 1
		    && px + i < ex && gcp == &gc
		    && !(gc.flags
			& (GRID_FLAG_PADDING | GRID_FLAG_SELECTED
			    | GRID_FLAG_TAB))
#ifdef ENABLE_IMAGES
		    && map_cell == NULL
#endif
		) {
			gl = grid_get_line(gd, gd->hsize + py);
			first = &gl->celldata[px + i];
			if (!(first->flags & GRID_FLAG_EXTENDED)) {
				for (run = 1; i + run < nx && px + i + run < ex;
				    run++) {
					gce = first + run;
					if (gce->flags != first->flags
					    || gce->data.attr
						!= first->data.attr
					    || gce->data.fg != first->data.fg
					    || gce->data.bg != first->data.bg
					    || (!(gce->flags
						    & GRID_FLAG_CLEARED)
						&& gce->data.data != ' '))
						break;
				}
				empty = run;
			}
		}
		if (log_get_level() != 0) {
			log_debug("%s: cell %u empty %u, bg %u; state: "
				  "current %s, next %s",
			    __func__, px + i, empty, gcp->bg,
			    tty_draw_line_states[current_state],
			    tty_draw_line_states[next_state]);
		}

		/* If the state has changed, flush any collected data. */
		if (next_state != current_state) {
			if (current_state == TTY_DRAW_LINE_EMPTY) {
				tty_attributes(tty, &last, style_ctx);
				tty_draw_line_clear(tty, atx + last_i, aty,
				    i - last_i, defaults, last.bg, wrapped);
				wrapped = 0;
			} else if (next_state != TTY_DRAW_LINE_SAME
			    && len != 0) {
				tty_attributes(tty, &last, style_ctx);
				if (atx + i - width != 0 || !wrapped)
					tty_cursor(tty, atx + i - width, aty);
				if (~last.attr & GRID_ATTR_CHARSET)
					tty_putn(tty, buf, len, width);
				else {
					for (j = 0; j < len; j++)
						tty_putc(tty, buf[j]);
				}
				len = 0;
				width = 0;
				wrapped = 0;
			}
			last_i = i;
		}

		/* Append the cell if it is not empty and not padding. */
		if (next_state != TTY_DRAW_LINE_EMPTY) {
			memcpy(buf + len, gcp->data.data, gcp->data.size);
			len += gcp->data.size;
			width += gcp->data.width;
		}

		/*
		 * Printable compact cells with the same style need no per-cell
		 * UTF-8 expansion or draw-state transition. Leave spaces and
		 * all special cells to the normal clearing and selection logic.
		 */
		if (next_state == TTY_DRAW_LINE_SAME && px + i < ex
		    && gcp == &gc && gc.data.size == 1 && gc.data.width == 1
		    && gc.data.data[0] > ' ' && gc.data.data[0] < 0x7f
		    && !(gc.flags
			& (GRID_FLAG_PADDING | GRID_FLAG_SELECTED
			    | GRID_FLAG_TAB | GRID_FLAG_CLEARED))
		    && !(gc.attr & GRID_ATTR_CHARSET)
#ifdef ENABLE_IMAGES
		    && map_cell == NULL
#endif
		) {
			gl = grid_get_line(gd, gd->hsize + py);
			first = &gl->celldata[px + i];
			if (!(first->flags & GRID_FLAG_EXTENDED)) {
				for (run = 1; i + run < nx && px + i + run < ex
				    && len < sizeof buf;
				    run++) {
					gce = first + run;
					if (gce->flags != first->flags
					    || gce->data.attr
						!= first->data.attr
					    || gce->data.fg != first->data.fg
					    || gce->data.bg != first->data.bg
					    || gce->data.data <= ' '
					    || gce->data.data >= 0x7f)
						break;
					buf[len++] = gce->data.data;
					width++;
				}
				i += run - 1;
			}
		}

		/* If this is the last cell, we are done. */
		if (next_state == TTY_DRAW_LINE_DONE)
			break;

		/* Otherwise move to the next. */
		current_state = next_state;
		memcpy(&last, gcp, sizeof last);
		if (empty != 0)
			i += empty;
		else
			i += gcp->data.width;
	}

out:
	tty->flags = (tty->flags & ~TTY_NOCURSOR) | flags;
	tty_update_mode(tty, tty->mode, s);
}

/* Plain output occupies the same columns as the sized text rectangle. */
static void
tty_draw_sized_fallback(struct tty *tty, const struct sized_text_span *span,
    u_int start, u_int end, u_int atx, u_int aty, const struct grid_cell *gc,
    const struct tty_style_ctx *style_ctx)
{
	const struct sized_text_block *block = span->block;
	const char *text = block->text;
	size_t left = block->text_len, size;
	u_int width, col = span->x, drawn = start;

	tty_attributes(tty, gc, style_ctx);
	if (span->row_offset == 0) {
		for (; left != 0; text += size, left -= size) {
			size = text_sizing_grapheme(text, left, &width);
			if (width == 0)
				continue;
			if (col + width > end)
				break;
			if (col >= start) {
				tty_draw_line_clear(tty, atx + drawn - start,
				    aty, col - drawn, style_ctx->defaults,
				    gc->bg, 0);
				tty_cursor(tty, atx + col - start, aty);
				tty_putn(tty, text, size, width);
				drawn = col + width;
			}
			col += width;
		}
	}
	tty_draw_line_clear(tty, atx + drawn - start, aty, end - drawn,
	    style_ctx->defaults, gc->bg, 0);
}

void
tty_draw_line_with_clip(struct tty *tty, struct screen *s, u_int px, u_int py,
    u_int nx, u_int atx, u_int aty, const struct tty_style_ctx *style_ctx,
    tty_sized_text_visible_cb visible, void *data)
{
	struct grid *gd = s->grid;
	struct tty_style_ctx defaults = { 0 };
	const struct sized_text_span *span = NULL;
	const struct sized_text_block *block;
	struct grid_cell gc;
	u_int start, end, limit, col, origin;
	int native, cursor;
	char meta[64];

	if (gd->sized_text != NULL)
		span = text_sizing_span_at(text_sizing_line_at(gd,
		    gd->hsize + py), px);
	if (span == NULL || span->x >= px + nx) {
		tty_draw_text(tty, s, px, py, nx, atx, aty, style_ctx);
		return;
	}
	if (atx >= tty->sx || aty >= tty->sy)
		return;
	if (nx > tty->sx - atx)
		nx = tty->sx - atx;
	limit = px + nx;
	col = px;
	if (style_ctx == NULL) {
		defaults.defaults = &grid_default_cell;
		defaults.hyperlinks = s->hyperlinks;
		style_ctx = &defaults;
	}

	cursor = tty->flags & TTY_NOCURSOR;
	tty->flags |= TTY_NOCURSOR;
	tty_update_mode(tty, tty->mode, s);
	tty_region_off(tty);
	tty_margin_off(tty);
	for (; span != NULL && span->x < limit; span = TAILQ_NEXT(span, entry)) {
		block = span->block;
		start = span->x > px ? span->x : px;
		end = span->x + block->bx;
		if (end > limit)
			end = limit;
		if (start > col)
			tty_draw_text(tty, s, col, py, start - col,
			    atx + col - px, aty, style_ctx);
		col = end;

		native = tty->term->flags & TERM_TEXTSIZING;
		native = native && start == span->x && end == start + block->bx &&
		    py >= span->row_offset && aty >= span->row_offset;
		origin = native ? aty - span->row_offset : 0;
		native = native && block->meta.s <= tty->sy - origin &&
		    block->meta.s <= screen_size_y(s) - (py - span->row_offset);
		if (native && visible != NULL)
			native = visible(data, atx + start - px, origin,
			    block->bx, block->meta.s);
		if (native && span->row_offset != 0)
			continue;

		gc = block->style;
		if ((gc.flags & GRID_FLAG_SELECTED) ||
		    screen_check_selection(s, span->x, py))
			screen_select_cell(s, &gc, &block->style);
		if (native) {
			tty_attributes(tty, &gc, style_ctx);
			tty_cursor(tty, atx + start - px, aty);
			text_sizing_format(&block->meta, meta, sizeof meta);
			tty_puts(tty, "\033]66;");
			tty_puts(tty, meta);
			tty_puts(tty, ";");
			tty_puts(tty, block->text);
			tty_puts(tty, "\033\\");
			tty->cx += block->bx;
		} else {
			tty_draw_sized_fallback(tty, span, start, end,
			    atx + start - px, aty, &gc, style_ctx);
		}
	}
	if (col < limit)
		tty_draw_text(tty, s, col, py, limit - col, atx + col - px,
		    aty, style_ctx);
	tty->flags = (tty->flags & ~TTY_NOCURSOR) | cursor;
	tty_update_mode(tty, tty->mode, s);
}

void
tty_draw_line(struct tty *tty, struct screen *s, u_int px, u_int py, u_int nx,
    u_int atx, u_int aty, const struct tty_style_ctx *style_ctx)
{
	tty_draw_line_with_clip(tty, s, px, py, nx, atx, aty, style_ctx,
	    NULL, NULL);
}
