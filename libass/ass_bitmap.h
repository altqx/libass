/*
 * Copyright (C) 2006 Evgeniy Stepanov <eugeni.stepanov@gmail.com>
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

#ifndef LIBASS_BITMAP_H
#define LIBASS_BITMAP_H

#include <stdbool.h>
#include <ft2build.h>
#include FT_GLYPH_H

#include "ass.h"
#include "ass_outline.h"
#include "ass_bitmap_engine.h"
#include "ass_utils.h"

typedef struct {
    int32_t left, top;
    int32_t w, h;         // width, height
    ptrdiff_t stride;
    uint8_t *buffer;      // h * stride buffer
} Bitmap;

bool ass_alloc_bitmap(const BitmapEngine *engine, Bitmap *bm, int32_t w, int32_t h, bool zero);
bool ass_realloc_bitmap(const BitmapEngine *engine, Bitmap *bm, int32_t w, int32_t h);
bool ass_copy_bitmap(const BitmapEngine *engine, Bitmap *dst, const Bitmap *src);
void ass_free_bitmap(Bitmap *bm);

struct render_context;
struct rasterizer_data;

bool ass_outline_to_bitmap(struct render_context *state, Bitmap *bm,
                           ASS_Outline *outline1, ASS_Outline *outline2);
bool ass_outline_to_bitmap_clipped_ex(const BitmapEngine *engine,
                                      struct rasterizer_data *rst, Bitmap *bm,
                                      ASS_Outline *outline1, ASS_Outline *outline2,
                                      int32_t cx0, int32_t cy0,
                                      int32_t cx1, int32_t cy1);
bool ass_outline_to_bitmap_clipped(struct render_context *state, Bitmap *bm,
                                   ASS_Outline *outline1, ASS_Outline *outline2,
                                   int32_t cx0, int32_t cy0,
                                   int32_t cx1, int32_t cy1);

typedef struct {
    int level, radius;
    int16_t coeff[8];
} BlurMethod;

#define BLUR_METHOD_CACHE_ORDER 4

// Per-renderer blur state
typedef struct {
    // direct-mapped memo of find_best_method(), keyed by bits of r2, 0 = empty
    uint64_t method_key[1 << BLUR_METHOD_CACHE_ORDER];
    BlurMethod method[1 << BLUR_METHOD_CACHE_ORDER];

    // scratch buffer reused by blur passes, aligned to 1 << engine->align_order,
    // so a context must always be used with the same engine
    void *tmp;
    size_t tmp_size;
} BlurContext;

void ass_blur_context_done(BlurContext *ctx);
void *ass_blur_alloc_tmp(const BitmapEngine *engine, BlurContext *ctx, size_t size);
void ass_blur_free_tmp(BlurContext *ctx, void *tmp);

void ass_synth_blur(const BitmapEngine *engine, BlurContext *ctx, Bitmap *bm,
                    int be, double blur_r2x, double blur_r2y);

bool ass_gaussian_blur(const BitmapEngine *engine, BlurContext *ctx, Bitmap *bm,
                       double r2x, double r2y);
bool ass_gaussian_blur_to(const BitmapEngine *engine, BlurContext *ctx,
                          Bitmap *dst, const Bitmap *src, double r2x, double r2y);
void ass_shift_bitmap(const BitmapEngine *engine, Bitmap *bm,
                      int shift_x, int shift_y);
void ass_fix_outline(const BitmapEngine *engine, Bitmap *bm_g, Bitmap *bm_o);

#endif                          /* LIBASS_BITMAP_H */
