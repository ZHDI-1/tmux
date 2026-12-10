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
			if (wp->ictx != NULL)
				count++;
		}
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			if (wp->ictx == NULL)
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

struct inpt_link_probe_ctx {
	struct restart_staging	*st;
	struct stg_term		*term;
};

static void
decode_inpt_link_cb(const char *id, const char *uri, void *arg)
{
	struct inpt_link_probe_ctx *pc = arg;

	restart_staging_account_link(pc->st, pc->term, id, uri);
}

static int
decode_inpt(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, int validate_only, char **cause)
{
	uint64_t	count, i;
	uint32_t	tid;
	u_char		*blob;
	size_t		 blen;

	if (st->has_inpt) {
		xasprintf(cause, "duplicate INPT chunk");
		return (-1);
	}
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_EXT_ITEMS) {
		xasprintf(cause, "too many INPT records");
		return (-1);
	}
	for (i = 0; i < count; i++) {
		struct stg_term	*t;
		size_t		 in_alloc = 0;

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
		if (t->has_inpt) {
			free(blob);
			xasprintf(cause, "duplicate INPT for term %u", tid);
			return (-1);
		}
		if (input_checkpoint_decode(NULL, blob, blen, &in_alloc,
		    cause) != 0) {
			free(blob);
			return (-1);
		}
		if (in_alloc != 0 &&
		    ckpt_reader_charge_alloc(r, in_alloc, cause) != 0) {
			free(blob);
			return (-1);
		}
		t->has_inpt = 1;
		if (validate_only) {
			struct inpt_link_probe_ctx pc = { st, t };

			input_checkpoint_visit_blob_links(blob, blen,
			    decode_inpt_link_cb, &pc);
			free(blob);
		} else {
			free(t->input_blob);
			t->input_blob = blob;
			t->input_blob_len = blen;
		}
	}
	st->has_inpt = 1;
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
			    wp->base.hyperlinks, cause) != 0)
				return (-1);
			if (wp->base.saved_grid != NULL &&
			    text_sizing_checkpoint_encode_grid(w, wp->id,
			    RESTART_GRID_SLOT_ALT, wp->base.saved_grid,
			    wp->base.hyperlinks, cause) != 0)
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

	if (st->has_os66) {
		xasprintf(cause, "duplicate OS66 chunk");
		return (-1);
	}
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_EXT_ITEMS) {
		xasprintf(cause, "too many OS66 blocks (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0) {
		st->has_os66 = 1;
		return (0);
	}
	if (ckpt_reader_charge_alloc(r,
	    (size_t)count * sizeof *st->osc66_blocks, cause) != 0)
		return (-1);

	/* Always populate metadata so probe & restore validate OS66 refs identically. */
	st->osc66_blocks = xcalloc((size_t)count, sizeof *st->osc66_blocks);
	st->osc66_count = (size_t)count;
	for (i = 0; i < count; i++) {
		struct stg_osc66_block	*b = &st->osc66_blocks[i];
		u_char			*tbuf = NULL;
		size_t			 tlen = 0;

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
		    restart_get_grid_cell(r, &b->style,
		    &b->style_link_id, &b->style_link_uri, cause) != 0)
			return (-1);
		if (validate_only) {
			if (ckpt_skip_blob(r, &tlen, 65536, cause) != 0)
				return (-1);
		} else if (ckpt_get_blob(r, &tbuf, &tlen, 65536, cause) != 0)
			return (-1);

		if (b->meta.s == 0 || b->meta.s > 7 ||
		    (b->grid_slot != RESTART_GRID_SLOT_PRIMARY &&
		    b->grid_slot != RESTART_GRID_SLOT_ALT)) {
			free(tbuf);
			xasprintf(cause, "invalid OS66 block metadata");
			return (-1);
		}
		if (!validate_only) {
			b->text = (char *)tbuf;
			b->text_len = tlen;
		}
	}
	st->has_os66 = 1;
	return (0);
}

void
restart_apply_osc66(struct restart_staging *st)
{
	size_t	i;

	for (i = 0; i < st->osc66_count; i++) {
		const struct stg_osc66_block	*b = &st->osc66_blocks[i];
		struct stg_term			*t;
		struct window_pane		*wp;
		struct grid			*gd;
		struct grid_cell		 style;

		t = restart_staging_find_term(st, b->term_id);
		wp = t != NULL ? t->restored_wp : NULL;
		if (wp == NULL)
			continue;
		gd = (b->grid_slot == RESTART_GRID_SLOT_PRIMARY) ?
		    wp->base.grid : wp->base.saved_grid;
		if (gd == NULL)
			continue;
		style = b->style;
		if (b->style_link_uri != NULL) {
			if (wp->base.hyperlinks == NULL)
				wp->base.hyperlinks = hyperlinks_init();
			style.link = hyperlinks_put(wp->base.hyperlinks,
			    b->style_link_uri,
			    b->style_link_id != NULL ? b->style_link_id : "");
		}
		text_sizing_checkpoint_restore_block(gd, b->rel_y, b->x, b->bx,
		    &b->meta, &style, b->text != NULL ? b->text : "",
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

	if (st->has_imgd) {
		xasprintf(cause, "duplicate IMGD chunk");
		return (-1);
	}
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > 4096) {
		xasprintf(cause, "too many IMGD images (%llu)",
		    (unsigned long long)count);
		return (-1);
	}
	if (count == 0) {
		st->has_imgd = 1;
		return (0);
	}
	if (ckpt_reader_charge_alloc(r,
	    (size_t)count * sizeof *st->images, cause) != 0)
		return (-1);

	/* Always populate metadata so probe & restore validate identically. */
	st->images = xcalloc((size_t)count, sizeof *st->images);
	st->image_count = (size_t)count;
	for (i = 0; i < count; i++) {
		struct stg_image_data	*d = &st->images[i];
		u_char			*pix = NULL;
		size_t			 psz = 0;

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
			if (validate_only) {
				if (ckpt_skip_blob(r, &psz, 0, cause) != 0)
					return (-1);
				d->size = psz;
			} else {
				if (ckpt_get_blob(r, &pix, &psz, 0, cause) != 0)
					return (-1);
				d->pixels = pix;
				d->size = psz;
			}
		} else {
			if (ckpt_get_u64(r, &poff, cause) != 0)
				return (-1);
			d->pixel_offset = (size_t)poff;
		}
	}
	st->has_imgd = 1;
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

	if (st->has_imgp) {
		xasprintf(cause, "duplicate IMGP chunk");
		return (-1);
	}
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_EXT_ITEMS) {
		xasprintf(cause, "too many IMGP placements");
		return (-1);
	}
	if (count == 0) {
		st->has_imgp = 1;
		return (0);
	}
	if (ckpt_reader_charge_alloc(r,
	    (size_t)count * sizeof *st->img_placements, cause) != 0)
		return (-1);

	/* Always populate IMGP records so probe validates refs identically. */
	st->img_placements = xcalloc((size_t)count,
	    sizeof *st->img_placements);
	st->img_placement_count = (size_t)count;
	for (i = 0; i < count; i++) {
		struct stg_image_placement	*p = &st->img_placements[i];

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
		if (scount != 0 && ckpt_reader_charge_alloc(r,
		    (size_t)scount * sizeof *p->spans, cause) != 0)
			return (-1);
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
	st->has_imgp = 1;
	return (0);
}

static int
encode_kity(struct ckpt_writer *w, __unused const struct restart_encode_ctx *ctx,
    char **cause)
{
	struct window		*win;
	struct window_pane	*wp;
	uint64_t		 count = 0;

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			void **kp = input_kitty_state_ptr(wp->ictx);

			if (kp != NULL && *kp != NULL)
				count += kitty_checkpoint_count(*kp);
		}
	}
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);
	if (count == 0)
		return (0);

	RB_FOREACH(win, windows, &windows) {
		TAILQ_FOREACH(wp, &win->panes, entry) {
			void **kp = input_kitty_state_ptr(wp->ictx);

			if (kp != NULL && *kp != NULL &&
			    kitty_checkpoint_encode(w, wp->id, *kp, cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
decode_kity(struct ckpt_reader *r, __unused uint16_t ver,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint64_t	count, pcount, i, j;

	if (st->has_kity) {
		xasprintf(cause, "duplicate KITY chunk");
		return (-1);
	}
	if (ckpt_get_varint(r, &count, cause) != 0)
		return (-1);
	if (count > MAX_EXT_ITEMS) {
		xasprintf(cause, "too many KITY entries");
		return (-1);
	}
	if (count == 0) {
		st->has_kity = 1;
		return (0);
	}
	if (ckpt_reader_charge_alloc(r,
	    (size_t)count * sizeof *st->kitty_maps, cause) != 0)
		return (-1);

	st->kitty_maps = xcalloc((size_t)count, sizeof *st->kitty_maps);
	st->kitty_map_count = (size_t)count;
	for (i = 0; i < count; i++) {
		struct stg_kitty_map	*km = &st->kitty_maps[i];

		if (ckpt_get_u32(r, &km->term_id, cause) != 0 ||
		    ckpt_get_u32(r, &km->kitty_id, cause) != 0 ||
		    ckpt_get_u32(r, &km->image_id, cause) != 0 ||
		    ckpt_get_varint(r, &pcount, cause) != 0)
			return (-1);
		if (pcount > 65536) {
			xasprintf(cause, "too many KITY placements");
			return (-1);
		}
		if (pcount != 0) {
			if (ckpt_reader_charge_alloc(r,
			    (size_t)pcount * sizeof *km->placements,
			    cause) != 0)
				return (-1);
			km->placements = xcalloc((size_t)pcount,
			    sizeof *km->placements);
			km->placement_count = (size_t)pcount;
			for (j = 0; j < pcount; j++) {
				if (ckpt_get_u32(r,
				    &km->placements[j].kitty_id, cause) != 0 ||
				    ckpt_get_u32(r,
				    &km->placements[j].image_id, cause) != 0)
					return (-1);
			}
		}
	}
	st->has_kity = 1;
	return (0);
}

static struct image *
find_restored_image(const struct restart_staging *st, struct image *const *map,
    u_int old_id)
{
	size_t	i;

	for (i = 0; i < st->image_count; i++) {
		if (st->images[i].id == old_id)
			return (map[i]);
	}
	return (NULL);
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
		struct image	*parent;

		if (st->images[i].parent_id == 0)
			continue;
		parent = find_restored_image(st, map, st->images[i].parent_id);
		if (parent != NULL)
			map[i] = image_checkpoint_restore_one(&st->images[i],
			    parent);
	}

	/* Place images onto restored grids (mapped via stg_term.restored_wp). */
	for (i = 0; i < st->img_placement_count; i++) {
		const struct stg_image_placement *p = &st->img_placements[i];
		struct stg_term			 *t;
		struct window_pane		 *wp;
		struct grid			 *gd;
		struct image			 *im;

		t = restart_staging_find_term(st, p->term_id);
		wp = t != NULL ? t->restored_wp : NULL;
		if (wp == NULL)
			continue;
		gd = (p->grid_slot == RESTART_GRID_SLOT_PRIMARY) ?
		    wp->base.grid : wp->base.saved_grid;
		if (gd == NULL)
			continue;
		im = find_restored_image(st, map, p->image_id);
		if (im != NULL)
			image_grid_checkpoint_restore_placement(gd, im, p->x,
			    p->recover_from, p->scroll, p->spans,
			    p->span_count);
	}

	/* Restore Kitty image ID & placement ownership BEFORE dropping refs. */
	for (i = 0; i < st->kitty_map_count; i++) {
		const struct stg_kitty_map	*km = &st->kitty_maps[i];
		struct stg_term			*t;
		struct window_pane		*wp;
		struct image			*root_im;
		void				**kp;
		u_int				*pkids = NULL;
		struct image			**pims = NULL;

		t = restart_staging_find_term(st, km->term_id);
		wp = t != NULL ? t->restored_wp : NULL;
		if (wp == NULL || wp->ictx == NULL)
			continue;
		kp = input_kitty_state_ptr(wp->ictx);
		root_im = find_restored_image(st, map, km->image_id);
		if (kp == NULL || root_im == NULL)
			continue;
		if (km->placement_count != 0) {
			pkids = xcalloc(km->placement_count, sizeof *pkids);
			pims = xcalloc(km->placement_count, sizeof *pims);
			for (j = 0; j < km->placement_count; j++) {
				pkids[j] = km->placements[j].kitty_id;
				pims[j] = find_restored_image(st, map,
				    km->placements[j].image_id);
			}
		}
		kitty_checkpoint_restore(kp, km->kitty_id, root_im, pkids,
		    pims, km->placement_count);
		free(pkids);
		free(pims);
	}

	/* Drop initial creation reference so placements & Kitty own images. */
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
static const struct restart_section_ops sec_kity = {
	.fourcc = "KITY", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_ANCILLARY, .encode_order = 160,
	.encode = encode_kity, .decode = decode_kity
};
#else
void
restart_apply_images(__unused struct restart_staging *st)
{
}
#endif

/* ---- PRGS (ANCILLARY): OSC 7501 pane program status ---- */

static int
prgs_valid_state(const char *s)
{
	return (s != NULL && (strcmp(s, "idle") == 0 ||
	    strcmp(s, "working") == 0 || strcmp(s, "done") == 0 ||
	    strcmp(s, "blocked") == 0 || strcmp(s, "error") == 0));
}

static int
encode_prgs(struct ckpt_writer *w,
    __unused const struct restart_encode_ctx *ectx, char **cause)
{
	struct window		*wptr;
	struct window_pane	*wp;
	uint32_t		 count = 0;

	RB_FOREACH(wptr, windows, &windows) {
		TAILQ_FOREACH(wp, &wptr->panes, entry) {
			if (wp->program_state != NULL)
				count++;
		}
	}
	if (ckpt_put_u32(w, count, cause) != 0)
		return (-1);
	RB_FOREACH(wptr, windows, &windows) {
		TAILQ_FOREACH(wp, &wptr->panes, entry) {
			if (wp->program_state == NULL)
				continue;
			if (ckpt_put_u32(w, wp->id, cause) != 0 ||
			    ckpt_put_str(w, wp->program_state, cause) != 0 ||
			    ckpt_put_optstr(w, wp->program_name, cause) != 0 ||
			    ckpt_put_optstr(w, wp->program_message, cause) != 0)
				return (-1);
		}
	}
	return (0);
}

static int
decode_prgs(struct ckpt_reader *r, __unused uint16_t version,
    struct restart_staging *st, __unused int validate_only, char **cause)
{
	uint32_t	count, i;

	if (st->has_prgs) {
		xasprintf(cause, "duplicate PRGS section");
		return (-1);
	}
	if (ckpt_get_u32(r, &count, cause) != 0)
		return (-1);
	if (count > 65536) {
		xasprintf(cause, "PRGS count %u exceeds limit", count);
		return (-1);
	}
	if (count != 0) {
		if (ckpt_reader_charge_alloc(r,
		    (size_t)count * sizeof *st->prgs, cause) != 0)
			return (-1);
		st->prgs = xcalloc(count, sizeof *st->prgs);
	}
	for (i = 0; i < count; i++) {
		struct stg_program_status	*ps = &st->prgs[i];
		uint32_t			 pid;

		if (ckpt_get_u32(r, &pid, cause) != 0 ||
		    ckpt_get_str(r, &ps->state, 32, cause) != 0 ||
		    ckpt_get_optstr(r, &ps->name, 256, cause) != 0 ||
		    ckpt_get_optstr(r, &ps->message, 4096, cause) != 0) {
			st->prgs_count = i + 1;
			return (-1);
		}
		ps->pane_id = pid;
		st->prgs_count = i + 1;
		if (!prgs_valid_state(ps->state)) {
			xasprintf(cause, "PRGS pane %u has invalid state", pid);
			return (-1);
		}
	}
	st->has_prgs = 1;
	return (0);
}

void
restart_apply_program_status(struct restart_staging *st)
{
	size_t	i;

	for (i = 0; i < st->prgs_count; i++) {
		struct stg_program_status	*ps = &st->prgs[i];
		struct window_pane		*wp;

		wp = window_pane_find_by_id(ps->pane_id);
		if (wp == NULL || !prgs_valid_state(ps->state))
			continue;
		window_pane_clear_program_status(wp, 0);
		wp->program_state = xstrdup(ps->state);
		if (ps->name != NULL)
			wp->program_name = xstrdup(ps->name);
		if (ps->message != NULL)
			wp->program_message = xstrdup(ps->message);
	}
}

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
static const struct restart_section_ops sec_prgs = {
	.fourcc = "PRGS", .schema_version = 1, .min_version = 1,
	.flags = CKPT_CHUNK_ANCILLARY, .encode_order = 170,
	.encode = encode_prgs, .decode = decode_prgs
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
	restart_register_section(&sec_kity);
#endif
}

void
restart_codec_prgs_register(void)
{
	restart_register_section(&sec_prgs);
}
