/* $OpenBSD$ */

/*
 * Copyright (c) 2007 Nicholas Marriott <nicholas.marriott@gmail.com>
 * Copyright (c) 2026 Michael Grant <mgrant@grant.org>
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

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "tmux.h"
#include "restart-staging.h"

/*
 * Store decoded images and map their pixels for drawing.
 *
 * An image contains RGBA pixels and geometry describing which part of the
 * source image to use, its size in cells, and any scaling or padding. Child
 * images can share a parent's pixels with different geometry. Each image has a
 * unique ID.
 *
 * Scaling and offsets are recorded in the geometry. The drawing backends use
 * the helpers here to map output cells or pixels back to the source image.
 * This lets clients with different cell pixel sizes draw the same image
 * without changing its stored pixels.
 */

/* An image. */
TAILQ_HEAD(image_list, image);
struct image {
	u_int			 id;
	enum image_type		 type;
	u_int			 references;
	struct image_geom	 geom;

	struct image		*parent;
	struct image_list	 children;
	u_int			 order_id;
	int			 in_pool;
	int			 evicted; /* atomic */

	/*
	 * RGBA pixels use four bytes each. Stride is the number of bytes
	 * between the start of each row. Size is the number of bytes
	 * containing all of this image's pixels - it may include pixels that
	 * are part of the parent image but not part of this image.
	 */
	size_t			 stride;
	size_t			 size;
	u_char			*pixels;

	RB_ENTRY(image)		 entry;
	TAILQ_ENTRY(image)	 all_entry;
	TAILQ_ENTRY(image)	 child_entry;
};
RB_HEAD(images, image);
static struct images images = RB_INITIALIZER(&images);

/* Leaf mutex protecting images, all_images, refcounts, and pool counters. */
static pthread_mutex_t image_mutex = PTHREAD_MUTEX_INITIALIZER;

/* All images, most recently used first. */
static struct image_list all_images = TAILQ_HEAD_INITIALIZER(all_images);

/* Number of images and size. */
static u_int image_count;
static size_t image_size;

/* Next image ID. */
static u_int image_next_id;

/* Cached global option limits (refreshed on Main, read atomically anywhere). */
static size_t image_opt_size_limit = 64 * 1024 * 1024;
static size_t image_opt_total_size_limit = 1024 * 1024 * 1024;
static u_int image_opt_total_count_limit = 1000;

/* Monotonic eviction epoch for lazy cross-pane tombstone pruning. */
static uint64_t image_evict_epoch;

/* Compare images by IDs. */
static int
image_cmp(struct image *a, struct image *b)
{
	if (a->id < b->id)
		return (-1);
	if (a->id > b->id)
		return (1);
	return (0);
}
RB_GENERATE_STATIC(images, image, entry, image_cmp);

/* Refresh cached image limits from global_options (Main thread only). */
void
image_refresh_limits(void)
{
	if (global_options == NULL)
		return;
	__atomic_store_n(&image_opt_size_limit,
	    (size_t)options_get_number(global_options, "image-size-limit"),
	    __ATOMIC_RELEASE);
	__atomic_store_n(&image_opt_total_size_limit,
	    (size_t)options_get_number(global_options,
	    "image-total-size-limit"), __ATOMIC_RELEASE);
	__atomic_store_n(&image_opt_total_count_limit,
	    (u_int)options_get_number(global_options,
	    "image-total-count-limit"), __ATOMIC_RELEASE);
}

size_t
image_get_size_limit(void)
{
	return (__atomic_load_n(&image_opt_size_limit, __ATOMIC_ACQUIRE));
}

size_t
image_get_total_size_limit(void)
{
	return (__atomic_load_n(&image_opt_total_size_limit, __ATOMIC_ACQUIRE));
}

u_int
image_get_total_count_limit(void)
{
	return (__atomic_load_n(&image_opt_total_count_limit,
	    __ATOMIC_ACQUIRE));
}

uint64_t
image_get_evict_epoch(void)
{
	return (__atomic_load_n(&image_evict_epoch, __ATOMIC_ACQUIRE));
}

int
image_is_evicted(const struct image *im)
{
	if (im == NULL)
		return (1);
	return (__atomic_load_n(&im->evicted, __ATOMIC_ACQUIRE) != 0);
}

static struct image *
image_find_locked(u_int id)
{
	struct image	find;

	find.id = id;
	return (RB_FIND(images, &images, &find));
}

static void
image_touch_locked(struct image *im)
{
	for (; im != NULL; im = im->parent) {
		if (im->in_pool && TAILQ_FIRST(&all_images) != im) {
			TAILQ_REMOVE(&all_images, im, all_entry);
			TAILQ_INSERT_HEAD(&all_images, im, all_entry);
		}
	}
}

/* Record use of an image and its parents. */
void
image_touch(struct image *im)
{
	pthread_mutex_lock(&image_mutex);
	image_touch_locked(im);
	pthread_mutex_unlock(&image_mutex);
}

/* Check whether an image ID currently exists in the live pool. */
int
image_exists(u_int id)
{
	int	found;

	pthread_mutex_lock(&image_mutex);
	found = (image_find_locked(id) != NULL);
	pthread_mutex_unlock(&image_mutex);
	return (found);
}

/* Find a live image by ID and acquire a reference to it. */
struct image *
image_find_ref(u_int id)
{
	struct image	*im;

	pthread_mutex_lock(&image_mutex);
	im = image_find_locked(id);
	if (im != NULL) {
		if (im->references == UINT_MAX)
			fatalx("invalid image reference %u", im->id);
		im->references++;
	}
	pthread_mutex_unlock(&image_mutex);
	return (im);
}

/* Get the ID of an image. */
u_int
image_get_id(struct image *im)
{
	return (im->id);
}

/* Get order ID of an image. */
u_int
image_get_order_id(struct image *im)
{
	return (__atomic_load_n(&im->order_id, __ATOMIC_ACQUIRE));
}

/* Set the order ID on an image. */
void
image_set_order_id(struct image *im, u_int id)
{
	__atomic_store_n(&im->order_id, id, __ATOMIC_RELEASE);
}

/* Get the type of an image. */
enum image_type
image_get_type(struct image *im)
{
	return (im->type);
}

/* Get the image owning the source pixels. */
struct image *
image_get_source(struct image *im)
{
	while (im->parent != NULL)
		im = im->parent;
	return (im);
}

/* Evict an image and its children from the live pool (tombstone until refs hit 0). */
static void
image_evict_locked(struct image *im)
{
	struct image	*child;

	TAILQ_FOREACH(child, &im->children, child_entry)
		image_evict_locked(child);
	if (!im->in_pool)
		return;
	im->in_pool = 0;
	__atomic_store_n(&im->evicted, 1, __ATOMIC_RELEASE);
	RB_REMOVE(images, &images, im);
	TAILQ_REMOVE(&all_images, im, all_entry);
	image_count--;
	if (im->parent == NULL)
		image_size -= im->size;
}

/* Find the oldest image. */
static struct image *
image_find_oldest_locked(struct image *keep, size_t size, size_t limit)
{
	struct image	*im, *parent;

	TAILQ_FOREACH_REVERSE(im, &all_images, image_list, all_entry) {
		if (im->parent != NULL &&
		    (image_size > limit || size > limit - image_size))
			continue;
		for (parent = keep; parent != NULL; parent = parent->parent) {
			if (parent == im)
				break;
		}
		if (parent == NULL)
			return (im);
	}
	return (NULL);
}

/* Is there enough space for this image? */
static int
image_can_add_locked(size_t size, u_int count_limit, size_t size_limit)
{
	if (image_count >= count_limit)
		return (0);
	if (image_size > size_limit || size > size_limit - image_size)
		return (0);
	return (1);
}

/* Check limits and evict oldest images if needed (caller holds image_mutex). */
static int
image_check_limits_locked(struct image *keep, size_t size, u_int count_limit,
    size_t size_limit, int *evicted_out)
{
	struct image	*oldest;

	if (size > size_limit)
		return (-1);
	if (image_can_add_locked(size, count_limit, size_limit))
		return (0);

	while (!image_can_add_locked(size, count_limit, size_limit)) {
		u_int	prev_count = image_count;
		size_t	prev_size = image_size;

		oldest = image_find_oldest_locked(keep, size, size_limit);
		if (oldest == NULL)
			break;
		image_evict_locked(oldest);
		*evicted_out = 1;
		if (image_count == prev_count && image_size == prev_size)
			break;
	}
	if (!image_can_add_locked(size, count_limit, size_limit))
		return (-1);
	return (0);
}

/* Allocate an image and assign a unique ID (caller holds image_mutex). */
static struct image *
image_alloc_locked(enum image_type type, struct image_geom *ig, size_t stride,
    u_char *pixels)
{
	struct image	*im;
	u_int		 id;

	do {
		if (++image_next_id == 0)
			image_next_id++;
		id = image_next_id;
	} while (image_find_locked(id) != NULL);

	im = xcalloc(1, sizeof *im);
	im->id = id;
	im->type = type;
	im->references = 1;
	im->order_id = id;
	im->in_pool = 1;
	im->geom = *ig;
	im->stride = stride;
	im->size = (ig->src_h - 1) * stride + ig->src_w * 4;
	im->pixels = pixels;
	TAILQ_INIT(&im->children);
	RB_INSERT(images, &images, im);
	image_count++;
	return (im);
}

/* Create an image with the provided pixels. */
struct image *
image_create(enum image_type type, struct image_geom *ig, u_char *pixels)
{
	size_t	stride = ig->src_w * 4;

	return (image_create_with_parent(type, NULL, ig, stride, pixels));
}

/* Create an image based on a parent image. */
struct image *
image_create_with_parent(enum image_type type, struct image *parent,
    struct image_geom *ig, size_t stride, u_char *pixels)
{
	struct image	*im;
	size_t		 size = 0, limit, total_size_limit;
	u_int		 total_count_limit;
	int		 evicted = 0;

	limit = image_get_size_limit();
	if (ig->src_w == 0 || ig->src_h == 0)
		return (NULL);
	if (ig->canvas_width == 0 || ig->canvas_height == 0)
		return (NULL);
	if (ig->sx == 0 || ig->sy == 0 || pixels == NULL)
		return (NULL);
	if ((uint64_t)ig->src_w * ig->src_h > limit / 4)
		return (NULL);
	if (ig->sx > USHRT_MAX || ig->sy > USHRT_MAX)
		return (NULL);
	if (ig->sx * ig->sy > limit || stride < ig->src_w * 4)
		return (NULL);
	if (ig->scaled_width <= 0 || ig->scaled_height <= 0)
		return (NULL);

	if (parent == NULL)
		size = (ig->src_h - 1) * stride + ig->src_w * 4;
	total_count_limit = image_get_total_count_limit();
	total_size_limit = image_get_total_size_limit();

	pthread_mutex_lock(&image_mutex);
	if (parent != NULL && !parent->in_pool) {
		pthread_mutex_unlock(&image_mutex);
		return (NULL);
	}
	if (image_check_limits_locked(parent, size, total_count_limit,
	    total_size_limit, &evicted) != 0) {
		pthread_mutex_unlock(&image_mutex);
		if (evicted) {
			__atomic_add_fetch(&image_evict_epoch, 1,
			    __ATOMIC_ACQ_REL);
			pane_actor_notify_image_evict();
		}
		return (NULL);
	}

	im = image_alloc_locked(type, ig, stride, pixels);
	im->parent = parent;
	if (parent == NULL)
		image_size += im->size;
	else {
		im->order_id = __atomic_load_n(&parent->order_id,
		    __ATOMIC_ACQUIRE);
		TAILQ_INSERT_TAIL(&parent->children, im, child_entry);
		if (parent->references == UINT_MAX)
			fatalx("invalid image reference %u", parent->id);
		parent->references++;
	}
	TAILQ_INSERT_HEAD(&all_images, im, all_entry);
	image_touch_locked(im);
	pthread_mutex_unlock(&image_mutex);

	if (evicted) {
		__atomic_add_fetch(&image_evict_epoch, 1, __ATOMIC_ACQ_REL);
		pane_actor_notify_image_evict();
	}
	return (im);
}

/* Add a reference to an image. */
void
image_ref(struct image *im)
{
	pthread_mutex_lock(&image_mutex);
	if (im->references == UINT_MAX)
		fatalx("invalid image reference %u", im->id);
	im->references++;
	pthread_mutex_unlock(&image_mutex);
}

static void
image_free_locked(struct image *im)
{
	if (im->references == 0)
		fatalx("invalid image reference %u", im->id);
	if (--im->references == 0) {
		if (im->in_pool) {
			im->in_pool = 0;
			RB_REMOVE(images, &images, im);
			TAILQ_REMOVE(&all_images, im, all_entry);
			image_count--;
			if (im->parent == NULL)
				image_size -= im->size;
		}
		if (im->parent == NULL) {
			free(im->pixels);
		} else {
			TAILQ_REMOVE(&im->parent->children, im, child_entry);
			image_free_locked(im->parent);
		}
		free(im);
	}
}

/* Free an image. */
void
image_free(struct image *im)
{
	if (im == NULL)
		return;
	pthread_mutex_lock(&image_mutex);
	image_free_locked(im);
	pthread_mutex_unlock(&image_mutex);
}

/* Get the image geometry. */
struct image_geom *
image_get_geometry(struct image *im)
{
	return (&im->geom);
}

/* Get the image pixels. */
u_char *
image_get_pixels(struct image *im, size_t *stride, size_t *size)
{
	if (stride != NULL)
		*stride = im->stride;
	if (size != NULL)
		*size = im->size;
	return (im->pixels + im->geom.src_y * im->stride + im->geom.src_x * 4);
}

/* Convert an output X position to a source image position in pixels. */
static double
image_map_x(struct image_geom *ig, u_int x, u_int w)
{
	double	p;

	p = (double)x * ig->canvas_width;
	p -= (double)ig->canvas_xoff * w;
	p *= ig->src_w;
	return (p / (w * ig->scaled_width));
}

/* Convert an output Y position to a source image position in pixels. */
static double
image_map_y(struct image_geom *ig, u_int y, u_int h)
{
	double	p;

	p = ((double)y * ig->canvas_height) - ((double)ig->canvas_yoff * h);
	return ((p * ig->src_h) / (h * ig->scaled_height));
}

/* Find source image bounds for part of an output. */
int
image_get_bounds(struct image_geom *ig, u_int x, u_int y, u_int w, u_int h,
    u_int sx, u_int sy, struct image_bounds *ib)
{
	if (x >= sx || y >= sy || w == 0 || h == 0)
		return (0);
	if (w > sx - x)
		w = sx - x;
	if (h > sy - y)
		h = sy - y;

	/* Map the requested area and clip it to the source image. */
	ib->left = image_map_x(ig, x, sx);
	ib->top = image_map_y(ig, y, sy);
	ib->right = image_map_x(ig, x + w, sx);
	ib->bottom = image_map_y(ig, y + h, sy);
	if (ib->left >= ig->src_w ||
	    ib->top >= ig->src_h ||
	    ib->right <= 0 ||
	    ib->bottom <= 0)
		return (0);
	ib->area = (ib->right - ib->left) * (ib->bottom - ib->top);

	if (ib->left < 0)
		ib->left = 0;
	if (ib->top < 0)
		ib->top = 0;
	if (ib->right > ig->src_w)
		ib->right = ig->src_w;
	if (ib->bottom > ig->src_h)
		ib->bottom = ig->src_h;
	return (1);
}

/* Map a pixel in the full output canvas to the original source pixels. */
u_char *
image_get_pixel(struct image *im, u_int x, u_int y, u_int w, u_int h)
{
	static u_char		 empty[4];
	struct image_geom	*ig = &im->geom;
	double			 px, py;
	u_int			 sx, sy;

	px = image_map_x(ig, x, w);
	py = image_map_y(ig, y, h);
	if (px < 0 || py < 0 || px >= ig->src_w || py >= ig->src_h)
		return (empty);
	sx = px;
	sy = py;
	return (image_get_pixels(im, NULL, NULL) + sy * im->stride + sx * 4);
}

/* Calculate the cell size. */
void
image_size_in_cells(u_int w, u_int h, u_int xpixel, u_int ypixel, u_int *sx,
    u_int *sy)
{
	if (xpixel == 0)
		xpixel = 8;
	if (ypixel == 0)
		ypixel = 16;
	*sx = w / xpixel + (w % xpixel != 0);
	*sy = h / ypixel + (h % ypixel != 0);
}

/* Find the source pixels covered by a rectangle of placement cells. */
void
image_get_pixel_area(struct image *im, u_int x, u_int y, u_int w, u_int h,
    u_int *px, u_int *py, u_int *pw, u_int *ph)
{
	struct image_geom	*ig;
	struct image_bounds	 ib;

	*px = *py = *pw = *ph = 0;

	if (im != NULL) {
		ig = &im->geom;
		if (image_get_bounds(ig, x, y, w, h, ig->sx, ig->sy, &ib)) {
			*px = floor(ib.left);
			*py = floor(ib.top);
			*pw = ceil(ib.right) - *px;
			*ph = ceil(ib.bottom) - *py;
		}
	}
}

static int
image_encode_one(struct ckpt_writer *w, const struct image *im, char **cause)
{
	uint64_t	sw_bits = 0, sh_bits = 0;
	u_int		parent_id = im->parent != NULL ? im->parent->id : 0;
	size_t		poff = 0;

	memcpy(&sw_bits, &im->geom.scaled_width, sizeof sw_bits);
	memcpy(&sh_bits, &im->geom.scaled_height, sizeof sh_bits);
	if (im->parent != NULL && im->pixels >= im->parent->pixels)
		poff = (size_t)(im->pixels - im->parent->pixels);

	if (ckpt_put_u32(w, im->id, cause) != 0 ||
	    ckpt_put_i32(w, (int32_t)im->type, cause) != 0 ||
	    ckpt_put_u32(w, parent_id, cause) != 0 ||
	    ckpt_put_u32(w, im->order_id, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.src_x, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.src_y, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.src_w, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.src_h, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.canvas_width, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.canvas_height, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.canvas_xoff, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.canvas_yoff, cause) != 0 ||
	    ckpt_put_u64(w, sw_bits, cause) != 0 ||
	    ckpt_put_u64(w, sh_bits, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.sx, cause) != 0 ||
	    ckpt_put_u32(w, im->geom.sy, cause) != 0 ||
	    ckpt_put_u64(w, (uint64_t)im->stride, cause) != 0)
		return (-1);

	if (parent_id == 0)
		return (ckpt_put_blob(w, im->pixels, im->size, cause));
	return (ckpt_put_u64(w, (uint64_t)poff, cause));
}

int
image_checkpoint_encode_all(struct ckpt_writer *w, char **cause)
{
	struct image	*im;
	uint64_t	 count = 0;

	TAILQ_FOREACH(im, &all_images, all_entry)
		count++;
	if (ckpt_put_varint(w, count, cause) != 0)
		return (-1);

	/* Emit root images first, then child views referencing parents. */
	TAILQ_FOREACH_REVERSE(im, &all_images, image_list, all_entry) {
		if (im->parent == NULL && image_encode_one(w, im, cause) != 0)
			return (-1);
	}
	TAILQ_FOREACH_REVERSE(im, &all_images, image_list, all_entry) {
		if (im->parent != NULL && image_encode_one(w, im, cause) != 0)
			return (-1);
	}
	return (0);
}

int
image_checkpoint_validate_geom(const struct stg_image_data *d,
    size_t parent_size, char **cause)
{
	double		sw = 0.0, sh = 0.0;
	uint64_t	last_row, end_col;
	size_t		row_bytes, need;

	if (d->id == 0) {
		xasprintf(cause, "IMGD has zero image id");
		return (-1);
	}
	if (d->type != IMAGE_TYPE_SIXEL && d->type != IMAGE_TYPE_KITTY) {
		xasprintf(cause, "IMGD %u has invalid type %d", d->id, d->type);
		return (-1);
	}
	if (d->src_w == 0 || d->src_h == 0 ||
	    d->canvas_width == 0 || d->canvas_height == 0 ||
	    d->sx == 0 || d->sy == 0 ||
	    d->sx > USHRT_MAX || d->sy > USHRT_MAX) {
		xasprintf(cause, "IMGD %u has invalid geometry", d->id);
		return (-1);
	}
	memcpy(&sw, &d->scaled_width_bits, sizeof sw);
	memcpy(&sh, &d->scaled_height_bits, sizeof sh);
	if (!(sw > 0.0) || !(sh > 0.0) || !isfinite(sw) || !isfinite(sh)) {
		xasprintf(cause, "IMGD %u has invalid scale", d->id);
		return (-1);
	}
	row_bytes = (size_t)d->src_w * 4;
	if ((uint64_t)d->src_w * 4 != row_bytes || d->stride < row_bytes) {
		xasprintf(cause, "IMGD %u stride %zu < row_bytes %zu",
		    d->id, d->stride, row_bytes);
		return (-1);
	}
	last_row = (uint64_t)d->src_y + (uint64_t)(d->src_h - 1);
	end_col = (uint64_t)d->src_x + (uint64_t)d->src_w;
	if (end_col > (uint64_t)(SIZE_MAX / 4) ||
	    (last_row != 0 &&
	    d->stride > (SIZE_MAX - (size_t)end_col * 4) / last_row)) {
		xasprintf(cause, "IMGD %u pixel buffer size overflow", d->id);
		return (-1);
	}
	need = (size_t)last_row * d->stride + (size_t)end_col * 4;
	if (d->parent_id == 0) {
		if (d->size == 0 || need > d->size) {
			xasprintf(cause,
			    "IMGD %u root blob size %zu < required %zu",
			    d->id, d->size, need);
			return (-1);
		}
	} else {
		if (d->pixel_offset > parent_size ||
		    need > parent_size - d->pixel_offset) {
			xasprintf(cause,
			    "IMGD %u child range (%zu + %zu) exceeds parent %zu",
			    d->id, d->pixel_offset, need, parent_size);
			return (-1);
		}
	}
	return (0);
}

struct image *
image_checkpoint_restore_one(const struct stg_image_data *d,
    struct image *parent)
{
	struct image_geom	 ig;
	struct image		*im;
	u_char			*pix;
	char			*cause = NULL;

	if (image_checkpoint_validate_geom(d, parent != NULL ? parent->size : 0,
	    &cause) != 0) {
		free(cause);
		return (NULL);
	}

	memset(&ig, 0, sizeof ig);
	ig.src_x = d->src_x;
	ig.src_y = d->src_y;
	ig.src_w = d->src_w;
	ig.src_h = d->src_h;
	ig.canvas_width = d->canvas_width;
	ig.canvas_height = d->canvas_height;
	ig.canvas_xoff = d->canvas_xoff;
	ig.canvas_yoff = d->canvas_yoff;
	memcpy(&ig.scaled_width, &d->scaled_width_bits,
	    sizeof ig.scaled_width);
	memcpy(&ig.scaled_height, &d->scaled_height_bits,
	    sizeof ig.scaled_height);
	ig.sx = d->sx;
	ig.sy = d->sy;

	/*
	 * Restore existing images directly without triggering limit-based
	 * eviction, so images that legitimately pre-dated a lowered limit
	 * survive live upgrade cleanly and never stall the eviction loop.
	 */
	pthread_mutex_lock(&image_mutex);
	if (parent == NULL) {
		if (d->pixels == NULL || d->size == 0) {
			pthread_mutex_unlock(&image_mutex);
			return (NULL);
		}
		pix = xmalloc(d->size);
		memcpy(pix, d->pixels, d->size);
		im = image_alloc_locked((enum image_type)d->type, &ig,
		    d->stride, pix);
		im->size = d->size;
		im->parent = NULL;
		image_size += im->size;
	} else {
		im = image_alloc_locked((enum image_type)d->type, &ig,
		    d->stride, parent->pixels + d->pixel_offset);
		im->parent = parent;
		TAILQ_INSERT_TAIL(&parent->children, im, child_entry);
		if (parent->references == UINT_MAX)
			fatalx("invalid image reference %u", parent->id);
		parent->references++;
	}
	TAILQ_INSERT_HEAD(&all_images, im, all_entry);
	image_touch_locked(im);
	im->order_id = d->order_id;
	pthread_mutex_unlock(&image_mutex);
	return (im);
}
