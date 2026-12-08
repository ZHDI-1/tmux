/* $OpenBSD$ */

/*
 * Extension checkpoint codecs:
 *   - INPT (CRITICAL):  input_ctx parser state & mid-sequence buffers
 *   - OS66 (ANCILLARY): OSC 66 native text sizing blocks
 *   - IMGD (ANCILLARY): Decoded RGBA image pool (ENABLE_IMAGES)
 *   - IMGP (ANCILLARY): Grid-resident image placements & spans (ENABLE_IMAGES)
 */

#include <sys/types.h>

#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "restart-staging.h"

#define MAX_EXT_ITEMS	131072

/* =========================================================================
 * INPT (Critical): Input parser state per live terminal
 * ========================================================================= */
static int
encode_inpt(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	uint64_t		 count = 0;
	u_char			*blob;
	size_t			 blen;

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (wp->fd != -1 && wp->ictx != NULL)
				count++;
		}
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (wp->fd == -1 || wp->ictx == NULL)
				continue;
			if (input_checkpoint_encode(wp->ictx, &blob,
			    &blen) != 0) {
				xasprintf(cause,
				    "failed to encode INPT for %%%u", wp->id);
				return (-1);
			}
			if (ckpt_put_u32(w, wp->id, cause) != 0 ||
			    ckpt_put_blob(w, blob, blen, cause) != 0) {
				free(blob);
				return (-1);
			}
			free(blob);
		}
	}
	return (0);
}

static int
decode_inpt(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, int validate_only, char **cause)
{
	uint64_t	count, i;
	uint32_t	tid;
	u_char		*blob;
	size_t		 blen;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_EXT_ITEMS) {
		xasprintf(cause, "too many INPT records");
		return (-1);
	}
	for (i = 0; i < count; i++) {
		struct stg_term	*t;

		if (ckpt_get_u32(r, &tid, cause) != 0 ||
		    ckpt_get_blob(r, &blob, &blen, 0, cause) != 0)
			return (-1);
		t = restart_staging_find_term(st, tid);
		if (t == NULL) {
			free(blob);
			xasprintf(cause, "INPT references unknown term %u",
			    tid);
			return (-1);
		}
		if (validate_only) {
			if (input_checkpoint_decode(NULL, blob, blen,
			    cause) != 0) {
				free(blob);
				return (-1);
			}
			free(blob);
		} else {
			free(t->input_blob);
			t->input_blob = blob;
			t->input_blob_len = blen;
		}
	}
	return (0);
}

/* =========================================================================
 * OS66 (Ancillary): OSC 66 text sizing blocks
 * ========================================================================= */
static int
encode_os66(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	uint64_t		 count = 0;

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			count += text_sizing_checkpoint_count(wp->base.grid);
			if (wp->base.saved_grid != NULL)
				count += text_sizing_checkpoint_count(
				    wp->base.saved_grid);
		}
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);
	if (count == 0)
		return (0);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (text_sizing_checkpoint_encode_grid(w, wp->id,
			    RESTART_GRID_SLOT_PRIMARY, wp->base.grid,
			    cause) != 0)
				return (-1);
			if (wp->base.saved_grid != NULL &&
			    text_sizing_checkpoint_encode_grid(w, wp->id,
			    RESTART_GRID_SLOT_ALT, wp->base.saved_grid,
			    cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
decode_os66(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, int validate_only, char **cause)
{
	uint64_t	count, i;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_EXT_ITEMS) {
		xasprintf(cause, "too many OS66 blocks (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	if (!validate_only) {
		st->osc66_blocks = xcalloc((size_t)count,
		    sizeof *st->osc66_blocks);
		st->osc66_count = (size_t)count;
	}
	for (i = 0; i < count; i++) {
		struct stg_osc66_block	 tmp, *b;
		u_char			*tbuf = NULL;
		size_t			 tlen = 0;

		memset(&tmp, 0, sizeof tmp);
		b = validate_only ? &tmp : &st->osc66_blocks[i];

		if (ckpt_get_u32(r, &b->term_id, cause) != 0 ||
		    ckpt_get_u8(r, &b->grid_slot, cause) != 0 ||
		    ckpt_get_u32(r, &b->rel_y, cause) != 0 ||
		    ckpt_get_u32(r, &b->x, cause) != 0 ||
		    ckpt_get_u32(r, &b->bx, cause) != 0 ||
		    ckpt_get_u8(r, &b->meta.s, cause) != 0 ||
		    ckpt_get_u8(r, &b->meta.w, cause) != 0 ||
		    ckpt_get_u8(r, &b->meta.n, cause) != 0 ||
		    ckpt_get_u8(r, &b->meta.d, cause) != 0 ||
		    ckpt_get_u8(r, &b->meta.v, cause) != 0 ||
		    ckpt_get_u8(r, &b->meta.h, cause) != 0 ||
		    restart_get_grid_cell(r, &b->style, cause) != 0 ||
		    ckpt_get_blob(r, &tbuf, &tlen, 65536, cause) != 0)
			return (-1);

		if (b->meta.s == 0 || b->meta.s > 7 ||
		    (b->grid_slot != RESTART_GRID_SLOT_PRIMARY &&
		    b->grid_slot != RESTART_GRID_SLOT_ALT)) {
			free(tbuf);
			xasprintf(cause, "invalid OS66 block metadata");
			return (-1);
		}
		if (validate_only) {
			free(tbuf);
		} else {
			b->text = (char *)tbuf;
			b->text_len = tlen;
		}
	}
	return (0);
}

void
restart_apply_osc66(struct restart_staging *st)
{
	size_t	i;

	for (i = 0; i < st->osc66_count; i++) {
		const struct stg_osc66_block	*b = &st->osc66_blocks[i];
		struct window_pane		*wp;
		struct grid			*gd;

		wp = window_pane_find_by_id(b->term_id);
		if (wp == NULL)
			continue;
		gd = (b->grid_slot == RESTART_GRID_SLOT_PRIMARY) ?
		    wp->base.grid : wp->base.saved_grid;
		if (gd == NULL)
			continue;
		text_sizing_checkpoint_restore_block(gd, b->rel_y, b->x, b->bx,
		    &b->meta, &b->style, b->text != NULL ? b->text : "",
		    b->text_len);
	}
}

/* =========================================================================
 * IMGD & IMGP (Ancillary): Decoded images and grid placements
 * ========================================================================= */
#ifdef ENABLE_IMAGES
static int
encode_imgd(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	return (image_checkpoint_encode_all(w, cause));
}

static int
decode_imgd(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, int validate_only, char **cause)
{
	uint64_t	count, i, stride, poff;
	int32_t		itype;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > 4096) {
		xasprintf(cause, "too many IMGD images (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0)
		return (0);

	if (!validate_only) {
		st->images = xcalloc((size_t)count, sizeof *st->images);
		st->image_count = (size_t)count;
	}
	for (i = 0; i < count; i++) {
		struct stg_image_data	 tmp, *d;
		u_char			*pix = NULL;
		size_t			 psz = 0;

		memset(&tmp, 0, sizeof tmp);
		d = validate_only ? &tmp : &st->images[i];

		if (ckpt_get_u32(r, &d->id, cause) != 0 ||
		    ckpt_get_i32(r, &itype, cause) != 0 ||
		    ckpt_get_u32(r, &d->parent_id, cause) != 0 ||
		    ckpt_get_u32(r, &d->order_id, cause) != 0 ||
		    ckpt_get_u32(r, &d->src_x, cause) != 0 ||
		    ckpt_get_u32(r, &d->src_y, cause) != 0 ||
		    ckpt_get_u32(r, &d->src_w, cause) != 0 ||
		    ckpt_get_u32(r, &d->src_h, cause) != 0 ||
		    ckpt_get_u32(r, &d->canvas_width, cause) != 0 ||
		    ckpt_get_u32(r, &d->canvas_height, cause) != 0 ||
		    ckpt_get_u32(r, &d->canvas_xoff, cause) != 0 ||
		    ckpt_get_u32(r, &d->canvas_yoff, cause) != 0 ||
		    ckpt_get_u64(r, &d->scaled_width_bits, cause) != 0 ||
		    ckpt_get_u64(r, &d->scaled_height_bits, cause) != 0 ||
		    ckpt_get_u32(r, &d->sx, cause) != 0 ||
		    ckpt_get_u32(r, &d->sy, cause) != 0 ||
		    ckpt_get_u64(r, &stride, cause) != 0)
			return (-1);
		d->type = itype;
		d->stride = (size_t)stride;

		if (d->parent_id == 0) {
			if (ckpt_get_blob(r, &pix, &psz, 0, cause) != 0)
				return (-1);
			if (validate_only)
				free(pix);
			else {
				d->pixels = pix;
				d->size = psz;
			}
		} else {
			if (ckpt_get_u64(r, &poff, cause) != 0)
				return (-1);
			d->pixel_offset = (size_t)poff;
		}
	}
	return (0);
}

static int
encode_imgp(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	uint64_t		 count = 0;

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			count += image_grid_checkpoint_count(wp->base.grid);
			if (wp->base.saved_grid != NULL)
				count += image_grid_checkpoint_count(
				    wp->base.saved_grid);
		}
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);
	if (count == 0)
		return (0);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (image_grid_checkpoint_encode_grid(w, wp->id,
			    RESTART_GRID_SLOT_PRIMARY, wp->base.grid,
			    cause) != 0)
				return (-1);
			if (wp->base.saved_grid != NULL &&
			    image_grid_checkpoint_encode_grid(w, wp->id,
			    RESTART_GRID_SLOT_ALT, wp->base.saved_grid,
			    cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
decode_imgp(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, int validate_only, char **cause)
{
	uint64_t	count, scount, i, j;
	int32_t		scroll;

	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_EXT_ITEMS) {
		xasprintf(cause, "too many IMGP placements");
		return (-1);
	}
	if (count == 0)
		return (0);

	if (!validate_only) {
		st->img_placements = xcalloc((size_t)count,
		    sizeof *st->img_placements);
		st->img_placement_count = (size_t)count;
	}
	for (i = 0; i < count; i++) {
		struct stg_image_placement	 tmp, *p;

		memset(&tmp, 0, sizeof tmp);
		p = validate_only ? &tmp : &st->img_placements[i];

		if (ckpt_get_u32(r, &p->term_id, cause) != 0 ||
		    ckpt_get_u8(r, &p->grid_slot, cause) != 0 ||
		    ckpt_get_u32(r, &p->image_id, cause) != 0 ||
		    ckpt_get_u32(r, &p->x, cause) != 0 ||
		    ckpt_get_u32(r, &p->recover_from, cause) != 0 ||
		    ckpt_get_i32(r, &scroll, cause) != 0 ||
		    ckpt_get_varint(r, &scount, cause) != 0)
			return (-1);
		p->scroll = scroll;
		if (scount > 65536) {
			xasprintf(cause, "too many spans in IMGP");
			return (-1);
		}
		if (!validate_only && scount != 0) {
			p->spans = xcalloc((size_t)scount, sizeof *p->spans);
			p->span_count = (size_t)scount;
		}
		for (j = 0; j < scount; j++) {
			struct stg_image_span	stmp, *sp;

			sp = validate_only ? &stmp : &p->spans[j];
			if (ckpt_get_u32(r, &sp->rel_y, cause) != 0 ||
			    ckpt_get_u32(r, &sp->x, cause) != 0 ||
			    ckpt_get_u32(r, &sp->sx, cause) != 0 ||
			    ckpt_get_u32(r, &sp->source_x, cause) != 0 ||
			    ckpt_get_u32(r, &sp->source_y, cause) != 0)
				return (-1);
		}
	}
	return (0);
}

void
restart_apply_images(struct restart_staging *st)
{
	struct image	**map = NULL;
	size_t		  i, j;

	if (st->image_count == 0)
		return;
	map = xcalloc(st->image_count, sizeof *map);

	/* Pass 1: root images. */
	for (i = 0; i < st->image_count; i++) {
		if (st->images[i].parent_id == 0)
			map[i] = image_checkpoint_restore_one(&st->images[i],
			    NULL);
	}
	/* Pass 2: child images referencing restored parents. */
	for (i = 0; i < st->image_count; i++) {
		struct image	*parent = NULL;

		if (st->images[i].parent_id == 0)
			continue;
		for (j = 0; j < st->image_count; j++) {
			if (st->images[j].id == st->images[i].parent_id) {
				parent = map[j];
				break;
			}
		}
		if (parent != NULL)
			map[i] = image_checkpoint_restore_one(&st->images[i],
			    parent);
	}

	/* Place images onto restored grids. */
	for (i = 0; i < st->img_placement_count; i++) {
		const struct stg_image_placement *p = &st->img_placements[i];
		struct window_pane		 *wp;
		struct grid			 *gd;
		struct image			 *im = NULL;

		wp = window_pane_find_by_id(p->term_id);
		if (wp == NULL)
			continue;
		gd = (p->grid_slot == RESTART_GRID_SLOT_PRIMARY) ?
		    wp->base.grid : wp->base.saved_grid;
		if (gd == NULL)
			continue;
		for (j = 0; j < st->image_count; j++) {
			if (st->images[j].id == p->image_id) {
				im = map[j];
				break;
			}
		}
		if (im != NULL)
			image_grid_checkpoint_restore_placement(gd, im, p->x,
			    p->recover_from, p->scroll, p->spans,
			    p->span_count);
	}

	/* Drop initial creation reference so placements solely own the images. */
	for (i = 0; i < st->image_count; i++) {
		if (map[i] != NULL)
			image_free(map[i]);
	}
	free(map);
}

static const struct restart_section_ops sec_imgd = {
	.fourcc = "IMGD", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_ANCILLARY, .encode_order = 140,
	.encode = encode_imgd, .decode = decode_imgd
};
static const struct restart_section_ops sec_imgp = {
	.fourcc = "IMGP", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_ANCILLARY, .encode_order = 150,
	.encode = encode_imgp, .decode = decode_imgp
};
#else
void
restart_apply_images(__unused struct restart_staging *st)
{
}
#endif

static const struct restart_section_ops sec_inpt = {
	.fourcc = "INPT", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_CRITICAL, .encode_order = 110,
	.encode = encode_inpt, .decode = decode_inpt
};
static const struct restart_section_ops sec_os66 = {
	.fourcc = "OS66", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_ANCILLARY, .encode_order = 130,
	.encode = encode_os66, .decode = decode_os66
};

void
restart_codec_input_register(void)
{
	restart_register_section(&sec_inpt);
}

void
restart_codec_osc66_register(void)
{
	restart_register_section(&sec_os66);
}

void
restart_codec_images_register(void)
{
#ifdef ENABLE_IMAGES
	restart_register_section(&sec_imgd);
	restart_register_section(&sec_imgp);
#endif
}
