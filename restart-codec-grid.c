/* $OpenBSD$ */

/*
 * High-speed streaming GRID checkpoint codec (Firewall 2).
 *
 * Uses only logical compact row iteration (grid_read_row_cells) on encode and
 * logical run-based row building (grid_builder_*) on decode, completely
 * decoupled from grid-lines.c radix internals, xpool slabs, and process-local
 * utf8_items indices.
 *
 * Wire opcodes per row:
 *   0x01 OP_SET_STYLE   : slot(u8), attr(u16), flags(u8), fg(i32), bg(i32),
 *                         us(i32), link(varint)
 *   0x02 OP_USE_STYLE   : slot(u8)
 *   0x03 OP_ASCII_RUN   : len(varint), bytes[len]
 *   0x04 OP_RLE_BLANK   : count(varint)
 *   0x05 OP_UTF8_INLINE : width(u8), len(u8, 0..3), bytes[len]
 *   0x06 OP_DEF_UTF8    : ckpt_id(varint), width(u8), len(u8, 4..31), bytes[len]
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
#define GRID_BLOCK_ROWS		4096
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

/* Fast flat scratch buffer for row encoding (one ckpt_put_bytes per row). */
struct row_enc_buf {
	u_char	*data;
	size_t	 len;
	size_t	 cap;
};

static void
rb_init(struct row_enc_buf *b)
{
	b->cap = 4096;
	b->data = xmalloc(b->cap);
	b->len = 0;
}

static void
rb_free(struct row_enc_buf *b)
{
	free(b->data);
	b->data = NULL;
	b->len = b->cap = 0;
}

static void
rb_grow(struct row_enc_buf *b, size_t need)
{
	size_t	ncap = b->cap == 0 ? 4096 : b->cap;

	while (ncap < b->len + need)
		ncap *= 2;
	b->data = xrealloc(b->data, ncap);
	b->cap = ncap;
}

static inline void
rb_ensure(struct row_enc_buf *b, size_t need)
{
	if (b->len + need > b->cap)
		rb_grow(b, need);
}

static inline void
rb_u8(struct row_enc_buf *b, uint8_t v)
{
	rb_ensure(b, 1);
	b->data[b->len++] = v;
}

static inline void
rb_u16(struct row_enc_buf *b, uint16_t v)
{
	u_char	*p;

	rb_ensure(b, 2);
	p = b->data + b->len;
	p[0] = (u_char)(v & 0xffU);
	p[1] = (u_char)((v >> 8) & 0xffU);
	b->len += 2;
}

static inline void
rb_u32(struct row_enc_buf *b, uint32_t v)
{
	u_char	*p;

	rb_ensure(b, 4);
	p = b->data + b->len;
	p[0] = (u_char)(v & 0xffU);
	p[1] = (u_char)((v >> 8) & 0xffU);
	p[2] = (u_char)((v >> 16) & 0xffU);
	p[3] = (u_char)((v >> 24) & 0xffU);
	b->len += 4;
}

static inline void
rb_varint(struct row_enc_buf *b, uint64_t v)
{
	u_char	*p;

	rb_ensure(b, 10);
	p = b->data + b->len;
	if (v < 0x80U) {
		p[0] = (u_char)v;
		b->len += 1;
		return;
	}
	do {
		u_char	byte = (u_char)(v & 0x7fU);

		v >>= 7;
		if (v != 0)
			byte |= 0x80U;
		*p++ = byte;
	} while (v != 0);
	b->len = (size_t)(p - b->data);
}

static inline void
rb_bytes(struct row_enc_buf *b, const void *src, size_t n)
{
	if (n == 0)
		return;
	rb_ensure(b, n);
	memcpy(b->data + b->len, src, n);
	b->len += n;
}

static void
rb_str(struct row_enc_buf *b, const char *s)
{
	size_t	len;

	if (s == NULL)
		s = "";
	len = strlen(s);
	rb_varint(b, len);
	rb_bytes(b, s, len);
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

static inline int
style_equal(const struct grid_style_key *a, const struct grid_style_key *b)
{
	return (a->attr == b->attr && a->flags == b->flags && a->fg == b->fg &&
	    a->bg == b->bg && a->us == b->us && a->link == b->link);
}

static void
style_lru_emit(struct row_enc_buf *rb, struct style_lru *lru,
    const struct grid_style_key *want)
{
	int		i, victim = 0;
	uint64_t	oldest = UINT64_MAX;

	if (lru->cur >= 0 && lru->valid[lru->cur] &&
	    style_equal(&lru->slots[lru->cur], want)) {
		lru->stamp[lru->cur] = ++lru->tick;
		return;
	}
	for (i = 0; i < GRID_STYLE_SLOTS; i++) {
		if (lru->valid[i] && style_equal(&lru->slots[i], want)) {
			lru->cur = i;
			lru->stamp[i] = ++lru->tick;
			rb_u8(rb, GRID_OP_USE_STYLE);
			rb_u8(rb, (uint8_t)i);
			return;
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

	rb_u8(rb, GRID_OP_SET_STYLE);
	rb_u8(rb, (uint8_t)victim);
	rb_u16(rb, want->attr);
	rb_u8(rb, want->flags);
	rb_u32(rb, (uint32_t)want->fg);
	rb_u32(rb, (uint32_t)want->bg);
	rb_u32(rb, (uint32_t)want->us);
	rb_varint(rb, want->link);
}

/* Strip per-cell storage flags that are reconstructed from content. */
static inline u_char
cell_style_flags(u_char flags)
{
	return (flags & (GRID_FLAG_NOPALETTE|GRID_FLAG_CLEARED));
}

/* Extract cell style key, emitting OP_DEF_LINK on first sight of a hyperlink. */
static inline void
cell_get_style(struct row_enc_buf *rb, const struct grid_row_cell *rc,
    struct hyperlinks *hl, struct u32_map *link_map,
    struct grid_style_key *out)
{
	int		 is_new;
	u_int		 ckpt_link = 0;
	const char	*id_str = NULL, *uri_str = NULL;

	if (rc->link != 0 && hl != NULL) {
		ckpt_link = u32_map_get_or_add(link_map, rc->link, &is_new);
		if (is_new) {
			if (hyperlinks_get_entry(hl, rc->link, &id_str,
			    &uri_str)) {
				rb_u8(rb, GRID_OP_DEF_LINK);
				rb_varint(rb, ckpt_link);
				rb_str(rb, id_str != NULL ? id_str : "");
				rb_str(rb, uri_str != NULL ? uri_str : "");
			} else {
				ckpt_link = 0;
			}
		}
	}
	out->attr = rc->attr;
	out->flags = cell_style_flags(rc->flags);
	out->fg = rc->fg;
	out->bg = rc->bg;
	out->us = rc->us;
	out->link = ckpt_link;
}

static inline int
cell_same_style(const struct grid_row_cell *a, const struct grid_row_cell *b,
    u_char a_sflags)
{
	return (b->attr == a->attr &&
	    cell_style_flags(b->flags) == a_sflags &&
	    b->fg == a->fg && b->bg == a->bg && b->us == a->us &&
	    b->link == a->link);
}

static int
encode_one_row(struct ckpt_writer *w, struct row_enc_buf *rb,
    const struct grid *gd, u_int y, struct hyperlinks *hl,
    struct style_lru *lru, struct u32_map *utf8_map, struct u32_map *link_map,
    struct grid_row_cell **row_cells_ptr, u_int *row_cap_ptr, char **cause)
{
	struct grid_row_cell	*cells = *row_cells_ptr;
	u_int			 cap = *row_cap_ptr;
	u_int			 x, cellused = 0, cellsize, run, rtime = 0;
	u_short			 rflags = 0;
	struct osc133_data	 osc;
	struct grid_style_key	 sk;

	cellsize = grid_read_row_cells(gd, y, cells, cap, &cellused, &rflags,
	    &rtime, &osc);
	if (cellsize > cap) {
		cap = cellsize;
		cells = xreallocarray(cells, cap, sizeof *cells);
		*row_cells_ptr = cells;
		*row_cap_ptr = cap;
		cellsize = grid_read_row_cells(gd, y, cells, cap, &cellused,
		    &rflags, &rtime, &osc);
	}

	rb->len = 0;
	rb_u16(rb, rflags);
	rb_u32(rb, rtime);
	if (rflags & GRID_LINE_OSC133_FLAGS) {
		rb_u16(rb, osc.prompt_col);
		rb_u16(rb, osc.cmd_col);
		rb_u16(rb, osc.out_start_col);
		rb_u16(rb, osc.out_end_col);
		rb_u8(rb, osc.exit_status);
	}
	rb_u16(rb, (uint16_t)cellused);
	rb_u16(rb, (uint16_t)cellsize);

	x = 0;
	while (x < cellsize) {
		const struct grid_row_cell	*rc = &cells[x];

		cell_get_style(rb, rc, hl, link_map, &sk);
		style_lru_emit(rb, lru, &sk);

		/* Padding run (right half of wide character), preserving style. */
		if (rc->flags & GRID_FLAG_PADDING) {
			run = 1;
			while (x + run < cellsize &&
			    (cells[x + run].flags & GRID_FLAG_PADDING) &&
			    cell_same_style(rc, &cells[x + run], sk.flags))
				run++;
			rb_u8(rb, GRID_OP_PADDING);
			rb_varint(rb, run);
			x += run;
			continue;
		}

		/* Tab cell. */
		if (rc->flags & GRID_FLAG_TAB) {
			u_int	tw = (u_int)rc->uc;

			if (tw == 0)
				tw = 1;
			if (tw > UTF8_SIZE)
				tw = UTF8_SIZE;
			rb_u8(rb, GRID_OP_TAB_CELL);
			rb_u8(rb, (uint8_t)tw);
			x++;
			continue;
		}

		/* Blank space RLE (>= 4 spaces of same style). */
		if (rc->is_ascii && (rc->uc & 0xffU) == ' ') {
			run = 1;
			while (x + run < cellsize) {
				const struct grid_row_cell *rc2 =
				    &cells[x + run];

				if (!rc2->is_ascii ||
				    (rc2->uc & 0xffU) != ' ' ||
				    !cell_same_style(rc, rc2, sk.flags))
					break;
				run++;
			}
			if (run >= 4) {
				rb_u8(rb, GRID_OP_RLE_BLANK);
				rb_varint(rb, run);
				x += run;
				continue;
			}
		}

		/* Contiguous ASCII run with identical style. */
		if (rc->is_ascii) {
			u_int	start = x, n;
			u_char	*dst;

			x++;
			while (x < cellsize) {
				const struct grid_row_cell *rc2 = &cells[x];

				if (!rc2->is_ascii ||
				    !cell_same_style(rc, rc2, sk.flags))
					break;
				/* Yield to RLE if 4+ spaces begin here. */
				if ((rc2->uc & 0xffU) == ' ' &&
				    x + 3 < cellsize &&
				    cells[x + 1].is_ascii &&
				    (cells[x + 1].uc & 0xffU) == ' ' &&
				    cells[x + 2].is_ascii &&
				    (cells[x + 2].uc & 0xffU) == ' ' &&
				    cells[x + 3].is_ascii &&
				    (cells[x + 3].uc & 0xffU) == ' ' &&
				    cell_same_style(rc, &cells[x + 1],
				    sk.flags) &&
				    cell_same_style(rc, &cells[x + 2],
				    sk.flags) &&
				    cell_same_style(rc, &cells[x + 3],
				    sk.flags))
					break;
				x++;
			}
			n = x - start;
			rb_u8(rb, GRID_OP_ASCII_RUN);
			rb_varint(rb, n);
			rb_ensure(rb, n);
			dst = rb->data + rb->len;
			for (run = 0; run < n; run++)
				dst[run] = (u_char)(cells[start + run].uc &
				    0xffU);
			rb->len += n;
			continue;
		}

		/* Inline 0..3 byte UTF-8 (CJK BMP & control bytes), zero lookup. */
		{
			u_int	ulen = UTF8_GET_SIZE(rc->uc);
			u_int	uwidth = UTF8_GET_WIDTH(rc->uc);

			if (ulen <= 3) {
				u_char	ub[3];

				ub[0] = (u_char)(rc->uc & 0xffU);
				ub[1] = (u_char)((rc->uc >> 8) & 0xffU);
				ub[2] = (u_char)((rc->uc >> 16) & 0xffU);
				rb_u8(rb, GRID_OP_UTF8_INLINE);
				rb_u8(rb, (uint8_t)uwidth);
				rb_u8(rb, (uint8_t)ulen);
				if (ulen != 0)
					rb_bytes(rb, ub, ulen);
				x++;
				continue;
			}
		}

		/* 4..31 byte UTF-8 (Emoji/ZWJ/combining): inline checkpoint dict. */
		{
			int		is_new = 0;
			u_int		cid;

			cid = u32_map_get_or_add(utf8_map, (u_int)rc->uc,
			    &is_new);
			if (is_new) {
				struct utf8_data	ud;

				utf8_to_data(rc->uc, &ud);
				rb_u8(rb, GRID_OP_DEF_UTF8);
				rb_varint(rb, cid);
				rb_u8(rb, ud.width);
				rb_u8(rb, ud.size);
				rb_bytes(rb, ud.data, ud.size);
			}
			rb_u8(rb, GRID_OP_UTF8_REF);
			rb_varint(rb, cid);
			x++;
		}
	}

	return (ckpt_put_bytes(w, rb->data, rb->len, cause));
}

struct replay_link_acc {
	struct hyperlinks	*hl;
	struct u32_map		*pane_named;
	uint64_t		*total;
};

static void
grid_account_replay_link(struct hyperlinks *hl, u_int inner,
    struct u32_map *pane_named, uint64_t *total)
{
	const char	*id_str = NULL, *uri_str = NULL;
	int		 is_new = 0;

	if (hl == NULL || inner == 0)
		return;
	if (!hyperlinks_get_entry(hl, inner, &id_str, &uri_str))
		return;
	if (id_str == NULL || *id_str == '\0') {
		(*total)++;
	} else {
		u32_map_get_or_add(pane_named, inner, &is_new);
		if (is_new)
			(*total)++;
	}
}

static void
grid_account_os66_link_cb(u_int inner, void *arg)
{
	struct replay_link_acc *acc = arg;

	grid_account_replay_link(acc->hl, inner, acc->pane_named, acc->total);
}

static int
encode_one_grid(struct ckpt_writer *w, u_int term_id, uint8_t slot,
    struct grid *gd, struct hyperlinks *hl, struct u32_map *pane_named,
    uint64_t *replay_links, char **cause)
{
	struct style_lru	 lru;
	struct u32_map		 utf8_map, link_map;
	struct row_enc_buf	 rb;
	struct grid_row_cell	*row_cells;
	u_int			 row_cap, total_rows, y, end, blk;
	size_t			 si;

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
	rb_init(&rb);
	row_cap = gd->sx < 256 ? 256 : gd->sx;
	row_cells = xcalloc(row_cap, sizeof *row_cells);

	y = 0;
	while (y < total_rows) {
		blk = total_rows - y;
		if (blk > GRID_BLOCK_ROWS)
			blk = GRID_BLOCK_ROWS;
		if (ckpt_put_u16(w, (uint16_t)blk, cause) != 0)
			goto fail;
		end = y + blk;
		for (; y < end; y++) {
			if (encode_one_row(w, &rb, gd, y, hl, &lru, &utf8_map,
			    &link_map, &row_cells, &row_cap, cause) != 0)
				goto fail;
		}
	}

	if (pane_named != NULL && replay_links != NULL && hl != NULL) {
		for (si = 0; si < link_map.cap; si++) {
			if (!link_map.slots[si].used)
				continue;
			grid_account_replay_link(hl, link_map.slots[si].key,
			    pane_named, replay_links);
		}
	}

	free(row_cells);
	rb_free(&rb);
	u32_map_free(&utf8_map);
	u32_map_free(&link_map);
	return (0);

fail:
	free(row_cells);
	rb_free(&rb);
	u32_map_free(&utf8_map);
	u32_map_free(&link_map);
	return (-1);
}

struct grid_str_set {
	char	**slots;
	size_t	  cap;
	size_t	  count;
};

static uint64_t
grid_str_hash(const char *s)
{
	uint64_t h = 1469598103934665603ULL;

	while (*s != '\0') {
		h ^= (u_char)*s++;
		h *= 1099511628211ULL;
	}
	return (h);
}

static void
grid_str_set_free(struct grid_str_set *ss)
{
	size_t i;

	for (i = 0; i < ss->cap; i++)
		free(ss->slots[i]);
	free(ss->slots);
	ss->slots = NULL;
	ss->cap = ss->count = 0;
}

static void
grid_str_set_insert_cb(const char *s, void *arg)
{
	struct grid_str_set	*ss = arg;
	size_t			 idx, ncap, i;
	char			**nslots;

	if (s == NULL || *s == '\0')
		return;
	if (ss->cap == 0 || (ss->count + 1) * 2 >= ss->cap) {
		ncap = ss->cap == 0 ? 32 : ss->cap * 2;
		nslots = xcalloc(ncap, sizeof *nslots);
		for (i = 0; i < ss->cap; i++) {
			if (ss->slots[i] == NULL)
				continue;
			idx = (size_t)(grid_str_hash(ss->slots[i]) & (ncap - 1));
			while (nslots[idx] != NULL)
				idx = (idx + 1) & (ncap - 1);
			nslots[idx] = ss->slots[i];
		}
		free(ss->slots);
		ss->slots = nslots;
		ss->cap = ncap;
	}
	idx = (size_t)(grid_str_hash(s) & (ss->cap - 1));
	while (ss->slots[idx] != NULL) {
		if (strcmp(ss->slots[idx], s) == 0)
			return;
		idx = (idx + 1) & (ss->cap - 1);
	}
	ss->slots[idx] = xstrdup(s);
	ss->count++;
}

static void
grid_visit_style_value(const char *val, struct grid_str_set *ss)
{
	char *expanded;

	if (val == NULL || *val == '\0')
		return;
	if (strstr(val, "#{") != NULL) {
		expanded = format_single(NULL, val, NULL, NULL, NULL, NULL);
		style_visit_links(expanded, grid_str_set_insert_cb, ss);
		free(expanded);
	} else {
		style_visit_links(val, grid_str_set_insert_cb, ss);
	}
}

static void
grid_collect_option_style_links(struct options *oo, struct grid_str_set *ss)
{
	struct options_entry		*o;
	struct options_array_item	*a;
	const struct options_table_entry *oe;
	char				*val;

	if (oo == NULL)
		return;
	for (o = options_first(oo); o != NULL; o = options_next(o)) {
		oe = options_table_entry(o);
		if (oe == NULL || !(oe->flags & OPTIONS_TABLE_IS_STYLE))
			continue;
		if (options_is_array(o)) {
			for (a = options_array_first(o); a != NULL;
			    a = options_array_next(a)) {
				val = options_to_string(o,
				    options_array_item_key(a), 0);
				grid_visit_style_value(val, ss);
				free(val);
			}
		} else {
			val = options_to_string(o, NULL, 0);
			grid_visit_style_value(val, ss);
			free(val);
		}
	}
}

static int
encode_grid_section(struct ckpt_writer *w,
    __unused const struct restart_encode_ctx *ctx, char **cause)
{
	struct session		*s;
	struct window		*win;
	struct window_pane	*wp;
	struct grid_str_set	 style_links;
	uint64_t		 count = 0, replay_links = 0, style_demand;

	memset(&style_links, 0, sizeof style_links);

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
			struct u32_map		pane_named;
			struct replay_link_acc	acc;
			u_int			cl = 0, ocl = 0;

			u32_map_init(&pane_named);
			if (encode_one_grid(w, wp->id,
			    RESTART_GRID_SLOT_PRIMARY, wp->base.grid,
			    wp->base.hyperlinks, &pane_named, &replay_links,
			    cause) != 0) {
				u32_map_free(&pane_named);
				return (-1);
			}
			if (wp->base.saved_grid != NULL) {
				if (encode_one_grid(w, wp->id,
				    RESTART_GRID_SLOT_ALT,
				    wp->base.saved_grid, wp->base.hyperlinks,
				    &pane_named, &replay_links, cause) != 0) {
					u32_map_free(&pane_named);
					return (-1);
				}
			}
			/* Account non-grid hyperlink replay insertions (TERM/INPT/OS66). */
			grid_account_replay_link(wp->base.hyperlinks,
			    wp->base.saved_cell.link, &pane_named,
			    &replay_links);
			input_checkpoint_links(wp->ictx, &cl, &ocl);
			grid_account_replay_link(wp->base.hyperlinks, cl,
			    &pane_named, &replay_links);
			grid_account_replay_link(wp->base.hyperlinks, ocl,
			    &pane_named, &replay_links);
			acc.hl = wp->base.hyperlinks;
			acc.pane_named = &pane_named;
			acc.total = &replay_links;
			text_sizing_checkpoint_visit_links(wp->base.grid,
			    grid_account_os66_link_cb, &acc);
			text_sizing_checkpoint_visit_links(wp->base.saved_grid,
			    grid_account_os66_link_cb, &acc);
			u32_map_free(&pane_named);
		}
	}
	grid_collect_option_style_links(global_options, &style_links);
	grid_collect_option_style_links(global_s_options, &style_links);
	grid_collect_option_style_links(global_w_options, &style_links);
	RB_FOREACH(s, sessions, &sessions)
		grid_collect_option_style_links(s->options, &style_links);
	RB_FOREACH(win, windows, &windows) {
		grid_collect_option_style_links(win->options, &style_links);
		TAILQ_FOREACH(wp, &win->panes, entry)
			grid_collect_option_style_links(wp->options,
			    &style_links);
	}
	style_demand = style_links.count;
	grid_str_set_free(&style_links);
	replay_links += style_demand;
	if (replay_links > 5000) {
		xasprintf(cause, "checkpoint hyperlink replay demand (%llu) "
		    "exceeds 5000 compatibility limit",
		    (unsigned long long)replay_links);
		return (-1);
	}
	return (0);
}

/*
 * Fast buffered reader window backed directly by ckpt_reader's 256 KiB buffer.
 */
struct grid_in {
	struct ckpt_reader	*r;
	const u_char		*start;
	const u_char		*p;
	const u_char		*end;
};

static inline void
gin_refresh(struct grid_in *g)
{
	size_t	avail;

	avail = ckpt_reader_peek(g->r, &g->start);
	g->p = g->start;
	g->end = g->start + avail;
}

static inline void
gin_begin(struct grid_in *g, struct ckpt_reader *r)
{
	g->r = r;
	gin_refresh(g);
}

static inline void
gin_sync(struct grid_in *g)
{
	if (g->p > g->start) {
		ckpt_reader_consume(g->r, (size_t)(g->p - g->start));
		g->start = g->p;
	}
}

static inline int
gin_u8(struct grid_in *g, uint8_t *v, char **cause)
{
	if (g->p < g->end) {
		*v = *g->p++;
		return (0);
	}
	gin_sync(g);
	if (ckpt_get_u8(g->r, v, cause) != 0)
		return (-1);
	gin_refresh(g);
	return (0);
}

static inline int
gin_u16(struct grid_in *g, uint16_t *v, char **cause)
{
	if (g->end - g->p >= 2) {
		*v = (uint16_t)g->p[0] | ((uint16_t)g->p[1] << 8);
		g->p += 2;
		return (0);
	}
	gin_sync(g);
	if (ckpt_get_u16(g->r, v, cause) != 0)
		return (-1);
	gin_refresh(g);
	return (0);
}

static inline int
gin_u32(struct grid_in *g, uint32_t *v, char **cause)
{
	if (g->end - g->p >= 4) {
		*v = (uint32_t)g->p[0] | ((uint32_t)g->p[1] << 8) |
		    ((uint32_t)g->p[2] << 16) | ((uint32_t)g->p[3] << 24);
		g->p += 4;
		return (0);
	}
	gin_sync(g);
	if (ckpt_get_u32(g->r, v, cause) != 0)
		return (-1);
	gin_refresh(g);
	return (0);
}

static inline int
gin_i32(struct grid_in *g, int32_t *v, char **cause)
{
	uint32_t	u;

	if (gin_u32(g, &u, cause) != 0)
		return (-1);
	*v = (int32_t)u;
	return (0);
}

static inline int
gin_varint(struct grid_in *g, uint64_t *v, char **cause)
{
	if (g->p < g->end && (*g->p & 0x80U) == 0) {
		*v = *g->p++;
		return (0);
	}
	if (g->end - g->p >= 2 && (g->p[1] & 0x80U) == 0) {
		*v = (uint64_t)(g->p[0] & 0x7fU) |
		    ((uint64_t)g->p[1] << 7);
		g->p += 2;
		return (0);
	}
	gin_sync(g);
	if (ckpt_get_varint(g->r, v, cause) != 0)
		return (-1);
	gin_refresh(g);
	return (0);
}

static inline int
gin_bytes(struct grid_in *g, void *dst, size_t n, char **cause)
{
	if ((size_t)(g->end - g->p) >= n) {
		if (dst != NULL && n != 0)
			memcpy(dst, g->p, n);
		g->p += n;
		return (0);
	}
	gin_sync(g);
	if (ckpt_get_bytes(g->r, dst, n, cause) != 0)
		return (-1);
	gin_refresh(g);
	return (0);
}

static inline int
gin_str(struct grid_in *g, char **out, size_t max_len, char **cause)
{
	gin_sync(g);
	if (ckpt_get_str(g->r, out, max_len, cause) != 0)
		return (-1);
	gin_refresh(g);
	return (0);
}

/* Resolved checkpoint UTF-8 dictionary entry (interned once on OP_DEF_UTF8). */
struct dec_utf8_entry {
	utf8_char	uc;
	u_char		ulen;
	u_char		width;
};

/* Decoder state for one GRID payload. */
struct grid_dec_state {
	struct grid_builder_style	 styles[GRID_STYLE_SLOTS];
	uint8_t				 style_valid[GRID_STYLE_SLOTS];
	int				 cur_style;

	struct dec_utf8_entry		*utf8_tab;
	size_t				 utf8_cap;

	u_int				*link_tab;
	size_t				 link_cap;

	struct grid_line_builder	 builder;
};

static void
grid_dec_init(struct grid_dec_state *ds)
{
	memset(ds, 0, sizeof *ds);
	ds->cur_style = -1;
	grid_builder_init(&ds->builder);
}

static void
grid_dec_free(struct grid_dec_state *ds)
{
	grid_builder_free(&ds->builder);
	free(ds->utf8_tab);
	free(ds->link_tab);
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

static int
decode_one_row(struct grid_in *gin, struct grid_dec_state *ds,
    struct restart_staging *stg, struct stg_term *term,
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

	if (gin_u16(gin, &rflags, cause) != 0 ||
	    gin_u32(gin, &rtime, cause) != 0)
		return (-1);
	if (rflags & GRID_LINE_OSC133_FLAGS) {
		memset(&osc, 0, sizeof osc);
		if (gin_u16(gin, &osc.prompt_col, cause) != 0 ||
		    gin_u16(gin, &osc.cmd_col, cause) != 0 ||
		    gin_u16(gin, &osc.out_start_col, cause) != 0 ||
		    gin_u16(gin, &osc.out_end_col, cause) != 0 ||
		    gin_u8(gin, &osc.exit_status, cause) != 0)
			return (-1);
	}
	if (gin_u16(gin, &cellused, cause) != 0 ||
	    gin_u16(gin, &cellsize, cause) != 0)
		return (-1);
	if (cellsize > CLIENT_MAX_TERM_SIZE || cellused > cellsize) {
		xasprintf(cause, "grid row cellused=%u cellsize=%u invalid",
		    cellused, cellsize);
		return (-1);
	}
	if (!validate_only) {
		grid_builder_begin(&ds->builder, cellsize, cellused, rflags,
		    rtime, (rflags & GRID_LINE_OSC133_FLAGS) ? &osc : NULL);
	}

	while (col < cellsize) {
		if (gin_u8(gin, &op, cause) != 0)
			goto fail;
		switch (op) {
		case GRID_OP_SET_STYLE: {
			struct grid_builder_style *st;

			if (gin_u8(gin, &slot, cause) != 0 ||
			    gin_u16(gin, &sattr, cause) != 0 ||
			    gin_u8(gin, &sflags, cause) != 0 ||
			    gin_i32(gin, &fg, cause) != 0 ||
			    gin_i32(gin, &bg, cause) != 0 ||
			    gin_i32(gin, &us, cause) != 0 ||
			    gin_varint(gin, &id, cause) != 0)
				goto fail;
			if (slot >= GRID_STYLE_SLOTS) {
				xasprintf(cause, "bad grid style slot %u",
				    slot);
				goto fail;
			}
			if (sflags & ~(GRID_FLAG_NOPALETTE|GRID_FLAG_CLEARED)) {
				xasprintf(cause, "bad grid style flags 0x%x",
				    sflags);
				goto fail;
			}
			st = &ds->styles[slot];
			st->attr = sattr;
			st->flags = sflags;
			st->fg = fg;
			st->bg = bg;
			st->us = us;
			st->link = (!validate_only && id != 0 &&
			    id < ds->link_cap) ? ds->link_tab[id] : 0;
			if (!validate_only)
				grid_builder_prepare_style(st);
			ds->style_valid[slot] = 1;
			ds->cur_style = slot;
			break;
		}
		case GRID_OP_USE_STYLE:
			if (gin_u8(gin, &slot, cause) != 0)
				goto fail;
			if (slot >= GRID_STYLE_SLOTS || !ds->style_valid[slot]) {
				xasprintf(cause, "invalid grid style slot %u",
				    slot);
				goto fail;
			}
			ds->cur_style = slot;
			break;
		case GRID_OP_DEF_LINK: {
			char	*id_str = NULL, *uri_str = NULL;

			if (gin_varint(gin, &id, cause) != 0 ||
			    gin_str(gin, &id_str, 4096, cause) != 0 ||
			    gin_str(gin, &uri_str, 4096, cause) != 0) {
				free(id_str);
				free(uri_str);
				goto fail;
			}
			if (id == 0 || id > 65536) {
				free(id_str);
				free(uri_str);
				xasprintf(cause, "bad hyperlink id %llu",
				    (unsigned long long)id);
				goto fail;
			}
			if (!validate_only && hl != NULL) {
				grid_dec_ensure_link(ds, (size_t)id);
				ds->link_tab[id] = hyperlinks_put(hl, uri_str,
				    id_str);
			} else if (validate_only && stg != NULL && term != NULL) {
				restart_staging_account_link(stg, term, id_str,
				    uri_str);
			}
			free(id_str);
			free(uri_str);
			break;
		}
		case GRID_OP_DEF_UTF8: {
			struct utf8_data	ud;
			utf8_char		uc = 0;

			memset(&ud, 0, sizeof ud);
			if (gin_varint(gin, &id, cause) != 0 ||
			    gin_u8(gin, &width, cause) != 0 ||
			    gin_u8(gin, &ulen, cause) != 0)
				goto fail;
			if (id == 0 || id > 1048576 || ulen < 4 ||
			    ulen > 31 || width > 2) {
				xasprintf(cause,
				    "bad DEF_UTF8 id=%llu len=%u width=%u",
				    (unsigned long long)id, ulen, width);
				goto fail;
			}
			if (gin_bytes(gin, ud.data, ulen, cause) != 0)
				goto fail;
			ud.size = ulen;
			ud.have = ulen;
			ud.width = width;
			if (!validate_only)
				utf8_from_data(&ud, &uc);
			grid_dec_ensure_utf8(ds, (size_t)id);
			ds->utf8_tab[id].uc = uc;
			ds->utf8_tab[id].ulen = ulen;
			ds->utf8_tab[id].width = width;
			break;
		}
		case GRID_OP_PADDING:
			if (ds->cur_style < 0) {
				xasprintf(cause, "PADDING before style");
				goto fail;
			}
			if (gin_varint(gin, &cnt, cause) != 0)
				goto fail;
			if (cnt == 0 || cnt > (uint64_t)(cellsize - col)) {
				xasprintf(cause, "padding run overflows row");
				goto fail;
			}
			if (!validate_only)
				grid_builder_padding(&ds->builder,
				    &ds->styles[ds->cur_style], (u_int)cnt);
			col += (u_int)cnt;
			break;
		case GRID_OP_TAB_CELL:
			if (ds->cur_style < 0) {
				xasprintf(cause, "TAB_CELL before style");
				goto fail;
			}
			if (gin_u8(gin, &width, cause) != 0)
				goto fail;
			if (width == 0 || width > UTF8_SIZE) {
				xasprintf(cause, "invalid TAB_CELL width %u",
				    width);
				goto fail;
			}
			if (!validate_only)
				grid_builder_tab(&ds->builder,
				    &ds->styles[ds->cur_style], width);
			col++;
			break;
		case GRID_OP_RLE_BLANK:
			if (ds->cur_style < 0) {
				xasprintf(cause, "RLE_BLANK before style");
				goto fail;
			}
			if (gin_varint(gin, &cnt, cause) != 0)
				goto fail;
			if (cnt == 0 || cnt > (uint64_t)(cellsize - col)) {
				xasprintf(cause, "RLE_BLANK overflows row");
				goto fail;
			}
			if (!validate_only)
				grid_builder_rle_blank(&ds->builder,
				    &ds->styles[ds->cur_style], (u_int)cnt);
			col += (u_int)cnt;
			break;
		case GRID_OP_ASCII_RUN:
			if (ds->cur_style < 0) {
				xasprintf(cause, "ASCII_RUN before style");
				goto fail;
			}
			if (gin_varint(gin, &cnt, cause) != 0)
				goto fail;
			if (cnt == 0 || cnt > (uint64_t)(cellsize - col)) {
				xasprintf(cause, "ASCII_RUN overflows row");
				goto fail;
			}
			if (validate_only) {
				if (gin_bytes(gin, NULL, (size_t)cnt,
				    cause) != 0)
					goto fail;
				col += (u_int)cnt;
			} else if ((size_t)(gin->end - gin->p) >= (size_t)cnt) {
				grid_builder_ascii_run(&ds->builder,
				    &ds->styles[ds->cur_style], gin->p,
				    (u_int)cnt);
				gin->p += (size_t)cnt;
				col += (u_int)cnt;
			} else {
				u_char		buf[256];
				uint64_t	left = cnt;
				size_t		take;

				while (left != 0) {
					take = left < sizeof buf ?
					    (size_t)left : sizeof buf;
					if (gin_bytes(gin, buf, take,
					    cause) != 0)
						goto fail;
					grid_builder_ascii_run(&ds->builder,
					    &ds->styles[ds->cur_style], buf,
					    (u_int)take);
					col += (u_int)take;
					left -= take;
				}
			}
			break;
		case GRID_OP_UTF8_INLINE: {
			u_char	ubuf[3] = { 0, 0, 0 };

			if (ds->cur_style < 0) {
				xasprintf(cause, "UTF8_INLINE before style");
				goto fail;
			}
			if (gin_u8(gin, &width, cause) != 0 ||
			    gin_u8(gin, &ulen, cause) != 0)
				goto fail;
			if (ulen > 3 || width > 2) {
				xasprintf(cause,
				    "bad UTF8_INLINE len=%u width=%u",
				    ulen, width);
				goto fail;
			}
			if (ulen != 0 &&
			    gin_bytes(gin, ubuf, ulen, cause) != 0)
				goto fail;
			if (!validate_only) {
				utf8_char uc = UTF8_SET_SIZE(ulen) |
				    UTF8_SET_WIDTH(width) |
				    (utf8_char)ubuf[0] |
				    ((utf8_char)ubuf[1] << 8) |
				    ((utf8_char)ubuf[2] << 16);

				grid_builder_utf8(&ds->builder,
				    &ds->styles[ds->cur_style], uc, ulen,
				    width);
			}
			col++;
			break;
		}
		case GRID_OP_UTF8_REF:
			if (ds->cur_style < 0) {
				xasprintf(cause, "UTF8_REF before style");
				goto fail;
			}
			if (gin_varint(gin, &id, cause) != 0)
				goto fail;
			if (id == 0 || id >= ds->utf8_cap ||
			    ds->utf8_tab[id].ulen == 0) {
				xasprintf(cause, "undefined UTF8_REF %llu",
				    (unsigned long long)id);
				goto fail;
			}
			if (!validate_only)
				grid_builder_utf8(&ds->builder,
				    &ds->styles[ds->cur_style],
				    ds->utf8_tab[id].uc,
				    ds->utf8_tab[id].ulen,
				    ds->utf8_tab[id].width);
			col++;
			break;
		default:
			xasprintf(cause, "unknown grid opcode 0x%02x", op);
			goto fail;
		}
	}

	if (!validate_only)
		grid_builder_commit(&ds->builder, gd, is_history, vp_y);
	return (0);

fail:
	if (!validate_only)
		grid_builder_abort(&ds->builder);
	return (-1);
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
	struct grid_in		 gin;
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
	if (slot == RESTART_GRID_SLOT_PRIMARY) {
		if (t->has_primary_grid) {
			xasprintf(cause, "duplicate primary GRID for term %u",
			    tid);
			return (-1);
		}
		t->has_primary_grid = 1;
		t->primary_sx = sx;
		t->primary_sy = sy;
	} else {
		if (t->has_alt_grid) {
			xasprintf(cause, "duplicate alternate GRID for term %u",
			    tid);
			return (-1);
		}
		t->has_alt_grid = 1;
		t->alt_sx = sx;
		t->alt_sy = sy;
	}

	if (!validate_only) {
		if (t->hyperlinks == NULL)
			t->hyperlinks = hyperlinks_init();
		hl = t->hyperlinks;
		gd = grid_create(sx, sy, hlimit);
		gd->flags = (int)(gflags & GRID_HISTORY);
		gd->hscrolled = hscrolled;
	}

	grid_dec_init(&ds);
	gin_begin(&gin, r);

	total_rows = hsize + sy;
	y = 0;
	while (y < total_rows) {
		if (gin_u16(&gin, &blk, cause) != 0)
			goto fail;
		if (blk == 0 || blk > total_rows - y) {
			xasprintf(cause, "bad grid row block size %u", blk);
			goto fail;
		}
		end = y + blk;
		for (; y < end; y++) {
			int	is_hist = (y < hsize);
			u_int	vp_y = is_hist ? 0 : (y - hsize);

			if (decode_one_row(&gin, &ds, st, t, gd, hl, is_hist,
			    vp_y, validate_only, cause) != 0)
				goto fail;
		}
	}

	gin_sync(&gin);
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
	gin_sync(&gin);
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

	if (st->has_grid) {
		xasprintf(cause, "duplicate GRID chunk");
		return (-1);
	}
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
	st->has_grid = 1;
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
