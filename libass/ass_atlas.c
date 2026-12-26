/*
 * Copyright (C) 2026 libass contributors
 *
 * This file is part of libass.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Frame atlas packing: copies the bitmaps of an ASS_Image list into R8
 * pages and emits one GPU-ready ASS_AtlasInstance per image (or tile).
 *
 * Layout is a deterministic shelf packer: unique bitmaps (deduplicated by
 * (bitmap, stride, w, h)) are split into cells, sorted by height then width
 * (descending) with cell index as the final tie-break, and placed onto the
 * first recent shelf with enough free width. Pixels are emitted cell by cell
 * with zero double-writing (every byte of the reported pages is written once).
 *
 * Bitmap reuse:
 *   1. Exact full-frame reuse: when the list is a frame of this renderer and
 *      its (bitmap, stride, w, h) sequence equals that of the previous pack,
 *      the pixels are left untouched and only positions/colors are refreshed.
 *   2. Incremental static-page + dynamic-zone packing: the last full pack's
 *      renderer frame is pinned (referenced via ass_frame_ref). When a later
 *      renderer frame shares >= 50% of its pixel area with pinned bitmaps and
 *      its dynamic cells fit within the pinned page size, pinned pages remain
 *      untouched in st->buffer; only the dynamic zone at the tail of the last
 *      pinned page (or appended dynamic pages) is cleared and repacked, and
 *      exact dirty row bands are recorded for ass_frame_atlas_dirty_bands().
 */

#include "config.h"
#include "ass_compat.h"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ass.h"
#include "ass_atlas.h"
#include "ass_render.h"
#include "ass_utils.h"

#define ATLAS_MAX_SIZE      32768
#define ATLAS_MAX_PADDING   64
// Number of most recent shelves searched for free space; bounds the packer
// to O(n * ATLAS_SHELF_WINDOW) on adversarial input.
#define ATLAS_SHELF_WINDOW  64
#define ATLAS_ALIGN         64

#define ATLAS_CHECK(name, cond) typedef char atlas_check_##name[(cond) ? 1 : -1]
ATLAS_CHECK(instance_size, sizeof(ASS_AtlasInstance) == 32);
ATLAS_CHECK(instance_rect, offsetof(ASS_AtlasInstance, w) == 8);
ATLAS_CHECK(instance_src, offsetof(ASS_AtlasInstance, atlas_x) == 16);
ATLAS_CHECK(instance_color, offsetof(ASS_AtlasInstance, color) == 28);
// Sort keys pack 15-bit size complements and a 31-bit index.
ATLAS_CHECK(key_bits, ATLAS_MAX_SIZE <= (1 << 15) && INT_MAX <= 0x7FFFFFFF);

typedef struct {
    const unsigned char *bitmap;
    int stride, w, h;
    int dst_x, dst_y;
    uint32_t color;
    int first;                  // index of first cell (in cells or pinned_cells)
    int n_tiles;                // >0 => cells[], <0 => pinned_cells[] (-n_tiles)
} AtlasImage;

typedef struct {
    const unsigned char *src;   // first source pixel of the tile
    int stride;
    int tx, ty;                 // tile offset inside the image
    int w, h;                   // tile size
    int x, y, shelf;            // placement
    int page;
} AtlasCell;

typedef struct {
    int page, y, h;
    int x;                      // first free column
    int first, count;           // cell range in AtlasState.shelf_cells
} AtlasShelf;

typedef struct {
    const unsigned char *bitmap;
    int stride, w, h;
    int first_cell;
    int n_tiles;
} BitmapMapEntry;

struct atlas_state {
    ASS_Atlas result;
    bool valid;                 // result describes the last successful pack
    ASS_Image *frame;           // referenced renderer frame of that pack
    int max_size, padding;

    AtlasImage *images;
    size_t images_cap;
    int n_images;

    AtlasCell *cells;           // unique packed cells (full or dynamic)
    size_t cells_cap;
    int n_unique_cells;

    uint64_t *keys;             // placement order
    size_t keys_cap;
    int *shelf_cells;           // cell indices grouped by shelf, x ascending
    size_t shelf_cells_cap;
    AtlasShelf *shelves;
    size_t shelves_cap;
    int n_shelves;

    // Open-addressed hash table for deduplicating identical bitmaps
    BitmapMapEntry *dedup_tab;
    size_t dedup_cap;
    size_t dedup_mask;

    // Persistent pinned static layout for incremental partial-animation updates
    ASS_Image *pinned_frame;    // referenced frame whose bitmaps are pinned
    BitmapMapEntry *pinned_tab; // open-addressed map: pinned bitmap -> cell range
    size_t pinned_cap;
    size_t pinned_mask;
    AtlasCell *pinned_cells;    // placed coordinates of pinned cells
    size_t pinned_cells_cap;
    int pinned_n_cells;
    int pinned_width;
    int pinned_height;
    int pinned_n_pages;
    int pinned_last_page_y;     // first free row on pinned_n_pages - 1
    int pinned_max_size;
    int pinned_padding;

    // High-water marks of the dynamic zone from the previous pack
    int dyn_prev_start_y;       // high-water row on pinned_n_pages - 1
    int dyn_prev_n_pages;       // total pages present in previous pack
    int dyn_prev_last_y;        // high-water row on dyn_prev_n_pages - 1 (> pinned_n_pages)

    ASS_AtlasDirtyBand *dirty_bands;
    size_t dirty_bands_cap;
    int n_dirty_bands;

    ASS_AtlasInstance *instances;
    size_t instances_cap;
    unsigned char *buffer;
    size_t buffer_cap;
};

static inline uint64_t hash_bitmap_key(const unsigned char *bm, int stride,
                                       int w, int h)
{
    uint64_t x = (uint64_t) (uintptr_t) bm;
    x ^= ((uint64_t) (uint32_t) w << 32) | (uint32_t) h;
    x ^= (uint64_t) (uint32_t) stride * 0x9e3779b97f4a7c15ULL;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

/**
 * \brief Ensure capacity for at least need elements, growing geometrically.
 * Contents are not preserved. On failure the array is released.
 */
static bool grow_array(void **ptr, size_t *cap, size_t need, size_t elem)
{
    if (need <= *cap)
        return true;
    size_t max = SIZE_MAX / elem;
    if (need > max)
        return false;
    size_t n = *cap > max / 2 ? max : 2 * *cap;
    if (n < need)
        n = need;
    if (n < 16 && 16 <= max)
        n = 16;
    free(*ptr);
    *ptr = malloc(n * elem);
    *cap = *ptr ? n : 0;
    return *ptr;
}

#define GROW(st, arr, need) \
    grow_array((void **) &(st)->arr, &(st)->arr##_cap, need, sizeof(*(st)->arr))

/**
 * \brief Ensure the pixel buffer holds at least need bytes.
 * Grows to need plus 25% headroom rather than doubling, so one large frame
 * pins at most 1.25 times its own size (until ass_frame_atlas_reset()) while
 * slowly growing frames still reallocate only geometrically often.
 */
static bool grow_buffer(AtlasState *st, size_t need)
{
    if (need <= st->buffer_cap)
        return true;
    size_t n = need > SIZE_MAX - need / 4 ? need : need + need / 4;
    ass_aligned_free(st->buffer);
    st->buffer = ass_aligned_alloc(ATLAS_ALIGN, n, false);
    if (!st->buffer && n > need)
        st->buffer = ass_aligned_alloc(ATLAS_ALIGN, n = need, false);
    st->buffer_cap = st->buffer ? n : 0;
    return st->buffer;
}

static bool grow_buffer_preserve(AtlasState *st, size_t keep, size_t need)
{
    if (need <= st->buffer_cap)
        return true;
    size_t n = need > SIZE_MAX - need / 4 ? need : need + need / 4;
    unsigned char *nb = ass_aligned_alloc(ATLAS_ALIGN, n, false);
    if (!nb && n > need)
        nb = ass_aligned_alloc(ATLAS_ALIGN, n = need, false);
    if (!nb)
        return false;
    if (st->buffer && keep > 0)
        memcpy(nb, st->buffer, keep);
    ass_aligned_free(st->buffer);
    st->buffer = nb;
    st->buffer_cap = n;
    return true;
}

static void set_frame(ASS_Renderer *priv, AtlasState *st, ASS_Image *frame)
{
    if (frame == st->frame)
        return;
    ass_frame_ref(frame);
    ass_frame_unref(priv, st->frame);
    st->frame = frame;
}

static void set_pinned_frame(ASS_Renderer *priv, AtlasState *st,
                             ASS_Image *frame)
{
    if (frame == st->pinned_frame)
        return;
    ass_frame_ref(frame);
    ass_frame_unref(priv, st->pinned_frame);
    st->pinned_frame = frame;
}

void ass_atlas_state_free(ASS_Renderer *priv, AtlasState *st)
{
    if (!st)
        return;
    ass_frame_unref(priv, st->frame);
    ass_frame_unref(priv, st->pinned_frame);
    free(st->images);
    free(st->cells);
    free(st->keys);
    free(st->shelf_cells);
    free(st->shelves);
    free(st->dedup_tab);
    free(st->pinned_tab);
    free(st->pinned_cells);
    free(st->dirty_bands);
    free(st->instances);
    ass_aligned_free(st->buffer);
    free(st);
}

void ass_frame_atlas_reset(ASS_Renderer *priv)
{
    if (!priv)
        return;
    ass_atlas_state_free(priv, priv->atlas);
    priv->atlas = NULL;
}

int ass_frame_atlas_dirty_bands(ASS_Renderer *priv,
                                ASS_AtlasDirtyBand *out, int cap)
{
    if (!priv || !priv->atlas || !priv->atlas->valid)
        return 0;
    const AtlasState *st = priv->atlas;
    if (!st->result.pixels_changed || st->n_dirty_bands <= 0)
        return 0;
    if (out && cap > 0) {
        int n = FFMIN(st->n_dirty_bands, cap);
        memcpy(out, st->dirty_bands, (size_t) n * sizeof(*out));
    }
    return st->n_dirty_bands;
}

static inline bool skip_image(const ASS_Image *img)
{
    return img->w <= 0 || img->h <= 0 || !img->bitmap ||
           (img->color & 0xFF) == 0xFF;
}

static void sift_down(uint64_t *keys, size_t root, size_t n)
{
    uint64_t v = keys[root];
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= n)
            break;
        if (child + 1 < n && keys[child + 1] > keys[child])
            child++;
        if (keys[child] <= v)
            break;
        keys[root] = keys[child];
        root = child;
    }
    keys[root] = v;
}

/**
 * \brief Sort keys ascending in place.
 * Heapsort instead of qsort(), which may allocate (glibc merge sort);
 * keys are unique, so the order is fully determined.
 */
static void sort_keys(uint64_t *keys, size_t n)
{
    if (n < 2)
        return;
    for (size_t i = n / 2; i-- > 0;)
        sift_down(keys, i, n);
    for (size_t end = n - 1; end > 0; end--) {
        uint64_t top = keys[0];
        keys[0] = keys[end];
        keys[end] = top;
        sift_down(keys, 0, end);
    }
}

static bool prepare_bitmap_map(BitmapMapEntry **tab, size_t *cap, size_t *mask,
                               size_t count)
{
    size_t max_entries = SIZE_MAX / sizeof(**tab);
    if (count > max_entries / 4)
        return false;
    size_t need = 32;
    while (need < count * 2)
        need <<= 1;
    if (need > *cap) {
        free(*tab);
        *tab = malloc(need * sizeof(**tab));
        if (!*tab) {
            *cap = 0;
            *mask = 0;
            return false;
        }
        *cap = need;
    }
    memset(*tab, 0, need * sizeof(**tab));
    *mask = need - 1;
    return true;
}

/**
 * \brief Place all cells on shelves of the given width.
 * The shelves array must hold n_cells entries (one shelf per cell at most).
 */
static void place_cells(AtlasState *st, int n_cells, int width, int max_size,
                        int pad, int *n_pages, int *used_w, int *height,
                        int *last_page_y)
{
    int n_shelves = 0, page = 0, next_y = pad, max_y = 0;
    for (int k = 0; k < n_cells; k++) {
        AtlasCell *cell = &st->cells[st->keys[k] & 0x7FFFFFFF];
        int need = cell->w + pad;

        int s = n_shelves > ATLAS_SHELF_WINDOW ? n_shelves - ATLAS_SHELF_WINDOW : 0;
        for (; s < n_shelves; s++)
            if (st->shelves[s].x <= width - need)
                break;

        if (s == n_shelves) {
            // Heights are non-increasing, so the new shelf is as tall as
            // this cell; cell->h + 2 * pad <= max_size holds by tiling.
            if (cell->h + pad > max_size - next_y) {
                if (next_y > max_y)
                    max_y = next_y;
                page++;
                next_y = pad;
            }
            st->shelves[s] = (AtlasShelf) {
                .page = page, .y = next_y, .h = cell->h, .x = pad,
            };
            next_y += cell->h + pad;
            n_shelves++;
        }

        AtlasShelf *shelf = &st->shelves[s];
        cell->x = shelf->x;
        cell->y = shelf->y;
        cell->shelf = s;
        cell->page = shelf->page;
        shelf->x += need;
        shelf->count++;
    }
    if (next_y > max_y)
        max_y = next_y;
    int max_x = 0;
    for (int s = 0; s < n_shelves; s++)
        max_x = FFMAX(max_x, st->shelves[s].x);
    st->n_shelves = n_shelves;
    *used_w = max_x;
    *n_pages = page + 1;
    *height = max_y;
    if (last_page_y)
        *last_page_y = next_y;
}

/**
 * \brief Emit all shelves cell-by-cell with zero double-writing.
 * Every byte of the page volume is written exactly once (image data or zero),
 * while reading each source bitmap sequentially row by row.
 */
static void emit_pages(AtlasState *st, int n_pages, int width, int height,
                       int pad)
{
    size_t page_size = (size_t) width * height;
    unsigned char *page = st->buffer;
    int cur = 0, row = 0;

    for (int s = 0; s < st->n_shelves; s++) {
        const AtlasShelf *shelf = &st->shelves[s];
        while (shelf->page != cur) {
            if (height > row)
                memset(page + (size_t) row * width, 0,
                       (size_t) (height - row) * width);
            page += page_size;
            cur++;
            row = 0;
        }
        if (shelf->y > row)
            memset(page + (size_t) row * width, 0,
                   (size_t) (shelf->y - row) * width);

        const int *list = st->shelf_cells + shelf->first;
        unsigned char *shelf_base = page + (size_t) shelf->y * width;

        if (pad > 0) {
            for (int r = 0; r < shelf->h; r++)
                memset(shelf_base + (size_t) r * width, 0, (size_t) pad);
        }

        for (int i = 0; i < shelf->count; i++) {
            const AtlasCell *cell = &st->cells[list[i]];
            unsigned char *dst = shelf_base + cell->x;
            const unsigned char *src = cell->src;
            const int w = cell->w, h = cell->h, stride = cell->stride;
            assert(cell->x + w + pad <= width);

            if (pad == 0) {
                if (w == width && stride == width) {
                    memcpy(dst, src, (size_t) w * h);
                } else {
                    for (int r = 0; r < h; r++) {
                        memcpy(dst, src, (size_t) w);
                        dst += width;
                        src += stride;
                    }
                }
                if (h < shelf->h) {
                    unsigned char *zd = shelf_base + (size_t) h * width + cell->x;
                    for (int r = h; r < shelf->h; r++) {
                        memset(zd, 0, (size_t) w);
                        zd += width;
                    }
                }
            } else {
                for (int r = 0; r < h; r++) {
                    memcpy(dst, src, (size_t) w);
                    if (pad == 1)
                        dst[w] = 0;
                    else
                        memset(dst + w, 0, (size_t) pad);
                    dst += width;
                    src += stride;
                }
                if (h < shelf->h) {
                    unsigned char *zd = shelf_base + (size_t) h * width + cell->x;
                    size_t span = (size_t) (w + pad);
                    for (int r = h; r < shelf->h; r++) {
                        memset(zd, 0, span);
                        zd += width;
                    }
                }
            }
        }

        if (width > shelf->x) {
            unsigned char *td = shelf_base + shelf->x;
            size_t tail_w = (size_t) (width - shelf->x);
            for (int r = 0; r < shelf->h; r++) {
                memset(td, 0, tail_w);
                td += width;
            }
        }
        row = shelf->y + shelf->h;
    }

    while (cur < n_pages) {
        if (height > row)
            memset(page + (size_t) row * width, 0,
                   (size_t) (height - row) * width);
        page += page_size;
        cur++;
        row = 0;
    }
}

static bool save_pinned_state(AtlasState *st, int n_unique_cells, int width,
                              int height, int n_pages, int last_page_y,
                              int max_size, int pad)
{
    if (!GROW(st, pinned_cells, (size_t) n_unique_cells))
        return false;
    memcpy(st->pinned_cells, st->cells,
           (size_t) n_unique_cells * sizeof(AtlasCell));

    if (!prepare_bitmap_map(&st->pinned_tab, &st->pinned_cap, &st->pinned_mask,
                            (size_t) st->n_images))
        return false;

    size_t mask = st->pinned_mask;
    for (int k = 0; k < st->n_images; k++) {
        const AtlasImage *im = &st->images[k];
        size_t slot = (size_t) hash_bitmap_key(im->bitmap, im->stride,
                                               im->w, im->h) & mask;
        while (st->pinned_tab[slot].bitmap) {
            const BitmapMapEntry *e = &st->pinned_tab[slot];
            if (e->bitmap == im->bitmap && e->stride == im->stride &&
                e->w == im->w && e->h == im->h)
                break;
            slot = (slot + 1) & mask;
        }
        if (!st->pinned_tab[slot].bitmap) {
            st->pinned_tab[slot] = (BitmapMapEntry) {
                .bitmap = im->bitmap, .stride = im->stride,
                .w = im->w, .h = im->h,
                .first_cell = im->first, .n_tiles = im->n_tiles,
            };
        }
    }

    st->pinned_n_cells = n_unique_cells;
    st->pinned_width = width;
    st->pinned_height = height;
    st->pinned_n_pages = n_pages;
    st->pinned_last_page_y = last_page_y;
    st->pinned_max_size = max_size;
    st->pinned_padding = pad;
    st->dyn_prev_start_y = last_page_y;
    st->dyn_prev_n_pages = n_pages;
    st->dyn_prev_last_y = 0;
    return true;
}

static inline const BitmapMapEntry *lookup_pinned(const AtlasState *st,
                                                  const ASS_Image *img)
{
    if (!st->pinned_frame || !st->pinned_tab)
        return NULL;
    size_t mask = st->pinned_mask;
    size_t slot = (size_t) hash_bitmap_key(img->bitmap, img->stride,
                                           img->w, img->h) & mask;
    while (st->pinned_tab[slot].bitmap) {
        const BitmapMapEntry *e = &st->pinned_tab[slot];
        if (e->bitmap == img->bitmap && e->stride == img->stride &&
            e->w == img->w && e->h == img->h)
            return e;
        slot = (slot + 1) & mask;
    }
    return NULL;
}

/**
 * \brief Incrementally pack a renderer frame against the pinned static pages.
 * Keeps pinned pages untouched in st->buffer, clears only max(cur, prev) rows
 * in the dynamic zone, packs & copies only dynamic cells, and emits all
 * instances in exact blend order.
 */
static bool try_pack_incremental(AtlasState *st, ASS_Image *images, int n,
                                 int max_size, int pad, int max_pages)
{
    if (!st->valid || !st->pinned_frame ||
            st->pinned_max_size != max_size || st->pinned_padding != pad)
        return false;

    const int width = st->pinned_width;
    const int height = st->pinned_height;
    const int tile = max_size - 2 * pad;

    if (!GROW(st, images, (size_t) n))
        return false;

    uint64_t pinned_area = 0, dyn_area = 0;
    int n_dyn_imgs = 0;
    uint64_t total_inst = 0;
    int k = 0;
    for (ASS_Image *img = images; img; img = img->next) {
        if (skip_image(img))
            continue;
        const BitmapMapEntry *pe = lookup_pinned(st, img);
        if (pe) {
            if ((uint64_t) pe->n_tiles > INT_MAX - total_inst)
                return false;
            pinned_area += (uint64_t) img->w * img->h;
            st->images[k++] = (AtlasImage) {
                .bitmap = img->bitmap, .stride = img->stride,
                .w = img->w, .h = img->h,
                .dst_x = img->dst_x, .dst_y = img->dst_y,
                .color = img->color,
                .first = pe->first_cell,
                .n_tiles = -pe->n_tiles,
            };
            total_inst += (uint64_t) pe->n_tiles;
        } else {
            int cw = FFMIN(img->w, tile);
            int ch = FFMIN(img->h, tile);
            if (cw + 2 * pad > width || ch + 2 * pad > height)
                return false;
            uint64_t nx = (img->w - 1) / tile + 1;
            uint64_t ny = (img->h - 1) / tile + 1;
            uint64_t tiles = nx * ny;
            if (tiles > INT_MAX - total_inst)
                return false;
            dyn_area += (uint64_t) img->w * img->h;
            st->images[k++] = (AtlasImage) {
                .bitmap = img->bitmap, .stride = img->stride,
                .w = img->w, .h = img->h,
                .dst_x = img->dst_x, .dst_y = img->dst_y,
                .color = img->color,
                .first = -1,
                .n_tiles = (int) tiles,
            };
            total_inst += tiles;
            n_dyn_imgs++;
        }
    }

    // Require at least 50% of pixel area to be pinned static content.
    if (pinned_area == 0 || pinned_area < dyn_area)
        return false;

    if (!GROW(st, instances, total_inst))
        return false;

    int n_dyn_cells = 0;
    if (n_dyn_imgs > 0) {
        if (!GROW(st, cells, total_inst) || !GROW(st, keys, total_inst) ||
                !GROW(st, shelves, total_inst))
            return false;
        if (!prepare_bitmap_map(&st->dedup_tab, &st->dedup_cap,
                                &st->dedup_mask, (size_t) n_dyn_imgs))
            return false;

        size_t dmask = st->dedup_mask;
        for (int i = 0; i < n; i++) {
            AtlasImage *im = &st->images[i];
            if (im->n_tiles < 0)
                continue;
            size_t slot = (size_t) hash_bitmap_key(im->bitmap, im->stride,
                                                   im->w, im->h) & dmask;
            bool found = false;
            while (st->dedup_tab[slot].bitmap) {
                const BitmapMapEntry *e = &st->dedup_tab[slot];
                if (e->bitmap == im->bitmap && e->stride == im->stride &&
                    e->w == im->w && e->h == im->h) {
                    im->first = e->first_cell;
                    found = true;
                    break;
                }
                slot = (slot + 1) & dmask;
            }
            if (found)
                continue;

            im->first = n_dyn_cells;
            st->dedup_tab[slot] = (BitmapMapEntry) {
                .bitmap = im->bitmap, .stride = im->stride,
                .w = im->w, .h = im->h,
                .first_cell = n_dyn_cells, .n_tiles = im->n_tiles,
            };
            for (int ty = 0; ty < im->h; ty += tile) {
                int th = FFMIN(tile, im->h - ty);
                for (int tx = 0; tx < im->w; tx += tile) {
                    int tw = FFMIN(tile, im->w - tx);
                    st->cells[n_dyn_cells] = (AtlasCell) {
                        .src = im->bitmap + (ptrdiff_t) ty * im->stride + tx,
                        .stride = im->stride, .tx = tx, .ty = ty,
                        .w = tw, .h = th,
                    };
                    st->keys[n_dyn_cells] =
                        (uint64_t) (ATLAS_MAX_SIZE - th) << 46 |
                        (uint64_t) (ATLAS_MAX_SIZE - tw) << 31 |
                        (uint64_t) n_dyn_cells;
                    n_dyn_cells++;
                }
            }
        }
        sort_keys(st->keys, (size_t) n_dyn_cells);
    }

    // Place dynamic cells starting at (pinned_n_pages - 1, pinned_last_page_y),
    // spilling onto appended dynamic pages if needed.
    const int start_page = st->pinned_n_pages - 1;
    const int start_y = st->pinned_last_page_y;
    int page = start_page;
    int next_y = start_y;
    int cur_start_y = start_y;
    int n_shelves = 0;

    for (int i = 0; i < n_dyn_cells; i++) {
        AtlasCell *cell = &st->cells[st->keys[i] & 0x7FFFFFFF];
        int need = cell->w + pad;
        int s = n_shelves > ATLAS_SHELF_WINDOW ? n_shelves - ATLAS_SHELF_WINDOW : 0;
        for (; s < n_shelves; s++)
            if (st->shelves[s].x <= width - need)
                break;

        if (s == n_shelves) {
            if (cell->h + pad > height - next_y) {
                page++;
                next_y = pad;
                if (page >= max_pages)
                    return false;
            }
            st->shelves[s] = (AtlasShelf) {
                .page = page, .y = next_y, .h = cell->h, .x = pad,
            };
            next_y += cell->h + pad;
            if (page == start_page)
                cur_start_y = next_y;
            n_shelves++;
        }

        AtlasShelf *shelf = &st->shelves[s];
        cell->x = shelf->x;
        cell->y = shelf->y;
        cell->page = shelf->page;
        cell->shelf = s;
        shelf->x += need;
        shelf->count++;
    }

    int total_pages = (n_dyn_cells > 0) ? (page + 1) : st->pinned_n_pages;
    if (total_pages > max_pages)
        return false;

    size_t page_size = (size_t) width * height;
    if ((size_t) total_pages > SIZE_MAX / page_size)
        return false;
    if (!GROW(st, dirty_bands, (size_t) total_pages))
        return false;

    const unsigned char *prev_buffer = st->buffer;
    const int prev_n_pages = st->result.n_pages;
    size_t pinned_bytes = (size_t) st->pinned_n_pages * page_size;
    size_t total_bytes = (size_t) total_pages * page_size;
    if (!grow_buffer_preserve(st, pinned_bytes, total_bytes))
        return false;

    // If the backing buffer moved, pages beyond pinned_n_pages were not copied
    // and must be initialized in full.
    if (st->buffer != prev_buffer) {
        st->dyn_prev_n_pages = st->pinned_n_pages;
        st->dyn_prev_last_y = 0;
    }

    int n_dirty = 0;

    // Clear dirty band on start_page (only rows between start_y and max(cur, prev)).
    int clear_start_y_end = FFMAX(cur_start_y, st->dyn_prev_start_y);
    if (clear_start_y_end > start_y) {
        memset(st->buffer + (size_t) start_page * page_size +
               (size_t) start_y * width,
               0, (size_t) (clear_start_y_end - start_y) * width);
        st->dirty_bands[n_dirty++] = (ASS_AtlasDirtyBand) {
            .page = start_page,
            .y = start_y,
            .height = clear_start_y_end - start_y,
        };
    }

    // Clear extra dynamic pages [pinned_n_pages, total_pages).
    for (int p = st->pinned_n_pages; p < total_pages; p++) {
        int clear_h;
        if (p >= st->dyn_prev_n_pages) {
            // Newly active page: zero entire page so trailing rows are 0.
            clear_h = height;
        } else {
            int cy = (p == page) ? next_y : height;
            int py = (p == st->dyn_prev_n_pages - 1) ? st->dyn_prev_last_y : height;
            clear_h = FFMAX(cy, py);
        }
        if (clear_h > 0) {
            memset(st->buffer + (size_t) p * page_size, 0,
                   (size_t) clear_h * width);
            st->dirty_bands[n_dirty++] = (ASS_AtlasDirtyBand) {
                .page = p,
                .y = 0,
                .height = clear_h,
            };
        }
    }

    // Copy only dynamic cells.
    for (int i = 0; i < n_dyn_cells; i++) {
        const AtlasCell *cell = &st->cells[i];
        unsigned char *dst = st->buffer + (size_t) cell->page * page_size +
                             (size_t) cell->y * width + cell->x;
        const unsigned char *src = cell->src;
        int w = cell->w, h = cell->h, stride = cell->stride;
        if (w == width && stride == width) {
            memcpy(dst, src, (size_t) w * h);
        } else {
            for (int r = 0; r < h; r++) {
                memcpy(dst, src, (size_t) w);
                dst += width;
                src += stride;
            }
        }
    }

    st->dyn_prev_start_y = cur_start_y;
    st->dyn_prev_n_pages = total_pages;
    st->dyn_prev_last_y = (total_pages > st->pinned_n_pages) ? next_y : 0;
    st->n_unique_cells = n_dyn_cells;
    st->n_shelves = n_shelves;
    st->n_dirty_bands = n_dirty;

    // Emit all instances in exact blend order.
    int inst_i = 0;
    for (int i = 0; i < n; i++) {
        const AtlasImage *im = &st->images[i];
        if (im->n_tiles < 0) {
            int nt = -im->n_tiles;
            for (int t = 0; t < nt; t++) {
                const AtlasCell *cell = &st->pinned_cells[im->first + t];
                st->instances[inst_i++] = (ASS_AtlasInstance) {
                    .dst_x = im->dst_x + cell->tx, .dst_y = im->dst_y + cell->ty,
                    .w = cell->w, .h = cell->h,
                    .atlas_x = cell->x, .atlas_y = cell->y,
                    .page = cell->page,
                    .color = im->color,
                };
            }
        } else {
            for (int t = 0; t < im->n_tiles; t++) {
                const AtlasCell *cell = &st->cells[im->first + t];
                st->instances[inst_i++] = (ASS_AtlasInstance) {
                    .dst_x = im->dst_x + cell->tx, .dst_y = im->dst_y + cell->ty,
                    .w = cell->w, .h = cell->h,
                    .atlas_x = cell->x, .atlas_y = cell->y,
                    .page = cell->page,
                    .color = im->color,
                };
            }
        }
    }

    bool pixels_changed = n_dirty > 0 || total_pages != prev_n_pages ||
                          st->buffer != prev_buffer;
    st->n_images = n;
    st->result = (ASS_Atlas) {
        .instances = st->instances, .n_instances = inst_i,
        .n_pages = total_pages, .width = width, .height = height,
        .buffer = st->buffer,
        .pixels_changed = pixels_changed ? 1 : 0,
        .instances_changed = 1,
    };
    return true;
}

static const ASS_Atlas *pack_empty(AtlasState *st)
{
    ASS_Atlas *res = &st->result;
    bool was_empty = st->valid && !res->n_pages;
    bool had_none = st->valid && !res->n_instances;
    st->n_dirty_bands = 0;
    *res = (ASS_Atlas) {
        .instances = st->instances,
        .pixels_changed = !was_empty,
        .instances_changed = !had_none,
    };
    return res;
}

/**
 * \brief Lay out and copy n validated images from scratch.
 * \return false if more than max_pages pages are needed, on size overflow
 * or on allocation failure
 */
static bool pack_full(AtlasState *st, ASS_Image *images, int n,
                      int max_size, int pad, int max_pages, bool own_frame)
{
    ASS_Atlas *res = &st->result;
    const int tile = max_size - 2 * pad;

    if (!GROW(st, images, (size_t) n))
        return false;
    if (!prepare_bitmap_map(&st->dedup_tab, &st->dedup_cap,
                            &st->dedup_mask, (size_t) n))
        return false;
    size_t dmask = st->dedup_mask;

    // Every unique cell occupies (w + pad) x (h + pad) texels inside the
    // (max_size - pad)^2 area of its page, which bounds the page count from
    // below; check it before anything proportional to the cell count is
    // allocated. The bound is at most 2^31 * 2^30, so it cannot overflow.
    const uint64_t page_area = (uint64_t) (max_size - pad) * (max_size - pad);
    const uint64_t max_area = (uint64_t) max_pages * page_area;
    uint64_t n_unique_cells = 0, n_total_inst = 0, area = 0;
    int k = 0;
    for (ASS_Image *img = images; img; img = img->next) {
        if (skip_image(img))
            continue;
        uint64_t nx = (img->w - 1) / tile + 1, ny = (img->h - 1) / tile + 1;
        uint64_t tiles = nx * ny;
        if (tiles > INT_MAX - n_total_inst)
            return false;

        int first_cell = -1;
        size_t slot = (size_t) hash_bitmap_key(img->bitmap, img->stride,
                                               img->w, img->h) & dmask;
        while (st->dedup_tab[slot].bitmap) {
            const BitmapMapEntry *e = &st->dedup_tab[slot];
            if (e->bitmap == img->bitmap && e->stride == img->stride &&
                e->w == img->w && e->h == img->h) {
                first_cell = e->first_cell;
                break;
            }
            slot = (slot + 1) & dmask;
        }
        if (first_cell < 0) {
            // Both factors are below 2^38; their product may not fit.
            uint64_t ew = img->w + nx * pad, eh = img->h + ny * pad;
            if (eh > (max_area - area) / ew)
                return false;
            area += ew * eh;
            first_cell = (int) n_unique_cells;
            st->dedup_tab[slot] = (BitmapMapEntry) {
                .bitmap = img->bitmap, .stride = img->stride,
                .w = img->w, .h = img->h,
                .first_cell = first_cell, .n_tiles = (int) tiles,
            };
            n_unique_cells += tiles;
        }

        st->images[k++] = (AtlasImage) {
            .bitmap = img->bitmap, .stride = img->stride,
            .w = img->w, .h = img->h,
            .dst_x = img->dst_x, .dst_y = img->dst_y,
            .color = img->color,
            .first = first_cell, .n_tiles = (int) tiles,
        };
        n_total_inst += tiles;
    }
    st->n_images = n;

    if (!GROW(st, cells, n_unique_cells) || !GROW(st, keys, n_unique_cells) ||
            !GROW(st, shelves, n_unique_cells) ||
            !GROW(st, shelf_cells, n_unique_cells) ||
            !GROW(st, instances, n_total_inst))
        return false;

    int max_w = 0;
    int c = 0;
    for (k = 0; k < n; k++) {
        const AtlasImage *img = &st->images[k];
        if (img->first < c)
            continue;
        for (int ty = 0; ty < img->h; ty += tile) {
            int th = FFMIN(tile, img->h - ty);
            for (int tx = 0; tx < img->w; tx += tile) {
                int tw = FFMIN(tile, img->w - tx);
                st->cells[c] = (AtlasCell) {
                    .src = img->bitmap + (ptrdiff_t) ty * img->stride + tx,
                    .stride = img->stride,
                    .tx = tx, .ty = ty, .w = tw, .h = th,
                };
                st->keys[c] = (uint64_t) (ATLAS_MAX_SIZE - th) << 46 |
                              (uint64_t) (ATLAS_MAX_SIZE - tw) << 31 |
                              (uint64_t) c;
                max_w = FFMAX(max_w, tw);
                c++;
            }
        }
    }
    st->n_unique_cells = c;
    sort_keys(st->keys, (size_t) c);

    // Aim for a roughly square page that fits the widest cell; width is
    // rounded up to a multiple of 4 where max_size permits.
    int width = max_w + 2 * pad;
    double side = ceil(sqrt((double) area)) + pad;
    if (side > width)
        width = side < max_size ? (int) side : max_size;
    width = FFMIN((width + 3) & ~3, max_size);

    int n_pages, used_w, height, last_page_y;
    place_cells(st, c, width, max_size, pad, &n_pages, &used_w, &height,
                &last_page_y);
    if (n_pages > 1 && width < max_size) {
        width = max_size;
        place_cells(st, c, width, max_size, pad, &n_pages, &used_w, &height,
                    &last_page_y);
    }
    if (n_pages > max_pages)
        return false;
    // Drop unused columns; every shelf ends at most at used_w.
    width = FFMIN((used_w + 3) & ~3, width);

    size_t page_size = (size_t) width * height;
    if ((size_t) n_pages > SIZE_MAX / page_size)
        return false;
    if (!GROW(st, dirty_bands, (size_t) n_pages))
        return false;
    if (!grow_buffer(st, (size_t) n_pages * page_size))
        return false;

    // Group cells by shelf; placement order keeps x ascending per shelf.
    int start = 0;
    for (int s = 0; s < st->n_shelves; s++) {
        st->shelves[s].first = start;
        start += st->shelves[s].count;
        st->shelves[s].count = 0;
    }
    for (int i = 0; i < c; i++) {
        int idx = st->keys[i] & 0x7FFFFFFF;
        AtlasShelf *shelf = &st->shelves[st->cells[idx].shelf];
        st->shelf_cells[shelf->first + shelf->count++] = idx;
    }

    emit_pages(st, n_pages, width, height, pad);

    int inst_i = 0;
    for (k = 0; k < n; k++) {
        const AtlasImage *img = &st->images[k];
        for (int t = 0; t < img->n_tiles; t++) {
            const AtlasCell *cell = &st->cells[img->first + t];
            st->instances[inst_i++] = (ASS_AtlasInstance) {
                .dst_x = img->dst_x + cell->tx, .dst_y = img->dst_y + cell->ty,
                .w = cell->w, .h = cell->h,
                .atlas_x = cell->x, .atlas_y = cell->y,
                .page = cell->page,
                .color = img->color,
            };
        }
    }

    if (height > 0) {
        for (int p = 0; p < n_pages; p++) {
            st->dirty_bands[p] = (ASS_AtlasDirtyBand) {
                .page = p, .y = 0, .height = height,
            };
        }
        st->n_dirty_bands = n_pages;
    } else {
        st->n_dirty_bands = 0;
    }

    if (own_frame) {
        if (!save_pinned_state(st, c, width, height, n_pages, last_page_y,
                               max_size, pad))
            st->pinned_n_cells = 0;
    }

    *res = (ASS_Atlas) {
        .instances = st->instances, .n_instances = inst_i,
        .n_pages = n_pages, .width = width, .height = height,
        .buffer = st->buffer,
        .pixels_changed = 1, .instances_changed = 1,
    };
    return true;
}

/**
 * \brief Refresh positions and colors after a pixel-identical frame.
 */
static void update_placement(AtlasState *st, ASS_Image *images)
{
    int inst_i = 0;
    int k = 0;
    for (ASS_Image *img = images; img; img = img->next) {
        if (skip_image(img))
            continue;
        AtlasImage *rec = &st->images[k++];
        rec->dst_x = img->dst_x;
        rec->dst_y = img->dst_y;
        rec->color = img->color;
        int nt = rec->n_tiles < 0 ? -rec->n_tiles : rec->n_tiles;
        const AtlasCell *base = rec->n_tiles < 0 ? st->pinned_cells : st->cells;
        for (int t = 0; t < nt; t++) {
            ASS_AtlasInstance *inst = &st->instances[inst_i++];
            inst->dst_x = rec->dst_x + base[rec->first + t].tx;
            inst->dst_y = rec->dst_y + base[rec->first + t].ty;
            inst->color = rec->color;
        }
    }
}

const ASS_Atlas *ass_frame_pack_atlas(ASS_Renderer *priv, ASS_Image *images,
                                      int max_size, int padding,
                                      int max_pages)
{
    if (!priv)
        return NULL;

    AtlasState *st = priv->atlas;
    if (!st) {
        st = priv->atlas = calloc(1, sizeof(*st));
        if (!st)
            return NULL;
    }

    if (padding < 0 || padding > ATLAS_MAX_PADDING ||
            max_size <= 2 * padding || max_pages < 1)
        goto fail;
    max_size = FFMIN(max_size, ATLAS_MAX_SIZE);

    // Only a frame of this renderer can be compared by bitmap address:
    // the previously packed frame is still referenced, see above.
    bool own_frame = images && (images == priv->images_root ||
                                images == st->frame);
    bool same_pixels = own_frame && st->frame && st->valid &&
                       st->max_size == max_size && st->padding == padding &&
                       st->result.n_pages <= max_pages;
    bool same_place = true;

    // Validate, count, and compare with the previous pack.
    int n = 0;
    for (ASS_Image *img = images; img; img = img->next) {
        if (skip_image(img))
            continue;
        if (img->stride < img->w || n == INT_MAX ||
                img->dst_x > INT_MAX - (img->w - 1) ||
                img->dst_y > INT_MAX - (img->h - 1))
            goto fail;
        if (same_pixels && n >= st->n_images) {
            same_pixels = false;
        } else if (same_pixels) {
            const AtlasImage *prev = &st->images[n];
            if (prev->bitmap != img->bitmap || prev->stride != img->stride ||
                    prev->w != img->w || prev->h != img->h)
                same_pixels = false;
            else if (prev->dst_x != img->dst_x || prev->dst_y != img->dst_y ||
                     prev->color != img->color)
                same_place = false;
        }
        n++;
    }

    if (same_pixels && n == st->n_images) {
        if (!same_place)
            update_placement(st, images);
        st->result.pixels_changed = 0;
        st->result.instances_changed = !same_place;
        st->n_dirty_bands = 0;
        set_frame(priv, st, images);
        return &st->result;
    }

    if (!n) {
        st->n_images = 0;
        pack_empty(st);
        set_pinned_frame(priv, st, NULL);
    } else if (own_frame &&
               try_pack_incremental(st, images, n, max_size, padding, max_pages)) {
        // Incremental update kept pinned_frame intact.
    } else {
        st->valid = false;
        if (!pack_full(st, images, n, max_size, padding, max_pages, own_frame))
            goto fail;
        set_pinned_frame(priv, st,
                         (own_frame && st->pinned_n_cells > 0) ? images : NULL);
    }
    st->valid = true;
    st->max_size = max_size;
    st->padding = padding;
    set_frame(priv, st, own_frame ? images : NULL);
    return &st->result;

fail:
    st->valid = false;
    st->n_images = 0;
    st->n_dirty_bands = 0;
    set_pinned_frame(priv, st, NULL);
    // Keep a frame that only this reference keeps alive (the previously
    // packed one, passed again after a newer ass_render_frame): the caller
    // may fall back to drawing it. It is not compared while !valid.
    set_frame(priv, st, images == st->frame ? images : NULL);
    st->result = (ASS_Atlas) { .pixels_changed = 1, .instances_changed = 1 };
    return NULL;
}
