/*
 * Copyright (C) 2006 Evgeniy Stepanov <eugeni.stepanov@gmail.com>
 * Copyright (C) 2011 Grigori Goronzy <greg@chown.ath.cx>
 * Copyright (c) 2011-2014, Yu Zhuohuang <yuzhuohuang@qq.com>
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

#include "config.h"
#include "ass_compat.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include <assert.h>
#include <ft2build.h>
#include FT_GLYPH_H
#include FT_OUTLINE_H

#include "ass_utils.h"
#include "ass_outline.h"
#include "ass_bitmap.h"
#include "ass_render.h"


static void be_blur_pre(uint8_t *buf, intptr_t stride, intptr_t width, intptr_t height)
{
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            // This is equivalent to (value * 64 + 127) / 255 for all
            // values from 0 to 256 inclusive. Assist vectorizing
            // compilers by noting that all temporaries fit in 8 bits.
            buf[y * stride + x] =
                (uint8_t) ((buf[y * stride + x] >> 1) + 1) >> 1;
        }
    }
}

static void be_blur_post(uint8_t *buf, intptr_t stride, intptr_t width, intptr_t height)
{
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            // This is equivalent to (value * 255 + 32) / 64 for all values
            // from 0 to 96 inclusive, and we only care about 0 to 64.
            uint8_t value = buf[y * stride + x];
            buf[y * stride + x] = (value << 2) - (value > 32);
        }
    }
}

void ass_synth_blur(const BitmapEngine *engine, BlurContext *ctx, Bitmap *bm,
                    int be, double blur_r2x, double blur_r2y)
{
    if (!bm->buffer)
        return;

    // Apply gaussian blur
    if (blur_r2x > 0.001 || blur_r2y > 0.001)
        ass_gaussian_blur(engine, ctx, bm, blur_r2x, blur_r2y);

    if (!be)
        return;

    // Apply box blur (multiple passes, if requested)
    size_t size = sizeof(uint16_t) * bm->stride * 2;
    uint16_t *tmp = ass_blur_alloc_tmp(engine, ctx, size);
    if (!tmp)
        return;

    int32_t w = bm->w;
    int32_t h = bm->h;
    ptrdiff_t stride = bm->stride;
    uint8_t *buf = bm->buffer;
    if (--be) {
        be_blur_pre(buf, stride, w, h);
        int pass = 0;
        do {
            ENGINE_CALL(engine, be_blur, buf, stride, w, h, tmp);
            pass++;
            if (be > 4 && (pass & 7) == 0) {
                uint8_t any = 0;
                for (int32_t y = 0; y < h && !any; y++) {
                    const uint8_t *row = buf + y * stride;
                    for (int32_t x = 0; x < w; x++)
                        any |= row[x];
                }
                if (!any) {
                    ass_blur_free_tmp(ctx, tmp);
                    return;
                }
            }
        } while (--be);
        be_blur_post(buf, stride, w, h);
    }
    ENGINE_CALL(engine, be_blur, buf, stride, w, h, tmp);
    ass_blur_free_tmp(ctx, tmp);
}

bool ass_alloc_bitmap(const BitmapEngine *engine, Bitmap *bm,
                      int32_t w, int32_t h, bool zero)
{
    unsigned align = 1 << engine->align_order;
    size_t s = ass_align(align, w);
    // Too often we use ints as offset for bitmaps => use INT_MAX.
    if (s > (INT_MAX - align) / FFMAX(h, 1))
        return false;
    uint8_t *buf = ass_aligned_alloc(align, s * h + align, zero);
    if (!buf)
        return false;
    bm->w = w;
    bm->h = h;
    bm->stride = s;
    bm->buffer = buf;
    return true;
}

bool ass_realloc_bitmap(const BitmapEngine *engine, Bitmap *bm, int32_t w, int32_t h)
{
    uint8_t *old = bm->buffer;
    if (!ass_alloc_bitmap(engine, bm, w, h, false))
        return false;
    ass_aligned_free(old);
    return true;
}

void ass_free_bitmap(Bitmap *bm)
{
    ass_aligned_free(bm->buffer);
}

bool ass_copy_bitmap(const BitmapEngine *engine, Bitmap *dst, const Bitmap *src)
{
    if (!src->buffer) {
        memset(dst, 0, sizeof(*dst));
        return true;
    }
    if (!ass_alloc_bitmap(engine, dst, src->w, src->h, false))
        return false;
    dst->left = src->left;
    dst->top  = src->top;
    if (dst->stride == src->stride) {
        memcpy(dst->buffer, src->buffer, (size_t) src->stride * src->h);
    } else {
        for (int32_t y = 0; y < src->h; y++) {
            memcpy(dst->buffer + y * dst->stride, src->buffer + y * src->stride, src->w);
            if (dst->stride > src->w)
                memset(dst->buffer + y * dst->stride + src->w, 0, dst->stride - src->w);
        }
    }
    return true;
}

bool ass_outline_to_bitmap_clipped_ex(const BitmapEngine *engine,
                                      RasterizerData *rst, Bitmap *bm,
                                      ASS_Outline *outline1, ASS_Outline *outline2,
                                      int32_t cx0, int32_t cy0,
                                      int32_t cx1, int32_t cy1)
{
    int32_t orig_min_x = INT32_MAX, orig_min_y = INT32_MAX;
    if (outline1)
        ass_rasterizer_outline_min(rst, outline1, &orig_min_x, &orig_min_y);
    if (outline2)
        ass_rasterizer_outline_min(rst, outline2, &orig_min_x, &orig_min_y);
    if (orig_min_x == INT32_MAX || orig_min_y == INT32_MAX)
        return false;

    int32_t orig_x_min = (orig_min_x - 1) >> 6;
    int32_t orig_y_min = (orig_min_y - 1) >> 6;

    int32_t tile_size = 1 << engine->tile_order;
    int32_t mask = tile_size - 1;
    const int32_t px_lim = (OUTLINE_MAX >> 6) - tile_size;

    cx0 = FFMINMAX(cx0, -px_lim, px_lim);
    cy0 = FFMINMAX(cy0, -px_lim, px_lim);
    cx1 = FFMINMAX(cx1, -px_lim, px_lim);
    cy1 = FFMINMAX(cy1, -px_lim, px_lim);
    if (cx0 >= cx1 || cy0 >= cy1)
        return false;

    // Align clip origin to the unclipped outline's tile grid so tile splits
    // match unclipped rasterization bit-for-bit.
    int32_t x_min = cx0 - (int32_t) (((uint32_t) cx0 - (uint32_t) orig_x_min) & (uint32_t) mask);
    int32_t y_min = cy0 - (int32_t) (((uint32_t) cy0 - (uint32_t) orig_y_min) & (uint32_t) mask);
    if (x_min < orig_x_min)
        x_min = orig_x_min;
    if (y_min < orig_y_min)
        y_min = orig_y_min;

    int32_t w = cx1 - x_min;
    int32_t h = cy1 - y_min;
    if (w <= 0 || h <= 0 || w > INT_MAX - mask || h > INT_MAX - mask)
        return false;

    int32_t tile_w = (w + mask) & ~mask;
    int32_t tile_h = (h + mask) & ~mask;
    if ((int64_t) x_min + tile_w > (OUTLINE_MAX >> 6) ||
        (int64_t) y_min + tile_h > (OUTLINE_MAX >> 6))
        return false;

    int32_t c_x0_d6 = int_to_d6(x_min);
    int32_t c_y0_d6 = int_to_d6(y_min);
    int32_t c_x1_d6 = int_to_d6(x_min + tile_w);
    int32_t c_y1_d6 = int_to_d6(y_min + tile_h);

    if (outline1 && !ass_rasterizer_set_outline_clipped(rst, outline1, false,
                                                        c_x0_d6, c_y0_d6, c_x1_d6, c_y1_d6))
        return false;
    if (outline2 && !ass_rasterizer_set_outline_clipped(rst, outline2, !!outline1,
                                                        c_x0_d6, c_y0_d6, c_x1_d6, c_y1_d6))
        return false;
    if (rst->bbox.x_min > rst->bbox.x_max || rst->bbox.y_min > rst->bbox.y_max)
        return false;

    if (!ass_alloc_bitmap(engine, bm, tile_w, tile_h, false))
        return false;
    bm->left = x_min;
    bm->top  = y_min;

    if (!ass_rasterizer_fill(engine, rst, bm->buffer,
                             x_min, y_min, bm->stride, tile_h, bm->stride)) {
        ass_free_bitmap(bm);
        return false;
    }

    return true;
}

bool ass_outline_to_bitmap_clipped(RenderContext *state, Bitmap *bm,
                                   ASS_Outline *outline1, ASS_Outline *outline2,
                                   int32_t cx0, int32_t cy0,
                                   int32_t cx1, int32_t cy1)
{
    return ass_outline_to_bitmap_clipped_ex(&state->renderer->engine,
                                            &state->rasterizer, bm,
                                            outline1, outline2,
                                            cx0, cy0, cx1, cy1);
}

bool ass_outline_to_bitmap(RenderContext *state, Bitmap *bm,
                           ASS_Outline *outline1, ASS_Outline *outline2)
{
    ASS_Renderer *render_priv = state->renderer;
    RasterizerData *rst = &state->rasterizer;
    if (outline1 && !ass_rasterizer_set_outline(rst, outline1, false)) {
        ass_msg(render_priv->library, MSGL_WARN, "Failed to process glyph outline!\n");
        return false;
    }
    if (outline2 && !ass_rasterizer_set_outline(rst, outline2, !!outline1)) {
        ass_msg(render_priv->library, MSGL_WARN, "Failed to process glyph outline!\n");
        return false;
    }
    if (rst->bbox.x_min > rst->bbox.x_max || rst->bbox.y_min > rst->bbox.y_max)
        return false;

    // enlarge by 1/64th of pixel to bypass slow rasterizer path, add 1 pixel for shift_bitmap
    int32_t x_min = (rst->bbox.x_min -   1) >> 6;
    int32_t y_min = (rst->bbox.y_min -   1) >> 6;
    int32_t x_max = (rst->bbox.x_max + 127) >> 6;
    int32_t y_max = (rst->bbox.y_max + 127) >> 6;
    int32_t w = x_max - x_min;
    int32_t h = y_max - y_min;

    int mask = (1 << render_priv->engine.tile_order) - 1;

    // XXX: is that possible to trigger at all?
    if (w < 0 || h < 0 || w > INT_MAX - mask || h > INT_MAX - mask) {
        ass_msg(render_priv->library, MSGL_WARN,
                "Glyph bounding box too large: %dx%dpx", w, h);
        return false;
    }

    int32_t tile_w = (w + mask) & ~mask;
    int32_t tile_h = (h + mask) & ~mask;
    if (!ass_alloc_bitmap(&render_priv->engine, bm, tile_w, tile_h, false))
        return false;
    bm->left = x_min;
    bm->top  = y_min;

    if (!ass_rasterizer_fill(&render_priv->engine, rst, bm->buffer,
                             x_min, y_min, bm->stride, tile_h, bm->stride)) {
        ass_msg(render_priv->library, MSGL_WARN, "Failed to rasterize glyph!\n");
        ass_free_bitmap(bm);
        return false;
    }

    // Trim trailing tile-aligned zero padding (keeps stride aligned & buffer intact)
    bm->w = w;
    bm->h = h;

    return true;
}

/**
 * \brief fix outline bitmap
 *
 * The glyph bitmap is subtracted from outline bitmap. This way looks much
 * better in some cases.
 */
void ass_fix_outline(const BitmapEngine *engine, Bitmap *bm_g, Bitmap *bm_o)
{
    if (!bm_g->buffer || !bm_o->buffer)
        return;

    int32_t l = FFMAX(bm_o->left, bm_g->left);
    int32_t t = FFMAX(bm_o->top,  bm_g->top);
    int32_t r = FFMIN(bm_o->left + bm_o->stride, bm_g->left + bm_g->stride);
    int32_t b = FFMIN(bm_o->top  + bm_o->h,      bm_g->top  + bm_g->h);
    if (l >= r || t >= b)
        return;

    const uint8_t *g = bm_g->buffer + (t - bm_g->top) * bm_g->stride + (l - bm_g->left);
    uint8_t *o = bm_o->buffer + (t - bm_o->top) * bm_o->stride + (l - bm_o->left);

    ENGINE_CALL(engine, fix_outline, o, bm_o->stride, g, bm_g->stride, r - l, b - t);
}

/**
 * \brief Shift a bitmap by the fraction of a pixel in x and y direction
 * expressed in 26.6 fixed point
 */
void ass_shift_bitmap(const BitmapEngine *engine, Bitmap *bm,
                      int shift_x, int shift_y)
{
    assert((shift_x & ~63) == 0 && (shift_y & ~63) == 0);

    if (!bm->buffer || bm->w <= 0 || bm->h <= 0)
        return;

    // Shift in x direction
    if (shift_x && bm->w > 1)
        ENGINE_CALL(engine, shift_horz, bm->buffer, bm->stride, bm->w, bm->h, shift_x);

    // Shift in y direction
    if (shift_y && bm->h > 1)
        ENGINE_CALL(engine, shift_vert, bm->buffer, bm->stride, bm->w, bm->h, shift_y);
}
