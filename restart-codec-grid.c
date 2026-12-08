/* $OpenBSD$ */

/*
 * High-speed streaming GRID checkpoint codec (Firewall 2).
 *
 * Uses only logical row iteration (grid_read_line / grid_get_cell) on encode
 * and logical line append (grid_restore_line) on decode, completely decoupled
 * from grid-lines.c radix internals, xpool slabs, and process-local utf8_items
 * indices.
 *
 * Wire opcodes per row:
 *   0x01 OP_SET_STYLE   : slot(u8), attr(u16), flags(u8), fg(i32), bg(i32),
 *                         us(i32), link(varint)
 *   0x02 OP_USE_STYLE   : slot(u8)
 *   0x03 OP_ASCII_RUN   : len(varint), bytes[len]
 *   0x04 OP_RLE_BLANK   : count(varint)
 *   0x05 OP_UTF8_INLINE : width(u8), len(u8, 1..3), bytes[len]
 *   0x06 OP_DEF_UTF8    : ckpt_id(varint), width(u8), len(u8, 4..32), bytes[len]
 *   0x07 OP_UTF8_REF    : ckpt_id(varint)
 *   0x08 OP_DEF_LINK    : ckpt_link_id(varint), internal_id(str), uri(str)
 *   0x09 OP_PADDING     : count(varint)
 *   0x0A OP_TAB_CELL    : width(u8)
 */

#include <sys/types.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "restart-staging.h"

#define GRID_OP_SET_STYLE	0x01
#define GRID_OP_USE_STYLE	0x02
#define GRID_OP_ASCII_RUN	0x03
#define GRID_OP_RLE_BLANK	0x04
#define GRID_OP_UTF8_INLINE	0x05
#define GRID_OP_DEF_UTF8	0x06
#define GRID_OP_UTF8_REF	0x07
#define GRID_OP_DEF_LINK	0x08
#define GRID_OP_PADDING		0x09
#define GRID_OP_TAB_CELL	0x0a

#define GRID_STYLE_SLOTS	16
#define GRID_BLOCK_ROWS		256
#define GRID_MAX_ROWS		(2U * 1024U * 1024U)

struct grid_style_key {
	u_short	 attr;
	u_char	 flags; /* non-content flags (e.g. NOPALETTE, CLEARED) */
	int	 fg;
	int	 bg;
	int	 us;
	u_int	 link;  /* checkpoint-local link ID */
};

/* Simple open-addressed map from process u_int -> checkpoint u_int (1-based). */
struct u32_map_slot {
	u_int	key;
	u_int	val;
	u_char	used;
};

struct u32_map {
	struct u32_map_slot	*slots;
	size_t			 cap;
	size_t			 count;
	u_int			 next_id;
};

static void
u32_map_init(struct u32_map *m)
{
	memset(m, 0, sizeof *m);
	m->next_id = 1;
}

static void
u32_map_free(struct u32_map *m)
{
	free(m->slots);
	memset(m, 0, sizeof *m);
}

static void
u32_map_grow(struct u32_map *m)
{
	size_t			 new_cap = m->cap == 0 ? 64 : m->cap * 2;
	struct u32_map_slot	*nslots = xcalloc(new_cap, sizeof *nslots);
	size_t			 i, idx;

	for (i = 0; i < m->cap; i++) {
		if (!m->slots[i].used)
			continue;
		idx = (m->slots[i].key * 2654435761U) & (new_cap - 1);
		while (nslots[idx].used)
			idx = (idx + 1) & (new_cap - 1);
		nslots[idx] = m->slots[i];
	}
	free(m->slots);
	m->slots = nslots;
	m->cap = new_cap;
}

static u_int
u32_map_get_or_add(struct u32_map *m, u_int key, int *is_new)
{
	size_t	idx;

	if (m->cap == 0 || (m->count + 1) * 10 >= m->cap * 7)
		u32_map_grow(m);
	idx = (key * 2654435761U) & (m->cap - 1);
	while (m->slots[idx].used) {
		if (m->slots[idx].key == key) {
			*is_new = 0;
			return (m->slots[idx].val);
		}
		idx = (idx + 1) & (m->cap - 1);
	}
	m->slots[idx].used = 1;
	m->slots[idx].key = key;
	m->slots[idx].val = m->next_id++;
	m->count++;
	*is_new = 1;
	return (m->slots[idx].val);
}

/* Style LRU helpers. */
struct style_lru {
	struct grid_style_key	 slots[GRID_STYLE_SLOTS];
	uint64_t		 stamp[GRID_STYLE_SLOTS];
	uint8_t			 valid[GRID_STYLE_SLOTS];
	uint64_t		 tick;
	int			 cur;
};

static void
style_lru_init(struct style_lru *lru)
{
	memset(lru, 0, sizeof *lru);
	lru->cur = -1;
}

static int
style_equal(const struct grid_style_key *a, const struct grid_style_key *b)
{
	return (a->attr == b->attr && a->flags == b->flags && a->fg == b->fg &&
	    a->bg == b->bg && a->us == b->us && a->link == b->link);
}

static int
style_lru_emit(struct ckpt_writer *w, struct style_lru *lru,
    const struct grid_style_key *want, char **cause)
{
	int		i, victim = 0;
	uint64_t	oldest = UINT64_MAX;

	if (lru->cur >= 0 && lru->valid[lru->cur] &&
	    style_equal(&lru->slots[lru->cur], want)) {
		lru->stamp[lru->cur] = ++lru->tick;
		return (0);
	}
	for (i = 0; i < GRID_STYLE_SLOTS; i++) {
		if (lru->valid[i] && style_equal(&lru->slots[i], want)) {
			lru->cur = i;
			lru->stamp[i] = ++lru->tick;
			if (ckpt_put_u8(w, GRID_OP_USE_STYLE, cause) != 0 ||
			    ckpt_put_u8(w, (uint8_t)i, cause) != 0)
				return (-1);
			return (0);
		}
	}
	for (i = 0; i < GRID_STYLE_SLOTS; i++) {
		if (!lru->valid[i]) {
			victim = i;
			break;
		}
		if (lru->stamp[i] < oldest) {
			oldest = lru->stamp[i];
			victim = i;
		}
	}
	lru->slots[victim] = *want;
	lru->valid[victim] = 1;
	lru->stamp[victim] = ++lru->tick;
	lru->cur = victim;

	if (ckpt_put_u8(w, GRID_OP_SET_STYLE, cause) != 0 ||
	    ckpt_put_u8(w, (uint8_t)victim, cause) != 0 ||
	    ckpt_put_u16(w, want->attr, cause) != 0 ||
	    ckpt_put_u8(w, want->flags, cause) != 0 ||
	    ckpt_put_i32(w, want->fg, cause) != 0 ||
	    ckpt_put_i32(w, want->bg, cause) != 0 ||
	    ckpt_put_i32(w, want->us, cause) != 0 ||
	    ckpt_put_varint(w, want->link, cause) != 0)
		return (-1);
	return (0);
}

/* Strip per-cell storage flags that are reconstructed from content. */
static u_char
cell_style_flags(u_char flags)
{
	return (flags & (GRID_FLAG_NOPALETTE|GRID_FLAG_CLEARED));
}

/* Extract cell style key, emitting OP_DEF_LINK on first sight of a hyperlink. */
static int
cell_get_style(struct ckpt_writer *w, const struct grid_cell *gc,
    struct hyperlinks *hl, struct u32_map *link_map,
    struct grid_style_key *out, char **cause)
{
	int		 is_new;
	u_int		 ckpt_link = 0;
	const char	*id_str = NULL, *uri_str = NULL;

	if (gc->link != 0 && hl != NULL) {
		if (hyperlinks_get_entry(hl, gc->link, &id_str, &uri_str)) {
			ckpt_link = u32_map_get_or_add(link_map, gc->link,
			    &is_new);
			if (is_new) {
				if (ckpt_put_u8(w, GRID_OP_DEF_LINK,
				    cause) != 0 ||
				    ckpt_put_varint(w, ckpt_link, cause) != 0 ||
				    ckpt_put_str(w, id_str != NULL ? id_str :
				    "", cause) != 0 ||
				    ckpt_put_str(w, uri_str != NULL ? uri_str :
				    "", cause) != 0)
					return (-1);
			}
		}
	}
	out->attr = gc->attr;
	out->flags = cell_style_flags(gc->flags);
	out->fg = gc->fg;
	out->bg = gc->bg;
	out->us = gc->us;
	out->link = ckpt_link;
	return (0);
}

static int
cell_is_plain_ascii(const struct grid_cell *gc)
{
	return (!(gc->flags & (GRID_FLAG_PADDING|GRID_FLAG_TAB)) &&
	    gc->data.size == 1 && gc->data.width == 1 &&
	    gc->data.data[0] >= 0x20 && gc->data.data[0] <= 0x7e);
}

static int
encode_one_row(struct ckpt_writer *w, struct grid *gd, u_int y,
    struct hyperlinks *hl, struct style_lru *lru, struct u32_map *utf8_map,
    struct u32_map *link_map, u_char *ascii_buf, size_t ascii_cap,
    char **cause)
{
	const struct grid_line	*gl;
	struct grid_cell	 gc;
	struct grid_style_key	 sk, sk2;
	u_int			 x, cellused, cellsize, run;
	u_short			 rflags;

	gl = grid_get_line(gd, y);
	rflags = gl->flags;
	cellused = gl->cellused;
	cellsize = gl->cellsize;
	if (cellused > cellsize)
		cellsize = cellused;

	if (ckpt_put_u16(w, rflags, cause) != 0 ||
	    ckpt_put_u32(w, gl->time, cause) != 0)
		return (-1);
	if (rflags & GRID_LINE_OSC133_FLAGS) {
		if (ckpt_put_u16(w, gl->osc133_data.prompt_col, cause) != 0 ||
		    ckpt_put_u16(w, gl->osc133_data.cmd_col, cause) != 0 ||
		    ckpt_put_u16(w, gl->osc133_data.out_start_col,
		    cause) != 0 ||
		    ckpt_put_u16(w, gl->osc133_data.out_end_col, cause) != 0 ||
		    ckpt_put_u8(w, gl->osc133_data.exit_status, cause) != 0)
			return (-1);
	}
	if (ckpt_put_u16(w, (uint16_t)cellused, cause) != 0 ||
	    ckpt_put_u16(w, (uint16_t)cellsize, cause) != 0)
		return (-1);

	x = 0;
	while (x < cellsize) {
		grid_get_cell(gd, x, y, &gc);

		/* Padding run (right half of wide character). */
		if (gc.flags & GRID_FLAG_PADDING) {
			run = 1;
			while (x + run < cellsize) {
				struct grid_cell	gc2;

				grid_get_cell(gd, x + run, y, &gc2);
				if (!(gc2.flags & GRID_FLAG_PADDING))
					break;
				run++;
			}
			if (ckpt_put_u8(w, GRID_OP_PADDING, cause) != 0 ||
			    ckpt_put_varint(w, run, cause) != 0)
				return (-1);
			x += run;
			continue;
		}

		if (cell_get_style(w, &gc, hl, link_map, &sk, cause) != 0 ||
		    style_lru_emit(w, lru, &sk, cause) != 0)
			return (-1);

		/* Tab cell. */
		if (gc.flags & GRID_FLAG_TAB) {
			if (ckpt_put_u8(w, GRID_OP_TAB_CELL, cause) != 0 ||
			    ckpt_put_u8(w, gc.data.width, cause) != 0)
				return (-1);
			x++;
			continue;
		}

		/* Blank space RLE (>= 4 spaces of same style). */
		if (cell_is_plain_ascii(&gc) && gc.data.data[0] == ' ') {
			run = 1;
			while (x + run < cellsize) {
				struct grid_cell	gc2;

				grid_get_cell(gd, x + run, y, &gc2);
				if (!cell_is_plain_ascii(&gc2) ||
				    gc2.data.data[0] != ' ')
					break;
				if (gc2.attr != gc.attr ||
				    cell_style_flags(gc2.flags) != sk.flags ||
				    gc2.fg != gc.fg || gc2.bg != gc.bg ||
				    gc2.us != gc.us || gc2.link != gc.link)
					break;
				run++;
			}
			if (run >= 4) {
				if (ckpt_put_u8(w, GRID_OP_RLE_BLANK,
				    cause) != 0 ||
				    ckpt_put_varint(w, run, cause) != 0)
					return (-1);
				x += run;
				continue;
			}
		}

		/* Contiguous ASCII run with identical style. */
		if (cell_is_plain_ascii(&gc)) {
			size_t	n = 0;

			ascii_buf[n++] = gc.data.data[0];
			x++;
			while (x < cellsize && n < ascii_cap) {
				struct grid_cell	gc2;

				grid_get_cell(gd, x, y, &gc2);
				if (!cell_is_plain_ascii(&gc2))
					break;
				if (gc2.attr != gc.attr ||
				    cell_style_flags(gc2.flags) != sk.flags ||
				    gc2.fg != gc.fg || gc2.bg != gc.bg ||
				    gc2.us != gc.us || gc2.link != gc.link)
					break;
				/* Yield to RLE if 4+ spaces begin here. */
				if (gc2.data.data[0] == ' ' &&
				    x + 3 < cellsize) {
					struct grid_cell	g3, g4, g5;

					grid_get_cell(gd, x + 1, y, &g3);
					grid_get_cell(gd, x + 2, y, &g4);
					grid_get_cell(gd, x + 3, y, &g5);
					if (cell_is_plain_ascii(&g3) &&
					    g3.data.data[0] == ' ' &&
					    cell_is_plain_ascii(&g4) &&
					    g4.data.data[0] == ' ' &&
					    cell_is_plain_ascii(&g5) &&
					    g5.data.data[0] == ' ' &&
					    g3.fg == gc.fg && g3.bg == gc.bg &&
					    g4.fg == gc.fg && g4.bg == gc.bg &&
					    g5.fg == gc.fg && g5.bg == gc.bg)
						break;
				}
				ascii_buf[n++] = gc2.data.data[0];
				x++;
			}
			if (ckpt_put_u8(w, GRID_OP_ASCII_RUN, cause) != 0 ||
			    ckpt_put_varint(w, n, cause) != 0 ||
			    ckpt_put_bytes(w, ascii_buf, n, cause) != 0)
				return (-1);
			continue;
		}

		/* Inline 1..3 byte UTF-8 (including CJK BMP & control bytes). */
		if (gc.data.size <= 3) {
			if (ckpt_put_u8(w, GRID_OP_UTF8_INLINE, cause) != 0 ||
			    ckpt_put_u8(w, gc.data.width, cause) != 0 ||
			    ckpt_put_u8(w, gc.data.size, cause) != 0 ||
			    ckpt_put_bytes(w, gc.data.data, gc.data.size,
			    cause) != 0)
				return (-1);
			x++;
			continue;
		}

		/* 4..32 byte UTF-8 (Emoji/ZWJ/combining): inline checkpoint dict. */
		{
			utf8_char	uc = 0;
			int		is_new = 0;
			u_int		cid;

			utf8_from_data(&gc.data, &uc);
			/* Key on raw utf8_char (unique within this process). */
			cid = u32_map_get_or_add(utf8_map, (u_int)uc, &is_new);
			if (is_new) {
				if (ckpt_put_u8(w, GRID_OP_DEF_UTF8,
				    cause) != 0 ||
				    ckpt_put_varint(w, cid, cause) != 0 ||
				    ckpt_put_u8(w, gc.data.width,
				    cause) != 0 ||
				    ckpt_put_u8(w, gc.data.size, cause) != 0 ||
				    ckpt_put_bytes(w, gc.data.data,
				    gc.data.size, cause) != 0)
					return (-1);
			}
			if (ckpt_put_u8(w, GRID_OP_UTF8_REF, cause) != 0 ||
			    ckpt_put_varint(w, cid, cause) != 0)
				return (-1);
			x++;
		}
	}
	(void)sk2;
	return (0);
}

static int
encode_one_grid(struct ckpt_writer *w, u_int term_id, uint8_t slot,
    struct grid *gd, struct hyperlinks *hl, char **cause)
{
	struct style_lru	 lru;
	struct u32_map		 utf8_map, link_map;
	u_char			*ascii_buf;
	u_int			 total_rows, y, end, blk;
	size_t			 ascii_cap;

	total_rows = gd->hsize + gd->sy;
	if (ckpt_put_u32(w, term_id, cause) != 0 ||
	    ckpt_put_u8(w, slot, cause) != 0 ||
	    ckpt_put_u32(w, (uint32_t)(gd->flags & GRID_HISTORY),
	    cause) != 0 ||
	    ckpt_put_u32(w, gd->sx, cause) != 0 ||
	    ckpt_put_u32(w, gd->sy, cause) != 0 ||
	    ckpt_put_u32(w, gd->hsize, cause) != 0 ||
	    ckpt_put_u32(w, gd->hlimit, cause) != 0 ||
	    ckpt_put_u32(w, gd->hscrolled, cause) != 0)
		return (-1);

	style_lru_init(&lru);
	u32_map_init(&utf8_map);
	u32_map_init(&link_map);
	ascii_cap = gd->sx < 256 ? 256 : gd->sx;
	ascii_buf = xmalloc(ascii_cap);

	y = 0;
	while (y < total_rows) {
		blk = total_rows - y;
		if (blk > GRID_BLOCK_ROWS)
			blk = GRID_BLOCK_ROWS;
		if (ckpt_put_u16(w, (uint16_t)blk, cause) != 0)
			goto fail;
		end = y + blk;
		for (; y < end; y++) {
			if (encode_one_row(w, gd, y, hl, &lru, &utf8_map,
			    &link_map, ascii_buf, ascii_cap, cause) != 0)
				goto fail;
		}
	}

	free(ascii_buf);
	u32_map_free(&utf8_map);
	u32_map_free(&link_map);
	return (0);

fail:
	free(ascii_buf);
	u32_map_free(&utf8_map);
	u32_map_free(&link_map);
	return (-1);
}

static int
encode_grid_section(struct ckpt_writer *w,
    __unused const struct restart_encode_ctx *ctx, char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	uint64_t		 count = 0;

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			count++;
			if (wp->base.saved_grid != NULL)
				count++;
		}
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (encode_one_grid(w, wp->id,
			    RESTART_GRID_SLOT_PRIMARY, wp->base.grid,
			    wp->base.hyperlinks, cause) != 0)
				return (-1);
			if (wp->base.saved_grid != NULL) {
				if (encode_one_grid(w, wp->id,
				    RESTART_GRID_SLOT_ALT,
				    wp->base.saved_grid, wp->base.hyperlinks,
				    cause) != 0)
					return (-1);
			}
		}
	}
	return (0);
}

/* Decoder state for one GRID payload. */
struct grid_dec_state {
	struct grid_style_key	 styles[GRID_STYLE_SLOTS];
	uint8_t			 style_valid[GRID_STYLE_SLOTS];
	int			 cur_style;

	struct utf8_data	*utf8_tab;
	size_t			 utf8_cap;

	u_int			*link_tab;
	size_t			 link_cap;

	struct grid_cell	*row_cells;
	size_t			 row_cap;
};

static void
grid_dec_free(struct grid_dec_state *ds)
{
	free(ds->utf8_tab);
	free(ds->link_tab);
	free(ds->row_cells);
	memset(ds, 0, sizeof *ds);
}

static void
grid_dec_ensure_utf8(struct grid_dec_state *ds, size_t idx)
{
	size_t	ncap;

	if (idx < ds->utf8_cap)
		return;
	ncap = ds->utf8_cap == 0 ? 64 : ds->utf8_cap;
	while (ncap <= idx)
		ncap *= 2;
	ds->utf8_tab = xreallocarray(ds->utf8_tab, ncap, sizeof *ds->utf8_tab);
	memset(ds->utf8_tab + ds->utf8_cap, 0,
	    (ncap - ds->utf8_cap) * sizeof *ds->utf8_tab);
	ds->utf8_cap = ncap;
}

static void
grid_dec_ensure_link(struct grid_dec_state *ds, size_t idx)
{
	size_t	ncap;

	if (idx < ds->link_cap)
		return;
	ncap = ds->link_cap == 0 ? 32 : ds->link_cap;
	while (ncap <= idx)
		ncap *= 2;
	ds->link_tab = xreallocarray(ds->link_tab, ncap, sizeof *ds->link_tab);
	memset(ds->link_tab + ds->link_cap, 0,
	    (ncap - ds->link_cap) * sizeof *ds->link_tab);
	ds->link_cap = ncap;
}

static void
grid_dec_ensure_row(struct grid_dec_state *ds, size_t n)
{
	if (n <= ds->row_cap)
		return;
	ds->row_cells = xreallocarray(ds->row_cells, n, sizeof *ds->row_cells);
	ds->row_cap = n;
}

static void
apply_style_to_cell(struct grid_cell *gc, const struct grid_style_key *sk,
    const struct grid_dec_state *ds)
{
	gc->attr = sk->attr;
	gc->flags = sk->flags;
	gc->fg = sk->fg;
	gc->bg = sk->bg;
	gc->us = sk->us;
	if (sk->link != 0 && sk->link < ds->link_cap)
		gc->link = ds->link_tab[sk->link];
	else
		gc->link = 0;
}

static int
decode_one_row(struct ckpt_reader *r, struct grid_dec_state *ds,
    struct grid *gd, struct hyperlinks *hl, int is_history, u_int vp_y,
    int validate_only, char **cause)
{
	uint16_t		 rflags, cellused, cellsize;
	uint32_t		 rtime;
	struct osc133_data	 osc;
	u_int			 col = 0;
	uint8_t			 op, slot, sflags, width, ulen;
	uint16_t		 sattr;
	int32_t			 fg, bg, us;
	uint64_t		 cnt, id;

	memset(&osc, 0, sizeof osc);
	if (ckpt_get_u16(r, &rflags, cause) != 0 ||
	    ckpt_get_u32(r, &rtime, cause) != 0)
		return (-1);
	if (rflags & GRID_LINE_OSC133_FLAGS) {
		if (ckpt_get_u16(r, &osc.prompt_col, cause) != 0 ||
		    ckpt_get_u16(r, &osc.cmd_col, cause) != 0 ||
		    ckpt_get_u16(r, &osc.out_start_col, cause) != 0 ||
		    ckpt_get_u16(r, &osc.out_end_col, cause) != 0 ||
		    ckpt_get_u8(r, &osc.exit_status, cause) != 0)
			return (-1);
	}
	if (ckpt_get_u16(r, &cellused, cause) != 0 ||
	    ckpt_get_u16(r, &cellsize, cause) != 0)
		return (-1);
	if (cellsize > CLIENT_MAX_TERM_SIZE || cellused > cellsize) {
		xasprintf(cause, "grid row cellused=%u cellsize=%u invalid",
		    cellused, cellsize);
		return (-1);
	}
	if (!validate_only && cellsize != 0)
		grid_dec_ensure_row(ds, cellsize);

	while (col < cellsize) {
		if (ckpt_get_u8(r, &op, cause) != 0)
			return (-1);
		switch (op) {
		case GRID_OP_SET_STYLE:
			if (ckpt_get_u8(r, &slot, cause) != 0 ||
			    ckpt_get_u16(r, &sattr, cause) != 0 ||
			    ckpt_get_u8(r, &sflags, cause) != 0 ||
			    ckpt_get_i32(r, &fg, cause) != 0 ||
			    ckpt_get_i32(r, &bg, cause) != 0 ||
			    ckpt_get_i32(r, &us, cause) != 0 ||
			    ckpt_get_varint(r, &id, cause) != 0)
				return (-1);
			if (slot >= GRID_STYLE_SLOTS) {
				xasprintf(cause, "bad grid style slot %u",
				    slot);
				return (-1);
			}
			ds->styles[slot].attr = sattr;
			ds->styles[slot].flags = sflags;
			ds->styles[slot].fg = fg;
			ds->styles[slot].bg = bg;
			ds->styles[slot].us = us;
			ds->styles[slot].link = (u_int)id;
			ds->style_valid[slot] = 1;
			ds->cur_style = slot;
			break;
		case GRID_OP_USE_STYLE:
			if (ckpt_get_u8(r, &slot, cause) != 0)
				return (-1);
			if (slot >= GRID_STYLE_SLOTS || !ds->style_valid[slot]) {
				xasprintf(cause, "invalid grid style slot %u",
				    slot);
				return (-1);
			}
			ds->cur_style = slot;
			break;
		case GRID_OP_DEF_LINK: {
			char	*id_str = NULL, *uri_str = NULL;

			if (ckpt_get_varint(r, &id, cause) != 0 ||
			    ckpt_get_str(r, &id_str, 4096, cause) != 0 ||
			    ckpt_get_str(r, &uri_str, 4096, cause) != 0) {
				free(id_str);
				free(uri_str);
				return (-1);
			}
			if (id == 0 || id > 65536) {
				free(id_str);
				free(uri_str);
				xasprintf(cause, "bad hyperlink id %llu",
				    (unsigned long long)id);
				return (-1);
			}
			if (!validate_only && hl != NULL) {
				grid_dec_ensure_link(ds, (size_t)id);
				ds->link_tab[id] = hyperlinks_put(hl, uri_str,
				    id_str);
			}
			free(id_str);
			free(uri_str);
			break;
		}
		case GRID_OP_DEF_UTF8: {
			struct utf8_data	ud;

			memset(&ud, 0, sizeof ud);
			if (ckpt_get_varint(r, &id, cause) != 0 ||
			    ckpt_get_u8(r, &width, cause) != 0 ||
			    ckpt_get_u8(r, &ulen, cause) != 0)
				return (-1);
			if (id == 0 || id > 1048576 || ulen < 4 ||
			    ulen > UTF8_SIZE) {
				xasprintf(cause,
				    "bad DEF_UTF8 id=%llu len=%u",
				    (unsigned long long)id, ulen);
				return (-1);
			}
			if (ckpt_get_bytes(r, ud.data, ulen, cause) != 0)
				return (-1);
			ud.size = ulen;
			ud.have = ulen;
			ud.width = width;
			grid_dec_ensure_utf8(ds, (size_t)id);
			ds->utf8_tab[id] = ud;
			break;
		}
		case GRID_OP_PADDING:
			if (ckpt_get_varint(r, &cnt, cause) != 0)
				return (-1);
			if (cnt == 0 || cnt > (uint64_t)(cellsize - col)) {
				xasprintf(cause, "padding run overflows row");
				return (-1);
			}
			if (!validate_only) {
				u_int	k;

				for (k = 0; k < (u_int)cnt; k++) {
					struct grid_cell *gc =
					    &ds->row_cells[col + k];

					memset(gc, 0, sizeof *gc);
					gc->data.data[0] = '!';
					gc->flags = GRID_FLAG_PADDING;
					gc->fg = 8;
					gc->bg = 8;
					gc->us = 8;
				}
			}
			col += (u_int)cnt;
			break;
		case GRID_OP_TAB_CELL:
			if (ds->cur_style < 0) {
				xasprintf(cause, "TAB_CELL before style");
				return (-1);
			}
			if (ckpt_get_u8(r, &width, cause) != 0)
				return (-1);
			if (!validate_only) {
				struct grid_cell *gc = &ds->row_cells[col];

				memset(gc, 0, sizeof *gc);
				apply_style_to_cell(gc,
				    &ds->styles[ds->cur_style], ds);
				gc->flags |= GRID_FLAG_TAB;
				gc->data.data[0] = ' ';
				gc->data.size = 1;
				gc->data.have = 1;
				gc->data.width = width;
			}
			col++;
			break;
		case GRID_OP_RLE_BLANK:
			if (ds->cur_style < 0) {
				xasprintf(cause, "RLE_BLANK before style");
				return (-1);
			}
			if (ckpt_get_varint(r, &cnt, cause) != 0)
				return (-1);
			if (cnt == 0 || cnt > (uint64_t)(cellsize - col)) {
				xasprintf(cause, "RLE_BLANK overflows row");
				return (-1);
			}
			if (!validate_only) {
				struct grid_cell	tpl;
				u_int			k;

				memset(&tpl, 0, sizeof tpl);
				apply_style_to_cell(&tpl,
				    &ds->styles[ds->cur_style], ds);
				tpl.data.data[0] = ' ';
				tpl.data.size = 1;
				tpl.data.have = 1;
				tpl.data.width = 1;
				for (k = 0; k < (u_int)cnt; k++)
					ds->row_cells[col + k] = tpl;
			}
			col += (u_int)cnt;
			break;
		case GRID_OP_ASCII_RUN: {
			u_char		buf[256];
			uint64_t	left;
			size_t		take, k;
			struct grid_cell tpl;

			if (ds->cur_style < 0) {
				xasprintf(cause, "ASCII_RUN before style");
				return (-1);
			}
			if (ckpt_get_varint(r, &cnt, cause) != 0)
				return (-1);
			if (cnt == 0 || cnt > (uint64_t)(cellsize - col)) {
				xasprintf(cause, "ASCII_RUN overflows row");
				return (-1);
			}
			memset(&tpl, 0, sizeof tpl);
			if (!validate_only) {
				apply_style_to_cell(&tpl,
				    &ds->styles[ds->cur_style], ds);
				tpl.data.size = 1;
				tpl.data.have = 1;
				tpl.data.width = 1;
			}
			left = cnt;
			while (left != 0) {
				take = left < sizeof buf ? (size_t)left :
				    sizeof buf;
				if (ckpt_get_bytes(r, buf, take, cause) != 0)
					return (-1);
				if (!validate_only) {
					for (k = 0; k < take; k++) {
						tpl.data.data[0] = buf[k];
						ds->row_cells[col++] = tpl;
					}
				} else
					col += (u_int)take;
				left -= take;
			}
			break;
		}
		case GRID_OP_UTF8_INLINE: {
			u_char	ubuf[3];

			if (ds->cur_style < 0) {
				xasprintf(cause, "UTF8_INLINE before style");
				return (-1);
			}
			if (ckpt_get_u8(r, &width, cause) != 0 ||
			    ckpt_get_u8(r, &ulen, cause) != 0)
				return (-1);
			if (ulen > 3) {
				xasprintf(cause, "bad UTF8_INLINE len %u",
				    ulen);
				return (-1);
			}
			if (ulen != 0 &&
			    ckpt_get_bytes(r, ubuf, ulen, cause) != 0)
				return (-1);
			if (!validate_only) {
				struct grid_cell *gc = &ds->row_cells[col];

				memset(gc, 0, sizeof *gc);
				apply_style_to_cell(gc,
				    &ds->styles[ds->cur_style], ds);
				if (ulen != 0)
					memcpy(gc->data.data, ubuf, ulen);
				gc->data.size = ulen;
				gc->data.have = ulen;
				gc->data.width = width;
			}
			col++;
			break;
		}
		case GRID_OP_UTF8_REF:
			if (ds->cur_style < 0) {
				xasprintf(cause, "UTF8_REF before style");
				return (-1);
			}
			if (ckpt_get_varint(r, &id, cause) != 0)
				return (-1);
			if (id == 0 || id >= ds->utf8_cap ||
			    ds->utf8_tab[id].size == 0) {
				xasprintf(cause, "undefined UTF8_REF %llu",
				    (unsigned long long)id);
				return (-1);
			}
			if (!validate_only) {
				struct grid_cell *gc = &ds->row_cells[col];

				memset(gc, 0, sizeof *gc);
				apply_style_to_cell(gc,
				    &ds->styles[ds->cur_style], ds);
				gc->data = ds->utf8_tab[id];
			}
			col++;
			break;
		default:
			xasprintf(cause, "unknown grid opcode 0x%02x", op);
			return (-1);
		}
	}

	if (!validate_only)
		grid_restore_line(gd, is_history, vp_y, ds->row_cells,
		    cellsize, cellused, rflags, rtime,
		    (rflags & GRID_LINE_OSC133_FLAGS) ? &osc : NULL);
	return (0);
}

static int
decode_one_grid(struct ckpt_reader *r, struct restart_staging *st,
    int validate_only, char **cause)
{
	uint32_t		 tid, gflags, sx, sy, hsize, hlimit, hscrolled;
	uint8_t			 slot;
	struct stg_term		*t;
	struct grid		*gd = NULL;
	struct hyperlinks	*hl = NULL;
	struct grid_dec_state	 ds;
	u_int			 total_rows, y, end;
	uint16_t		 blk;

	if (ckpt_get_u32(r, &tid, cause) != 0 ||
	    ckpt_get_u8(r, &slot, cause) != 0 ||
	    ckpt_get_u32(r, &gflags, cause) != 0 ||
	    ckpt_get_u32(r, &sx, cause) != 0 ||
	    ckpt_get_u32(r, &sy, cause) != 0 ||
	    ckpt_get_u32(r, &hsize, cause) != 0 ||
	    ckpt_get_u32(r, &hlimit, cause) != 0 ||
	    ckpt_get_u32(r, &hscrolled, cause) != 0)
		return (-1);

	if (slot != RESTART_GRID_SLOT_PRIMARY && slot != RESTART_GRID_SLOT_ALT) {
		xasprintf(cause, "bad grid slot %u", slot);
		return (-1);
	}
	if (sx == 0 || sx > CLIENT_MAX_TERM_SIZE ||
	    sy == 0 || sy > CLIENT_MAX_TERM_SIZE ||
	    hsize > GRID_MAX_ROWS || (uint64_t)hsize + sy > GRID_MAX_ROWS) {
		xasprintf(cause, "invalid grid dims %ux%u hsize=%u",
		    sx, sy, hsize);
		return (-1);
	}

	t = restart_staging_find_term(st, tid);
	if (t == NULL) {
		xasprintf(cause, "GRID references unknown term %u", tid);
		return (-1);
	}

	if (!validate_only) {
		if (t->hyperlinks == NULL)
			t->hyperlinks = hyperlinks_init();
		hl = t->hyperlinks;
		gd = grid_create(sx, sy, hlimit);
		gd->flags = (int)(gflags & GRID_HISTORY);
		gd->hscrolled = hscrolled;
	}

	memset(&ds, 0, sizeof ds);
	ds.cur_style = -1;

	total_rows = hsize + sy;
	y = 0;
	while (y < total_rows) {
		if (ckpt_get_u16(r, &blk, cause) != 0)
			goto fail;
		if (blk == 0 || blk > total_rows - y) {
			xasprintf(cause, "bad grid row block size %u", blk);
			goto fail;
		}
		end = y + blk;
		for (; y < end; y++) {
			int	is_hist = (y < hsize);
			u_int	vp_y = is_hist ? 0 : (y - hsize);

			if (decode_one_row(r, &ds, gd, hl, is_hist, vp_y,
			    validate_only, cause) != 0)
				goto fail;
		}
	}

	grid_dec_free(&ds);
	if (!validate_only) {
		if (slot == RESTART_GRID_SLOT_PRIMARY) {
			if (t->primary_grid != NULL)
				grid_destroy(t->primary_grid);
			t->primary_grid = gd;
		} else {
			if (t->alt_grid != NULL)
				grid_destroy(t->alt_grid);
			t->alt_grid = gd;
		}
	}
	return (0);

fail:
	grid_dec_free(&ds);
	if (gd != NULL)
		grid_destroy(gd);
	return (-1);
}

static int
decode_grid_section(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, int validate_only, char **cause)
{
	uint64_t	count, i;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > 131072) {
		xasprintf(cause, "too many GRID entries (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	for (i = 0; i < count; i++) {
		if (decode_one_grid(r, st, validate_only, cause) != 0)
			return (-1);
	}
	return (0);
}

static const struct restart_section_ops sec_grid = {
	.fourcc = "GRID", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 100,
	.encode = encode_grid_section, .decode = decode_grid_section
};

void
restart_codec_grid_register(void)
{
	restart_register_section(&sec_grid);
}
