/* $OpenBSD$ */

/*
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted.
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

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "restart-staging.h"

RB_HEAD(sized_text_lines, sized_text_line);
TAILQ_HEAD(sized_text_blocks, sized_text_block);

struct sized_text_store {
	struct sized_text_lines	 lines;
	struct sized_text_blocks blocks;
};

static int
text_sizing_line_cmp(struct sized_text_line *a, struct sized_text_line *b)
{
	return (a->key < b->key ? -1 : a->key > b->key);
}

RB_GENERATE_STATIC(sized_text_lines, sized_text_line, entry,
    text_sizing_line_cmp);

/* Logical rows keep their keys when a full-screen scroll extends history. */
struct sized_text_line *
text_sizing_line_at(struct grid *gd, u_int y)
{
	struct sized_text_line key = { .key = gd->row_first + y };

	if (gd->sized_text == NULL)
		return (NULL);
	return (RB_FIND(sized_text_lines, &gd->sized_text->lines, &key));
}

/* Return the first span ending after x, including one that starts after x. */
const struct sized_text_span *
text_sizing_span_at(const struct sized_text_line *line, u_int x)
{
	const struct sized_text_span *span;

	if (line == NULL)
		return (NULL);
	TAILQ_FOREACH(span, &line->spans, entry) {
		if (span->x + span->block->bx > x)
			return (span);
	}
	return (NULL);
}

int
text_sizing_contains(struct grid *gd, u_int x, u_int y)
{
	const struct sized_text_span *span;

	span = text_sizing_span_at(text_sizing_line_at(gd, y), x);
	return (span != NULL && span->x <= x);
}

int
text_sizing_visible(struct grid *gd)
{
	struct sized_text_line *line;

	if (gd->sized_text == NULL)
		return (0);
	line = RB_MAX(sized_text_lines, &gd->sized_text->lines);
	return (line != NULL && line->key >= gd->row_first + gd->hsize);
}

static void
text_sizing_link(struct grid *gd, struct sized_text_block *block)
{
	struct sized_text_store *store = gd->sized_text;
	struct sized_text_line *line;
	struct sized_text_span *span, *next;
	u_int row;

	for (row = 0; row < block->meta.s; row++) {
		line = text_sizing_line_at(gd,
		    block->origin_key - gd->row_first + row);
		if (line == NULL) {
			line = xcalloc(1, sizeof *line);
			line->key = block->origin_key + row;
			line->reflow_key = UINT64_MAX;
			TAILQ_INIT(&line->spans);
			RB_INSERT(sized_text_lines, &store->lines, line);
		}
		span = &block->spans[row];
		span->block = block;
		span->x = block->x;
		span->row_offset = row;
		span->line = line;
		if (block->meta.s > 1)
			line->multiline++;
		next = TAILQ_LAST(&line->spans, sized_text_spans);
		if (next == NULL || next->x < span->x) {
			TAILQ_INSERT_TAIL(&line->spans, span, entry);
			continue;
		}
		TAILQ_FOREACH(next, &line->spans, entry) {
			if (next->x > span->x)
				break;
		}
		if (next != NULL)
			TAILQ_INSERT_BEFORE(next, span, entry);
		else
			TAILQ_INSERT_TAIL(&line->spans, span, entry);
	}
}

static void
text_sizing_unlink(struct sized_text_store *store, struct sized_text_block *block)
{
	struct sized_text_span *span;
	u_int row;

	for (row = 0; row < block->meta.s; row++) {
		span = &block->spans[row];
		TAILQ_REMOVE(&span->line->spans, span, entry);
		if (block->meta.s > 1)
			span->line->multiline--;
		if (TAILQ_EMPTY(&span->line->spans)) {
			RB_REMOVE(sized_text_lines, &store->lines, span->line);
			free(span->line);
		}
	}
}

static void
text_sizing_add(struct grid *gd, u_int x, u_int y, u_int bx,
    const struct sized_text_meta *meta, const struct grid_cell *style,
    const char *text, size_t len)
{
	struct sized_text_store *store = gd->sized_text;
	struct sized_text_block *block;

	if (store == NULL) {
		gd->sized_text = store = xcalloc(1, sizeof *store);
		RB_INIT(&store->lines);
		TAILQ_INIT(&store->blocks);
	}
	block = xcalloc(1, sizeof *block + meta->s * sizeof *block->spans);
	block->origin_key = gd->row_first + y;
	block->x = x;
	block->bx = bx;
	block->meta = *meta;
	block->style = *style;
	block->text = xmalloc(len + 1);
	if (len != 0)
		memcpy(block->text, text, len);
	block->text[len] = '\0';
	block->text_len = len;
	TAILQ_INSERT_TAIL(&store->blocks, block, entry);
	text_sizing_link(gd, block);
}

static void
text_sizing_remove(struct grid *gd, struct sized_text_block *block, u_int bg)
{
	struct sized_text_store *store = gd->sized_text;
	u_int y = block->origin_key - gd->row_first;

	if (y + block->meta.s > gd->hsize)
		gd->flags |= GRID_TEXTSIZING_REDRAW;
	text_sizing_unlink(store, block);
	TAILQ_REMOVE(&store->blocks, block, entry);
	grid_clear_cells(gd, block->x, y, block->bx, block->meta.s, bg);
	free(block->text);
	free(block);
}

static void
text_sizing_prune(struct grid *gd)
{
	if (TAILQ_EMPTY(&gd->sized_text->blocks)) {
		free(gd->sized_text);
		gd->sized_text = NULL;
	}
}

void
text_sizing_free(struct grid *gd)
{
	struct sized_text_store *store = gd->sized_text;
	struct sized_text_block *block, *next;

	TAILQ_FOREACH_SAFE(block, &store->blocks, entry, next) {
		text_sizing_unlink(store, block);
		free(block->text);
		free(block);
	}
	free(store);
	gd->sized_text = NULL;
}

/* Clear an entire block as soon as any row of it intersects the rectangle. */
void
text_sizing_clear(struct grid *gd, u_int x, u_int y, u_int nx, u_int ny, u_int bg)
{
	struct sized_text_line key = { .key = gd->row_first + y }, *line;
	const struct sized_text_span *span;
	uint64_t end = key.key + ny;

	if (nx == 0 || ny == 0)
		return;
	while ((line = RB_NFIND(sized_text_lines, &gd->sized_text->lines,
	    &key)) != NULL && line->key < end) {
		key.key = line->key;
		span = text_sizing_span_at(line, x);
		if (span != NULL && span->x < (uint64_t)x + nx)
			text_sizing_remove(gd, span->block, bg);
		else
			key.key++;
	}
	text_sizing_prune(gd);
}

void
text_sizing_place(struct grid *gd, u_int x, u_int y, u_int bx,
    const struct sized_text_meta *meta, const struct grid_cell *style,
    const char *text, size_t len)
{
	struct grid_cell cell = *style;
	u_int row, col;

	if (gd->sized_text != NULL)
		text_sizing_clear(gd, x, y, bx, meta->s, style->bg);
	cell.flags &= ~(GRID_FLAG_PADDING|GRID_FLAG_CLEARED|GRID_FLAG_TAB);
	cell.attr &= ~GRID_ATTR_CHARSET;
	utf8_set(&cell.data, ' ');
	grid_set_cell(gd, x, y, &cell);
	for (row = 0; row < meta->s; row++) {
		for (col = (row == 0); col < bx; col++)
			grid_set_padding(gd, x + col, y + row, style->bg);
	}
	text_sizing_add(gd, x, y, bx, meta, &cell, text, len);
	gd->flags |= GRID_TEXTSIZING_REDRAW;
}

/* Duplicate whole blocks and erase copied backing cells of partial blocks. */
void
text_sizing_copy(struct grid *dst, u_int dy, struct grid *src, u_int sy,
    u_int ny)
{
	struct sized_text_line	 needle = { .key = src->row_first + sy };
	struct sized_text_line	*line;
	struct sized_text_span	*span;
	struct sized_text_block	*block;
	uint64_t		 end_key = needle.key + ny;
	u_int			 y, start, end;

	if (src->sized_text == NULL || ny == 0)
		return;
	/* Walk only overlapping rows via the RB-tree index (Codex B12). */
	for (line = RB_NFIND(sized_text_lines, &src->sized_text->lines,
	    &needle); line != NULL && line->key < end_key;
	    line = RB_NEXT(sized_text_lines, &src->sized_text->lines, line)) {
		TAILQ_FOREACH(span, &line->spans, entry) {
			block = span->block;
			y = block->origin_key - src->row_first;
			start = y > sy ? y : sy;
			/* Process each block once on its first overlapping row. */
			if (line->key != src->row_first + start)
				continue;
			end = y + block->meta.s;
			if (end > sy + ny)
				end = sy + ny;
			if (start == y && end == y + block->meta.s) {
				text_sizing_add(dst, block->x, dy + y - sy,
				    block->bx, &block->meta, &block->style,
				    block->text, block->text_len);
			} else {
				grid_clear_cells(dst, block->x,
				    dy + start - sy, block->bx, end - start,
				    block->style.bg);
			}
		}
	}
}

static void
text_sizing_finish_move(struct grid *gd, struct sized_text_blocks *moved)
{
	struct sized_text_store *store = gd->sized_text;
	struct sized_text_block *block, *next;

	TAILQ_FOREACH_SAFE(block, moved, entry, next) {
		TAILQ_REMOVE(moved, block, entry);
		TAILQ_INSERT_TAIL(&store->blocks, block, entry);
		text_sizing_link(gd, block);
	}
	text_sizing_prune(gd);
}

/* Column edits can shift an intact one-row block. */
void
text_sizing_move_cells(struct grid *gd, u_int dx, u_int x, u_int y, u_int nx,
    u_int bg)
{
	struct sized_text_store *store = gd->sized_text;
	struct sized_text_line *line = text_sizing_line_at(gd, y);
	struct sized_text_blocks moved;
	struct sized_text_block *block;
	struct sized_text_span *span, *next;
	u_int start, end;

	if (line == NULL)
		return;
	TAILQ_INIT(&moved);
	TAILQ_FOREACH_SAFE(span, &line->spans, entry, next) {
		block = span->block;
		start = span->x;
		end = start + block->bx;
		if (block->meta.s == 1 && start >= x && end <= x + nx) {
			text_sizing_unlink(store, block);
			TAILQ_REMOVE(&store->blocks, block, entry);
			block->x = dx + (start - x);
			TAILQ_INSERT_TAIL(&moved, block, entry);
			gd->flags |= GRID_TEXTSIZING_REDRAW;
		} else if ((start < x + nx && end > x) ||
		    (start < dx + nx && end > dx))
			text_sizing_remove(gd, block, bg);
	}
	text_sizing_finish_move(gd, &moved);
}

/*
 * Detach moving blocks before inserting them at their destinations. This
 * keeps the old coordinates valid for clearing blocks split by the move.
 */
void
text_sizing_move(struct grid *gd, u_int dy, u_int sy, u_int ny, u_int bg)
{
	struct sized_text_store *store = gd->sized_text;
	struct sized_text_blocks moved;
	struct sized_text_block *block, *next;
	u_int y, end;

	TAILQ_INIT(&moved);
	TAILQ_FOREACH_SAFE(block, &store->blocks, entry, next) {
		y = block->origin_key - gd->row_first;
		end = y + block->meta.s;
		if (y >= sy && end <= sy + ny) {
			text_sizing_unlink(store, block);
			TAILQ_REMOVE(&store->blocks, block, entry);
			block->origin_key = gd->row_first + dy + (y - sy);
			TAILQ_INSERT_TAIL(&moved, block, entry);
			gd->flags |= GRID_TEXTSIZING_REDRAW;
		} else if ((y < sy + ny && end > sy) ||
		    (y < dy + ny && end > dy))
			text_sizing_remove(gd, block, bg);
	}
	text_sizing_finish_move(gd, &moved);
}

/*
 * Region scroll appends its first row to history and shifts rows above and
 * below the region by one logical index. Keep a block only if all its rows
 * participate in the same move.
 */
void
text_sizing_scroll_region(struct grid *gd, u_int upper, u_int lower, u_int bg)
{
	struct sized_text_store *store = gd->sized_text;
	struct sized_text_blocks moved;
	struct sized_text_block *block, *next;
	u_int y, end, dest;

	TAILQ_INIT(&moved);
	TAILQ_FOREACH_SAFE(block, &store->blocks, entry, next) {
		y = block->origin_key - gd->row_first;
		end = y + block->meta.s;
		if (end <= gd->hsize)
			continue;
		if (y == upper && end == upper + 1)
			dest = gd->hsize;
		else if (y > upper && end <= lower + 1)
			continue;
		else if ((y >= gd->hsize && end <= upper) || y > lower)
			dest = y + 1;
		else {
			text_sizing_remove(gd, block, bg);
			continue;
		}
		text_sizing_unlink(store, block);
		TAILQ_REMOVE(&store->blocks, block, entry);
		block->origin_key = gd->row_first + dest;
		TAILQ_INSERT_TAIL(&moved, block, entry);
	}
	text_sizing_finish_move(gd, &moved);
}

void
text_sizing_reflow_prepare(struct grid *gd, u_int sx)
{
	struct sized_text_block *block, *next;

	TAILQ_FOREACH_SAFE(block, &gd->sized_text->blocks, entry, next) {
		if (block->bx > sx)
			text_sizing_remove(gd, block, block->style.bg);
	}
	text_sizing_prune(gd);
}

/* Move single-row blocks along with their complete backing fragments. */
void
text_sizing_reflow_copy(struct grid *target, u_int x, u_int y,
    const struct sized_text_line *line, u_int start, u_int n)
{
	const struct sized_text_span *span;
	const struct sized_text_block *block;

	for (span = text_sizing_span_at(line, start); span != NULL;
	    span = TAILQ_NEXT(span, entry)) {
		block = span->block;
		if (span->x + block->bx > start + n)
			break;
		text_sizing_add(target, x + span->x - start, y, block->bx,
		    &block->meta, &block->style, block->text, block->text_len);
	}
}

/* Multi-row blocks are retained at their original x on consecutive rows. */
void
text_sizing_reflow_finish(struct grid *gd, struct grid *target)
{
	struct sized_text_block *block;
	struct sized_text_line *line;

	TAILQ_FOREACH(block, &gd->sized_text->blocks, entry) {
		line = block->spans[0].line;
		if (line->reflow_key == UINT64_MAX)
			continue;
		text_sizing_add(target, block->x, line->reflow_key, block->bx,
		    &block->meta, &block->style, block->text, block->text_len);
	}
	text_sizing_free(gd);
	gd->sized_text = target->sized_text;
}

static enum utf8_state
text_sizing_decode(const char *text, size_t len, struct utf8_data *ud,
    wchar_t *wc)
{
	if ((u_char)*text < 0x80) {
		utf8_set(ud, *text);
		*wc = (u_char)*text;
		return (UTF8_DONE);
	}
	if (utf8_decode(text, len, ud) != UTF8_DONE)
		return (UTF8_ERROR);
	return (utf8_towc(ud, wc));
}

int
text_sizing_parse(const char *p, struct sized_text_meta *meta, const char **text)
{
	const char *end = strchr(p, ';'), *start;
	u_char *field;
	u_int value, max, i;
	struct utf8_data ud;
	wchar_t wc;

	if (end == NULL || end[1] == '\0' || strlen(end + 1) > 4096)
		return (0);
	*meta = (struct sized_text_meta){ .s = 1 };
	while (p < end) {
		start = p;
		while (p < end && *p != '=' && *p != ':')
			p++;
		if (p == end || *p++ != '=')
			return (0);
		field = NULL;
		max = 15;
		if (p - start == 2) {
			switch (*start) {
			case 's': field = &meta->s; max = 7; break;
			case 'w': field = &meta->w; max = 7; break;
			case 'n': field = &meta->n; break;
			case 'd': field = &meta->d; break;
			case 'v': field = &meta->v; max = 2; break;
			case 'h': field = &meta->h; max = 2; break;
			}
		}
		if (field == NULL) {
			while (p < end && *p != ':')
				p++;
		} else {
			if (p == end || *p < '0' || *p > '9')
				return (0);
			value = 0;
			for (; p < end && *p >= '0' && *p <= '9'; p++) {
				value = value * 10 + *p - '0';
				if (value > max)
					return (0);
			}
			*field = value;
		}
		if (p < end && (*p++ != ':' || p == end))
			return (0);
	}
	if (meta->s == 0 ||
	    ((meta->n != 0 || meta->d != 0) &&
	    (meta->n == 0 || meta->n >= meta->d)))
		return (0);

	*text = ++end;
	/* Validate all text before placing any part of the sequence. */
	for (i = strlen(end); i != 0; i -= ud.size, end += ud.size) {
		if (text_sizing_decode(end, i, &ud, &wc) != UTF8_DONE ||
		    wc < 32 || (wc >= 0x7f && wc <= 0x9f))
			return (0);
	}
	return (1);
}

void
text_sizing_format(const struct sized_text_meta *meta, char *buf, size_t len)
{
	xsnprintf(buf, len, "s=%u:w=%u:n=%u:d=%u:v=%u:h=%u", meta->s, meta->w,
	    meta->n, meta->d, meta->v, meta->h);
}

/* Get a grapheme's byte length and cell width using tmux's width policy. */
size_t
text_sizing_grapheme(const char *text, size_t len, u_int *width)
{
	struct utf8_data ud, previous;
	wchar_t wc, prev_wc;
#ifndef HAVE_UTF8PROC
	int regional_pair = 0;
#else
	utf8proc_int32_t state = 0;
#endif
	size_t size;

	text_sizing_decode(text, len, &previous, &prev_wc);
	*width = previous.width;
	for (size = previous.size; size < len; size += ud.size) {
		text_sizing_decode(text + size, len - size, &ud, &wc);
#ifdef HAVE_UTF8PROC
		if (utf8proc_grapheme_break_stateful(prev_wc, wc, &state) &&
		    ud.width != 0)
			break;
#else
		if (ud.width != 0 && !utf8_is_zwj(&previous) &&
		    (regional_pair || !utf8_should_combine(&ud, &previous)) &&
		    hanguljamo_check_state(&previous, &ud) !=
		    HANGULJAMO_STATE_COMPOSABLE)
			break;
#endif
		if (ud.width > *width)
			*width = ud.width;
		if (prev_wc >= 0x1f1e6 && prev_wc <= 0x1f1ff &&
		    wc >= 0x1f1e6 && wc <= 0x1f1ff) {
			*width = 2;
#ifndef HAVE_UTF8PROC
			regional_pair = 1;
#endif
		}
		prev_wc = wc;
		if (wc == 0xfe0f && utf8_variation_selector_always_wide())
			*width = 2;
		previous = ud;
	}
	if (*width > 2)
		*width = 2;
	return (size);
}

size_t
text_sizing_checkpoint_count(const struct grid *gd)
{
	struct sized_text_block	*block;
	size_t			 count = 0;

	if (gd == NULL || gd->sized_text == NULL)
		return (0);
	TAILQ_FOREACH(block, &gd->sized_text->blocks, entry)
		count++;
	return (count);
}

void
text_sizing_checkpoint_visit_links(const struct grid *gd,
    void (*cb)(u_int, void *), void *arg)
{
	struct sized_text_block	*block;

	if (gd == NULL || gd->sized_text == NULL || cb == NULL)
		return;
	TAILQ_FOREACH(block, &gd->sized_text->blocks, entry) {
		if (block->origin_key < gd->row_first)
			continue;
		if (block->style.link != 0)
			cb(block->style.link, arg);
	}
}

int
text_sizing_checkpoint_encode_grid(struct ckpt_writer *w, u_int term_id,
    uint8_t grid_slot, const struct grid *gd, struct hyperlinks *hl,
    char **cause)
{
	struct sized_text_block	*block;
	uint32_t		 rel_y;

	if (gd == NULL || gd->sized_text == NULL)
		return (0);
	TAILQ_FOREACH(block, &gd->sized_text->blocks, entry) {
		if (block->origin_key < gd->row_first)
			continue;
		rel_y = (uint32_t)(block->origin_key - gd->row_first);
		if (ckpt_put_u32(w, term_id, cause) != 0 ||
		    ckpt_put_u8(w, grid_slot, cause) != 0 ||
		    ckpt_put_u32(w, rel_y, cause) != 0 ||
		    ckpt_put_u32(w, block->x, cause) != 0 ||
		    ckpt_put_u32(w, block->bx, cause) != 0 ||
		    ckpt_put_u8(w, block->meta.s, cause) != 0 ||
		    ckpt_put_u8(w, block->meta.w, cause) != 0 ||
		    ckpt_put_u8(w, block->meta.n, cause) != 0 ||
		    ckpt_put_u8(w, block->meta.d, cause) != 0 ||
		    ckpt_put_u8(w, block->meta.v, cause) != 0 ||
		    ckpt_put_u8(w, block->meta.h, cause) != 0 ||
		    restart_put_grid_cell(w, &block->style, hl, cause) != 0 ||
		    ckpt_put_blob(w, block->text, block->text_len, cause) != 0)
			return (-1);
	}
	return (0);
}

void
text_sizing_checkpoint_restore_block(struct grid *gd, u_int rel_y, u_int x,
    u_int bx, const struct sized_text_meta *meta, const struct grid_cell *style,
    const char *text, size_t len)
{
	if (gd == NULL || meta->s == 0 || rel_y + meta->s > gd->hsize + gd->sy)
		return;
	text_sizing_add(gd, x, rel_y, bx, meta, style, text, len);
}
