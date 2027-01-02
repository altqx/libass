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

#include "config.h"
#include "ass_compat.h"

#include <assert.h>
#include <math.h>
#include <string.h>
#include <stdbool.h>

#ifdef CONFIG_UNIBREAK
#include <linebreak.h>
#endif

#include "ass.h"
#include "ass_outline.h"
#include "ass_render.h"
#include "ass_parse.h"
#include "ass_priv.h"
#include "ass_shaper.h"

#define WYHASH_LITTLE_ENDIAN 1
#if defined(__wasm__) || (!defined(__SIZEOF_INT128__) && UINTPTR_MAX <= UINT32_MAX)
#define WYHASH_32BIT_MUM 1
#endif
#include "wyhash.h"

// Pooled image nodes are poisoned in ASan builds,
// so stale ASS_Image pointers are still caught there.
#if defined(__SANITIZE_ADDRESS__)
#define ASS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ASS_ASAN 1
#endif
#endif

#ifdef ASS_ASAN
#include <sanitizer/asan_interface.h>
#else
#define ASAN_POISON_MEMORY_REGION(addr, size) ((void) (addr), (void) (size))
#define ASAN_UNPOISON_MEMORY_REGION(addr, size) ((void) (addr), (void) (size))
#endif

#define MAX_GLYPHS_INITIAL 1024
#define MAX_LINES_INITIAL 64
#define MAX_BITMAPS_INITIAL 16
#define MAX_BITMAP_REFS_INITIAL 64
#define SUBPIXEL_MASK 63
#define STROKER_PRECISION 16     // stroker error in integer units, unrelated to final accuracy
#define RASTERIZER_PRECISION 16  // rasterizer spline approximation error in 1/64 pixel units
#define POSITION_PRECISION 8.0   // rough estimate of transform error in 1/64 pixel units
#define MAX_PERSP_SCALE 16.0
#define SUBPIXEL_ORDER 3  // ~ log2(64 / POSITION_PRECISION)
#define BLUR_PRECISION (1.0 / 256)  // blur error as fraction of full input range


static bool text_info_init(TextInfo* text_info)
{
    text_info->max_bitmaps = MAX_BITMAPS_INITIAL;
    text_info->max_glyphs = MAX_GLYPHS_INITIAL;
    text_info->max_lines = MAX_LINES_INITIAL;
    text_info->max_bitmap_refs = MAX_BITMAP_REFS_INITIAL;
    text_info->n_bitmaps = 0;
    text_info->combined_bitmaps = calloc(MAX_BITMAPS_INITIAL, sizeof(CombinedBitmapInfo));
    text_info->glyphs = calloc(MAX_GLYPHS_INITIAL, sizeof(GlyphInfo));
    text_info->event_text = calloc(MAX_GLYPHS_INITIAL, sizeof(FriBidiChar));
    text_info->breaks = malloc(MAX_GLYPHS_INITIAL);
    text_info->lines = calloc(MAX_LINES_INITIAL, sizeof(LineInfo));
    text_info->bitmap_refs = malloc(MAX_BITMAP_REFS_INITIAL * sizeof(BitmapRef));

    if (!text_info->combined_bitmaps || !text_info->glyphs || !text_info->lines ||
        !text_info->breaks || !text_info->event_text || !text_info->bitmap_refs)
        return false;

    return true;
}

static void text_info_done(TextInfo* text_info)
{
    free(text_info->glyphs);
    free(text_info->event_text);
    free(text_info->breaks);
    free(text_info->lines);
    free(text_info->combined_bitmaps);
    free(text_info->bitmap_refs);
}

static bool render_context_init(RenderContext *state, ASS_Renderer *priv)
{
    state->renderer = priv;

    if (!text_info_init(&state->text_info))
        return false;

    if (!(state->shaper = ass_shaper_new(priv->cache.metrics_cache, priv->cache.face_size_metrics_cache)))
        return false;

    return ass_rasterizer_init(&priv->engine, &state->rasterizer, RASTERIZER_PRECISION);
}

static void render_context_done(RenderContext *state)
{
    ass_cache_dec_ref(state->clip_drawing_outline);
    state->clip_drawing_outline = NULL;

    ass_rasterizer_done(&state->rasterizer);
    ass_blur_context_done(&state->blur_ctx);

    if (state->shaper)
        ass_shaper_free(state->shaper);

    free(state->event_color_ops);
    text_info_done(&state->text_info);
}

ASS_Renderer *ass_renderer_init(ASS_Library *library)
{
    int error;
    FT_Library ft;
    ASS_Renderer *priv = 0;
    int vmajor, vminor, vpatch;

    ass_msg(library, MSGL_INFO, "libass API version: 0x%X", LIBASS_VERSION);
    ass_msg(library, MSGL_INFO, "libass source: %s", CONFIG_SOURCEVERSION);

    error = FT_Init_FreeType(&ft);
    if (error) {
        ass_msg(library, MSGL_FATAL, "%s failed", "FT_Init_FreeType");
        goto fail;
    }

    FT_Library_Version(ft, &vmajor, &vminor, &vpatch);
    ass_msg(library, MSGL_V, "Raster: FreeType %d.%d.%d",
           vmajor, vminor, vpatch);

    priv = calloc(1, sizeof(ASS_Renderer));
    if (!priv) {
        FT_Done_FreeType(ft);
        goto fail;
    }

    priv->library = library;
    priv->ftlibrary = ft;
    // images_root and related stuff is zero-filled in calloc

    unsigned flags = ASS_CPU_FLAG_ALL;
#if CONFIG_LARGE_TILES
    flags |= ASS_FLAG_LARGE_TILES;
#endif
    priv->engine = ass_bitmap_engine_init(flags);

    priv->cache.font_cache = ass_font_cache_create();
    priv->cache.bitmap_cache = ass_bitmap_cache_create();
    priv->cache.composite_cache = ass_composite_cache_create();
    priv->cache.outline_cache = ass_outline_cache_create();
    priv->cache.face_size_metrics_cache = ass_face_size_metrics_cache_create();
    priv->cache.metrics_cache = ass_glyph_metrics_cache_create();
    priv->cache.tags_cache = ass_tags_cache_create();
    if (!priv->cache.font_cache || !priv->cache.bitmap_cache ||
        !priv->cache.composite_cache || !priv->cache.outline_cache ||
        !priv->cache.face_size_metrics_cache || !priv->cache.metrics_cache ||
        !priv->cache.tags_cache)
        goto fail;

    priv->cache.glyph_max = GLYPH_CACHE_MAX;
    priv->cache.bitmap_max_size = BITMAP_CACHE_MAX_SIZE;
    priv->cache.composite_max_size = COMPOSITE_CACHE_MAX_SIZE;
    priv->cache.tags_max_size = TAGS_CACHE_MAX_SIZE;

    if (!render_context_init(&priv->state, priv))
        goto fail;

    priv->user_override_style.Name = "OverrideStyle"; // name insignificant

    priv->settings.font_size_coeff = 1.;
    priv->settings.selective_style_overrides = ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;

    ass_shaper_info(library);
    priv->settings.shaper = ASS_SHAPING_COMPLEX;

    ass_msg(library, MSGL_V, "Initialized");

    return priv;

fail:
    ass_msg(library, MSGL_ERR, "Initialization failed");
    ass_renderer_done(priv);

    return NULL;
}

static void shards_done(ASS_Renderer *priv);

void ass_renderer_done(ASS_Renderer *render_priv)
{
    if (!render_priv)
        return;

    ass_atlas_state_free(render_priv, render_priv->atlas);
    ass_event_cache_clear(render_priv);
    free(render_priv->event_cache);
    free(render_priv->style_fp);
    free(render_priv->style_fp_frame);
    ass_frame_unref(render_priv, render_priv->images_root);
    ass_frame_unref(render_priv, render_priv->prev_images_root);
    ASS_ImagePriv *pooled = render_priv->image_pool;
    while (pooled) {
        ASAN_UNPOISON_MEMORY_REGION(pooled, sizeof(*pooled));
        ASS_ImagePriv *next = (ASS_ImagePriv *) pooled->result.next;
        free(pooled);
        pooled = next;
    }
    // Needs the font selector and font files, and must outlive the images
    shards_done(render_priv);

    render_context_done(&render_priv->state);

    ass_cache_done(render_priv->cache.composite_cache);
    ass_cache_done(render_priv->cache.bitmap_cache);
    ass_cache_done(render_priv->cache.tags_cache);
    ass_cache_done(render_priv->cache.outline_cache);
    ass_cache_done(render_priv->cache.face_size_metrics_cache);
    ass_cache_done(render_priv->cache.metrics_cache);
    ass_cache_done(render_priv->cache.font_cache);

    if (render_priv->fontselect)
        ass_fontselect_free(render_priv->fontselect);
    if (render_priv->ftlibrary)
        FT_Done_FreeType(render_priv->ftlibrary);
    free(render_priv->eimg);
    free(render_priv->active_eids);
    free(render_priv->collision_scratch);
    ass_set_frame_dispatch(render_priv, NULL, NULL);

    free(render_priv->settings.default_font);
    free(render_priv->settings.default_family);

    free(render_priv->user_override_style.FontName);

    free(render_priv);
}

static inline void shared_buf_inc(SharedBitmapBuf *sb)
{
    if (sb)
        sb->ref_count++;
}

static inline void shared_buf_dec(SharedBitmapBuf *sb)
{
    if (sb && --sb->ref_count == 0) {
        ass_aligned_free(sb->data);
        free(sb);
    }
}

static SharedBitmapBuf *shared_buf_adopt(ASS_ImagePriv *ip)
{
    if (ip->shared_buf)
        return ip->shared_buf;
    if (!ip->buffer)
        return NULL;
    SharedBitmapBuf *sb = malloc(sizeof(*sb));
    if (!sb)
        return NULL;
    sb->ref_count = 1;
    sb->data = ip->buffer;
    sb->bytes = (size_t) ip->result.stride * (size_t) FFMAX(ip->result.h, 0);
    ip->shared_buf = sb;
    ip->buffer = NULL;
    return sb;
}

/**
 * \brief Create a new ASS_Image
 * Parameters are the same as ASS_Image fields.
 */
static ASS_Image *my_draw_bitmap_shared(ASS_Renderer *render_priv,
                                        unsigned char *bitmap, int bitmap_w,
                                        int bitmap_h, int stride, int dst_x,
                                        int dst_y, uint32_t color, unsigned type,
                                        CompositeHashValue *source,
                                        SharedBitmapBuf *shared_buf)
{
    ASS_ImagePriv *img = render_priv->image_pool;
    if (img) {
        ASAN_UNPOISON_MEMORY_REGION(img, sizeof(*img));
        render_priv->image_pool = (ASS_ImagePriv *) img->result.next;
    } else
        img = malloc(sizeof(ASS_ImagePriv));
    if (!img) {
        if (!source && !shared_buf)
            ass_aligned_free(bitmap);
        return NULL;
    }

    img->result.w = bitmap_w;
    img->result.h = bitmap_h;
    img->result.stride = stride;
    img->result.bitmap = bitmap;
    img->result.color = color;
    img->result.dst_x = dst_x;
    img->result.dst_y = dst_y;
    img->result.next = NULL;
    img->result.type = type;

    img->owner = render_priv;
    img->source = source;
    ass_cache_inc_ref(source);
    img->shared_buf = shared_buf;
    shared_buf_inc(shared_buf);
    img->buffer = (source || shared_buf) ? NULL : bitmap;
    img->ref_count = 0;
    img->composite_id = 0;

    return &img->result;
}

static ASS_Image *my_draw_bitmap(ASS_Renderer *render_priv,
                                 unsigned char *bitmap, int bitmap_w,
                                 int bitmap_h, int stride, int dst_x,
                                 int dst_y, uint32_t color, unsigned type,
                                 CompositeHashValue *source)
{
    return my_draw_bitmap_shared(render_priv, bitmap, bitmap_w, bitmap_h,
                                 stride, dst_x, dst_y, color, type,
                                 source, NULL);
}

/**
 * \brief Mapping between script and screen coordinates
 */
static double x2scr_pos(ASS_Renderer *render_priv, double x)
{
    return x * render_priv->frame_content_width / render_priv->par_scale_x / render_priv->track->PlayResX +
        render_priv->settings.left_margin;
}
static double x2scr_left(RenderContext *state, double x)
{
    ASS_Renderer *render_priv = state->renderer;
    if (state->explicit || !render_priv->settings.use_margins)
        return x2scr_pos(render_priv, x);
    return x * render_priv->fit_width / render_priv->par_scale_x /
        render_priv->track->PlayResX;
}
static double x2scr_right(RenderContext *state, double x)
{
    ASS_Renderer *render_priv = state->renderer;
    if (state->explicit || !render_priv->settings.use_margins)
        return x2scr_pos(render_priv, x);
    return x * render_priv->fit_width / render_priv->par_scale_x /
        render_priv->track->PlayResX +
        (render_priv->width - render_priv->fit_width);
}
static double x2scr_pos_scaled(ASS_Renderer *render_priv, double x)
{
    return x * render_priv->frame_content_width / render_priv->track->PlayResX +
        render_priv->settings.left_margin;
}
/**
 * \brief Mapping between script and screen coordinates
 */
static double y2scr_pos(ASS_Renderer *render_priv, double y)
{
    return y * render_priv->frame_content_height / render_priv->track->PlayResY +
        render_priv->settings.top_margin;
}
static double y2scr(RenderContext *state, double y)
{
    ASS_Renderer *render_priv = state->renderer;
    if (state->explicit || !render_priv->settings.use_margins)
        return y2scr_pos(render_priv, y);
    return y * render_priv->fit_height /
        render_priv->track->PlayResY +
        (render_priv->height - render_priv->fit_height) * 0.5;
}

// the same for toptitles
static double y2scr_top(RenderContext *state, double y)
{
    ASS_Renderer *render_priv = state->renderer;
    if (state->explicit || !render_priv->settings.use_margins)
        return y2scr_pos(render_priv, y);
    return y * render_priv->fit_height /
        render_priv->track->PlayResY;
}
// the same for subtitles
static double y2scr_sub(RenderContext *state, double y)
{
    ASS_Renderer *render_priv = state->renderer;
    if (state->explicit || !render_priv->settings.use_margins)
        return y2scr_pos(render_priv, y);
    return y * render_priv->fit_height /
        render_priv->track->PlayResY +
        (render_priv->height - render_priv->fit_height);
}

typedef struct {
    ASS_Renderer *renderer;
    CombinedBitmapInfo *bitmaps;
    unsigned n_bitmaps;
    int clip_x0, clip_y0, clip_x1, clip_y1;
    int clip_mode, clip_drawing_mode, border_style;
    Bitmap *mask;
    Bitmap tight_mask;
    BitmapHashKey clip_key;
    int clip_mask_state; // 0=normal/none, 1=all_empty, 2=all_solid
    bool owns_tight_mask;
    bool has_deferred_clip;
    ASS_Vector pos;
} ImageContext;

/*
 * \brief Convert bitmap glyphs into ASS_Image list with inverse clipping
 *
 * Inverse clipping with the following strategy:
 * - find rectangle from (x0, y0) to (cx0, y1)
 * - find rectangle from (cx0, y0) to (cx1, cy0)
 * - find rectangle from (cx0, cy1) to (cx1, y1)
 * - find rectangle from (cx1, y0) to (x1, y1)
 * These rectangles can be invalid and in this case are discarded.
 * Afterwards, they are clipped against the screen coordinates.
 * In an additional pass, the rectangles need to be split up left/right for
 * karaoke effects.  This can result in a lot of bitmaps (6 to be exact).
 */
static ASS_Image **render_glyph_i(ImageContext *state,
                                  Bitmap *bm, int dst_x, int dst_y,
                                  uint32_t color, uint32_t color2, int brk,
                                  ASS_Image **tail, unsigned type,
                                  CompositeHashValue *source)
{
    ASS_Renderer *render_priv = state->renderer;
    int i, j, x0, y0, x1, y1, cx0, cy0, cx1, cy1, sx, sy, zx, zy;
    Rect r[4];
    ASS_Image *img;

    dst_x += bm->left;
    dst_y += bm->top;
    brk -= dst_x;

    // we still need to clip against screen boundaries
    zx = x2scr_pos_scaled(render_priv, 0);
    zy = y2scr_pos(render_priv, 0);
    sx = x2scr_pos_scaled(render_priv, render_priv->track->PlayResX);
    sy = y2scr_pos(render_priv, render_priv->track->PlayResY);

    x0 = 0;
    y0 = 0;
    x1 = bm->w;
    y1 = bm->h;
    cx0 = state->clip_x0 - dst_x;
    cy0 = state->clip_y0 - dst_y;
    cx1 = state->clip_x1 - dst_x;
    cy1 = state->clip_y1 - dst_y;

    // calculate rectangles and discard invalid ones while we're at it.
    i = 0;
    r[i].x0 = x0;
    r[i].y0 = y0;
    r[i].x1 = (cx0 > x1) ? x1 : cx0;
    r[i].y1 = y1;
    if (r[i].x1 > r[i].x0 && r[i].y1 > r[i].y0) i++;
    r[i].x0 = (cx0 < 0) ? x0 : cx0;
    r[i].y0 = y0;
    r[i].x1 = (cx1 > x1) ? x1 : cx1;
    r[i].y1 = (cy0 > y1) ? y1 : cy0;
    if (r[i].x1 > r[i].x0 && r[i].y1 > r[i].y0) i++;
    r[i].x0 = (cx0 < 0) ? x0 : cx0;
    r[i].y0 = (cy1 < 0) ? y0 : cy1;
    r[i].x1 = (cx1 > x1) ? x1 : cx1;
    r[i].y1 = y1;
    if (r[i].x1 > r[i].x0 && r[i].y1 > r[i].y0) i++;
    r[i].x0 = (cx1 < 0) ? x0 : cx1;
    r[i].y0 = y0;
    r[i].x1 = x1;
    r[i].y1 = y1;
    if (r[i].x1 > r[i].x0 && r[i].y1 > r[i].y0) i++;

    // clip each rectangle to screen coordinates
    for (j = 0; j < i; j++) {
        r[j].x0 = (r[j].x0 + dst_x < zx) ? zx - dst_x : r[j].x0;
        r[j].y0 = (r[j].y0 + dst_y < zy) ? zy - dst_y : r[j].y0;
        r[j].x1 = (r[j].x1 + dst_x > sx) ? sx - dst_x : r[j].x1;
        r[j].y1 = (r[j].y1 + dst_y > sy) ? sy - dst_y : r[j].y1;
    }

    // draw the rectangles
    for (j = 0; j < i; j++) {
        int lbrk = brk;
        // kick out rectangles that are invalid now
        if (r[j].x1 <= r[j].x0 || r[j].y1 <= r[j].y0)
            continue;
        // split up into left and right for karaoke, if needed
        if (lbrk > r[j].x0) {
            if (lbrk > r[j].x1) lbrk = r[j].x1;
            img = my_draw_bitmap(render_priv, bm->buffer + r[j].y0 * bm->stride + r[j].x0,
                                 lbrk - r[j].x0, r[j].y1 - r[j].y0, bm->stride,
                                 dst_x + r[j].x0, dst_y + r[j].y0, color, type, source);
            if (!img) break;
            *tail = img;
            tail = &img->next;
        }
        if (lbrk < r[j].x1) {
            if (lbrk < r[j].x0) lbrk = r[j].x0;
            img = my_draw_bitmap(render_priv, bm->buffer + r[j].y0 * bm->stride + lbrk,
                                 r[j].x1 - lbrk, r[j].y1 - r[j].y0, bm->stride,
                                 dst_x + lbrk, dst_y + r[j].y0, color2, type, source);
            if (!img) break;
            *tail = img;
            tail = &img->next;
        }
    }

    return tail;
}

/**
 * \brief convert bitmap glyph into ASS_Image struct(s)
 * \param bit freetype bitmap glyph, FT_PIXEL_MODE_GRAY
 * \param dst_x bitmap x coordinate in video frame
 * \param dst_y bitmap y coordinate in video frame
 * \param color first color, RGBA
 * \param color2 second color, RGBA
 * \param brk x coordinate relative to glyph origin, color is used to the left of brk, color2 - to the right
 * \param tail pointer to the last image's next field, head of the generated list should be stored here
 * \return pointer to the new list tail
 * Performs clipping. Uses my_draw_bitmap for actual bitmap conversion.
 */
static ASS_Image **
render_glyph(ImageContext *state, Bitmap *bm, int dst_x, int dst_y,
             uint32_t color, uint32_t color2, int brk, ASS_Image **tail,
             unsigned type, CompositeHashValue *source)
{
    // Inverse clipping in use?
    if (state->clip_mode)
        return render_glyph_i(state, bm, dst_x, dst_y, color, color2,
                              brk, tail, type, source);

    // brk is absolute
    // color = color left of brk
    // color2 = color right of brk
    int b_x0, b_y0, b_x1, b_y1; // visible part of the bitmap
    int clip_x0, clip_y0, clip_x1, clip_y1;
    int tmp;
    ASS_Image *img;
    ASS_Renderer *render_priv = state->renderer;

    dst_x += bm->left;
    dst_y += bm->top;
    brk -= dst_x;

    // clipping
    clip_x0 = FFMINMAX(state->clip_x0, 0, render_priv->width);
    clip_y0 = FFMINMAX(state->clip_y0, 0, render_priv->height);
    clip_x1 = FFMINMAX(state->clip_x1, 0, render_priv->width);
    clip_y1 = FFMINMAX(state->clip_y1, 0, render_priv->height);
    b_x0 = 0;
    b_y0 = 0;
    b_x1 = bm->w;
    b_y1 = bm->h;

    tmp = dst_x - clip_x0;
    if (tmp < 0)
        b_x0 = -tmp;
    tmp = dst_y - clip_y0;
    if (tmp < 0)
        b_y0 = -tmp;
    tmp = clip_x1 - dst_x - bm->w;
    if (tmp < 0)
        b_x1 = bm->w + tmp;
    tmp = clip_y1 - dst_y - bm->h;
    if (tmp < 0)
        b_y1 = bm->h + tmp;

    if ((b_y0 >= b_y1) || (b_x0 >= b_x1))
        return tail;

    if (brk > b_x0) {           // draw left part
        if (brk > b_x1)
            brk = b_x1;
        img = my_draw_bitmap(render_priv, bm->buffer + bm->stride * b_y0 + b_x0,
                             brk - b_x0, b_y1 - b_y0, bm->stride,
                             dst_x + b_x0, dst_y + b_y0, color, type, source);
        if (!img) return tail;
        *tail = img;
        tail = &img->next;
    }
    if (brk < b_x1) {           // draw right part
        if (brk < b_x0)
            brk = b_x0;
        img = my_draw_bitmap(render_priv, bm->buffer + bm->stride * b_y0 + brk,
                             b_x1 - brk, b_y1 - b_y0, bm->stride,
                             dst_x + brk, dst_y + b_y0, color2, type, source);
        if (!img) return tail;
        *tail = img;
        tail = &img->next;
    }
    return tail;
}

static bool quantize_transform(double m[3][3], ASS_Vector *pos,
                               ASS_DVector *offset, bool first,
                               BitmapHashKey *key,
                               double *c0_out, int32_t *qr0_out)
{
    // Full transform:
    // x_out = (m_xx * x + m_xy * y + m_xz) / z,
    // y_out = (m_yx * x + m_yy * y + m_yz) / z,
    // z     =  m_zx * x + m_zy * y + m_zz.

    const double max_val = 1000000;

    const ASS_Rect *bbox = &key->outline->cbox;
    double x0 = (bbox->x_min + bbox->x_max) / 2.0;
    double y0 = (bbox->y_min + bbox->y_max) / 2.0;
    double dx = (bbox->x_max - bbox->x_min) / 2.0 + 64;
    double dy = (bbox->y_max - bbox->y_min) / 2.0 + 64;

    // Change input coordinates' origin to (x0, y0),
    // after that transformation x:[-dx, dx], y:[-dy, dy],
    // max|x| = dx and max|y| = dy.
    for (int i = 0; i < 3; i++)
        m[i][2] += m[i][0] * x0 + m[i][1] * y0;

    if (m[2][2] <= 0)
        return false;

    double w = 1 / m[2][2];
    // Transformed center of bounding box
    double center[2] = { m[0][2] * w, m[1][2] * w };
    // Change output coordinates' origin to center,
    // m_xz and m_yz is skipped as it becomes 0 and no longer needed.
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++)
            m[i][j] -= m[2][j] * center[i];

    double delta[2] = {0};
    if (!first) {
        delta[0] = offset->x;
        delta[1] = offset->y;
    }

    int32_t qr[2];  // quantized center position
    for (int i = 0; i < 2; i++) {
        center[i] /= 64 >> SUBPIXEL_ORDER;
        center[i] -= delta[i];
        if (!(fabs(center[i]) < max_val))
            return false;
        qr[i] = ass_lrint(center[i]);
    }

    // Minimal bounding box z coordinate
    double z0 = m[2][2] - fabs(m[2][0]) * dx - fabs(m[2][1]) * dy;
    // z0 clamped to z_center / MAX_PERSP_SCALE to mitigate problems with small z
    w = 1.0 / POSITION_PRECISION / FFMAX(z0, m[2][2] / MAX_PERSP_SCALE);
    double mul[2] = { dx * w, dy * w };  // 1 / q_x, 1 / q_y

    // z0 = m_zz - |m_zx| * dx - |m_zy| * dy,
    // m_zz = z0 + |m_zx| * dx + |m_zy| * dy,
    // z = m_zx * x + m_zy * y + m_zz
    //  = m_zx * (x + sign(m_zx) * dx) + m_zy * (y + sign(m_zy) * dy) + z0.

    // Let D(f) denote the absolute error of a quantity f.
    // Our goal is to determine tolerable error for matrix coefficients,
    // so that the total error of the output x_out, y_out is still acceptable.
    // As glyph dimensions are usually larger than a couple of pixels, errors
    // will be relatively small and we can use first order approximation.

    // z0 is effectively a scale factor and can thus be treated as a constant.
    // Error of constants is obviously zero, so:  D(dx) = D(dy) = D(z0) = 0.
    // For arbitrary quantities A, B, C with C not zero, the following holds true:
    //   D(A * B) <= D(A) * max|B| + max|A| * D(B),
    //   D(1 / C) <= D(C) * max|1 / C^2|.
    // Write ~ for 'same magnitude' and ~= for 'approximately'.

    // D(x_out) = D((m_xx * x + m_xy * y) / z)
    //  <= D(m_xx * x + m_xy * y) * max|1 / z| + max|m_xx * x + m_xy * y| * D(1 / z)
    //  <= (D(m_xx) * dx + D(m_xy) * dy) / z0 + (|m_xx| * dx + |m_xy| * dy) * D(z) / z0^2,
    // D(y_out) = D((m_yx * x + m_yy * y) / z)
    //  <= D(m_yx * x + m_yy * y) * max|1 / z| + max|m_yx * x + m_yy * y| * D(1 / z)
    //  <= (D(m_yx) * dx + D(m_yy) * dy) / z0 + (|m_yx| * dx + |m_yy| * dy) * D(z) / z0^2,
    // |m_xx| * dx + |m_xy| * dy = x_lim,
    // |m_yx| * dx + |m_yy| * dy = y_lim,
    // D(z) <= 2 * (D(m_zx) * dx + D(m_zy) * dy),
    // D(x_out) <= (D(m_xx) * dx + D(m_xy) * dy) / z0
    //       + 2 * (D(m_zx) * dx + D(m_zy) * dy) * x_lim / z0^2,
    // D(y_out) <= (D(m_yx) * dx + D(m_yy) * dy) / z0
    //       + 2 * (D(m_zx) * dx + D(m_zy) * dy) * y_lim / z0^2.

    // To estimate acceptable error in a matrix coefficient, pick ACCURACY for this substep,
    // set error in all other coefficients to zero and solve the system
    // D(x_out) <= ACCURACY, D(y_out) <= ACCURACY for desired D(m_ij).
    // Note that ACCURACY isn't equal to total error.
    // Total error is larger than each ACCURACY, but still of the same magnitude.
    // Via our choice of ACCURACY, we get a total error of up to several POSITION_PRECISION.

    // Quantization steps (pick: ACCURACY = POSITION_PRECISION):
    // D(m_xx), D(m_yx) ~ q_x = POSITION_PRECISION * z0 / dx,
    // D(m_xy), D(m_yy) ~ q_y = POSITION_PRECISION * z0 / dy,
    // qm_xx = round(m_xx / q_x), qm_xy = round(m_xy / q_y),
    // qm_yx = round(m_yx / q_x), qm_yy = round(m_yy / q_y).

    int32_t qm[3][2];
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            double val = m[i][j] * mul[j];
            if (!(fabs(val) < max_val))
                return false;
            qm[i][j] = ass_lrint(val);
        }

    // x_lim = |m_xx| * dx + |m_xy| * dy
    //  ~= |qm_xx| * q_x * dx + |qm_xy| * q_y * dy
    //  = (|qm_xx| + |qm_xy|) * POSITION_PRECISION * z0,
    // y_lim = |m_yx| * dx + |m_yy| * dy
    //  ~= |qm_yx| * q_x * dx + |qm_yy| * q_y * dy
    //  = (|qm_yx| + |qm_yy|) * POSITION_PRECISION * z0,
    // max(x_lim, y_lim) / z0 ~= w
    //  = max(|qm_xx| + |qm_xy|, |qm_yx| + |qm_yy|) * POSITION_PRECISION.

    // Quantization steps (pick: ACCURACY = 2 * POSITION_PRECISION):
    // D(m_zx) ~ POSITION_PRECISION * z0^2 / max(x_lim, y_lim) / dx ~= q_zx = q_x / w,
    // D(m_zy) ~ POSITION_PRECISION * z0^2 / max(x_lim, y_lim) / dy ~= q_zy = q_y / w,
    // qm_zx = round(m_zx / q_zx), qm_zy = round(m_zy / q_zy).

    int32_t qmx = abs(qm[0][0]) + abs(qm[0][1]);
    int32_t qmy = abs(qm[1][0]) + abs(qm[1][1]);
    w = POSITION_PRECISION * FFMAX(qmx, qmy);
    mul[0] *= w;
    mul[1] *= w;

    for (int j = 0; j < 2; j++) {
        double val = m[2][j] * mul[j];
        if (!(fabs(val) < max_val))
            return false;
        qm[2][j] = ass_lrint(val);
    }

    if (first && offset) {
        offset->x = center[0] - qr[0];
        offset->y = center[1] - qr[1];
    }
    if (first && c0_out && qr0_out) {
        c0_out[0] = center[0];
        c0_out[1] = center[1];
        qr0_out[0] = qr[0];
        qr0_out[1] = qr[1];
    }
    *pos = (ASS_Vector) {
        .x = qr[0] >> SUBPIXEL_ORDER,
        .y = qr[1] >> SUBPIXEL_ORDER,
    };
    key->offset.x = qr[0] & ((1 << SUBPIXEL_ORDER) - 1);
    key->offset.y = qr[1] & ((1 << SUBPIXEL_ORDER) - 1);
    key->matrix_x.x = qm[0][0];  key->matrix_x.y = qm[0][1];
    key->matrix_y.x = qm[1][0];  key->matrix_y.y = qm[1][1];
    key->matrix_z.x = qm[2][0];  key->matrix_z.y = qm[2][1];
    key->clip_min.x = key->clip_min.y = 0;
    key->clip_max.x = key->clip_max.y = 0;
    return true;
}

static void restore_transform(double m[3][3], const BitmapHashKey *key)
{
    const ASS_Rect *bbox = &key->outline->cbox;
    double x0 = (bbox->x_min + bbox->x_max) / 2.0;
    double y0 = (bbox->y_min + bbox->y_max) / 2.0;
    double dx = (bbox->x_max - bbox->x_min) / 2.0 + 64;
    double dy = (bbox->y_max - bbox->y_min) / 2.0 + 64;

    // Arbitrary scale has chosen so that z0 = 1
    double q_x = POSITION_PRECISION / dx;
    double q_y = POSITION_PRECISION / dy;
    m[0][0] = key->matrix_x.x * q_x;
    m[0][1] = key->matrix_x.y * q_y;
    m[1][0] = key->matrix_y.x * q_x;
    m[1][1] = key->matrix_y.y * q_y;

    int32_t qmx = abs(key->matrix_x.x) + abs(key->matrix_x.y);
    int32_t qmy = abs(key->matrix_y.x) + abs(key->matrix_y.y);
    double scale_z = 1.0 / POSITION_PRECISION / FFMAX(qmx, qmy);
    m[2][0] = key->matrix_z.x * q_x * scale_z;  // qm_zx * q_zx
    m[2][1] = key->matrix_z.y * q_y * scale_z;  // qm_zy * q_zy

    m[0][2] = m[1][2] = 0;
    m[2][2] = 1 + fabs(m[2][0]) * dx + fabs(m[2][1]) * dy;
    m[2][2] = FFMIN(m[2][2], MAX_PERSP_SCALE);

    double center[2] = {
        key->offset.x * (64 >> SUBPIXEL_ORDER),
        key->offset.y * (64 >> SUBPIXEL_ORDER),
    };
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 3; j++)
            m[i][j] += m[2][j] * center[i];

    for (int i = 0; i < 3; i++)
        m[i][2] -= m[i][0] * x0 + m[i][1] * y0;
}

// Calculate bitmap memory footprint
static inline size_t bitmap_size(const Bitmap *bm)
{
    return bm->stride * bm->h;
}

typedef struct {
    uint8_t *dst;
    const uint8_t *src, *mask;
    int dst_stride, src_stride, mask_stride;
    int w, h;
    bool inverse;
    size_t copy_bytes;
    int aleft, atop;
} ClipJob;

typedef struct {
    CompositeHashKey *key;
    CompositeHashValue *value;
    bool done;
} CompositeJob;

typedef struct {
    BitmapHashKey *key;
    Bitmap *value;
    bool done;
} BitmapJob;

typedef struct {
    ImageContext context;
    int event_index;
} PendingEvent;

enum {
    RUN_BATCH_CAPACITY = 512,
    BITMAP_BATCH_CAPACITY = 2048,
    CLIP_BATCH_CAPACITY = 256,
    DEFERRED_MASK_CAPACITY = 512,
    COMPOSITE_WORKERS = 8,
    CLIP_REUSE_LOOKAHEAD = 8,
    CLIP_PARALLEL_MIN_PIXELS = 64 * 1024
};

typedef struct frame_batch {
    ASS_FrameDispatch dispatch;
    void *opaque;
    const BitmapEngine *engine;
    unsigned n_clips;
    size_t clip_pixels;
    ClipJob clips[CLIP_BATCH_CAPACITY];
    unsigned n_deferred_masks;
    uint8_t *deferred_masks[DEFERRED_MASK_CAPACITY];
    unsigned n_composites, n_composite_chunks, n_runs, n_events;
    CompositeJob composites[RUN_BATCH_CAPACITY];
    CombinedBitmapInfo runs[RUN_BATCH_CAPACITY];
    PendingEvent events[RUN_BATCH_CAPACITY];
    BlurContext blurs[COMPOSITE_WORKERS];
    bool defer_bitmaps;
    unsigned n_bitmaps, n_bitmap_chunks;
    BitmapJob bitmaps[BITMAP_BATCH_CAPACITY];
    RasterizerData rasterizers[COMPOSITE_WORKERS];
    unsigned rasterizers_inited;
} FrameBatch;

static void frame_batch_done(FrameBatch *batch)
{
    if (!batch)
        return;
    for (unsigned i = 0; i < batch->n_deferred_masks; i++)
        ass_aligned_free(batch->deferred_masks[i]);
    for (unsigned i = 0; i < COMPOSITE_WORKERS; i++)
        ass_blur_context_done(&batch->blurs[i]);
    for (unsigned i = 0; i < batch->rasterizers_inited; i++)
        ass_rasterizer_done(&batch->rasterizers[i]);
    free(batch);
}

void ass_set_frame_dispatch(ASS_Renderer *priv, ASS_FrameDispatch dispatch,
                            void *opaque)
{
    if (!dispatch) {
        frame_batch_done(priv->batch);
        priv->batch = NULL;
        return;
    }
    if (!priv->batch) {
        priv->batch = calloc(1, sizeof(FrameBatch));
        if (priv->batch) {
            unsigned i = 0;
            for (; i < COMPOSITE_WORKERS; i++) {
                if (!ass_rasterizer_init(&priv->engine,
                                         &priv->batch->rasterizers[i],
                                         RASTERIZER_PRECISION))
                    break;
            }
            if (i < COMPOSITE_WORKERS) {
                for (unsigned j = 0; j < i; j++)
                    ass_rasterizer_done(&priv->batch->rasterizers[j]);
                priv->batch->rasterizers_inited = 0;
            } else {
                priv->batch->rasterizers_inited = COMPOSITE_WORKERS;
            }
        }
    }
    if (priv->batch) {
        priv->batch->dispatch = dispatch;
        priv->batch->opaque = opaque;
        priv->batch->engine = &priv->engine;
    }
}

/**
 * \brief Copy a bitmap without the part that the clip mask covers
 * Does a few rows at a time, so that they are still in the cache for the mask.
 */
static void inverse_clip(const BitmapEngine *engine, uint8_t *dst, const uint8_t *src,
                         ptrdiff_t stride, size_t bytes,
                         const uint8_t *mask, ptrdiff_t mask_stride,
                         int left, int top, int w, int h)
{
    int rows = FFMAX(1, 32768 / stride);
    for (int y = 0; (size_t) y * stride < bytes; y += rows) {
        size_t offset = (size_t) y * stride;
        memcpy(dst + offset, src + offset, FFMIN((size_t) rows * stride, bytes - offset));
        int start = FFMAX(y, top), end = FFMIN(y + rows, top + h);
        if (start < end)
            ENGINE_CALL(engine, imul_bitmaps, dst + start * stride + left, stride,
                        mask + (start - top) * mask_stride, mask_stride, w, end - start);
    }
}

static void run_clip(void *data, unsigned index)
{
    const FrameBatch *batch = data;
    const ClipJob *job = &batch->clips[index];
    if (job->inverse) {
        inverse_clip(batch->engine, job->dst, job->src, job->dst_stride, job->copy_bytes,
                     job->mask, job->mask_stride, job->aleft, job->atop, job->w, job->h);
    } else {
        ENGINE_CALL(batch->engine, mul_bitmaps, job->dst, job->dst_stride,
                    job->src, job->src_stride, job->mask, job->mask_stride,
                    job->w, job->h);
    }
}

static void flush_clips(FrameBatch *batch)
{
    if (!batch)
        return;
    if (batch->n_clips) {
        if (batch->n_clips == 1 || batch->clip_pixels < CLIP_PARALLEL_MIN_PIXELS ||
            batch->dispatch(batch->opaque, run_clip, batch, batch->n_clips)) {
            for (unsigned i = 0; i < batch->n_clips; i++)
                run_clip(batch, i);
        }
        batch->n_clips = 0;
        batch->clip_pixels = 0;
    }
    for (unsigned i = 0; i < batch->n_deferred_masks; i++)
        ass_aligned_free(batch->deferred_masks[i]);
    batch->n_deferred_masks = 0;
}

static void compute_event_bitmaps_bbox(const ImageContext *context,
                                       int *ux0, int *uy0, int *ux1, int *uy1)
{
    ASS_Renderer *render_priv = context->renderer;
    int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
    for (unsigned i = 0; i < context->n_bitmaps; i++) {
        const CombinedBitmapInfo *info = &context->bitmaps[i];
        if (!info->image)
            continue;
        const Bitmap *bms[3] = {
            &info->image->bm, &info->image->bm_o,
            context->border_style == 4 ? NULL : &info->image->bm_s
        };
        for (int k = 0; k < 3; k++) {
            const Bitmap *bm = bms[k];
            if (!bm || !bm->buffer || bm->w <= 0 || bm->h <= 0)
                continue;
            int bx0 = info->x + bm->left;
            int by0 = info->y + bm->top;
            int bx1 = bx0 + bm->w;
            int by1 = by0 + bm->h;
            if (bx0 < x0) x0 = bx0;
            if (by0 < y0) y0 = by0;
            if (bx1 > x1) x1 = bx1;
            if (by1 > y1) y1 = by1;
        }
    }
    if (x0 >= x1 || y0 >= y1) {
        *ux0 = *uy0 = *ux1 = *uy1 = 0;
        return;
    }
    int sx0 = 0, sy0 = 0, sx1 = render_priv->width, sy1 = render_priv->height;
    if (!context->clip_mode) {
        sx0 = FFMAX(sx0, context->clip_x0);
        sy0 = FFMAX(sy0, context->clip_y0);
        sx1 = FFMIN(sx1, context->clip_x1);
        sy1 = FFMIN(sy1, context->clip_y1);
    }
    *ux0 = FFMAX(x0, sx0);
    *uy0 = FFMAX(y0, sy0);
    *ux1 = FFMIN(x1, sx1);
    *uy1 = FFMIN(y1, sy1);
}

/**
 * \brief Get a box that holds the whole vector clip, in screen pixels
 */
static bool vector_clip_bounds(const BitmapHashKey *key, double tm[3][3], ASS_Vector pos,
                               int64_t *x0, int64_t *y0, int64_t *x1, int64_t *y1)
{
    const ASS_Rect *cb = &key->outline->cbox;
    double ax0 = cb->x_min * tm[0][0] + tm[0][2];
    double ax1 = cb->x_max * tm[0][0] + tm[0][2];
    double ay0 = cb->y_min * tm[1][1] + tm[1][2];
    double ay1 = cb->y_max * tm[1][1] + tm[1][2];
    double tx_min = FFMIN(ax0, ax1), tx_max = FFMAX(ax0, ax1);
    double ty_min = FFMIN(ay0, ay1), ty_max = FFMAX(ay0, ay1);

    if (!(tx_min > -1e9 && tx_max < 1e9 && ty_min > -1e9 && ty_max < 1e9))
        return false;
    *x0 = (int64_t) pos.x + (((int32_t) floor(tx_min) - 1) >> 6);
    *y0 = (int64_t) pos.y + (((int32_t) floor(ty_min) - 1) >> 6);
    *x1 = (int64_t) pos.x + (((int32_t) ceil(tx_max) + 127) >> 6);
    *y1 = (int64_t) pos.y + (((int32_t) ceil(ty_max) + 127) >> 6);
    return true;
}

static void resolve_vector_clip(RenderContext *state, ImageContext *context,
                                BitmapHashKey *key, ASS_Vector pos)
{
    ASS_Renderer *render_priv = state->renderer;

    // 1. O(1) hit if already cached in bitmap_cache (e.g. reused static clip)
    Bitmap *cached = ass_cache_peek(render_priv->cache.bitmap_cache, key);
    if (cached) {
        context->mask = cached;
        context->pos = pos;
        return;
    }

    // 2. Tight event-union window rasterization when full clip bbox is much larger
    //    than the event's visible bitmaps.
    int ux0, uy0, ux1, uy1;
    compute_event_bitmaps_bbox(context, &ux0, &uy0, &ux1, &uy1);
    if (ux0 >= ux1 || uy0 >= uy1) {
        context->clip_mask_state = 1; // all empty
        return;
    }

    const ASS_Rect *cb = &key->outline->cbox;
    if (cb->x_min > cb->x_max || cb->y_min > cb->y_max) {
        context->clip_mask_state = 1;
        return;
    }

    double tm[3][3];
    restore_transform(tm, key);
    int64_t cx0_64, cy0_64, cx1_64, cy1_64;
    if (vector_clip_bounds(key, tm, pos, &cx0_64, &cy0_64, &cx1_64, &cy1_64)) {
        int64_t ix0_64 = FFMAX((int64_t) ux0, cx0_64);
        int64_t iy0_64 = FFMAX((int64_t) uy0, cy0_64);
        int64_t ix1_64 = FFMIN((int64_t) ux1, cx1_64);
        int64_t iy1_64 = FFMIN((int64_t) uy1, cy1_64);
        if (ix0_64 >= ix1_64 || iy0_64 >= iy1_64) {
            context->clip_mask_state = 1; // clip doesn't overlap event bitmaps
            return;
        }
        int ix0 = (int) ix0_64, iy0 = (int) iy0_64;
        int ix1 = (int) ix1_64, iy1 = (int) iy1_64;

        uint64_t full_area = (uint64_t) (cx1_64 - cx0_64) * (uint64_t) (cy1_64 - cy0_64);
        uint64_t tight_area = (uint64_t) (ix1 - ix0) * (uint64_t) (iy1 - iy0);
        if (full_area > 32768 && full_area > 2 * tight_area) {
            ASS_Outline ol[2] = {0};
            bool tok = ass_outline_transform_2d(&ol[0], &key->outline->outline[0], tm) &&
                       ass_outline_transform_2d(&ol[1], &key->outline->outline[1], tm);
            RasterizerData *rst = &state->rasterizer;
            bool ok = tok &&
                      ass_rasterizer_set_outline(rst, &ol[0], false) &&
                      (!ol[1].n_points || ass_rasterizer_set_outline(rst, &ol[1], true));
            ass_outline_free(&ol[0]);
            ass_outline_free(&ol[1]);
            if (ok) {
                int res = ass_rasterizer_fill_window(&render_priv->engine, rst,
                                                     &context->tight_mask,
                                                     ix0 - pos.x, iy0 - pos.y,
                                                     ix1 - ix0, iy1 - iy0);
                if (res == RAST_WINDOW_EMPTY) {
                    context->clip_mask_state = 1;
                    return;
                }
                if (res == RAST_WINDOW_SOLID) {
                    if (ix0 <= ux0 && iy0 <= uy0 && ix1 >= ux1 && iy1 >= uy1) {
                        context->clip_mask_state = 2;
                        return;
                    }
                    if (ass_alloc_bitmap(&render_priv->engine, &context->tight_mask,
                                         ix1 - ix0, iy1 - iy0, false)) {
                        memset(context->tight_mask.buffer, 255,
                               (size_t) context->tight_mask.stride * (size_t) (iy1 - iy0));
                        context->tight_mask.left = ix0 - pos.x;
                        context->tight_mask.top  = iy0 - pos.y;
                        context->mask = &context->tight_mask;
                        context->owns_tight_mask = true;
                        context->pos = pos;
                        return;
                    }
                }
                if (res == RAST_WINDOW_BITMAP) {
                    context->mask = &context->tight_mask;
                    context->owns_tight_mask = true;
                    context->pos = pos;
                    return;
                }
            }
        }
    }

    context->mask = ass_cache_get(render_priv->cache.bitmap_cache, key, state);
    context->pos = pos;
}

int ass_be_padding(int be);

static inline int32_t floor_align(int32_t v, int32_t align)
{
    return v - (int32_t) ((uint32_t) v & (uint32_t) (align - 1));
}

static inline int32_t ceil_align(int32_t v, int32_t align)
{
    return floor_align(v + align - 1, align);
}

/**
 * \brief Look up the outline of the vector clip and its place on the screen
 */
static bool vector_clip_key(RenderContext *state, BitmapHashKey *key, ASS_Vector *pos)
{
    if (!state->clip_drawing_text.str)
        return false;

    ASS_Renderer *render_priv = state->renderer;

    double m[3][3] = {{0}};
    int32_t scale_base = lshiftwrapi(1, state->clip_drawing_scale - 1);
    double w = scale_base > 0 ? (1.0 / scale_base) : 0;
    m[0][0] = state->screen_scale_x * w;
    m[1][1] = state->screen_scale_y * w;
    m[2][2] = 1;

    m[0][2] = int_to_d6(render_priv->settings.left_margin);
    m[1][2] = int_to_d6(render_priv->settings.top_margin);

    if (state->clip_drawing_outline) {
        key->outline = state->clip_drawing_outline;
    } else {
        OutlineHashKey ol_key;
        ol_key.type = OUTLINE_DRAWING;
        ol_key.u.drawing.text = state->clip_drawing_text;
        key->outline = ass_cache_get(render_priv->cache.outline_cache, &ol_key, render_priv);
    }
    return key->outline && key->outline->valid &&
           quantize_transform(m, pos, NULL, true, key, NULL, NULL);
}

static void prepare_vector_clip(RenderContext *state, ImageContext *context,
                                bool defer_raster)
{
    ASS_Renderer *render_priv = state->renderer;
    ASS_Vector pos;
    BitmapHashKey key;
    if (!vector_clip_key(state, &key, &pos))
        return;

    // Fast path: if already in bitmap_cache, bind immediately even for deferred MT events.
    Bitmap *cached = ass_cache_peek(render_priv->cache.bitmap_cache, &key);
    if (cached) {
        context->mask = cached;
        context->pos = pos;
        return;
    }

    if (defer_raster) {
        // Composites haven't been built yet; defer tight-window rasterization to flush_events.
        ass_cache_inc_ref(key.outline);
        context->clip_key = key;
        context->pos = pos;
        context->has_deferred_clip = true;
        return;
    }

    resolve_vector_clip(state, context, &key, pos);
}

static SharedBitmapBuf *reuse_clip(ASS_Renderer *render_priv, ASS_ImagePriv *img,
                                   Bitmap *bitmap, uint8_t clip_mode,
                                   const uint8_t *src, const uint8_t *mask,
                                   int res_w, int res_h, int res_stride,
                                   int clip_atop, int clip_aleft,
                                   int clip_w, int clip_h)
{
    if (!img->source || !bitmap)
        return NULL;
    img->composite_id = ass_cache_item_id(img->source);
    img->mask_id = ass_cache_item_id(bitmap);
    img->source_pixels = (uintptr_t) src;
    img->mask_pixels = (uintptr_t) mask;
    img->clip_mode = clip_mode;
    img->clip_atop = clip_atop;
    img->clip_aleft = clip_aleft;
    img->clip_w = clip_w;
    img->clip_h = clip_h;

    ASS_Image *cur = render_priv->prev_clip_cursor;
    unsigned seen = 0;
    while (cur && seen < CLIP_REUSE_LOOKAHEAD) {
        ASS_ImagePriv *old = (ASS_ImagePriv *) cur;
        cur = old->result.next;
        // Cache ids and buffers are only meaningful within one event shard
        if (old->owner != render_priv || !old->composite_id)
            continue;
        if (!seen)
            render_priv->prev_clip_cursor = &old->result;
        seen++;
        uint8_t *old_data = old->shared_buf ? old->shared_buf->data : old->buffer;
        if (!old_data || old->result.bitmap != old_data ||
            old->composite_id != img->composite_id || old->mask_id != img->mask_id ||
            old->source_pixels != img->source_pixels || old->mask_pixels != img->mask_pixels ||
            old->clip_mode != clip_mode ||
            old->clip_atop != clip_atop || old->clip_aleft != clip_aleft ||
            old->clip_w != clip_w || old->clip_h != clip_h ||
            old->result.w != res_w || old->result.h != res_h ||
            old->result.stride != res_stride)
            continue;

        SharedBitmapBuf *sb = shared_buf_adopt(old);
        if (!sb)
            return NULL;
        render_priv->prev_clip_cursor = cur;
        return sb;
    }
    if (!seen)
        render_priv->prev_clip_cursor = cur;
    return NULL;
}

static void blend_vector_clip(ImageContext *state, ASS_Image *head)
{
    ASS_Renderer *render_priv = state->renderer;
    if (state->clip_mask_state == 1) {
        // All-empty mask: regular \clip zeroes all images; \iclip is a complete no-op.
        if (!state->clip_drawing_mode) {
            for (ASS_Image *cur = head; cur; cur = cur->next)
                cur->w = cur->h = cur->stride = 0;
        }
        return;
    }
    if (state->clip_mask_state == 2) {
        // All-solid mask covering entire event: regular \clip is a no-op; \iclip zeroes all.
        if (state->clip_drawing_mode) {
            for (ASS_Image *cur = head; cur; cur = cur->next)
                cur->w = cur->h = cur->stride = 0;
        }
        return;
    }
    ASS_Vector pos = state->pos;
    const Bitmap *clip_bm = state->mask;
    if (!clip_bm)
        return;

    bool queued_clip_job = false;

    // Iterate through bitmaps and blend/clip them
    for (ASS_Image *cur = head; cur; cur = cur->next) {
        int left, top, right, bottom, w, h;
        int ax, ay, aw, ah, as;
        int bx, by, bw, bh, bs;
        int aleft, atop, bleft, btop;
        unsigned char *abuffer, *bbuffer, *nbuffer;
        SharedBitmapBuf *reused = NULL;

        abuffer = cur->bitmap;
        bbuffer = clip_bm->buffer;
        ax = cur->dst_x;
        ay = cur->dst_y;
        aw = cur->w;
        ah = cur->h;
        as = cur->stride;
        bx = pos.x + clip_bm->left;
        by = pos.y + clip_bm->top;
        bw = clip_bm->w;
        bh = clip_bm->h;
        bs = clip_bm->stride;

        // Calculate overlap coordinates
        left = (ax > bx) ? ax : bx;
        top = (ay > by) ? ay : by;
        right = ((ax + aw) < (bx + bw)) ? (ax + aw) : (bx + bw);
        bottom = ((ay + ah) < (by + bh)) ? (ay + ah) : (by + bh);
        aleft = left - ax;
        atop = top - ay;
        w = right - left;
        h = bottom - top;
        bleft = left - bx;
        btop = top - by;

        unsigned align = 1 << render_priv->engine.align_order;
        if (state->clip_drawing_mode) {
            // Inverse clip
            if (ax + aw < bx || ay + ah < by || ax > bx + bw ||
                ay > by + bh || !h || !w) {
                continue;
            }

            const uint8_t *mask = bbuffer + btop * bs + bleft;
            FrameBatch *batch = render_priv->batch;
            if (!state->owns_tight_mask) {
                reused = reuse_clip(render_priv, (ASS_ImagePriv *) cur, state->mask, 1,
                                    abuffer, mask, aw, ah, as, atop, aleft, w, h);
            }
            if (!reused) {
                nbuffer = ass_aligned_alloc(align, as * ah + align, false);
                if (!nbuffer) {
                    ((ASS_ImagePriv *) cur)->composite_id = 0;
                    break;
                }
                size_t copy_bytes = (size_t) (ah - 1) * as + aw;
                if (batch) {
                    batch->clips[batch->n_clips++] = (ClipJob) {
                        .dst = nbuffer,
                        .src = abuffer,
                        .mask = mask,
                        .dst_stride = as,
                        .src_stride = as,
                        .mask_stride = bs,
                        .w = w,
                        .h = h,
                        .inverse = true,
                        .copy_bytes = copy_bytes,
                        .aleft = aleft,
                        .atop = atop,
                    };
                    batch->clip_pixels += (size_t) w * h;
                    queued_clip_job = true;
                    if (batch->n_clips == CLIP_BATCH_CAPACITY) {
                        flush_clips(batch);
                        queued_clip_job = false;
                    }
                } else {
                    inverse_clip(&render_priv->engine, nbuffer, abuffer, as, copy_bytes,
                                 mask, bs, aleft, atop, w, h);
                }
            }
        } else {
            // Regular clip
            if (ax + aw < bx || ay + ah < by || ax > bx + bw ||
                ay > by + bh || !h || !w) {
                cur->w = cur->h = cur->stride = 0;
                continue;
            }

            unsigned ns = ass_align(align, w);
            const uint8_t *src = abuffer + atop * as + aleft;
            const uint8_t *mask = bbuffer + btop * bs + bleft;
            FrameBatch *batch = render_priv->batch;
            if (!state->owns_tight_mask) {
                reused = reuse_clip(render_priv, (ASS_ImagePriv *) cur, state->mask, 0,
                                    src, mask, w, h, (int) ns, 0, 0, w, h);
            }
            if (!reused) {
                nbuffer = ass_aligned_alloc(align, ns * h + align, false);
                if (!nbuffer) {
                    ((ASS_ImagePriv *) cur)->composite_id = 0;
                    break;
                }
                if (batch) {
                    batch->clips[batch->n_clips++] = (ClipJob) {
                        .dst = nbuffer, .src = src, .mask = mask,
                        .dst_stride = (int) ns, .src_stride = as, .mask_stride = bs,
                        .w = w, .h = h, .inverse = false,
                    };
                    batch->clip_pixels += (size_t) w * h;
                    queued_clip_job = true;
                    if (batch->n_clips == CLIP_BATCH_CAPACITY) {
                        flush_clips(batch);
                        queued_clip_job = false;
                    }
                } else {
                    ENGINE_CALL(&render_priv->engine, mul_bitmaps, nbuffer, ns,
                                src, as, mask, bs, w, h);
                }
            }
            cur->dst_x += aleft;
            cur->dst_y += atop;
            cur->w = w;
            cur->h = h;
            cur->stride = ns;
        }

        ASS_ImagePriv *priv = (ASS_ImagePriv *) cur;
        if (reused) {
            priv->shared_buf = reused;
            shared_buf_inc(reused);
            priv->buffer = NULL;
            cur->bitmap = reused->data;
        } else {
            priv->buffer = cur->bitmap = nbuffer;
        }
        ass_cache_dec_ref(priv->source);
        priv->source = NULL;
    }

    if (state->owns_tight_mask) {
        FrameBatch *batch = render_priv->batch;
        if (queued_clip_job && batch) {
            if (batch->n_deferred_masks == DEFERRED_MASK_CAPACITY)
                flush_clips(batch);
            if (batch->n_clips)
                batch->deferred_masks[batch->n_deferred_masks++] = state->tight_mask.buffer;
            else
                ass_aligned_free(state->tight_mask.buffer);
        } else {
            ass_free_bitmap(&state->tight_mask);
        }
        state->tight_mask.buffer = NULL;
        state->owns_tight_mask = false;
        state->mask = NULL;
    }
}

/**
 * \brief Convert combined bitmaps to an ASS_Image list
 * Splits glyphs in halves when needed (for \kf karaoke).
 */
static ASS_Image *render_text(ImageContext *state)
{
    ASS_Image *head;
    ASS_Image **tail = &head;
    unsigned n_bitmaps = state->n_bitmaps;
    CombinedBitmapInfo *bitmaps = state->bitmaps;

    for (unsigned i = 0; i < n_bitmaps; i++) {
        CombinedBitmapInfo *info = &bitmaps[i];
        if (!info->image || !info->image->bm_s.buffer || state->border_style == 4)
            continue;

        ASS_Image **prev_tail = tail;
        tail =
            render_glyph(state, &info->image->bm_s, info->x, info->y, info->c[3], 0,
                         1000000, tail, IMAGE_TYPE_SHADOW, info->image);
        *tail = NULL;
        for (ASS_Image *img = *prev_tail; img; img = img->next)
            ((ASS_ImagePriv *) img)->base_color = info->base_c[3];
    }

    for (unsigned i = 0; i < n_bitmaps; i++) {
        CombinedBitmapInfo *info = &bitmaps[i];
        if (!info->image || !info->image->bm_o.buffer)
            continue;

        if ((info->effect_type == EF_KARAOKE_KO)
                && (info->effect_timing <= 0)) {
            // do nothing
        } else {
            ASS_Image **prev_tail = tail;
            tail =
                render_glyph(state, &info->image->bm_o, info->x, info->y, info->c[2],
                             0, 1000000, tail, IMAGE_TYPE_OUTLINE, info->image);
            *tail = NULL;
            for (ASS_Image *img = *prev_tail; img; img = img->next)
                ((ASS_ImagePriv *) img)->base_color = info->base_c[2];
        }
    }

    for (unsigned i = 0; i < n_bitmaps; i++) {
        CombinedBitmapInfo *info = &bitmaps[i];
        if (!info->image || !info->image->bm.buffer)
            continue;

        if ((info->effect_type == EF_KARAOKE)
                || (info->effect_type == EF_KARAOKE_KO)) {
            if (info->effect_timing > 0)
                tail =
                    render_glyph(state, &info->image->bm, info->x, info->y,
                                 info->c[0], 0, 1000000, tail,
                                 IMAGE_TYPE_CHARACTER, info->image);
            else
                tail =
                    render_glyph(state, &info->image->bm, info->x, info->y,
                                 info->c[1], 0, 1000000, tail,
                                 IMAGE_TYPE_CHARACTER, info->image);
        } else if (info->effect_type == EF_KARAOKE_KF) {
            tail =
                render_glyph(state, &info->image->bm, info->x, info->y, info->c[0],
                             info->c[1], info->effect_timing, tail,
                             IMAGE_TYPE_CHARACTER, info->image);
        } else {
            ASS_Image **prev_tail = tail;
            tail =
                render_glyph(state, &info->image->bm, info->x, info->y, info->c[0],
                             0, 1000000, tail, IMAGE_TYPE_CHARACTER, info->image);
            *tail = NULL;
            for (ASS_Image *img = *prev_tail; img; img = img->next)
                ((ASS_ImagePriv *) img)->base_color = info->base_c[0];
        }
    }

    *tail = 0;
    blend_vector_clip(state, head);

    return head;
}

static void compute_string_bbox(TextInfo *text, ASS_DRect *bbox)
{
    if (text->length > 0) {
        bbox->x_min = +32000;
        bbox->x_max = -32000;
        bbox->y_min = -text->lines[0].asc;
        bbox->y_max = bbox->y_min + text->height;

        for (int i = 0; i < text->length; i++) {
            GlyphInfo *info = text->glyphs + i;
            if (info->skip) continue;
            double s = d6_to_double(info->pos.x);
            double e = s + d6_to_double(info->cluster_advance.x);
            bbox->x_min = FFMIN(bbox->x_min, s);
            bbox->x_max = FFMAX(bbox->x_max, e);
        }
    } else
        bbox->x_min = bbox->x_max = bbox->y_min = bbox->y_max = 0;
}

static ASS_Style *handle_selective_style_overrides(RenderContext *state,
                                                   ASS_Style *rstyle)
{
    // The script style is the one the event was declared with.
    ASS_Renderer *render_priv = state->renderer;
    ASS_Style *script = render_priv->track->styles +
                        state->event->Style;
    // The user style was set with ass_set_selective_style_override().
    ASS_Style *user = &render_priv->user_override_style;
    ASS_Style *new = &state->override_style_temp_storage;
    int explicit = state->explicit;
    int requested = render_priv->settings.selective_style_overrides;
    double scale;

    // Either the event's style, or the style forced with a \r tag.
    if (!rstyle)
        rstyle = script;

    // Create a new style that contains a mix of the original style and
    // user_style (the user's override style). Copy only fields from the
    // script's style that are deemed necessary.
    *new = *rstyle;

    state->apply_font_scale =
        !explicit || !(requested & ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE);

    // On positioned events, do not apply most overrides.
    if (explicit)
        requested = 0;

    if (requested & ASS_OVERRIDE_BIT_STYLE)
        requested |= ASS_OVERRIDE_BIT_FONT_NAME |
                     ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS |
                     ASS_OVERRIDE_BIT_COLORS |
                     ASS_OVERRIDE_BIT_BORDER |
                     ASS_OVERRIDE_BIT_ATTRIBUTES;

    // Copies fields even not covered by any of the other bits.
    if (requested & ASS_OVERRIDE_FULL_STYLE)
        *new = *user;

    // The user style is supposed to be independent of the script resolution.
    // Treat the user style's values as if they were specified for a script with
    // PlayResY=288, and rescale the values to the current script.
    scale = render_priv->track->PlayResY / 288.0;

    if (requested & ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS) {
        new->FontSize = user->FontSize * scale;
        new->Spacing = user->Spacing * scale;
        new->ScaleX = user->ScaleX;
        new->ScaleY = user->ScaleY;
    }

    if (requested & ASS_OVERRIDE_BIT_FONT_NAME) {
        new->FontName = user->FontName;
        new->treat_fontname_as_pattern = user->treat_fontname_as_pattern;
    }

    if (requested & ASS_OVERRIDE_BIT_COLORS) {
        new->PrimaryColour = user->PrimaryColour;
        new->SecondaryColour = user->SecondaryColour;
        new->OutlineColour = user->OutlineColour;
        new->BackColour = user->BackColour;
    }

    if (requested & ASS_OVERRIDE_BIT_ATTRIBUTES) {
        new->Bold = user->Bold;
        new->Italic = user->Italic;
        new->Underline = user->Underline;
        new->StrikeOut = user->StrikeOut;
    }

    if (requested & ASS_OVERRIDE_BIT_BORDER) {
        new->BorderStyle = user->BorderStyle;
        new->Outline = user->Outline * scale;
        new->Shadow = user->Shadow * scale;
    }

    if (requested & ASS_OVERRIDE_BIT_BLUR)
        new->Blur = user->Blur * scale;

    if (requested & ASS_OVERRIDE_BIT_ALIGNMENT)
        new->Alignment = user->Alignment;

    if (requested & ASS_OVERRIDE_BIT_JUSTIFY)
        new->Justify = user->Justify;

    if (requested & ASS_OVERRIDE_BIT_MARGINS) {
        new->MarginL = user->MarginL;
        new->MarginR = user->MarginR;
        new->MarginV = user->MarginV;
    }

    if (!new->FontName)
        new->FontName = rstyle->FontName;

    state->style = new;
    state->overrides = requested;

    return new;
}

ASS_Vector ass_layout_res(ASS_Renderer *render_priv)
{
    ASS_Track *track = render_priv->track;
    if (track->LayoutResX > 0 && track->LayoutResY > 0)
        return (ASS_Vector) { track->LayoutResX, track->LayoutResY };

    ASS_Settings *settings = &render_priv->settings;
    if (settings->storage_width > 0 && settings->storage_height > 0)
        return (ASS_Vector) { settings->storage_width, settings->storage_height };

    if (settings->par <= 0 || settings->par == 1 ||
            !render_priv->frame_content_width || !render_priv->frame_content_height)
        return (ASS_Vector) { track->PlayResX, track->PlayResY };
    if (settings->par > 1)
        return (ASS_Vector) {
            FFMAX(1, lround(track->PlayResY * render_priv->frame_content_width
                    / render_priv->frame_content_height / settings->par)),
            track->PlayResY
        };
    else
        return (ASS_Vector) {
            track->PlayResX,
            FFMAX(1, lround(track->PlayResX * render_priv->frame_content_height
                    / render_priv->frame_content_width * settings->par))
        };
}

static void init_font_scale(RenderContext *state)
{
    ASS_Renderer *render_priv = state->renderer;
    ASS_Settings *settings_priv = &render_priv->settings;

    double font_scr_w = render_priv->frame_content_width;
    double font_scr_h = render_priv->frame_content_height;
    if (!state->explicit && render_priv->settings.use_margins) {
        font_scr_w = render_priv->fit_width;
        font_scr_h = render_priv->fit_height;
    }

    state->screen_scale_x = font_scr_w / render_priv->track->PlayResX;
    state->screen_scale_y = font_scr_h / render_priv->track->PlayResY;

    ASS_Vector layout_res = ass_layout_res(render_priv);
    state->blur_scale_x = font_scr_w / layout_res.x;
    state->blur_scale_y = font_scr_h / layout_res.y;
    if (render_priv->track->ScaledBorderAndShadow) {
        state->border_scale_x = state->screen_scale_x;
        state->border_scale_y = state->screen_scale_y;
    } else {
        state->border_scale_x = state->blur_scale_x;
        state->border_scale_y = state->blur_scale_y;
    }

    if (state->apply_font_scale) {
        state->screen_scale_x *= settings_priv->font_size_coeff;
        state->screen_scale_y *= settings_priv->font_size_coeff;
        state->border_scale_x *= settings_priv->font_size_coeff;
        state->border_scale_y *= settings_priv->font_size_coeff;
        state->blur_scale_x *= settings_priv->font_size_coeff;
        state->blur_scale_y *= settings_priv->font_size_coeff;
    }
}

/**
 * \brief partially reset render_context to style values
 * Works like {\r}: resets some style overrides
 */
void ass_reset_render_context(RenderContext *state, ASS_Style *style)
{
    style = handle_selective_style_overrides(state, style);

    init_font_scale(state);

    state->c[0] = state->color_init_c[0] = style->PrimaryColour;
    state->c[1] = state->color_init_c[1] = style->SecondaryColour;
    state->c[2] = state->color_init_c[2] = style->OutlineColour;
    state->c[3] = state->color_init_c[3] = style->BackColour;
    state->n_color_ops = 0;
    state->color_ops_dirty = false;
    state->last_color_ops_start = 0;
    state->flags =
        (style->Underline ? DECO_UNDERLINE : 0) |
        (style->StrikeOut ? DECO_STRIKETHROUGH : 0);
    state->font_size = style->FontSize;

    state->family.str = style->FontName;
    state->family.len = strlen(style->FontName);
    state->treat_family_as_pattern = style->treat_fontname_as_pattern;
    state->bold = style->Bold;
    state->italic = style->Italic;
    ass_update_font(state);

    state->border_style = style->BorderStyle;
    state->border_x = style->Outline;
    state->border_y = style->Outline;
    state->scale_x = style->ScaleX;
    state->scale_y = style->ScaleY;
    state->hspacing = style->Spacing;
    state->be = 0;
    state->blur = style->Blur;
    state->shadow_x = style->Shadow;
    state->shadow_y = style->Shadow;
    state->frx = state->fry = 0.;
    state->frz = style->Angle;
    state->fax = state->fay = 0.;
    state->font_encoding = style->Encoding;
}

/**
 * \brief Start new event. Reset state.
 */
static void
init_render_context(RenderContext *state, ASS_Event *event)
{
    ASS_Renderer *render_priv = state->renderer;

    state->event = event;
    state->parsed_tags = 0;
    state->evt_type = EVENT_NORMAL;

    state->wrap_style = render_priv->track->WrapStyle;

    state->pos_x = 0;
    state->pos_y = 0;
    state->org_x = 0;
    state->org_y = 0;
    state->have_origin = 0;
    state->clip_x0 = 0;
    state->clip_y0 = 0;
    state->clip_x1 = render_priv->track->PlayResX;
    state->clip_y1 = render_priv->track->PlayResY;
    state->clip_mode = 0;
    state->detect_collisions = 1;
    state->fade = 0;
    state->drawing_scale = 0;
    state->pbo = 0;
    state->effect_type = EF_NONE;
    state->effect_timing = 0;
    state->effect_skip_timing = 0;
    state->reset_effect = false;
    state->event_cache_kind = EVENT_CACHE_STATIC;
    state->event_has_fade = false;
    state->has_move_tag = false;
    state->scroll_delay_x = 0;
    state->scroll_delay_y = 0;
    state->fade_a1 = state->fade_a2 = state->fade_a3 = 0;
    state->fade_t1 = state->fade_t2 = state->fade_t3 = state->fade_t4 = 0;
    state->n_color_ops = 0;
    state->color_ops_dirty = false;
    state->last_color_ops_start = 0;
    state->event_color_ops_len = 0;

    ass_apply_transition_effects(state);
    state->explicit = state->evt_type != EVENT_NORMAL ||
                      ass_event_has_hard_overrides(event->Text);

    ass_reset_render_context(state, NULL);
    state->alignment = state->style->Alignment;
    state->justify = state->style->Justify;
}

static void free_render_context(RenderContext *state)
{
    state->font = NULL;
    state->family.str = NULL;
    state->family.len = 0;
    state->clip_drawing_text.str = NULL;
    state->clip_drawing_text.len = 0;
    ass_cache_dec_ref(state->clip_drawing_outline);
    state->clip_drawing_outline = NULL;
    state->text_info.length = 0;
}

/**
 * \brief Get normal and outline (border) glyphs
 * \param info out: struct filled with extracted data
 * Tries to get both glyphs from cache.
 * If they can't be found, gets a glyph from font face, generates outline,
 * and add them to cache.
 */
static void
get_outline_glyph(RenderContext *state, GlyphInfo *info)
{
    ASS_Renderer *priv = state->renderer;
    OutlineHashValue *val;
    ASS_DVector scale, offset = {0};

    int32_t asc, desc;
    OutlineHashKey key;
    if (info->drawing_text.str) {
        key.type = OUTLINE_DRAWING;
        key.u.drawing.text = info->drawing_text;
        val = ass_cache_get(priv->cache.outline_cache, &key, priv);
        if (!val || !val->valid)
            return;

        int32_t scale_base = lshiftwrapi(1, info->drawing_scale - 1);
        double w = scale_base > 0 ? (1.0 / scale_base) : 0;
        scale.x = info->scale_x * w * state->screen_scale_x / priv->par_scale_x;
        scale.y = info->scale_y * w * state->screen_scale_y;
        desc = 64 * info->drawing_pbo;
        asc = val->asc - desc;

        offset.y = -asc * scale.y;
    } else {
        key.type = OUTLINE_GLYPH;
        GlyphHashKey *k = &key.u.glyph;
        k->font = info->font;
        k->size = info->font_size;
        k->face_index = info->face_index;
        k->glyph_index = info->glyph_index;
        k->bold = info->bold;
        k->italic = info->italic;
        k->flags = info->flags;

        val = ass_cache_get(priv->cache.outline_cache, &key, priv);
        if (!val || !val->valid)
            return;

        scale.x = info->scale_x;
        scale.y = info->scale_y;
        asc  = val->asc;
        desc = val->desc;
    }

    info->outline = val;
    info->transform.scale = scale;
    info->transform.offset = offset;

    info->bbox.x_min = ass_lrint(val->cbox.x_min * scale.x + offset.x);
    info->bbox.y_min = ass_lrint(val->cbox.y_min * scale.y + offset.y);
    info->bbox.x_max = ass_lrint(val->cbox.x_max * scale.x + offset.x);
    info->bbox.y_max = ass_lrint(val->cbox.y_max * scale.y + offset.y);

    if (info->drawing_text.str || priv->settings.shaper == ASS_SHAPING_SIMPLE) {
        info->cluster_advance.x = info->advance.x = ass_lrint(val->advance * scale.x);
        info->cluster_advance.y = info->advance.y = 0;
    }
    info->asc  = ass_lrint(asc  * scale.y);
    info->desc = ass_lrint(desc * scale.y);
}

size_t ass_outline_construct(void *key, void *value, void *priv)
{
    ASS_Renderer *render_priv = priv;
    OutlineHashKey *outline_key = key;
    OutlineHashValue *v = value;
    memset(v, 0, sizeof(*v));

    switch (outline_key->type) {
    case OUTLINE_GLYPH:
        {
            GlyphHashKey *k = &outline_key->u.glyph;
            FT_Face face = k->font->faces[k->face_index];
            FT_Face primary_face = k->font->faces[0];
            // Keep underlines and strikethroughs continuous across fallback glyphs.
            if (face != primary_face && (k->flags & (DECO_UNDERLINE | DECO_STRIKETHROUGH)))
                ass_face_set_size(primary_face, k->size);
            ass_face_set_size(face, k->size);
            if (!ass_font_get_glyph(k->font, k->face_index, k->glyph_index,
                                    render_priv->settings.hinting))
                return 1;
            if (!ass_get_glyph_outline(&v->outline[0], &v->advance,
                                       face, primary_face, k->flags))
                return 1;
            ass_font_get_asc_desc(k->font, k->face_index,
                                  &v->asc, &v->desc);
            break;
        }
    case OUTLINE_DRAWING:
        {
            ASS_Rect bbox;
            const char *text = outline_key->u.drawing.text.str;  // always zero-terminated
            if (!ass_drawing_parse(&v->outline[0], &bbox, text, render_priv->library))
                return 1;

            if (bbox.x_min <= bbox.x_max && bbox.y_min <= bbox.y_max) {
                v->advance = bbox.x_max - bbox.x_min;
                v->asc = bbox.y_max - bbox.y_min;
            } else {
                v->advance = 0;
                v->asc = 0;
            }
            v->desc = 0;
            break;
        }
    case OUTLINE_BORDER:
        {
            BorderHashKey *k = &outline_key->u.border;
            if (!k->border.x && !k->border.y)
                break;
            if (!k->outline->outline[0].n_points)
                break;

            ASS_Outline src;
            if (!ass_outline_scale_pow2(&src, &k->outline->outline[0],
                                        k->scale_ord_x, k->scale_ord_y))
                return 1;
            if (!ass_outline_stroke(&v->outline[0], &v->outline[1], &src,
                                    k->border.x * STROKER_PRECISION,
                                    k->border.y * STROKER_PRECISION,
                                    STROKER_PRECISION)) {
                ass_msg(render_priv->library, MSGL_WARN, "Cannot stroke outline");
                ass_outline_free(&v->outline[0]);
                ass_outline_free(&v->outline[1]);
                ass_outline_free(&src);
                return 1;
            }
            ass_outline_free(&src);
            break;
        }
    case OUTLINE_BOX:
        {
            ASS_Outline *ol = &v->outline[0];
            if (!ass_outline_alloc(ol, 4, 4))
                return 1;
            ol->points[0].x = ol->points[3].x = 0;
            ol->points[1].x = ol->points[2].x = 64;
            ol->points[0].y = ol->points[1].y = 0;
            ol->points[2].y = ol->points[3].y = 64;
            ol->segments[0] = OUTLINE_LINE_SEGMENT;
            ol->segments[1] = OUTLINE_LINE_SEGMENT;
            ol->segments[2] = OUTLINE_LINE_SEGMENT;
            ol->segments[3] = OUTLINE_LINE_SEGMENT | OUTLINE_CONTOUR_END;
            ol->n_points = ol->n_segments = 4;
            break;
        }
    default:
        return 1;
    }

    rectangle_reset(&v->cbox);
    ass_outline_update_cbox(&v->outline[0], &v->cbox);
    ass_outline_update_cbox(&v->outline[1], &v->cbox);
    if (v->cbox.x_min > v->cbox.x_max || v->cbox.y_min > v->cbox.y_max)
        v->cbox.x_min = v->cbox.y_min = v->cbox.x_max = v->cbox.y_max = 0;
    v->valid = true;
    return 1;
}

/**
 * \brief Calculate outline transformation matrix
 */
static void calc_transform_matrix(RenderContext *state,
                                  GlyphInfo *info, double m[3][3])
{
    ASS_Renderer *render_priv = state->renderer;

    if (info->frx == 0.0 && info->fry == 0.0 && info->frz == 0.0 &&
        info->fax == 0.0 && info->fay == 0.0) {
        double dist = 20000 * state->blur_scale_y;
        double scale_x = dist * render_priv->par_scale_x;
        double offs_x = info->pos.x - info->shift.x * render_priv->par_scale_x;
        double offs_y = (double) info->pos.y - info->shift.y;
        m[0][0] = scale_x; m[0][1] = 0.0;  m[0][2] = dist * offs_x + info->shift.x * scale_x;
        m[1][0] = 0.0;     m[1][1] = dist; m[1][2] = dist * offs_y + info->shift.y * dist;
        m[2][0] = 0.0;     m[2][1] = 0.0;  m[2][2] = dist;
        return;
    }

    double frx = ASS_PI / 180 * info->frx;
    double fry = ASS_PI / 180 * info->fry;
    double frz = ASS_PI / 180 * info->frz;

    double sx = -sin(frx), cx = cos(frx);
    double sy =  sin(fry), cy = cos(fry);
    double sz = -sin(frz), cz = cos(frz);

    double fax = info->fax * info->scale_x / info->scale_y;
    double fay = info->fay * info->scale_y / info->scale_x;
    double x1[3] = { 1, fax, info->shift.x + info->asc * fax };
    double y1[3] = { fay, 1, info->shift.y };

    double x2[3], y2[3];
    for (int i = 0; i < 3; i++) {
        x2[i] = x1[i] * cz - y1[i] * sz;
        y2[i] = x1[i] * sz + y1[i] * cz;
    }

    double y3[3], z3[3];
    for (int i = 0; i < 3; i++) {
        y3[i] = y2[i] * cx;
        z3[i] = y2[i] * sx;
    }

    double x4[3], z4[3];
    for (int i = 0; i < 3; i++) {
        x4[i] = x2[i] * cy - z3[i] * sy;
        z4[i] = x2[i] * sy + z3[i] * cy;
    }

    double dist = 20000 * state->blur_scale_y;
    z4[2] += dist;

    double scale_x = dist * render_priv->par_scale_x;
    double offs_x = info->pos.x - info->shift.x * render_priv->par_scale_x;
    double offs_y = (double) info->pos.y - info->shift.y;
    for (int i = 0; i < 3; i++) {
        m[0][i] = z4[i] * offs_x + x4[i] * scale_x;
        m[1][i] = z4[i] * offs_y + y3[i] * dist;
        m[2][i] = z4[i];
    }
}

/**
 * \brief Get bitmaps for a glyph
 * \param info glyph info
 * Tries to get glyph bitmaps from bitmap cache.
 * If they can't be found, they are generated by rotating and rendering the glyph.
 * After that, bitmaps are added to the cache.
 * They are returned in info->bm (glyph), info->bm_o (outline).
 */
// Compute conservative screen-space pixel bbox of an outline under 3x3 matrix `m`.
// Returns false if perspective crosses near plane (z <= 0.1) or coordinates exceed safe range.
static bool project_cbox_screen(const ASS_Rect *cbox, const double m[3][3],
                                double pad_x, double pad_y,
                                int32_t *ox0, int32_t *oy0,
                                int32_t *ox1, int32_t *oy1)
{
    if (cbox->x_min > cbox->x_max || cbox->y_min > cbox->y_max)
        return false;
    double xs[2] = { (double) cbox->x_min - pad_x, (double) cbox->x_max + pad_x };
    double ys[2] = { (double) cbox->y_min - pad_y, (double) cbox->y_max + pad_y };
    double min_x = 1e30, min_y = 1e30, max_x = -1e30, max_y = -1e30;
    for (int ix = 0; ix < 2; ix++) {
        for (int iy = 0; iy < 2; iy++) {
            double z = m[2][0] * xs[ix] + m[2][1] * ys[iy] + m[2][2];
            if (!(z > 0.1))
                return false;
            double inv_z = 1.0 / (z * 64.0);
            double px = (m[0][0] * xs[ix] + m[0][1] * ys[iy] + m[0][2]) * inv_z;
            double py = (m[1][0] * xs[ix] + m[1][1] * ys[iy] + m[1][2]) * inv_z;
            if (px < min_x) min_x = px;
            if (px > max_x) max_x = px;
            if (py < min_y) min_y = py;
            if (py > max_y) max_y = py;
        }
    }
    if (!(min_x > -1e8 && max_x < 1e8 && min_y > -1e8 && max_y < 1e8))
        return false;
    *ox0 = (int32_t) floor(min_x) - 2;
    *oy0 = (int32_t) floor(min_y) - 2;
    *ox1 = (int32_t) ceil(max_x) + 2;
    *oy1 = (int32_t) ceil(max_y) + 2;
    return true;
}

static void apply_viewport_clip_key(ASS_Renderer *render_priv, BitmapHashKey *key,
                                    ASS_Vector pos, int pad_x, int pad_y)
{
    double m[3][3];
    restore_transform(m, key);
    const ASS_Rect *cb = &key->outline->cbox;
    if (cb->x_min > cb->x_max || cb->y_min > cb->y_max)
        return;

    int32_t lx0, ly0, lx1, ly1;
    bool finite = project_cbox_screen(cb, m, 64.0, 64.0, &lx0, &ly0, &lx1, &ly1);

    // Viewport in bitmap-local coords (relative to `pos`), snapped to 64px grid
    int32_t vx0 = floor_align(-pad_x - pos.x, 64);
    int32_t vy0 = floor_align(-pad_y - pos.y, 64);
    int32_t vx1 = ceil_align(render_priv->width + pad_x - pos.x, 64);
    int32_t vy1 = ceil_align(render_priv->height + pad_y - pos.y, 64);

    if (!finite) {
        // Perspective crossed near plane -> clip to padded viewport to prevent OOM
        key->clip_min.x = vx0;
        key->clip_min.y = vy0;
        key->clip_max.x = vx1;
        key->clip_max.y = vy1;
        return;
    }

    int64_t uw = (int64_t) lx1 - lx0;
    int64_t uh = (int64_t) ly1 - ly0;
    if (uw <= 0 || uh <= 0)
        return;
    int32_t cx0 = FFMAX(lx0, vx0);
    int32_t cy0 = FFMAX(ly0, vy0);
    int32_t cx1 = FFMIN(lx1, vx1);
    int32_t cy1 = FFMIN(ly1, vy1);
    if (cx0 >= cx1 || cy0 >= cy1)
        return;

    int64_t cw = (int64_t) cx1 - cx0;
    int64_t ch = (int64_t) cy1 - cy0;
    int64_t unclipped_area = uw * uh;
    int64_t clipped_area   = cw * ch;
    int64_t frame_area     = (int64_t) render_priv->width * render_priv->height;

    if (unclipped_area > 256 * 256 &&
        (unclipped_area > 2 * clipped_area || unclipped_area > frame_area)) {
        key->clip_min.x = cx0;
        key->clip_min.y = cy0;
        key->clip_max.x = cx1;
        key->clip_max.y = cy1;
    }
}

static void
get_bitmap_glyph(RenderContext *state, GlyphInfo *info,
                 int32_t *leftmost_x,
                 ASS_Vector *pos, ASS_Vector *pos_o,
                 ASS_DVector *offset, bool *has_offset, int flags,
                 double *c0_out, int32_t *qr0_out)
{
    ASS_Renderer *render_priv = state->renderer;

    if (!info->outline || info->symbol == '\n' || info->symbol == 0 || info->skip)
        return;

    double m1[3][3], m2[3][3], m[3][3];
    const ASS_Transform *tr = &info->transform;
    calc_transform_matrix(state, info, m1);
    for (int i = 0; i < 3; i++) {
        m2[i][0] = m1[i][0] * tr->scale.x;
        m2[i][1] = m1[i][1] * tr->scale.y;
        m2[i][2] = m1[i][0] * tr->offset.x + m1[i][1] * tr->offset.y + m1[i][2];
    }
    memcpy(m, m2, sizeof(m));

    if (info->effect_type == EF_KARAOKE_KF)
        ass_outline_update_min_transformed_x(&info->outline->outline[0], m, leftmost_x);

    // Conservative screen-space padding covering \be, Gaussian \blur support, and \shad
    int pad_x = 8 + ass_be_padding(info->be) +
                (info->blur > 0.0 ? (int) ceil(info->blur * state->blur_scale_x * 7.5) + 8 : 0) +
                ((flags & FILTER_NONZERO_SHADOW) ?
                    (int) ceil(fabs(info->shadow_x * state->border_scale_x)) + 2 : 0);
    int pad_y = 8 + ass_be_padding(info->be) +
                (info->blur > 0.0 ? (int) ceil(info->blur * state->blur_scale_y * 7.5) + 8 : 0) +
                ((flags & FILTER_NONZERO_SHADOW) ?
                    (int) ceil(fabs(info->shadow_y * state->border_scale_y)) + 2 : 0);

    bool first = !(*has_offset);

    if (!(flags & FILTER_BORDER_STYLE_3) &&
        (!(flags & FILTER_NONZERO_BORDER) ||
         (fabs(tr->scale.x) > 1e-6 && fabs(tr->scale.y) > 1e-6))) {
        int32_t vx0 = 0, vy0 = 0;
        int32_t vx1 = render_priv->width, vy1 = render_priv->height;
        if (!state->clip_mode) {
            vx0 = FFMINMAX(state->clip_x0, 0, render_priv->width);
            vy0 = FFMINMAX(state->clip_y0, 0, render_priv->height);
            vx1 = FFMINMAX(state->clip_x1, 0, render_priv->width);
            vy1 = FFMINMAX(state->clip_y1, 0, render_priv->height);
        }
        bool empty_clip = (vx0 >= vx1 || vy0 >= vy1);
        bool culled = empty_clip;
        if (!culled) {
            double bx_ol = (flags & FILTER_NONZERO_BORDER) ?
                (64.0 * state->border_scale_x * fabs(info->border_x) /
                 fabs(tr->scale.x) / render_priv->par_scale_x) : 0.0;
            double by_ol = (flags & FILTER_NONZERO_BORDER) ?
                (64.0 * state->border_scale_y * fabs(info->border_y) /
                 fabs(tr->scale.y)) : 0.0;
            int32_t sx0, sy0, sx1, sy1;
            if (project_cbox_screen(&info->outline->cbox, m,
                                    bx_ol + 128.0, by_ol + 128.0,
                                    &sx0, &sy0, &sx1, &sy1)) {
                if (sx1 <= vx0 - pad_x || sy1 <= vy0 - pad_y ||
                    sx0 >= vx1 + pad_x || sy0 >= vy1 + pad_y)
                    culled = true;
            }
        }
        if (culled) {
            if (state->event_cache_kind == EVENT_CACHE_TRANSLATE)
                state->event_cache_kind = EVENT_CACHE_NONE;
            if (first && offset && info->outline->outline[0].n_points) {
                BitmapHashKey tmp_key;
                tmp_key.outline = info->outline;
                ASS_Vector tmp_pos;
                if (quantize_transform(m, &tmp_pos, offset, true, &tmp_key, NULL, NULL))
                    *has_offset = true;
            }
            return;
        }
    }

    BitmapHashKey key;
    key.outline = info->outline;
    if (!quantize_transform(m, pos, offset, first, &key, c0_out, qr0_out))
        return;

    apply_viewport_clip_key(render_priv, &key, *pos, pad_x, pad_y);
    if (key.clip_max.x > key.clip_min.x && state->event_cache_kind == EVENT_CACHE_TRANSLATE)
        state->event_cache_kind = EVENT_CACHE_NONE;
    info->bm = ass_cache_get(render_priv->cache.bitmap_cache, &key, state);
    if (!info->bm || (!info->bm->buffer && info->bm->w != -1))
        info->bm = NULL;
    else
        *has_offset = true;

    *pos_o = *pos;

    OutlineHashKey ol_key;
    if (flags & FILTER_BORDER_STYLE_3) {
        if (!(flags & (FILTER_NONZERO_BORDER | FILTER_NONZERO_SHADOW)))
            return;

        ol_key.type = OUTLINE_BOX;

        ASS_DVector bord = {
            64 * info->border_x * state->border_scale_x /
                render_priv->par_scale_x,
            64 * info->border_y * state->border_scale_y,
        };
        double width = (double) info->hspacing_scaled + info->advance.x;
        double height = (double) info->asc + info->desc;

        ASS_DVector orig_scale;
        orig_scale.x = info->scale_x * info->scale_fix;
        orig_scale.y = info->scale_y * info->scale_fix;

        // Emulate the WTFish behavior of VSFilter, i.e. double-scale
        // the sizes of the opaque box.
        bord.x *= orig_scale.x;
        bord.y *= orig_scale.y;
        width  *= orig_scale.x;
        height *= orig_scale.y;

        // to avoid gaps
        bord.x = FFMAX(64, bord.x);
        bord.y = FFMAX(64, bord.y);

        ASS_DVector scale = {
            (width  + 2 * bord.x) / 64,
            (height + 2 * bord.y) / 64,
        };
        ASS_DVector offset = { -bord.x, -bord.y - info->asc };
        for (int i = 0; i < 3; i++) {
            m[i][0] = m1[i][0] * scale.x;
            m[i][1] = m1[i][1] * scale.y;
            m[i][2] = m1[i][0] * offset.x + m1[i][1] * offset.y + m1[i][2];
        }
    } else {
        if (!(flags & FILTER_NONZERO_BORDER))
            return;

        ol_key.type = OUTLINE_BORDER;
        BorderHashKey *k = &ol_key.u.border;
        k->outline = info->outline;

        double bord_x =
            64 * state->border_scale_x * info->border_x / tr->scale.x /
                render_priv->par_scale_x;
        double bord_y =
            64 * state->border_scale_y * info->border_y / tr->scale.y;

        const ASS_Rect *bbox = &info->outline->cbox;
        // Estimate bounding box half size after stroking
        double dx = (bbox->x_max - bbox->x_min) / 2.0 + (bord_x + 64);
        double dy = (bbox->y_max - bbox->y_min) / 2.0 + (bord_y + 64);

        // Matrix after quantize_transform() has
        // input and output origin at bounding box center.
        double mxx = fabs(m[0][0]), mxy = fabs(m[0][1]);
        double myx = fabs(m[1][0]), myy = fabs(m[1][1]);
        double mzx = fabs(m[2][0]), mzy = fabs(m[2][1]);

        double z0 = m[2][2] - mzx * dx - mzy * dy;
        double w = 1 / FFMAX(z0, m[2][2] / MAX_PERSP_SCALE);

        // Notation from quantize_transform().
        // Note that goal here is to estimate acceptable error for stroking, i. e. D(x) and D(y).
        // Matrix coefficients are constants now, so D(m_ij) = 0 for all i, j from {x, y, z}.

        // D(z) <= |m_zx| * D(x) + |m_zy| * D(y),
        // D(x_out) = D((m_xx * x + m_xy * y) / z)
        //  <= (|m_xx| * D(x) + |m_xy| * D(y)) / z0 + x_lim * D(z) / z0^2
        //  <= (|m_xx| / z0 + |m_zx| * x_lim / z0^2) * D(x)
        //   + (|m_xy| / z0 + |m_zy| * x_lim / z0^2) * D(y),
        // D(y_out) = D((m_yx * x + m_yy * y) / z)
        //  <= (|m_yx| * D(x) + |m_yy| * D(y)) / z0 + y_lim * D(z) / z0^2
        //  <= (|m_yx| / z0 + |m_zx| * y_lim / z0^2) * D(x)
        //   + (|m_yy| / z0 + |m_zy| * y_lim / z0^2) * D(y).

        // Quantization steps (pick: ACCURACY = POSITION_PRECISION):
        // STROKER_PRECISION / 2^scale_ord_x ~ D(x) ~ POSITION_PRECISION /
        //   (max(|m_xx|, |m_yx|) / z0 + |m_zx| * max(x_lim, y_lim) / z0^2),
        // STROKER_PRECISION / 2^scale_ord_y ~ D(y) ~ POSITION_PRECISION /
        //   (max(|m_xy|, |m_yy|) / z0 + |m_zy| * max(x_lim, y_lim) / z0^2).

        double x_lim = mxx * dx + mxy * dy;
        double y_lim = myx * dx + myy * dy;
        double rz = FFMAX(x_lim, y_lim) * w;

        w *= STROKER_PRECISION / POSITION_PRECISION;
        frexp(w * (FFMAX(mxx, myx) + mzx * rz), &k->scale_ord_x);
        frexp(w * (FFMAX(mxy, myy) + mzy * rz), &k->scale_ord_y);
        bord_x = ldexp(bord_x, k->scale_ord_x);
        bord_y = ldexp(bord_y, k->scale_ord_y);
        if (!(bord_x < OUTLINE_MAX && bord_y < OUTLINE_MAX))
            return;
        k->border.x = ass_lrint(bord_x / STROKER_PRECISION);
        k->border.y = ass_lrint(bord_y / STROKER_PRECISION);
        if (!k->border.x && !k->border.y) {
            info->bm_o = info->bm;
            return;
        }

        for (int i = 0; i < 3; i++) {
            m[i][0] = ldexp(m2[i][0], -k->scale_ord_x);
            m[i][1] = ldexp(m2[i][1], -k->scale_ord_y);
            m[i][2] = m2[i][2];
        }
    }

    key.outline = ass_cache_get(render_priv->cache.outline_cache, &ol_key, render_priv);
    if (!key.outline || !key.outline->valid ||
            !quantize_transform(m, pos_o, offset, false, &key, NULL, NULL))
        return;

    apply_viewport_clip_key(render_priv, &key, *pos_o, pad_x, pad_y);
    if (key.clip_max.x > key.clip_min.x && state->event_cache_kind == EVENT_CACHE_TRANSLATE)
        state->event_cache_kind = EVENT_CACHE_NONE;
    info->bm_o = ass_cache_get(render_priv->cache.bitmap_cache, &key, state);
    if (!info->bm_o || (!info->bm_o->buffer && info->bm_o->w != -1)) {
        info->bm_o = NULL;
        *pos_o = *pos;
    } else {
        *has_offset = true;
        if (!info->bm)
            *pos = *pos_o;
    }
}

static inline size_t outline_size(const ASS_Outline* outline)
{
    return sizeof(ASS_Vector) * outline->n_points + outline->n_segments;
}

static bool outline_to_bitmap_mt(const BitmapEngine *engine, RasterizerData *rst,
                                 Bitmap *bm, ASS_Outline *o1, ASS_Outline *o2)
{
    if (o1 && !ass_rasterizer_set_outline(rst, o1, false))
        return false;
    if (o2 && !ass_rasterizer_set_outline(rst, o2, !!o1))
        return false;
    if (rst->bbox.x_min > rst->bbox.x_max || rst->bbox.y_min > rst->bbox.y_max)
        return false;

    int32_t x_min = (rst->bbox.x_min -   1) >> 6;
    int32_t y_min = (rst->bbox.y_min -   1) >> 6;
    int32_t x_max = (rst->bbox.x_max + 127) >> 6;
    int32_t y_max = (rst->bbox.y_max + 127) >> 6;
    int32_t w = x_max - x_min;
    int32_t h = y_max - y_min;

    int mask = (1 << engine->tile_order) - 1;
    if (w < 0 || h < 0 || w > INT_MAX - mask || h > INT_MAX - mask)
        return false;

    int32_t tile_w = (w + mask) & ~mask;
    int32_t tile_h = (h + mask) & ~mask;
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

static void build_bitmap_job(const BitmapEngine *engine, RasterizerData *rst,
                             BitmapHashKey *k, Bitmap *bm)
{
    double m[3][3];
    restore_transform(m, k);

    ASS_Outline outline[2] = {{0}};
    if (k->matrix_z.x || k->matrix_z.y) {
        ass_outline_transform_3d(&outline[0], &k->outline->outline[0], m);
        ass_outline_transform_3d(&outline[1], &k->outline->outline[1], m);
    } else {
        ass_outline_transform_2d(&outline[0], &k->outline->outline[0], m);
        ass_outline_transform_2d(&outline[1], &k->outline->outline[1], m);
    }

    bool ok;
    if (k->clip_max.x > k->clip_min.x && k->clip_max.y > k->clip_min.y)
        ok = ass_outline_to_bitmap_clipped_ex(engine, rst, bm,
                                              &outline[0], &outline[1],
                                              k->clip_min.x, k->clip_min.y,
                                              k->clip_max.x, k->clip_max.y);
    else
        ok = outline_to_bitmap_mt(engine, rst, bm, &outline[0], &outline[1]);
    if (!ok)
        memset(bm, 0, sizeof(*bm));
    ass_outline_free(&outline[0]);
    ass_outline_free(&outline[1]);
}

static void run_bitmap(void *data, unsigned index)
{
    FrameBatch *batch = data;
    RasterizerData *rst = &batch->rasterizers[index];
    for (unsigned i = index; i < batch->n_bitmaps; i += batch->n_bitmap_chunks) {
        BitmapJob *job = &batch->bitmaps[i];
        build_bitmap_job(batch->engine, rst, job->key, job->value);
        job->done = true;
    }
}

static void flush_bitmaps(ASS_Renderer *priv)
{
    FrameBatch *batch = priv->batch;
    if (!batch || !batch->n_bitmaps)
        return;

    if (batch->n_bitmaps > 1 && batch->rasterizers_inited == COMPOSITE_WORKERS) {
        batch->n_bitmap_chunks = FFMIN(batch->n_bitmaps, COMPOSITE_WORKERS);
        batch->dispatch(batch->opaque, run_bitmap, batch, batch->n_bitmap_chunks);
    }
    for (unsigned i = 0; i < batch->n_bitmaps; i++) {
        BitmapJob *job = &batch->bitmaps[i];
        if (!job->done)
            build_bitmap_job(batch->engine, &priv->state.rasterizer,
                             job->key, job->value);
        ass_cache_add_size(job->value, bitmap_size(job->value));
    }
    batch->n_bitmaps = batch->n_bitmap_chunks = 0;
}

size_t ass_bitmap_construct(void *key, void *value, void *priv)
{
    RenderContext *state = priv;
    BitmapHashKey *k = key;
    Bitmap *bm = value;
    FrameBatch *batch = state->renderer->batch;
    size_t meta = sizeof(BitmapHashKey) + sizeof(Bitmap) +
                  sizeof(OutlineHashValue) +
                  outline_size(&k->outline->outline[0]) +
                  outline_size(&k->outline->outline[1]);

    if (batch && batch->defer_bitmaps &&
            batch->rasterizers_inited == COMPOSITE_WORKERS &&
            (k->outline->outline[0].n_segments ||
             k->outline->outline[1].n_segments)) {
        if (batch->n_bitmaps == BITMAP_BATCH_CAPACITY)
            flush_bitmaps(state->renderer);
        memset(bm, 0, sizeof(*bm));
        bm->w = -1;
        batch->bitmaps[batch->n_bitmaps++] = (BitmapJob) { k, bm, false };
        return meta;
    }

    build_bitmap_job(&state->renderer->engine, &state->rasterizer, k, bm);
    return meta + bitmap_size(bm);
}

static void measure_text_on_eol(RenderContext *state, double scale, int cur_line,
                                int max_asc, int max_desc,
                                double max_border_x, double max_border_y)
{
    TextInfo *text_info = &state->text_info;
    text_info->lines[cur_line].asc  = scale * max_asc;
    text_info->lines[cur_line].desc = scale * max_desc;
    text_info->height += scale * max_asc + scale * max_desc;
    // For *VSFilter compatibility do biased rounding on max_border*
    // https://github.com/Cyberbeing/xy-VSFilter/blob/xy_sub_filter_rc4@%7B2020-05-17%7D/src/subtitles/RTS.cpp#L1465
    text_info->border_bottom = (int) (state->border_scale_y * max_border_y + 0.5);
    if (cur_line == 0)
        text_info->border_top = text_info->border_bottom;
    // VSFilter takes max \bordx into account for collision, even if far from edge
    text_info->border_x = FFMAX(text_info->border_x,
            (int) (state->border_scale_x * max_border_x + 0.5));
}


/**
 * This function goes through text_info and calculates text parameters.
 * The following text_info fields are filled:
 *   height
 *   border_top
 *   border_bottom
 *   border_x
 *   lines[].asc
 *   lines[].desc
 */
static void measure_text(RenderContext *state)
{
    ASS_Renderer *render_priv = state->renderer;
    TextInfo *text_info = &state->text_info;
    text_info->height = 0;
    text_info->border_x = 0;

    int cur_line = 0;
    double scale = 0.5 / 64;
    int max_asc = 0, max_desc = 0;
    double max_border_y = 0, max_border_x = 0;
    bool empty_trimmed_line = true;
    for (int i = 0; i < text_info->length; i++) {
        if (text_info->glyphs[i].linebreak) {
            measure_text_on_eol(state, scale, cur_line,
                    max_asc, max_desc, max_border_x, max_border_y);
            empty_trimmed_line = true;
            max_asc = max_desc = 0;
            max_border_y = max_border_x = 0;
            scale = 0.5 / 64;
            cur_line++;
        }
        GlyphInfo *cur = text_info->glyphs + i;
        // VSFilter ignores metrics of line-leading/trailing (trimmed)
        // whitespace, except when the line becomes empty after trimming
        if (empty_trimmed_line && !cur->is_trimmed_whitespace) {
            empty_trimmed_line = false;
            // Forget metrics of line-leading whitespace
            max_asc = max_desc = 0;
            max_border_y = max_border_x = 0;
        } else if (!empty_trimmed_line && cur->is_trimmed_whitespace) {
            // Ignore metrics of line-trailing whitespace
            continue;
        }
        max_asc  = FFMAX(max_asc,  cur->asc);
        max_desc = FFMAX(max_desc, cur->desc);
        max_border_y = FFMAX(max_border_y, cur->border_y);
        max_border_x = FFMAX(max_border_x, cur->border_x);
        if (cur->symbol != '\n')
            scale = 1.0 / 64;
    }
    assert(cur_line == text_info->n_lines - 1);
    measure_text_on_eol(state, scale, cur_line,
            max_asc, max_desc, max_border_x, max_border_y);
    text_info->height += cur_line * render_priv->settings.line_spacing;
}

/**
 * Mark extra whitespace for later removal.
 */
#define IS_WHITESPACE(x) ((x->symbol == ' ' || x->symbol == '\n') \
                          && !x->linebreak)
static void trim_whitespace(RenderContext *state)
{
    int i, j;
    GlyphInfo *cur;
    TextInfo *ti = &state->text_info;

    if (!ti->length)
      return;

    // Mark trailing spaces
    i = ti->length - 1;
    cur = ti->glyphs + i;
    while (i && IS_WHITESPACE(cur)) {
        cur->skip = true;
        cur->is_trimmed_whitespace = true;
        cur = ti->glyphs + --i;
    }

    // Mark leading whitespace
    i = 0;
    cur = ti->glyphs;
    while (i < ti->length && IS_WHITESPACE(cur)) {
        cur->skip = true;
        cur->is_trimmed_whitespace = true;
        cur = ti->glyphs + ++i;
    }
    if (i < ti->length)
        cur->starts_new_run = true;

    // Mark all extraneous whitespace inbetween
    // XXX: should this really start at 0 again?
    for (i = 0; i < ti->length; ++i) {
        cur = ti->glyphs + i;
        if (cur->linebreak) {
            // Mark whitespace before
            j = i - 1;
            cur = ti->glyphs + j;
            // Use > instead of >= to avoid UB from moving the pointer outside valid range.
            // White space at j == 0 was already trimmed in the "leading" loop before anyway.
            while (j > 0 && IS_WHITESPACE(cur)) {
                cur->skip = true;
                cur->is_trimmed_whitespace = true;
                cur = ti->glyphs + --j;
            }

            // A break itself can contain a whitespace, too
            cur = ti->glyphs + i;
            if (cur->symbol == ' ' || cur->symbol == '\n') {
                cur->skip = true;
                cur->is_trimmed_whitespace = true;
                // Mark whitespace after
                j = i + 1;
                cur = ti->glyphs + j;
                while (j < ti->length && IS_WHITESPACE(cur)) {
                    cur->skip = true;
                    cur->is_trimmed_whitespace = true;
                    cur = ti->glyphs + ++j;
                }
                i = j - 1;
            }
            if (cur < ti->glyphs + ti->length)
                cur->starts_new_run = true;
        }
    }
}
#undef IS_WHITESPACE

#ifdef CONFIG_UNIBREAK
    #define ALLOWBREAK(glyph, index) (unibrks ? unibrks[index] == LINEBREAK_ALLOWBREAK : glyph == ' ')
    #define FORCEBREAK(glyph, index) (unibrks ? unibrks[index] == LINEBREAK_MUSTBREAK  : glyph == '\n')
#else
    #define ALLOWBREAK(glyph, index) (glyph == ' ')
    #define FORCEBREAK(glyph, index) (glyph == '\n')
#endif

/*
 * Starts a new line on the first breakable character after overflow
 */
static void
wrap_lines_naive(RenderContext *state, double max_text_width, char *unibrks)
{
    ASS_Renderer *render_priv = state->renderer;
    TextInfo *text_info = &state->text_info;
    GlyphInfo *s1  = text_info->glyphs; // current line start
    int last_breakable = -1;
    int break_type = 0;

    text_info->n_lines = 1;
    for (int i = 0; i < text_info->length; ++i) {
        GlyphInfo *cur = text_info->glyphs + i;
        int break_at = -1;
        double s_offset = d6_to_double(s1->bbox.x_min) + d6_to_double(s1->pos.x);
        double len = d6_to_double(cur->bbox.x_max) + d6_to_double(cur->pos.x) - s_offset;

        if (FORCEBREAK(cur->symbol, i)) {
            break_type = 2;
            break_at = i;
            ass_msg(render_priv->library, MSGL_DBG2,
                    "forced line break at %d", break_at);
        } else if (len >= max_text_width &&
                   cur->symbol != ' ' /* get trimmed */ &&
                   (state->wrap_style != 2)) {
            break_type = 1;
            break_at = last_breakable;
            if (break_at >= 0)
                ass_msg(render_priv->library, MSGL_DBG2, "line break at %d",
                        break_at);
        }
        if (ALLOWBREAK(cur->symbol, i)) {
            last_breakable = i;
        }

        if (break_at != -1 && break_at + 1 < text_info->length) {
            // need to use one more line
            if (text_info->n_lines >= text_info->max_lines) {
                // Try to raise the maximum number of lines
                bool success = false;
                if (text_info->max_lines <= INT_MAX / 2) {
                    success = ASS_REALLOC_ARRAY(text_info->lines, 2 * text_info->max_lines);
                    if (success)
                        text_info->max_lines *= 2;
                }
                // If realloc fails it's screwed and due to error-info not propagating (FIXME),
                // the best we can do is to avoid UB by discarding the previous break
                if (!success) {
                    s1->linebreak = 0;
                    text_info->n_lines--;
                }
            }

            // marking break_at+1 as start of a new line
            int lead = break_at + 1; // the first symbol of the new line
            text_info->glyphs[lead].linebreak = break_type;
            last_breakable = -1;
            s1 = text_info->glyphs + lead;
            text_info->n_lines++;
        }
    }
}

/*
 * Rewind from a linestart position back to the first non-whitespace (0x20)
 * character. Trailing ASCII whitespace gets trimmed in rendering.
 * Assumes both arguments are part of the same array.
 * start2 is never dereferenced.
 */
static inline GlyphInfo *rewind_trailing_spaces(GlyphInfo *start1, GlyphInfo* start2)
{
    GlyphInfo *g = start2;
    do {
        --g;
    } while ((g > start1) && (g->symbol == ' '));
    return g;
}

/*
 * Shift soft linebreaks to balance out line lengths
 * Does not change the linebreak count
 * FIXME: implement style 0 and 3 correctly
 */
static void
wrap_lines_rebalance(RenderContext *state, double max_text_width, char *unibrks)
{
    TextInfo *text_info = &state->text_info;
    if (state->wrap_style == 1 || text_info->n_lines <= 1) {
        assert(text_info->n_lines >= 1);
        return;
    }

    int n = text_info->n_lines;
    int stack_starts[128];
    int *starts = (n + 1 <= 128) ? stack_starts
                  : malloc((size_t) (n + 1) * sizeof(int));
    if (!starts)
        return;

    int k = 0;
    starts[k++] = 0;
    for (int i = 1; i < text_info->length && k < n; ++i) {
        if (text_info->glyphs[i].linebreak)
            starts[k++] = i;
    }
    starts[k] = text_info->length;
    int n_breaks = k;

#define DIFF(x,y) (((x) < (y)) ? (y - x) : (x - y))
    GlyphInfo *glyphs = text_info->glyphs;
    int exit = 0;
    while (!exit) {
        exit = 1;
        for (int b = 1; b < n_breaks; ++b) {
            GlyphInfo *s1 = glyphs + starts[b - 1];
            GlyphInfo *s2 = glyphs + starts[b];
            GlyphInfo *s3 = glyphs + starts[b + 1];
            if (s2->linebreak == 1) {       // have at least 2 lines, and linebreak is 'soft'
                double l1, l2, l1_new, l2_new;

                // Find last word of line and trim surrounding whitespace before measuring
                // (whitespace ' ' will also get trimmed in rendering)
                GlyphInfo *w = rewind_trailing_spaces(s1, s2);
                GlyphInfo *e1_old = w;
                while ((w > s1) && (!ALLOWBREAK(w->symbol, w - glyphs))) {
                    --w;
                }
                GlyphInfo *e1 = w;
                while ((e1 > s1) && (e1->symbol == ' ')) {
                    --e1;
                }
                if (w->symbol == ' ')
                    ++w;
                if (w == s1)
                    continue; // Merging linebreaks is never beneficial

                GlyphInfo *e2 = rewind_trailing_spaces(s2, s3);

                l1 = d6_to_double(e1_old->bbox.x_max) + d6_to_double(e1_old->pos.x) -
                     d6_to_double(s1->bbox.x_min) - d6_to_double(s1->pos.x);
                l2 = d6_to_double(e2->bbox.x_max) + d6_to_double(e2->pos.x) -
                     d6_to_double(s2->bbox.x_min) - d6_to_double(s2->pos.x);
                l1_new = d6_to_double(e1->bbox.x_max) + d6_to_double(e1->pos.x) -
                         d6_to_double(s1->bbox.x_min) - d6_to_double(s1->pos.x);
                l2_new = d6_to_double(e2->bbox.x_max) + d6_to_double(e2->pos.x) -
                         d6_to_double(w->bbox.x_min) - d6_to_double(w->pos.x);

                if (DIFF(l1_new, l2_new) < DIFF(l1, l2)) {
                    w->linebreak = 1;
                    s2->linebreak = 0;
                    starts[b] = (int) (w - glyphs);
                    exit = 0;
                }
            }
        }
    }
    if (starts != stack_starts)
        free(starts);
    assert(text_info->n_lines >= 1);
#undef DIFF
}

#undef ALLOWBREAK
#undef FORCEBREAK

/**
 * \brief rearrange text between lines
 * \param max_text_width maximal text line width in pixels
 * The algo is similar to the one in libvo/sub.c:
 * 1. Place text, wrapping it when current line is full
 * 2. Try moving words from the end of a line to the beginning of the next one while it reduces
 * the difference in lengths between this two lines.
 * The result may not be optimal, but usually is good enough.
 *
 * FIXME: implement style 0 and 3 correctly
 */
static void
wrap_lines_smart(RenderContext *state, double max_text_width)
{
    char *unibrks = NULL;

#ifdef CONFIG_UNIBREAK
    ASS_Renderer *render_priv = state->renderer;
    TextInfo *text_info = &state->text_info;
    if (render_priv->track->parser_priv->feature_flags & FEATURE_MASK(ASS_FEATURE_WRAP_UNICODE)) {
        unibrks = text_info->breaks;
        set_linebreaks_utf32(
            text_info->event_text, text_info->length,
            render_priv->track->Language, unibrks);
#if UNIBREAK_VERSION < 0x0500UL
        // Prior to 5.0 libunibreaks always ended text with LINE_BREAKMUSTBREAK, matching
        // Unicode spec, but messing with our text-overflow detection.
        // Thus reevaluate the last char in a different context.
        // (Later versions set either MUSTBREAK or the newly added INDETERMINATE)
        unibrks[text_info->length - 1] = is_line_breakable(
            text_info->event_text[text_info->length - 1],
            ' ',
            render_priv->track->Language
        );
#endif
    }
#endif

    wrap_lines_naive(state, max_text_width, unibrks);
    wrap_lines_rebalance(state, max_text_width, unibrks);

    trim_whitespace(state);
    measure_text(state);
}

/**
 * \brief Calculate base point for positioning and rotation
 * \param bbox text bbox
 * \param alignment alignment
 * \param bx, by out: base point coordinates
 */
static void get_base_point(ASS_DRect *bbox, int alignment, double *bx, double *by)
{
    const int halign = alignment & 3;
    const int valign = alignment & 12;
    if (bx)
        switch (halign) {
        case HALIGN_LEFT:
            *bx = bbox->x_min;
            break;
        case HALIGN_CENTER:
            *bx = (bbox->x_max + bbox->x_min) / 2.0;
            break;
        case HALIGN_RIGHT:
            *bx = bbox->x_max;
            break;
        }
    if (by)
        switch (valign) {
        case VALIGN_TOP:
            *by = bbox->y_min;
            break;
        case VALIGN_CENTER:
            *by = (bbox->y_max + bbox->y_min) / 2.0;
            break;
        case VALIGN_SUB:
            *by = bbox->y_max;
            break;
        }
}

/**
 * \brief Adjust the glyph's font size and scale factors to ensure smooth
 *  scaling and handle pathological font sizes. The main problem here is
 *  freetype's grid fitting, which destroys animations by font size, or will
 *  result in incorrect final text size if font sizes are very small and
 *  scale factors very large. See Google Code issue #46.
 * \param priv guess what
 * \param glyph the glyph to be modified
 */
static void
fix_glyph_scaling(ASS_Renderer *priv, GlyphInfo *glyph)
{
    double ft_size;
    if (priv->settings.hinting == ASS_HINTING_NONE) {
        // arbitrary, not too small to prevent grid fitting rounding effects
        // XXX: this is a rather crude hack
        ft_size = 256.0;
    } else {
        // If hinting is enabled, we want to pass the real font size
        // to freetype. Normalize scale_y to 1.0.
        ft_size = glyph->scale_y * glyph->font_size;
    }

    if (!ft_size || !glyph->font_size)
        return;

    double mul = glyph->font_size / ft_size;
    glyph->scale_fix = 1 / mul;
    glyph->scale_x *= mul;
    glyph->scale_y *= mul;
    glyph->font_size = ft_size;
}

// Initial run splitting based purely on the characters' styles
static void split_style_runs(RenderContext *state)
{
    TextInfo *text_info = &state->text_info;
    Effect last_effect_type = text_info->glyphs[0].effect_type;
    text_info->glyphs[0].starts_new_run = true;
    for (int i = 1; i < text_info->length; i++) {
        GlyphInfo *info = text_info->glyphs + i;
        GlyphInfo *last = text_info->glyphs + (i - 1);
        Effect effect_type = info->effect_type;
        bool non_color_split =
            info->effect_timing ||  // but ignore effect_skip_timing
            (effect_type != EF_NONE && effect_type != last_effect_type) ||
            info->drawing_text.str ||
            last->drawing_text.str ||
            !ass_string_equal(last->font->desc.family, info->font->desc.family) ||
            last->font->desc.vertical != info->font->desc.vertical ||
            last->font_size != info->font_size ||
            last->be != info->be ||
            last->blur != info->blur ||
            last->shadow_x != info->shadow_x ||
            last->shadow_y != info->shadow_y ||
            last->frx != info->frx ||
            last->fry != info->fry ||
            last->frz != info->frz ||
            last->fax != info->fax ||
            last->fay != info->fay ||
            last->scale_x != info->scale_x ||
            last->scale_y != info->scale_y ||
            last->border_style != info->border_style ||
            last->border_x != info->border_x ||
            last->border_y != info->border_y ||
            last->hspacing != info->hspacing ||
            last->italic != info->italic ||
            last->bold != info->bold ||
            ((last->flags ^ info->flags) & ~DECO_ROTATE);
        bool color_split =
            last->c[0] != info->c[0] ||
            last->c[1] != info->c[1] ||
            last->c[2] != info->c[2] ||
            last->c[3] != info->c[3];
        info->starts_new_run = non_color_split || color_split;
        info->color_only_split = !non_color_split && color_split;
        if (effect_type != EF_NONE)
            last_effect_type = effect_type;
    }
}

// Parse event text.
// Fill render_priv->text_info.
static bool parse_events(RenderContext *state, ASS_Event *event)
{
    TextInfo *text_info = &state->text_info;
    ASS_Renderer *render_priv = state->renderer;

    char *p = event->Text, *q;
    state->grapheme_pending_len = 0;
    state->grapheme_pending_pos = 0;

    // Event parsing.
    while (true) {
        ASS_StringView drawing_text = {NULL, 0};

        // get next char, executing style override
        // this affects render_context
        unsigned code = 0;
        while (*p || state->grapheme_pending_pos < state->grapheme_pending_len) {
            if (state->grapheme_pending_pos < state->grapheme_pending_len) {
                code = ass_get_next_char(state, &p);
                break;
            } else if ((*p == '{') && (q = strchr(p, '}'))) {
                p = ass_parse_tags(state, p, q);
                assert(*p == '}');
                p++;
            } else if (state->drawing_scale) {
                q = p;
                if (*p == '{')
                    q++;
                while ((*q != '{') && (*q != 0))
                    q++;
                drawing_text.str = p;
                drawing_text.len = q - p;
                code = 0xfffc; // object replacement character
                p = q;
                break;
            } else {
                code = ass_get_next_char(state, &p);
                break;
            }
        }

        if (code == 0)
            break;

        // face could have been changed in get_next_char
        if (!state->font && !drawing_text.str)
            goto fail;

        if (text_info->length >= text_info->max_glyphs) {
            // Raise maximum number of glyphs
            int new_max = 2 * FFMIN(FFMAX(text_info->max_glyphs, text_info->length / 2 + 1),
                                    INT_MAX / 2);
            if (text_info->length >= new_max)
                goto fail;
            if (!ASS_REALLOC_ARRAY(text_info->glyphs, new_max) ||
                    !ASS_REALLOC_ARRAY(text_info->event_text, new_max) ||
                    !ASS_REALLOC_ARRAY(text_info->breaks, new_max))
                goto fail;
            text_info->max_glyphs = new_max;
        }

        GlyphInfo *info = &text_info->glyphs[text_info->length];

        // Clear current GlyphInfo
        memset(info, 0, sizeof(GlyphInfo));

        // Parse drawing
        if (drawing_text.str) {
            info->drawing_text = drawing_text;
            info->drawing_scale = state->drawing_scale;
            info->drawing_pbo = state->pbo;
        }

        // Fill glyph information
        info->symbol = code;
        info->font = state->font;
        for (int i = 0; i < 4; i++)
            info->c[i] = state->c[i];

        info->effect_type = state->effect_type;
        info->effect_timing = state->effect_timing;
        info->effect_skip_timing = state->effect_skip_timing;
        info->reset_effect = state->reset_effect;
        // VSFilter compatibility: font glyphs use PlayResY scaling in both dimensions
        info->font_size =
            fabs(state->font_size * state->screen_scale_y);
        info->be = state->be;
        info->blur = state->blur;
        info->shadow_x = state->shadow_x;
        info->shadow_y = state->shadow_y;
        info->scale_x = state->scale_x;
        info->scale_y = state->scale_y;
        info->border_style = state->border_style;
        info->border_x = state->border_x;
        info->border_y = state->border_y;
        info->hspacing = state->hspacing;
        info->bold = state->bold;
        info->italic = state->italic;
        info->flags = state->flags;
        if (info->font && info->font->desc.vertical && code >= VERTICAL_LOWER_BOUND)
            info->flags |= DECO_ROTATE;
        info->frx = state->frx;
        info->fry = state->fry;
        info->frz = state->frz;
        info->fax = state->fax;
        info->fay = state->fay;
        info->fade = state->fade;
        if (state->event_cache_kind == EVENT_CACHE_COLOR_T) {
            info->color_ops_count = state->n_color_ops;
            if (state->n_color_ops > 0) {
                if (!state->color_ops_dirty) {
                    info->color_ops_start = state->last_color_ops_start;
                } else {
                    int need = state->event_color_ops_len + state->n_color_ops;
                    if (need > state->event_color_ops_cap) {
                        int ncap = FFMAX(64, state->event_color_ops_cap * 2);
                        while (ncap < need)
                            ncap *= 2;
                        ColorAnimOp *tmp = ass_realloc_array(
                            state->event_color_ops, ncap, sizeof(*tmp));
                        if (tmp) {
                            state->event_color_ops = tmp;
                            state->event_color_ops_cap = ncap;
                        } else {
                            state->event_cache_kind = EVENT_CACHE_NONE;
                        }
                    }
                    if (state->event_cache_kind == EVENT_CACHE_COLOR_T) {
                        state->last_color_ops_start = state->event_color_ops_len;
                        info->color_ops_start = state->event_color_ops_len;
                        memcpy(state->event_color_ops + state->event_color_ops_len,
                               state->color_ops,
                               (size_t) state->n_color_ops * sizeof(ColorAnimOp));
                        state->event_color_ops_len += state->n_color_ops;
                        state->color_ops_dirty = false;
                    }
                }
            }
        }

        info->hspacing_scaled = 0;
        info->scale_fix = 1;

        if (!drawing_text.str) {
            info->hspacing_scaled = double_to_d6(info->hspacing *
                    state->screen_scale_x / render_priv->par_scale_x *
                    info->scale_x);
            fix_glyph_scaling(render_priv, info);
        }

        text_info->length++;

        state->effect_type = EF_NONE;
        state->effect_timing = 0;
        state->effect_skip_timing = 0;
        state->reset_effect = false;
    }

    return true;

fail:
    free_render_context(state);
    return false;
}

// Process render_priv->text_info and load glyph outlines.
static void retrieve_glyphs(RenderContext *state)
{
    GlyphInfo *glyphs = state->text_info.glyphs;
    int i;

    for (i = 0; i < state->text_info.length; i++) {
        GlyphInfo *info = glyphs + i;
        do {
            get_outline_glyph(state, info);
            info = info->next;
        } while (info);
        info = glyphs + i;

        // Add additional space after italic to non-italic style changes
        if (i && glyphs[i - 1].italic && !info->italic) {
            int back = i - 1;
            GlyphInfo *og = &glyphs[back];
            while (back && og->bbox.x_max - og->bbox.x_min == 0
                    && og->italic)
                og = &glyphs[--back];
            if (og->bbox.x_max > og->cluster_advance.x)
                og->cluster_advance.x = og->bbox.x_max;
        }

        // add horizontal letter spacing
        info->cluster_advance.x += (uint32_t) info->hspacing_scaled;
    }
}

// Preliminary layout (for line wrapping)
static void preliminary_layout(RenderContext *state)
{
    ASS_Vector pen = { 0, 0 };
    for (int i = 0; i < state->text_info.length; i++) {
        GlyphInfo *info = state->text_info.glyphs + i;
        ASS_Vector cluster_pen = pen;
        do {
            info->pos.x = cluster_pen.x;
            info->pos.y = cluster_pen.y;

            cluster_pen.x += (uint32_t) info->advance.x;
            cluster_pen.y += (uint32_t) info->advance.y;

            info = info->next;
        } while (info);
        info = state->text_info.glyphs + i;
        pen.x += (uint32_t) info->cluster_advance.x;
        pen.y += (uint32_t) info->cluster_advance.y;
    }
}

// Reorder text into visual order
static void reorder_text(RenderContext *state)
{
    ASS_Renderer *render_priv = state->renderer;
    TextInfo *text_info = &state->text_info;
    FriBidiStrIndex *cmap = ass_shaper_reorder(state->shaper, text_info);
    if (!cmap) {
        ass_msg(render_priv->library, MSGL_ERR, "Failed to reorder text");
        ass_shaper_cleanup(state->shaper, text_info);
        free_render_context(state);
        return;
    }

    // Reposition according to the map
    ASS_Vector pen = { 0, 0 };
    int lineno = 1;
    for (int i = 0; i < text_info->length; i++) {
        GlyphInfo *info = text_info->glyphs + cmap[i];
        if (text_info->glyphs[i].linebreak) {
            pen.x = 0;
            pen.y += (uint32_t) double_to_d6(text_info->lines[lineno-1].desc);
            pen.y += (uint32_t) double_to_d6(text_info->lines[lineno].asc);
            pen.y += (uint32_t) double_to_d6(render_priv->settings.line_spacing);
            lineno++;
        }
        if (info->skip)
            continue;
        ASS_Vector cluster_pen = pen;
        pen.x += (uint32_t) info->cluster_advance.x;
        pen.y += (uint32_t) info->cluster_advance.y;
        while (info) {
            info->pos.x = info->offset.x + (uint32_t) cluster_pen.x;
            info->pos.y = info->offset.y + (uint32_t) cluster_pen.y;
            cluster_pen.x += (uint32_t) info->advance.x;
            cluster_pen.y += (uint32_t) info->advance.y;
            info = info->next;
        }
    }
}

static void apply_baseline_shear(RenderContext *state)
{
    ASS_Renderer *render_priv = state->renderer;
    TextInfo *text_info = &state->text_info;
    FriBidiStrIndex *cmap = ass_shaper_get_reorder_map(state->shaper);
    int32_t shear = 0;
    bool whole_text_layout =
        render_priv->track->parser_priv->feature_flags &
        FEATURE_MASK(ASS_FEATURE_WHOLE_TEXT_LAYOUT);
    for (int i = 0; i < text_info->length; i++) {
        GlyphInfo *info = text_info->glyphs + cmap[i];
        if (text_info->glyphs[i].linebreak ||
            (!whole_text_layout && text_info->glyphs[i].starts_new_run))
            shear = 0;
        if (!info->scale_x || !info->scale_y)
            info->skip = true;
        if (info->skip)
            continue;
        double fay = info->fay / info->scale_x * info->scale_y;
        for (GlyphInfo *cur = info; cur; cur = cur->next) {
            cur->pos.y = dtoi32(cur->pos.y + (shear + fay * cur->offset.x));
            shear = dtoi32(shear + fay * cur->advance.x);
        }
    }
}

static void align_lines(RenderContext *state, double max_text_width)
{
    TextInfo *text_info = &state->text_info;
    GlyphInfo *glyphs = text_info->glyphs;
    int i, j;
    double width = 0;
    int last_break = -1;
    int halign = state->alignment & 3;
    int justify = state->justify;
    double max_width = 0;

    if (state->evt_type & EVENT_HSCROLL) {
        justify = halign;
        halign = HALIGN_LEFT;
    }

    for (i = 0; i <= text_info->length; ++i) {   // (text_info->length + 1) is the end of the last line
        if ((i == text_info->length) || glyphs[i].linebreak) {
            max_width = FFMAX(max_width,width);
            width = 0;
        }
        if (i < text_info->length && !glyphs[i].skip &&
                glyphs[i].symbol != '\n' && glyphs[i].symbol != 0) {
            width += d6_to_double(glyphs[i].cluster_advance.x);
        }
    }
    for (i = 0; i <= text_info->length; ++i) {   // (text_info->length + 1) is the end of the last line
        if ((i == text_info->length) || glyphs[i].linebreak) {
            double shift = 0;
            if (halign == HALIGN_LEFT) {    // left aligned, no action
                if (justify == ASS_JUSTIFY_RIGHT) {
                    shift = max_width - width;
                } else if (justify == ASS_JUSTIFY_CENTER) {
                    shift = (max_width - width) / 2.0;
                } else {
                    shift = 0;
                }
            } else if (halign == HALIGN_RIGHT) {    // right aligned
                if (justify == ASS_JUSTIFY_LEFT) {
                    shift = max_text_width - max_width;
                } else if (justify == ASS_JUSTIFY_CENTER) {
                    shift = max_text_width - max_width + (max_width - width) / 2.0;
                } else {
                    shift = max_text_width - width;
                }
            } else if (halign == HALIGN_CENTER) {   // centered
                if (justify == ASS_JUSTIFY_LEFT) {
                    shift = (max_text_width - max_width) / 2.0;
                } else if (justify == ASS_JUSTIFY_RIGHT) {
                    shift = (max_text_width - max_width) / 2.0 + max_width - width;
                } else {
                    shift = (max_text_width - width) / 2.0;
                }
            }
            for (j = last_break + 1; j < i; ++j) {
                GlyphInfo *info = glyphs + j;
                while (info) {
                    info->pos.x += (uint32_t) double_to_d6(shift);
                    info = info->next;
                }
            }
            last_break = i - 1;
            width = 0;
        }
        if (i < text_info->length && !glyphs[i].skip &&
                glyphs[i].symbol != '\n' && glyphs[i].symbol != 0) {
            width += d6_to_double(glyphs[i].cluster_advance.x);
        }
    }
}

static void calculate_rotation_params(RenderContext *state, ASS_DRect *bbox,
                                      double device_x, double device_y)
{
    ASS_Renderer *render_priv = state->renderer;
    ASS_DVector center;
    if (state->have_origin) {
        center.x = x2scr_pos(render_priv, state->org_x);
        center.y = y2scr_pos(render_priv, state->org_y);
    } else {
        double bx = 0., by = 0.;
        get_base_point(bbox, state->alignment, &bx, &by);
        center.x = device_x + bx;
        center.y = device_y + by;
    }

    TextInfo *text_info = &state->text_info;
    for (int i = 0; i < text_info->length; i++) {
        GlyphInfo *info = text_info->glyphs + i;
        while (info) {
            info->shift.x = (uint32_t) info->pos.x + double_to_d6(device_x - center.x +
                    info->shadow_x * state->border_scale_x /
                    render_priv->par_scale_x);
            info->shift.y = (uint32_t) info->pos.y + double_to_d6(device_y - center.y +
                    info->shadow_y * state->border_scale_y);
            info = info->next;
        }
    }
}


static int quantize_blur(double radius, int32_t *shadow_mask)
{
    // Gaussian filter kernel (1D):
    // G(x, r2) = exp(-x^2 / (2 * r2)) / sqrt(2 * pi * r2),
    // position unit is 1/64th of pixel, r = 64 * radius, r2 = r^2.

    // Difference between kernels with different but near r2:
    // G(x, r2 + dr2) - G(x, r2) ~= dr2 * G(x, r2) * (x^2 - r2) / (2 * r2^2).
    // Maximal possible error relative to full pixel value is half of
    // integral (from -inf to +inf) of absolute value of that difference.
    // E_max ~= dr2 / 2 * integral(G(x, r2) * |x^2 - r2| / (2 * r2^2), x)
    //  = dr2 / (4 * r2) * integral(G(y, 1) * |y^2 - 1|, y)
    //  = dr2 / (4 * r2) * 4 / sqrt(2 * pi * e)
    //  ~ dr2 / (4 * r2) ~= dr / (2 * r).
    // E_max ~ BLUR_PRECISION / 2 as we have 2 dimensions.

    // To get discretized blur radius solve the following
    // differential equation (n--quantization index):
    // dr(n) / dn = BLUR_PRECISION * r + POSITION_PRECISION, r(0) = 0,
    // r(n) = (exp(BLUR_PRECISION * n) - 1) * POSITION_PRECISION / BLUR_PRECISION,
    // n = log(1 + r * BLUR_PRECISION / POSITION_PRECISION) / BLUR_PRECISION.

    // To get shadow offset quantization estimate difference of
    // G(x + dx, r2) - G(x, r2) ~= dx * G(x, r2) * (-x / r2).
    // E_max ~= dx / 2 * integral(G(x, r2) * |x| / r2, x)
    //  = dx / sqrt(2 * pi * r2) ~ dx / (2 * r).
    // 2^ord ~ dx ~ BLUR_PRECISION * r + POSITION_PRECISION.

    const double scale = 64 * BLUR_PRECISION / POSITION_PRECISION;
    radius *= scale;

    int ord;
    // ord = floor(log2(BLUR_PRECISION * r + POSITION_PRECISION))
    //     = floor(log2(64 * radius * BLUR_PRECISION + POSITION_PRECISION))
    //     = floor(log2((radius * scale + 1) * POSITION_PRECISION)),
    // floor(log2(x)) = frexp(x) - 1 = frexp(x / 2).
    frexp((1 + radius) * (POSITION_PRECISION / 2), &ord);
    *shadow_mask = ((uint32_t) 1 << ord) - 1;
    return ass_lrint(log1p(radius) / BLUR_PRECISION);
}

static double restore_blur(int qblur)
{
    const double scale = 64 * BLUR_PRECISION / POSITION_PRECISION;
    double sigma = expm1(BLUR_PRECISION * qblur) / scale;
    return sigma * sigma;
}

static inline void rectangle_combine(ASS_Rect *rect, const Bitmap *bm, ASS_Vector pos)
{
    pos.x += bm->left;
    pos.y += bm->top;
    rectangle_update(rect, pos.x, pos.y, pos.x + bm->w, pos.y + bm->h);
}

// A longer event can move or change its clip. Then it is faster to keep the whole
// text in the cache than to leave out glyphs.
#define DROP_MAX_DURATION 200

/**
 * \brief Find the events that only differ in clip and color from one before them
 * A gradient has many of them. They share the whole blurred text, which is
 * faster than to blur a part of it for each.
 */
static void mark_repeated_text(ASS_Renderer *priv, const int *eids, int n)
{
    uint32_t last[8] = {0};
    for (int i = 0; i < n; i++) {
        ASS_Event *event = priv->track->events + eids[i];
        priv->eimg[i].repeated_text = false;
        uint32_t hash = 0;
        if (event->Duration < DROP_MAX_DURATION) {
            hash = 1;
            for (const char *p = event->Text; p && *p; p++) {
                // colors are between two &
                const char *end = *p == '&' ? strchr(p + 1, '&') :
                    *p == '\\' && !strncmp(p, "\\clip(", 6) ? strchr(p, ')') : NULL;
                if (end)
                    p = end;
                hash = hash * 33 + (unsigned char) *p;
            }
            hash |= 1;
            for (int j = 1; j <= FFMIN(i, 8); j++)
                if (last[(i - j) & 7] == hash)
                    priv->eimg[i - j].repeated_text = priv->eimg[i].repeated_text = true;
        }
        last[i & 7] = hash;
    }
}

/**
 * \brief Get the box that the clips of a short event leave visible
 * \return false if the whole text has to be rendered
 */
static bool get_visible_box(RenderContext *state, bool repeated_text, ASS_Rect *box)
{
    // Cached images of other kinds can be used with another position
    if (state->event->Duration >= DROP_MAX_DURATION || repeated_text || state->clip_mode ||
            (state->event_cache_kind != EVENT_CACHE_NONE &&
             state->event_cache_kind != EVENT_CACHE_STATIC))
        return false;

    *box = (ASS_Rect) { state->clip_x0, state->clip_y0, state->clip_x1, state->clip_y1 };
    BitmapHashKey key;
    ASS_Vector pos;
    if (!state->clip_drawing_mode && vector_clip_key(state, &key, &pos)) {
        double tm[3][3];
        int64_t x0, y0, x1, y1;
        restore_transform(tm, &key);
        const ASS_Rect *cb = &key.outline->cbox;
        if (cb->x_min <= cb->x_max && cb->y_min <= cb->y_max &&
                vector_clip_bounds(&key, tm, pos, &x0, &y0, &x1, &y1)) {
            box->x_min = FFMAX(box->x_min, x0);
            box->y_min = FFMAX(box->y_min, y0);
            box->x_max = FFMIN(box->x_max, x1);
            box->y_max = FFMIN(box->y_max, y1);
        }
    }
    return true;
}

/**
 * \brief Leave out the glyphs that are completely outside of the visible box
 */
static void drop_hidden_glyphs(CompositeHashKey *key, const ASS_Rect *box)
{
    FilterDesc *filter = &key->filter;
    double r2 = FFMAX(restore_blur(filter->blur_x), restore_blur(filter->blur_y));
    // A larger blur depends on more bits of the corner, an opaque box has 2 corners
    if (r2 > 136 || filter->flags & FILTER_BORDER_STYLE_3)
        return;

    // The blur filter reaches less than this, also when it is downscaled
    int margin = 8.2 * sqrt(r2) + 12 + filter->be +
        FFMAX(abs(filter->shadow.x), abs(filter->shadow.y)) / 64;
    bool border = filter->flags & FILTER_NONZERO_BORDER;
    ASS_Rect all;
    rectangle_reset(&all);
    size_t count = 0;
    for (size_t i = 0; i < key->bitmap_count; i++) {
        const BitmapRef *ref = &key->bitmaps[i];
        const Bitmap *bm = border ? ref->bm_o : ref->bm;
        ASS_Rect rect;
        rectangle_reset(&rect);
        if (bm) {
            rectangle_combine(&rect, bm, border ? ref->pos_o : ref->pos);
            rectangle_update(&all, rect.x_min, rect.y_min, rect.x_max, rect.y_max);
        }
        if (!bm || (rect.x_max > box->x_min - margin && rect.x_min < box->x_max + margin &&
                    rect.y_max > box->y_min - margin && rect.y_min < box->y_max + margin))
            key->bitmaps[count++] = *ref;
    }
    // Dither and downscaling start at the corner of the whole text, keep it modulo 4
    if (count < key->bitmap_count && r2 > 0)
        filter->corner = (ASS_Vector) { 4 + (all.x_min & 3), 4 + (all.y_min & 3) };
    key->bitmap_count = count;
}

typedef struct {
    ASS_Renderer *renderer;
    FrameBatch *batch;
} CompositeRequest;

static void flush_events(ASS_Renderer *priv);

static void render_and_combine_glyphs(RenderContext *state, bool repeated_text,
                                      double device_x, double device_y)
{
    ASS_Renderer *render_priv = state->renderer;
    TextInfo *text_info = &state->text_info;
    int left = render_priv->settings.left_margin;
    device_x = (device_x - left) * render_priv->par_scale_x + left;
    unsigned nb_bitmaps = 0;
    size_t nb_refs = 0;
    bool new_run = true;
    bool has_offset = false;
    CombinedBitmapInfo *combined_info = text_info->combined_bitmaps;
    CombinedBitmapInfo *current_info = NULL;
    ASS_DVector offset;
    if (render_priv->batch &&
            render_priv->batch->rasterizers_inited == COMPOSITE_WORKERS)
        render_priv->batch->defer_bitmaps = true;
    for (int i = 0; i < text_info->length; i++) {
        GlyphInfo *info = text_info->glyphs + i;
        if (info->starts_new_run) new_run = true;
        if (info->skip)
            continue;

        for (; info; info = info->next) {
            bool has_nonzero_shadow = (info->shadow_x != 0.0 || info->shadow_y != 0.0);
            int flags = 0;
            if (info->border_style == 3)
                flags |= FILTER_BORDER_STYLE_3;
            if (info->border_x || info->border_y)
                flags |= FILTER_NONZERO_BORDER;
            if (has_nonzero_shadow)
                flags |= FILTER_NONZERO_SHADOW;
            if (flags & FILTER_NONZERO_SHADOW &&
                (info->effect_type == EF_KARAOKE_KF ||
                 info->effect_type == EF_KARAOKE_KO ||
                 _a(info->c[0]) != 0xFF ||
                 info->border_style == 3))
                flags |= FILTER_FILL_IN_SHADOW;
            if (!(flags & FILTER_NONZERO_BORDER) &&
                !(flags & FILTER_FILL_IN_SHADOW))
                flags &= ~FILTER_NONZERO_SHADOW;
            if ((flags & FILTER_NONZERO_BORDER &&
                 _a(info->c[0]) == 0 &&
                 _a(info->c[1]) == 0 &&
                 info->fade == 0) ||
                info->border_style == 3)
                flags |= FILTER_FILL_IN_BORDER;

            if (new_run) {
                if (nb_bitmaps >= text_info->max_bitmaps) {
                    size_t new_size = 2 * text_info->max_bitmaps;
                    if (!ASS_REALLOC_ARRAY(text_info->combined_bitmaps, new_size))
                        continue;

                    text_info->max_bitmaps = new_size;
                    combined_info = text_info->combined_bitmaps;
                }
                current_info = &combined_info[nb_bitmaps];

                memcpy(&current_info->c, &info->c, sizeof(info->c));
                memcpy(&current_info->base_c, &info->c, sizeof(info->c));
                if (info->k_swapped) {
                    uint32_t tmp_c = current_info->base_c[0];
                    current_info->base_c[0] = current_info->base_c[1];
                    current_info->base_c[1] = tmp_c;
                }
                for (int i = 0; i < 4; i++)
                    ass_apply_fade(&current_info->c[i], info->fade);

                current_info->effect_type = info->effect_type;
                current_info->effect_timing = info->effect_timing;
                current_info->leftmost_x = OUTLINE_MAX;
                current_info->k_tm_start = info->k_tm_start;
                current_info->k_tm_end = info->k_tm_end;
                current_info->k_x_start = info->k_x_start;
                current_info->k_x_end = info->k_x_end;
                current_info->k_origin_pos_x = info->k_origin_pos_x;
                current_info->k_rtl_fill = info->k_rtl_fill;
                current_info->k_has_timing = info->k_has_timing;
                current_info->color_ops_start = info->color_ops_start;
                current_info->color_ops_count = info->color_ops_count;
                current_info->anim_merged_mismatch = false;
                current_info->has_nonzero_shadow = has_nonzero_shadow;
                current_info->color_only_split = info->color_only_split;
                current_info->has_anchor = false;

                FilterDesc *filter = &current_info->filter;
                filter->flags = flags;
                filter->be = info->be;

                int32_t shadow_mask_x, shadow_mask_y;
                if (info->blur == 0.0) {
                    filter->blur_x = 0;
                    filter->blur_y = 0;
                    shadow_mask_x = 7;
                    shadow_mask_y = 7;
                } else {
                    static const double blur_radius_scale = 0.8493218002880191; // 2 / sqrt(log(256))
                    double blur_scale_x = state->blur_scale_x * blur_radius_scale;
                    double blur_scale_y = state->blur_scale_y * blur_radius_scale;
                    filter->blur_x = quantize_blur(info->blur * blur_scale_x, &shadow_mask_x);
                    filter->blur_y = quantize_blur(info->blur * blur_scale_y, &shadow_mask_y);
                }
                if (flags & FILTER_NONZERO_SHADOW) {
                    int32_t x = double_to_d6(info->shadow_x * state->border_scale_x);
                    int32_t y = double_to_d6(info->shadow_y * state->border_scale_y);
                    filter->shadow.x = (x + (shadow_mask_x >> 1)) & ~shadow_mask_x;
                    filter->shadow.y = (y + (shadow_mask_y >> 1)) & ~shadow_mask_y;
                } else
                    filter->shadow.x = filter->shadow.y = 0;
                filter->corner = (ASS_Vector) {0};

                current_info->x = current_info->y = INT_MAX;
                current_info->image = NULL;

                current_info->bitmap_count = 0;
                current_info->first_bitmap = nb_refs;

                nb_bitmaps++;
                new_run = false;
                has_offset = false;
            }
            assert(current_info);
            if (state->event_cache_kind == EVENT_CACHE_COLOR_T &&
                (info->color_ops_start != current_info->color_ops_start ||
                 info->color_ops_count != current_info->color_ops_count))
                current_info->anim_merged_mismatch = true;

            ASS_Vector pos, pos_o;
            double c0_tmp[2] = {0, 0};
            int32_t qr0_tmp[2] = {0, 0};
            bool is_first_bm = !current_info->bitmap_count;
            info->pos.x = double_to_d6(device_x + d6_to_double(info->pos.x) * render_priv->par_scale_x);
            info->pos.y = double_to_d6(device_y) + (uint32_t) info->pos.y;
            get_bitmap_glyph(state, info, &current_info->leftmost_x, &pos, &pos_o,
                             &offset, &has_offset, flags,
                             is_first_bm ? c0_tmp : NULL,
                             is_first_bm ? qr0_tmp : NULL);

            if (!info->bm && !info->bm_o)
                continue;

            if (is_first_bm) {
                current_info->c0_x = c0_tmp[0];
                current_info->c0_y = c0_tmp[1];
                current_info->qr0_x = qr0_tmp[0];
                current_info->qr0_y = qr0_tmp[1];
                current_info->has_anchor = true;
            }

            if (nb_refs >= text_info->max_bitmap_refs) {
                size_t new_size = 2 * text_info->max_bitmap_refs;
                if (!ASS_REALLOC_ARRAY(text_info->bitmap_refs, new_size))
                    continue;

                text_info->max_bitmap_refs = new_size;
            }
            // runs are only ever appended to, so each one is contiguous
            assert(nb_refs == current_info->first_bitmap + current_info->bitmap_count);
            BitmapRef *ref = &text_info->bitmap_refs[nb_refs++];
            ref->bm    = info->bm;
            ref->bm_o  = info->bm_o;
            ref->pos   = pos;
            ref->pos_o = pos_o;
            current_info->bitmap_count++;

            current_info->x = FFMIN(current_info->x, pos.x);
            current_info->y = FFMIN(current_info->y, pos.y);
        }
    }

    FrameBatch *batch = render_priv->batch;
    if (batch && batch->defer_bitmaps) {
        batch->defer_bitmaps = false;
        if (batch->n_bitmaps) {
            flush_bitmaps(render_priv);
            for (int r_i = 0; r_i < (int) nb_bitmaps; r_i++) {
                CombinedBitmapInfo *ci = &combined_info[r_i];
                BitmapRef *brefs = text_info->bitmap_refs + ci->first_bitmap;
                size_t out = 0;
                bool changed = false;
                for (size_t j = 0; j < ci->bitmap_count; j++) {
                    BitmapRef ref = brefs[j];
                    if (ref.bm && !ref.bm->buffer) {
                        ref.bm = NULL;
                        changed = true;
                    }
                    if (ref.bm_o && !ref.bm_o->buffer) {
                        ref.bm_o = NULL;
                        changed = true;
                    }
                    if (!ref.bm && !ref.bm_o)
                        continue;
                    if (!ref.bm)
                        ref.pos = ref.pos_o;
                    else if (!ref.bm_o)
                        ref.pos_o = ref.pos;
                    brefs[out++] = ref;
                }
                if (changed) {
                    ci->bitmap_count = out;
                    ci->x = ci->y = INT_MAX;
                    for (size_t j = 0; j < out; j++) {
                        ci->x = FFMIN(ci->x, brefs[j].pos.x);
                        ci->y = FFMIN(ci->y, brefs[j].pos.y);
                    }
                }
            }
        }
    }
    if (batch && (nb_bitmaps > RUN_BATCH_CAPACITY - batch->n_runs ||
                  state->border_style == 4))
        flush_events(render_priv);
    if (nb_bitmaps > RUN_BATCH_CAPACITY || state->border_style == 4)
        batch = NULL;
    CompositeRequest request = {render_priv, batch};
    ASS_Rect box;
    bool drop = get_visible_box(state, repeated_text, &box);
    for (int i = 0; i < nb_bitmaps; i++) {
        CombinedBitmapInfo *info = &combined_info[i];
        if (!info->bitmap_count)
            continue;

        if (info->effect_type == EF_KARAOKE_KF)
            info->effect_timing = lround(d6_to_double(info->leftmost_x) +
                d6_to_double(info->effect_timing) * render_priv->par_scale_x);

        // bitmap_refs no longer grows at this point, so the pointer stays valid
        BitmapRef *bitmaps = text_info->bitmap_refs + info->first_bitmap;
        for (int j = 0; j < info->bitmap_count; j++) {
            bitmaps[j].pos.x -= info->x;
            bitmaps[j].pos.y -= info->y;
            bitmaps[j].pos_o.x -= info->x;
            bitmaps[j].pos_o.y -= info->y;
        }

        CompositeHashKey key;
        key.filter = info->filter;
        key.bitmap_count = info->bitmap_count;
        key.bitmaps = bitmaps;
        if (drop)
            drop_hidden_glyphs(&key, &(ASS_Rect) { box.x_min - info->x, box.y_min - info->y,
                                                   box.x_max - info->x, box.y_max - info->y });
        if (!key.bitmap_count)
            continue;
        info->image = ass_cache_get(render_priv->cache.composite_cache, &key, &request);
    }

    text_info->n_bitmaps = nb_bitmaps;
}

/*
 * To find these values, simulate blur on the border between two
 * half-planes, one zero-filled (background) and the other filled
 * with the maximum supported value (foreground). Keep incrementing
 * the \be argument. The necessary padding is the distance by which
 * the blurred foreground image extends beyond the original border
 * and into the background. Initially it increases along with \be,
 * but very soon it grinds to a halt. At some point, the blurred
 * image actually reaches a stationary point and stays unchanged
 * forever after, simply _shifting_ by one pixel for each \be
 * step--moving in the direction of the non-zero half-plane and
 * thus decreasing the necessary padding (although the large
 * padding is still needed for intermediate results). In practice,
 * images are finite rather than infinite like half-planes, but
 * this can only decrease the required padding. Half-planes filled
 * with extreme values are the theoretical limit of the worst case.
 * Make sure to use the right pixel value range in the simulation!
 */
int ass_be_padding(int be)
{
    if (be <= 3)
        return be;
    if (be <= 7)
        return 4;
    return 5;
}


static void build_composite(const BitmapEngine *engine, BlurContext *blur,
                            CompositeHashKey *k, CompositeHashValue *v)
{
    memset(v, 0, sizeof(*v));

    ASS_Rect rect, rect_o;
    rectangle_reset(&rect);
    rectangle_reset(&rect_o);

    size_t n_bm = 0, n_bm_o = 0;
    BitmapRef *last = NULL, *last_o = NULL;
    for (int i = 0; i < k->bitmap_count; i++) {
        BitmapRef *ref = &k->bitmaps[i];
        if (ref->bm) {
            rectangle_combine(&rect, ref->bm, ref->pos);
            last = ref;
            n_bm++;
        }
        if (ref->bm_o) {
            rectangle_combine(&rect_o, ref->bm_o, ref->pos_o);
            last_o = ref;
            n_bm_o++;
        }
    }

    int flags = k->filter.flags;
    ASS_Vector corner = k->filter.corner;
    if (corner.x) {
        ASS_Rect *r = flags & FILTER_NONZERO_BORDER ? &rect_o : &rect;
        r->x_min -= (r->x_min - corner.x) & 3;
        r->y_min -= (r->y_min - corner.y) & 3;
    }
    bool same_size = !corner.x;
    double r2x = restore_blur(k->filter.blur_x);
    double r2y = restore_blur(k->filter.blur_y);
    bool will_blur_bm = (!(flags & FILTER_NONZERO_BORDER) || (flags & FILTER_BORDER_STYLE_3)) &&
                        (k->filter.be > 0 || r2x > 0.001 || r2y > 0.001);

    bool bm_blurred = false, bm_o_blurred = false;
    int bord = ass_be_padding(k->filter.be);
    if (!bord && n_bm == 1 && (same_size || flags & FILTER_NONZERO_BORDER)) {
        if (!will_blur_bm) {
            // Zero-copy alias: k->bitmaps[i].bm is ref-counted for the lifetime of CompositeHashKey.
            v->bm = *last->bm;
            v->bm.left += last->pos.x;
            v->bm.top  += last->pos.y;
            v->shared_flags |= COMPOSITE_BM_SHARED;
        } else {
            bm_blurred = ass_gaussian_blur_to(engine, blur, &v->bm, last->bm, r2x, r2y);
            if (!bm_blurred)
                ass_copy_bitmap(engine, &v->bm, last->bm);
            v->bm.left += last->pos.x;
            v->bm.top  += last->pos.y;
        }
    } else if (n_bm && ass_alloc_bitmap(engine, &v->bm,
                                        rect.x_max - rect.x_min + 2 * bord,
                                        rect.y_max - rect.y_min + 2 * bord,
                                        true)) {
        Bitmap *dst = &v->bm;
        dst->left = rect.x_min - bord;
        dst->top  = rect.y_min - bord;
        for (int i = 0; i < k->bitmap_count; i++) {
            Bitmap *src = k->bitmaps[i].bm;
            if (!src)
                continue;
            int x = k->bitmaps[i].pos.x + src->left - dst->left;
            int y = k->bitmaps[i].pos.y + src->top  - dst->top;
            assert(x >= 0 && x + src->w <= dst->w);
            assert(y >= 0 && y + src->h <= dst->h);
            unsigned char *buf = dst->buffer + y * dst->stride + x;
            ENGINE_CALL(engine, add_bitmaps, buf, dst->stride,
                        src->buffer, src->stride,
                        src->w, src->h);
        }
    }
    if (!bord && n_bm_o == 1 && same_size) {
        bm_o_blurred = ass_gaussian_blur_to(engine, blur, &v->bm_o, last_o->bm_o, r2x, r2y);
        if (!bm_o_blurred)
            ass_copy_bitmap(engine, &v->bm_o, last_o->bm_o);
        v->bm_o.left += last_o->pos_o.x;
        v->bm_o.top  += last_o->pos_o.y;
    } else if (n_bm_o && ass_alloc_bitmap(engine, &v->bm_o,
                                          rect_o.x_max - rect_o.x_min + 2 * bord,
                                          rect_o.y_max - rect_o.y_min + 2 * bord,
                                          true)) {
        Bitmap *dst = &v->bm_o;
        dst->left = rect_o.x_min - bord;
        dst->top  = rect_o.y_min - bord;
        for (int i = 0; i < k->bitmap_count; i++) {
            Bitmap *src = k->bitmaps[i].bm_o;
            if (!src)
                continue;
            int x = k->bitmaps[i].pos_o.x + src->left - dst->left;
            int y = k->bitmaps[i].pos_o.y + src->top  - dst->top;
            assert(x >= 0 && x + src->w <= dst->w);
            assert(y >= 0 && y + src->h <= dst->h);
            unsigned char *buf = dst->buffer + y * dst->stride + x;
            ENGINE_CALL(engine, add_bitmaps, buf, dst->stride,
                        src->buffer, src->stride,
                        src->w, src->h);
        }
    }

    if (will_blur_bm && !bm_blurred)
        ass_synth_blur(engine, blur,
                       &v->bm, k->filter.be, r2x, r2y);
    if (!bm_o_blurred)
        ass_synth_blur(engine, blur,
                       &v->bm_o, k->filter.be, r2x, r2y);

    if (!(flags & FILTER_FILL_IN_BORDER) && !(flags & FILTER_FILL_IN_SHADOW))
        ass_fix_outline(engine, &v->bm, &v->bm_o);

    if (flags & FILTER_NONZERO_SHADOW) {
        int sx = k->filter.shadow.x & SUBPIXEL_MASK;
        int sy = k->filter.shadow.y & SUBPIXEL_MASK;
        bool int_shift = (sx == 0 && sy == 0);
        if (flags & FILTER_NONZERO_BORDER) {
            bool fix_s = (flags & FILTER_FILL_IN_BORDER) && !(flags & FILTER_FILL_IN_SHADOW);
            bool fix_o_later = (flags & FILTER_FILL_IN_SHADOW) && !(flags & FILTER_FILL_IN_BORDER);
            if (int_shift && !fix_s && !fix_o_later) {
                // Zero-copy shadow alias: identical pixel buffer to bm_o.
                v->bm_s = v->bm_o;
                v->shared_flags |= COMPOSITE_BM_S_SHARED;
            } else {
                ass_copy_bitmap(engine, &v->bm_s, &v->bm_o);
                if (fix_s)
                    ass_fix_outline(engine, &v->bm, &v->bm_s);
            }
        } else if (flags & FILTER_BORDER_STYLE_3) {
            v->bm_s = v->bm_o;
            memset(&v->bm_o, 0, sizeof(v->bm_o));
        } else {
            if (int_shift) {
                v->bm_s = v->bm;
                v->shared_flags |= COMPOSITE_BM_S_SHARED;
            } else {
                ass_copy_bitmap(engine, &v->bm_s, &v->bm);
            }
        }

        // Works right even for negative offsets
        // '>>' rounds toward negative infinity, '&' returns correct remainder
        v->bm_s.left += k->filter.shadow.x >> 6;
        v->bm_s.top  += k->filter.shadow.y >> 6;
        if (!int_shift)
            ass_shift_bitmap(engine, &v->bm_s, sx, sy);
    }

    if ((flags & FILTER_FILL_IN_SHADOW) && !(flags & FILTER_FILL_IN_BORDER))
        ass_fix_outline(engine, &v->bm, &v->bm_o);
}

static size_t composite_bytes(const CompositeHashValue *v)
{
    size_t sz = bitmap_size(&v->bm_o);
    if (!(v->shared_flags & COMPOSITE_BM_SHARED))
        sz += bitmap_size(&v->bm);
    if (!(v->shared_flags & COMPOSITE_BM_S_SHARED))
        sz += bitmap_size(&v->bm_s);
    return sz;
}

size_t ass_composite_construct(void *key, void *value, void *priv)
{
    CompositeRequest *request = priv;
    FrameBatch *batch = request->batch;
    CompositeHashKey *k = key;
    size_t bytes = sizeof(*k) + sizeof(CompositeHashValue) +
                   k->bitmap_count * sizeof(BitmapRef);
    if (batch) {
        assert(batch->n_composites < RUN_BATCH_CAPACITY);
        memset(value, 0, sizeof(CompositeHashValue));
        ((CompositeHashValue *) value)->bm.w = -1;
        batch->composites[batch->n_composites++] = (CompositeJob) {k, value, false};
        return bytes;
    }
    ASS_Renderer *renderer = request->renderer;
    build_composite(&renderer->engine, &renderer->state.blur_ctx, k, value);
    return bytes + composite_bytes(value);
}

static void run_composite(void *data, unsigned index)
{
    FrameBatch *batch = data;
    BlurContext *blur = &batch->blurs[index];
    for (unsigned i = index; i < batch->n_composites; i += batch->n_composite_chunks) {
        CompositeJob *job = &batch->composites[i];
        build_composite(batch->engine, blur, job->key, job->value);
        job->done = true;
    }
}

static void flush_events(ASS_Renderer *priv)
{
    FrameBatch *batch = priv->batch;
    if (!batch || (!batch->n_events && !batch->n_composites))
        return;

    if (batch->n_composites > 1) {
        batch->n_composite_chunks = FFMIN(batch->n_composites, COMPOSITE_WORKERS);
        batch->dispatch(batch->opaque, run_composite, batch, batch->n_composite_chunks);
    }

    for (unsigned i = 0; i < batch->n_composites; i++) {
        CompositeJob *job = &batch->composites[i];
        if (!job->done)
            build_composite(batch->engine, &priv->state.blur_ctx, job->key, job->value);
        ass_cache_add_size(job->value, composite_bytes(job->value));
    }
    for (unsigned i = 0; i < batch->n_events; i++) {
        PendingEvent *event = &batch->events[i];
        if (event->context.has_deferred_clip) {
            event->context.has_deferred_clip = false;
            resolve_vector_clip(&priv->state, &event->context,
                                &event->context.clip_key, event->context.pos);
            ass_cache_dec_ref(event->context.clip_key.outline);
            event->context.clip_key.outline = NULL;
        }
        priv->eimg[event->event_index].imgs = render_text(&event->context);
    }
    batch->n_composites = batch->n_composite_chunks = batch->n_events = batch->n_runs = 0;
}

static void render_event_bitmaps(RenderContext *state, EventImages *event)
{
    ASS_Renderer *priv = state->renderer;
    FrameBatch *batch = priv->batch;
    ImageContext context = {
        .renderer = priv,
        .bitmaps = state->text_info.combined_bitmaps,
        .n_bitmaps = state->text_info.n_bitmaps,
        .clip_x0 = state->clip_x0, .clip_y0 = state->clip_y0,
        .clip_x1 = state->clip_x1, .clip_y1 = state->clip_y1,
        .clip_mode = state->clip_mode,
        .clip_drawing_mode = state->clip_drawing_mode,
        .border_style = state->border_style,
    };
    bool event_has_pending_composite = false;
    if (batch && batch->n_composites) {
        for (unsigned i = 0; i < context.n_bitmaps; i++) {
            if (context.bitmaps[i].image &&
                    context.bitmaps[i].image->bm.w == -1) {
                event_has_pending_composite = true;
                break;
            }
        }
    }
    prepare_vector_clip(state, &context, event_has_pending_composite);
    if (!event_has_pending_composite) {
        event->imgs = render_text(&context);
        return;
    }

    assert(context.n_bitmaps <= RUN_BATCH_CAPACITY - batch->n_runs);
    memcpy(batch->runs + batch->n_runs, context.bitmaps,
           context.n_bitmaps * sizeof(*context.bitmaps));
    context.bitmaps = batch->runs + batch->n_runs;
    batch->n_runs += context.n_bitmaps;
    batch->events[batch->n_events++] = (PendingEvent) {context, event - priv->eimg};
    if (batch->n_events == RUN_BATCH_CAPACITY)
        flush_events(priv);
}

static void add_background(RenderContext *state, EventImages *event_images)
{
    ASS_Renderer *render_priv = state->renderer;
    int size_x = state->shadow_x > 0 ?
        lround(state->shadow_x * state->border_scale_x) : 0;
    int size_y = state->shadow_y > 0 ?
        lround(state->shadow_y * state->border_scale_y) : 0;
    int left    = event_images->left - size_x;
    int top     = event_images->top  - size_y;
    int right   = event_images->left + event_images->width  + size_x;
    int bottom  = event_images->top  + event_images->height + size_y;
    left        = FFMINMAX(left,   0, render_priv->width);
    top         = FFMINMAX(top,    0, render_priv->height);
    right       = FFMINMAX(right,  0, render_priv->width);
    bottom      = FFMINMAX(bottom, 0, render_priv->height);
    int w = right - left;
    int h = bottom - top;
    if (w < 1 || h < 1)
        return;
    void *nbuffer = ass_aligned_alloc(1, w * h, false);
    if (!nbuffer)
        return;
    memset(nbuffer, 0xFF, w * h);
    uint32_t clr = state->c[3];
    uint32_t base_clr = clr;
    ass_apply_fade(&clr, state->fade);
    ASS_Image *img = my_draw_bitmap(render_priv, nbuffer, w, h, w, left, top,
                                    clr, IMAGE_TYPE_SHADOW, NULL);
    if (img) {
        ((ASS_ImagePriv *) img)->base_color = base_clr;
        img->next = event_images->imgs;
        event_images->imgs = img;
    }
}

#define EVENT_CACHE_MAX_IMGS 256
#define EVENT_CACHE_MAX_RUNS 256
#define TRANSLATE_MAX_PHASES 8

typedef struct {
    CompositeHashValue *source;
    SharedBitmapBuf *shared_buf;
    unsigned char *bitmap;
    int w, h, stride, dst_x, dst_y;
    uint32_t color;
    uint32_t base_color;
    unsigned type;
} CachedEventImg;

typedef struct {
    CompositeHashValue *image;
    int x, y;
    uint32_t base_c[4];
    Effect effect_type;
    int32_t effect_timing_static;
    long long k_tm_start, k_tm_end;
    int32_t k_x_start, k_x_end;
    int32_t k_origin_pos_x;
    int32_t leftmost_x;
    bool k_rtl_fill;
    bool k_has_timing;
    // Color \t replay
    int filter_flags;
    bool has_nonzero_shadow;
    bool color_only_split;
    int color_ops_start;
    int color_ops_count;
    // Translate subpixel anchor
    double c0_x, c0_y;
    int32_t qr0_x, qr0_y;
    bool has_anchor;
} CachedEventRun;

typedef struct {
    double dx_scr, dy_scr;
    int32_t d6_x, d6_y;
    bool x_d6_safe;
    uint64_t last_frame;
    int n_runs;
    CachedEventRun *runs;
} TranslatePhase;

typedef struct {
    uint8_t translate_flags; // 1=move, 2=hscroll, 4=vscroll
    uint8_t scroll_dir;
    uint8_t explicit_flag;
    double move_x1, move_y1, move_x2, move_y2;
    int32_t move_t1, move_t2;
    double scroll_delay_x, scroll_delay_y;
    int scroll_y0, scroll_y1;
    double cached_dev_x, cached_dev_y;
    double base_x, base_y;
    double bbox_w, bbox_y_min, bbox_y_max;
    double top_offset, left_offset;
    int n_phases;
    TranslatePhase phases[TRANSLATE_MAX_PHASES];
} TranslateCacheData;

typedef struct event_render_cache_entry {
    uint64_t key_hash;
    uint64_t style_fp;
    uint64_t text_hash;
    uint64_t text_head;
    uint64_t text_tail;
    uint64_t effect_hash;
    uint64_t last_frame;
    size_t text_len;
    size_t effect_len;
    size_t shared_bytes;
    long long start;
    long long duration;
    int margin_l, margin_r, margin_v;
    int top, height, left, width;
    int detect_collisions, shift_direction;
    uint8_t kind;
    uint8_t has_fade;
    uint8_t cached_fade_zero;
    int32_t fade_a1, fade_a2, fade_a3;
    int32_t fade_t1, fade_t2, fade_t3, fade_t4;
    int n_imgs;
    CachedEventImg *imgs;
    // Run-level cache (karaoke / color \t / translate)
    int clip_x0, clip_y0, clip_x1, clip_y1, clip_mode, border_style;
    int n_runs;
    CachedEventRun *runs;
    uint32_t color_init_c[4];
    int n_color_ops;
    ColorAnimOp *color_ops;
    long long valid_t_min;
    long long valid_t_max;
    TranslateCacheData *translate;
} EventRenderCacheEntry;

typedef struct {
    uint64_t key_hash;
    uint64_t style_fp;
    uint64_t text_hash;
    uint64_t text_head;
    uint64_t text_tail;
    uint64_t effect_hash;
    size_t text_len;
    size_t effect_len;
    long long start;
    long long duration;
    int margin_l, margin_r, margin_v;
} EventCacheKey;

static inline uint64_t ec_mix64(uint64_t h, uint64_t v)
{
    return wyhash64(h ^ 0x9e3779b97f4a7c15ULL, v);
}

static inline uint64_t ec_mix_double(uint64_t h, double d)
{
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return ec_mix64(h, bits);
}

static inline uint64_t ec_hash_cstr(uint64_t h, const char *s)
{
    if (!s)
        return ec_mix64(h, 0xdeadbeefULL);
    size_t len = strlen(s);
    return ec_mix64(h, wyhash(s, len, len ^ 0x517cc1b727220a95ULL, _wyp));
}

static void translate_phase_release(TranslatePhase *ph)
{
    for (int i = 0; i < ph->n_runs; i++)
        ass_cache_dec_ref(ph->runs[i].image);
    free(ph->runs);
    ph->runs = NULL;
    ph->n_runs = 0;
}

static void event_cache_entry_release(ASS_Renderer *priv,
                                      EventRenderCacheEntry *e)
{
    if (!e->kind)
        return;
    for (int i = 0; i < e->n_imgs; i++) {
        ass_cache_dec_ref(e->imgs[i].source);
        shared_buf_dec(e->imgs[i].shared_buf);
    }
    if (priv->event_cache_shared_bytes >= e->shared_bytes)
        priv->event_cache_shared_bytes -= e->shared_bytes;
    else
        priv->event_cache_shared_bytes = 0;
    free(e->imgs);
    e->imgs = NULL;
    e->n_imgs = 0;
    e->shared_bytes = 0;
    for (int i = 0; i < e->n_runs; i++)
        ass_cache_dec_ref(e->runs[i].image);
    free(e->runs);
    e->runs = NULL;
    e->n_runs = 0;
    free(e->color_ops);
    e->color_ops = NULL;
    e->n_color_ops = 0;
    if (e->translate) {
        for (int p = 0; p < e->translate->n_phases; p++)
            translate_phase_release(&e->translate->phases[p]);
        free(e->translate);
        e->translate = NULL;
    }
    e->kind = EVENT_CACHE_NONE;
}

void ass_event_cache_clear(ASS_Renderer *priv)
{
    if (!priv || !priv->event_cache)
        return;
    for (int i = 0; i < EVENT_RENDER_CACHE_SIZE; i++)
        event_cache_entry_release(priv, &priv->event_cache[i]);
}

static void ass_event_cache_prune_stale(ASS_Renderer *priv)
{
    if (!priv || !priv->event_cache || priv->frame_seq <= 1)
        return;
    uint64_t stale_cutoff = priv->frame_seq - 1;
    bool has_translate = false;
    // Pass 1: evict entries not touched in the previous or current frame
    for (int i = 0; i < EVENT_RENDER_CACHE_SIZE; i++) {
        EventRenderCacheEntry *e = &priv->event_cache[i];
        if (e->kind == EVENT_CACHE_NONE)
            continue;
        if (e->last_frame < stale_cutoff)
            event_cache_entry_release(priv, e);
        else if (e->kind == EVENT_CACHE_TRANSLATE && e->translate &&
                 e->translate->n_phases > 1)
            has_translate = true;
    }
    ass_cache_cut(priv->cache.composite_cache, priv->cache.composite_max_size);

    // Pass 2: if still over limit, progressively evict oldest stale translate phases
    // and stop immediately once composite_cache drops below composite_max_size.
    while (has_translate &&
           ass_cache_size(priv->cache.composite_cache) > priv->cache.composite_max_size) {
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < EVENT_RENDER_CACHE_SIZE; i++) {
            EventRenderCacheEntry *e = &priv->event_cache[i];
            if (e->kind != EVENT_CACHE_TRANSLATE || !e->translate)
                continue;
            TranslateCacheData *tr = e->translate;
            for (int p = 0; p < tr->n_phases; p++) {
                if (tr->phases[p].last_frame < stale_cutoff &&
                    tr->phases[p].last_frame < oldest)
                    oldest = tr->phases[p].last_frame;
            }
        }
        if (oldest == UINT64_MAX)
            break;
        for (int i = 0; i < EVENT_RENDER_CACHE_SIZE; i++) {
            EventRenderCacheEntry *e = &priv->event_cache[i];
            if (e->kind != EVENT_CACHE_TRANSLATE || !e->translate)
                continue;
            TranslateCacheData *tr = e->translate;
            bool evicted = false;
            int dst_p = 0;
            for (int p = 0; p < tr->n_phases; p++) {
                if (tr->phases[p].last_frame <= oldest) {
                    translate_phase_release(&tr->phases[p]);
                    evicted = true;
                } else {
                    if (dst_p != p)
                        tr->phases[dst_p] = tr->phases[p];
                    dst_p++;
                }
            }
            tr->n_phases = dst_p;
            if (evicted) {
                ass_cache_cut(priv->cache.composite_cache,
                              priv->cache.composite_max_size);
                if (ass_cache_size(priv->cache.composite_cache) <=
                    priv->cache.composite_max_size)
                    return;
            }
        }
    }
}

static uint64_t compute_frame_state_hash(ASS_Renderer *priv, ASS_Track *track)
{
    uint64_t h = 0xb3e46a540bd36cd4ULL;
    h = ec_mix64(h, (uint64_t) (uint32_t) priv->render_id);
    h = ec_mix64(h, (uint64_t) priv->num_emfonts);
    h = ec_mix64(h, (uint64_t) ass_fontselect_epoch(priv->fontselect));
    h = ec_mix64(h, (uint64_t) priv->settings.shaper);
    h = ec_mix64(h, (uint64_t) priv->settings.use_margins);
    h = ec_mix_double(h, priv->settings.line_spacing);
    h = ec_mix_double(h, priv->par_scale_x);
    h = ec_mix64(h, (uint64_t) track->PlayResX);
    h = ec_mix64(h, (uint64_t) track->PlayResY);
    h = ec_mix64(h, (uint64_t) track->LayoutResX);
    h = ec_mix64(h, (uint64_t) track->LayoutResY);
    h = ec_mix_double(h, track->Timer);
    h = ec_mix64(h, (uint64_t) track->WrapStyle);
    h = ec_mix64(h, (uint64_t) track->ScaledBorderAndShadow);
    h = ec_mix64(h, (uint64_t) track->Kerning);
    h = ec_mix64(h, (uint64_t) track->track_type);
    h = ec_mix64(h, (uint64_t) track->default_style);
    h = ec_mix64(h, (uint64_t) track->YCbCrMatrix);
    h = ec_mix64(h, (uint64_t) track->parser_priv->feature_flags);
    h = ec_hash_cstr(h, track->Language);
    if (priv->library->style_overrides) {
        for (char **p = priv->library->style_overrides; *p; p++)
            h = ec_hash_cstr(h, *p);
    }
    return h;
}

static uint64_t get_style_fingerprint(ASS_Renderer *priv, int sid)
{
    if (sid >= priv->style_fp_cap) {
        int cap = priv->style_fp_cap ? priv->style_fp_cap : 16;
        while (cap <= sid)
            cap *= 2;
        uint64_t *fp = ass_realloc_array(priv->style_fp, cap, sizeof(*fp));
        if (!fp)
            return 0;
        priv->style_fp = fp;
        uint64_t *fr = ass_realloc_array(priv->style_fp_frame, cap, sizeof(*fr));
        if (!fr)
            return 0;
        memset(fr + priv->style_fp_cap, 0,
               (size_t) (cap - priv->style_fp_cap) * sizeof(*fr));
        priv->style_fp_frame = fr;
        priv->style_fp_cap = cap;
    }
    if (priv->style_fp_frame[sid] == priv->frame_seq)
        return priv->style_fp[sid];

    const ASS_Style *s = &priv->track->styles[sid];
    uint64_t h = 0x243f6a8885a308d3ULL;
    h = ec_hash_cstr(h, s->Name);
    h = ec_hash_cstr(h, s->FontName);
    h = ec_mix_double(h, s->FontSize);
    h = ec_mix64(h, ((uint64_t) s->PrimaryColour << 32) | s->SecondaryColour);
    h = ec_mix64(h, ((uint64_t) s->OutlineColour << 32) | s->BackColour);
    h = ec_mix64(h, ((uint64_t) (uint32_t) s->Bold << 32) | (uint32_t) s->Italic);
    h = ec_mix64(h, ((uint64_t) (uint32_t) s->Underline << 32) | (uint32_t) s->StrikeOut);
    h = ec_mix_double(h, s->ScaleX);
    h = ec_mix_double(h, s->ScaleY);
    h = ec_mix_double(h, s->Spacing);
    h = ec_mix_double(h, s->Angle);
    h = ec_mix64(h, ((uint64_t) (uint32_t) s->BorderStyle << 32) | (uint32_t) s->Alignment);
    h = ec_mix_double(h, s->Outline);
    h = ec_mix_double(h, s->Shadow);
    h = ec_mix64(h, ((uint64_t) (uint32_t) s->MarginL << 32) | (uint32_t) s->MarginR);
    h = ec_mix64(h, ((uint64_t) (uint32_t) s->MarginV << 32) | (uint32_t) s->Encoding);
    h = ec_mix64(h, ((uint64_t) (uint32_t) s->treat_fontname_as_pattern << 32) | (uint32_t) s->Justify);
    h = ec_mix_double(h, s->Blur);
    if (!h)
        h = 1;

    priv->style_fp[sid] = h;
    priv->style_fp_frame[sid] = priv->frame_seq;
    return h;
}

static inline uint64_t read_u64_edge(const char *s, size_t len, bool tail)
{
    uint64_t v = 0;
    if (!len)
        return 0;
    size_t n = len < 8 ? len : 8;
    const char *p = tail ? (s + len - n) : s;
    memcpy(&v, p, n);
    return v;
}

static void compute_event_cache_key(ASS_Renderer *priv, const ASS_Event *event,
                                    uint64_t style_fp, EventCacheKey *key)
{
    const char *text = event->Text;
    size_t text_len = strlen(text);
    uint64_t text_hash = wyhash(text, text_len, 0x13198a2e03707344ULL, _wyp);
    uint64_t text_head = read_u64_edge(text, text_len, false);
    uint64_t text_tail = read_u64_edge(text, text_len, true);

    size_t effect_len = event->Effect ? strlen(event->Effect) : 0;
    uint64_t effect_hash = effect_len ?
        wyhash(event->Effect, effect_len, 0xa4093822299f31d0ULL, _wyp) : 0;

    uint64_t h = style_fp;
    h = ec_mix64(h, text_hash);
    h = ec_mix64(h, (uint64_t) text_len);
    h = ec_mix64(h, effect_hash);
    h = ec_mix64(h, ((uint64_t) (uint32_t) event->MarginL << 32) | (uint32_t) event->MarginR);
    h = ec_mix64(h, (uint64_t) (uint32_t) event->MarginV);
    h = ec_mix64(h, (uint64_t) event->Start);
    h = ec_mix64(h, (uint64_t) event->Duration);

    key->key_hash = h;
    key->style_fp = style_fp;
    key->text_hash = text_hash;
    key->text_head = text_head;
    key->text_tail = text_tail;
    key->effect_hash = effect_hash;
    key->text_len = text_len;
    key->effect_len = effect_len;
    key->start = event->Start;
    key->duration = event->Duration;
    key->margin_l = event->MarginL;
    key->margin_r = event->MarginR;
    key->margin_v = event->MarginV;
}

static inline bool event_cache_key_matches(const EventRenderCacheEntry *e,
                                           const EventCacheKey *k)
{
    return e->kind != EVENT_CACHE_NONE &&
           e->key_hash == k->key_hash &&
           e->style_fp == k->style_fp &&
           e->text_hash == k->text_hash &&
           e->text_len == k->text_len &&
           e->text_head == k->text_head &&
           e->text_tail == k->text_tail &&
           e->effect_hash == k->effect_hash &&
           e->effect_len == k->effect_len &&
           e->start == k->start &&
           e->duration == k->duration &&
           e->margin_l == k->margin_l &&
           e->margin_r == k->margin_r &&
           e->margin_v == k->margin_v;
}

static ASS_Image *ass_free_image(ASS_Renderer *render_priv, ASS_Image *img);

static bool event_cache_replay(ASS_Renderer *priv, ASS_Event *event,
                               const EventCacheKey *k,
                               EventImages *event_images)
{
    if (!priv->event_cache)
        return false;

    unsigned base = ((unsigned) k->key_hash & (EVENT_RENDER_CACHE_SIZE - 1)) & ~3u;
    EventRenderCacheEntry *e = NULL;
    for (unsigned w = 0; w < 4; w++) {
        if (event_cache_key_matches(&priv->event_cache[base + w], k)) {
            e = &priv->event_cache[base + w];
            break;
        }
    }
    if (!e)
        return false;

    long long tm_current = priv->time - event->Start;
    int fade = 0;
    if (e->has_fade) {
        fade = ass_interpolate_alpha(tm_current,
                                     e->fade_t1, e->fade_t2,
                                     e->fade_t3, e->fade_t4,
                                     e->fade_a1, e->fade_a2, e->fade_a3);
        if ((fade == 0) != (e->cached_fade_zero != 0))
            return false;
    }

    if (e->kind == EVENT_CACHE_TRANSLATE) {
        TranslateCacheData *tr = e->translate;
        if (!tr || tr->n_phases == 0)
            return false;

        double new_dev_x = tr->cached_dev_x;
        double new_dev_y = tr->cached_dev_y;
        if (tr->translate_flags & 1) {
            int32_t t1 = tr->move_t1, t2 = tr->move_t2;
            int32_t delta_t = (uint32_t) t2 - t1;
            int32_t t = (int32_t) tm_current;
            double mk;
            if (t <= t1)
                mk = 0.0;
            else if (t >= t2)
                mk = 1.0;
            else
                mk = ((double) (int32_t) ((uint32_t) t - t1)) / delta_t;
            double mx = mk * (tr->move_x2 - tr->move_x1) + tr->move_x1;
            double my = mk * (tr->move_y2 - tr->move_y1) + tr->move_y1;
            new_dev_x = x2scr_pos(priv, mx) - tr->base_x;
            new_dev_y = y2scr_pos(priv, my) - tr->base_y;
        }
        if (tr->translate_flags & 2) {
            double shift = tm_current / tr->scroll_delay_x;
            if (tr->scroll_dir == SCROLL_RL)
                new_dev_x = x2scr_pos(priv, priv->track->PlayResX - shift);
            else if (tr->scroll_dir == SCROLL_LR)
                new_dev_x = x2scr_pos(priv, shift) - tr->bbox_w;
        }
        if (tr->translate_flags & 4) {
            double shift = tm_current / tr->scroll_delay_y;
            double sy_pos = (tr->scroll_dir == SCROLL_TB)
                ? (tr->scroll_y0 + shift) : (tr->scroll_y1 - shift);
            double scr_y = (tr->explicit_flag || !priv->settings.use_margins)
                ? y2scr_pos(priv, sy_pos)
                : sy_pos * priv->fit_height / priv->track->PlayResY +
                  (priv->height - priv->fit_height) * 0.5;
            new_dev_y = scr_y - ((tr->scroll_dir == SCROLL_TB)
                ? tr->bbox_y_max : tr->bbox_y_min);
        }

        int left_margin = priv->settings.left_margin;
        double new_dx_scr = (new_dev_x - left_margin) * priv->par_scale_x + left_margin;
        double new_dy_scr = new_dev_y;
        int32_t new_d6_x = double_to_d6(new_dx_scr);
        int32_t new_d6_y = double_to_d6(new_dy_scr);
        double x64 = new_dx_scr * 64.0;
        bool x_d6_safe = fabs((x64 - floor(x64)) - 0.5) >= 1e-6;

        int stack_dx[64], stack_dy[64];
        TranslatePhase *matched = NULL;
        int *run_dx = stack_dx, *run_dy = stack_dy;
        int run_cap = 64;

        for (int p = 0; p < tr->n_phases; p++) {
            TranslatePhase *ph = &tr->phases[p];
            int n_runs = ph->n_runs;
            if (n_runs > run_cap) {
                if (run_dx != stack_dx) {
                    free(run_dx);
                    free(run_dy);
                }
                run_dx = malloc((size_t) n_runs * sizeof(int));
                run_dy = malloc((size_t) n_runs * sizeof(int));
                if (!run_dx || !run_dy) {
                    free(run_dx);
                    free(run_dy);
                    return false;
                }
                run_cap = n_runs;
            }

            if (new_dx_scr == ph->dx_scr && new_dy_scr == ph->dy_scr) {
                for (int i = 0; i < n_runs; i++)
                    run_dx[i] = run_dy[i] = 0;
                matched = ph;
                break;
            }

            double delta_dx = new_dx_scr - ph->dx_scr;
            long int_dx = lround(delta_dx);
            bool exact_int_x = fabs(delta_dx - (double) int_dx) < 1e-9;
            if (!exact_int_x) {
                if (priv->par_scale_x != 1.0 || !x_d6_safe || !ph->x_d6_safe)
                    continue;
            }
            int32_t diff_x = exact_int_x
                ? (int32_t) (int_dx * 64)
                : (int32_t) ((uint32_t) new_d6_x - (uint32_t) ph->d6_x);
            int32_t diff_y = (int32_t) ((uint32_t) new_d6_y - (uint32_t) ph->d6_y);

            bool ok = true;
            for (int i = 0; i < n_runs; i++) {
                const CachedEventRun *cr = &ph->runs[i];
                if (!cr->has_anchor) {
                    run_dx[i] = 0;
                    run_dy[i] = 0;
                    continue;
                }
                int dx_r, dy_r;
                if (((unsigned) diff_x & 63u) == 0) {
                    dx_r = diff_x / 64;
                } else {
                    double cx = cr->c0_x + diff_x * 0.125;
                    if (fabs((cx - floor(cx)) - 0.5) < 1e-6) {
                        ok = false;
                        break;
                    }
                    int32_t nqr_x = ass_lrint(cx);
                    if (((unsigned) nqr_x & 7u) != ((unsigned) cr->qr0_x & 7u)) {
                        ok = false;
                        break;
                    }
                    dx_r = (nqr_x - cr->qr0_x) / 8;
                }
                if (((unsigned) diff_y & 63u) == 0) {
                    dy_r = diff_y / 64;
                } else {
                    double cy = cr->c0_y + diff_y * 0.125;
                    if (fabs((cy - floor(cy)) - 0.5) < 1e-6) {
                        ok = false;
                        break;
                    }
                    int32_t nqr_y = ass_lrint(cy);
                    if (((unsigned) nqr_y & 7u) != ((unsigned) cr->qr0_y & 7u)) {
                        ok = false;
                        break;
                    }
                    dy_r = (nqr_y - cr->qr0_y) / 8;
                }
                run_dx[i] = dx_r;
                run_dy[i] = dy_r;
            }
            if (ok) {
                matched = ph;
                break;
            }
        }

        if (!matched) {
            if (run_dx != stack_dx) {
                free(run_dx);
                free(run_dy);
            }
            return false;
        }

        int n_runs = matched->n_runs;
        CombinedBitmapInfo stack_runs[64];
        CombinedBitmapInfo *runs = n_runs <= 64 ? stack_runs :
            malloc((size_t) n_runs * sizeof(CombinedBitmapInfo));
        if (!runs && n_runs > 0) {
            if (run_dx != stack_dx) {
                free(run_dx);
                free(run_dy);
            }
            return false;
        }

        for (int i = 0; i < n_runs; i++) {
            const CachedEventRun *cr = &matched->runs[i];
            CombinedBitmapInfo *dst = &runs[i];
            dst->image = cr->image;
            dst->x = cr->x + run_dx[i];
            dst->y = cr->y + run_dy[i];
            dst->effect_type = EF_NONE;
            dst->effect_timing = 0;
            memcpy(dst->base_c, cr->base_c, sizeof(dst->base_c));
            memcpy(dst->c, cr->base_c, sizeof(dst->c));
            if (e->has_fade) {
                for (int c = 0; c < 4; c++)
                    ass_apply_fade(&dst->c[c], fade);
            }
        }
        if (run_dx != stack_dx) {
            free(run_dx);
            free(run_dy);
        }

        ImageContext ctx = {
            .renderer = priv,
            .bitmaps = runs,
            .n_bitmaps = (unsigned) n_runs,
            .clip_x0 = e->clip_x0,
            .clip_y0 = e->clip_y0,
            .clip_x1 = e->clip_x1,
            .clip_y1 = e->clip_y1,
            .clip_mode = e->clip_mode,
            .clip_drawing_mode = 0,
            .border_style = e->border_style,
            .mask = NULL,
        };
        event_images->imgs = render_text(&ctx);
        if (runs != stack_runs)
            free(runs);
        matched->last_frame = priv->frame_seq;
        e->last_frame = priv->frame_seq;
        event_images->top = (int) (new_dev_y + tr->top_offset);
        event_images->height = e->height;
        event_images->left = (int) (new_dev_x * priv->par_scale_x + tr->left_offset);
        event_images->width = e->width;
        event_images->detect_collisions = e->detect_collisions;
        event_images->shift_direction = e->shift_direction;
        event_images->event = event;
        return true;
    }

    if (e->kind == EVENT_CACHE_KARAOKE || e->kind == EVENT_CACHE_COLOR_T) {
        if (e->kind == EVENT_CACHE_COLOR_T &&
            (tm_current < e->valid_t_min || tm_current >= e->valid_t_max))
            return false;

        int n_runs = e->n_runs;
        CombinedBitmapInfo stack_runs[64];
        CombinedBitmapInfo *runs = n_runs <= 64 ? stack_runs :
            malloc((size_t) n_runs * sizeof(CombinedBitmapInfo));
        if (!runs && n_runs > 0)
            return false;

        for (int i = 0; i < n_runs; i++) {
            const CachedEventRun *cr = &e->runs[i];
            CombinedBitmapInfo *dst = &runs[i];
            dst->image = cr->image;
            dst->x = cr->x;
            dst->y = cr->y;
            dst->effect_type = cr->effect_type;
            dst->effect_timing = cr->effect_timing_static;

            if (e->kind == EVENT_CACHE_KARAOKE) {
                memcpy(dst->base_c, cr->base_c, sizeof(dst->base_c));
                if (cr->k_has_timing) {
                    int x;
                    if (tm_current < cr->k_tm_start) {
                        x = -100000000;
                    } else if (tm_current >= cr->k_tm_end) {
                        x = 100000000;
                    } else {
                        double dt = (double) (tm_current - cr->k_tm_start) /
                                    (cr->k_tm_end - cr->k_tm_start);
                        if (cr->k_rtl_fill) {
                            dt = 1.0 - dt;
                            uint32_t tmp = dst->base_c[0];
                            dst->base_c[0] = dst->base_c[1];
                            dst->base_c[1] = tmp;
                        }
                        x = cr->k_x_start +
                            (uint32_t) ass_lrint(((double) cr->k_x_end - cr->k_x_start) * dt);
                    }
                    int32_t et = x - (uint32_t) cr->k_origin_pos_x;
                    if (cr->effect_type == EF_KARAOKE_KF)
                        dst->effect_timing = lround(d6_to_double(cr->leftmost_x) +
                            d6_to_double(et) * priv->par_scale_x);
                    else
                        dst->effect_timing = et;
                }
            } else {
                // EVENT_CACHE_COLOR_T: replay color/alpha ops
                if (cr->color_ops_count == 0) {
                    memcpy(dst->base_c, cr->base_c, sizeof(dst->base_c));
                } else {
                    memcpy(dst->base_c, e->color_init_c, sizeof(dst->base_c));
                    const ColorAnimOp *ops = e->color_ops + cr->color_ops_start;
                    int32_t t = (int32_t) tm_current;
                    for (int o = 0; o < cr->color_ops_count; o++) {
                        const ColorAnimOp *op = &ops[o];
                        if (op->op >= 3) {
                            if (op->op == 3)
                                ass_change_color(&dst->base_c[op->channel], op->val, 1.0);
                            else if (op->op == 4)
                                ass_change_alpha(&dst->base_c[op->channel], (int32_t) op->val, 1.0);
                            else
                                for (int c = 0; c < 4; c++)
                                    ass_change_alpha(&dst->base_c[c], (int32_t) op->val, 1.0);
                        } else {
                            int32_t t1 = op->t1, t2 = op->t2;
                            int32_t delta_t = (uint32_t) t2 - t1;
                            double pwr;
                            if (t < t1)
                                pwr = 0.0;
                            else if (t >= t2)
                                pwr = 1.0;
                            else
                                pwr = pow((double) (int32_t) ((uint32_t) t - t1) / delta_t, op->accel);
                            if (op->op == 0)
                                ass_change_color(&dst->base_c[op->channel], op->val, pwr);
                            else if (op->op == 1)
                                ass_change_alpha(&dst->base_c[op->channel], (int32_t) op->val, pwr);
                            else
                                for (int c = 0; c < 4; c++)
                                    ass_change_alpha(&dst->base_c[c], (int32_t) op->val, pwr);
                        }
                    }
                    // Verify exact composite filter flags match cached run
                    int orig_f = cr->filter_flags;
                    int want_f = 0;
                    if (orig_f & FILTER_BORDER_STYLE_3)
                        want_f |= FILTER_BORDER_STYLE_3;
                    if (orig_f & FILTER_NONZERO_BORDER)
                        want_f |= FILTER_NONZERO_BORDER;
                    if (cr->has_nonzero_shadow)
                        want_f |= FILTER_NONZERO_SHADOW;
                    if ((want_f & FILTER_NONZERO_SHADOW) &&
                        (_a(dst->base_c[0]) != 0xFF ||
                         (want_f & FILTER_BORDER_STYLE_3)))
                        want_f |= FILTER_FILL_IN_SHADOW;
                    if (!(want_f & FILTER_NONZERO_BORDER) &&
                        !(want_f & FILTER_FILL_IN_SHADOW))
                        want_f &= ~FILTER_NONZERO_SHADOW;
                    if (((want_f & FILTER_NONZERO_BORDER) &&
                         _a(dst->base_c[0]) == 0 &&
                         _a(dst->base_c[1]) == 0 &&
                         fade == 0) ||
                        (want_f & FILTER_BORDER_STYLE_3))
                        want_f |= FILTER_FILL_IN_BORDER;
                    if (want_f != orig_f) {
                        if (runs != stack_runs)
                            free(runs);
                        return false;
                    }
                }
                if (i > 0 && cr->color_only_split &&
                    memcmp(dst->base_c, runs[i - 1].base_c, sizeof(dst->base_c)) == 0) {
                    if (runs != stack_runs)
                        free(runs);
                    return false;
                }
            }

            memcpy(dst->c, dst->base_c, sizeof(dst->c));
            if (e->has_fade) {
                for (int c = 0; c < 4; c++)
                    ass_apply_fade(&dst->c[c], fade);
            }
        }

        ImageContext ctx = {
            .renderer = priv,
            .bitmaps = runs,
            .n_bitmaps = (unsigned) n_runs,
            .clip_x0 = e->clip_x0,
            .clip_y0 = e->clip_y0,
            .clip_x1 = e->clip_x1,
            .clip_y1 = e->clip_y1,
            .clip_mode = e->clip_mode,
            .clip_drawing_mode = 0,
            .border_style = e->border_style,
            .mask = NULL,
        };
        event_images->imgs = render_text(&ctx);
        if (runs != stack_runs)
            free(runs);
        e->last_frame = priv->frame_seq;
        event_images->top = e->top;
        event_images->height = e->height;
        event_images->left = e->left;
        event_images->width = e->width;
        event_images->detect_collisions = e->detect_collisions;
        event_images->shift_direction = e->shift_direction;
        event_images->event = event;
        return true;
    }

    ASS_Image *head = NULL;
    ASS_Image **tail = &head;
    bool is_fad = (e->kind == EVENT_CACHE_FAD_ONLY);
    for (int i = 0; i < e->n_imgs; i++) {
        const CachedEventImg *ci = &e->imgs[i];
        uint32_t clr = ci->color;
        if (is_fad) {
            clr = ci->base_color;
            ass_apply_fade(&clr, fade);
        }
        unsigned char *bm_ptr = (ci->source || ci->shared_buf) ? ci->bitmap : NULL;
        ASS_Image *img = my_draw_bitmap_shared(priv, bm_ptr, ci->w, ci->h,
                                               ci->stride, ci->dst_x, ci->dst_y,
                                               clr, ci->type, ci->source,
                                               ci->shared_buf);
        if (!img) {
            while (head)
                head = ass_free_image(priv, head);
            return false;
        }
        *tail = img;
        tail = &img->next;
    }

    e->last_frame = priv->frame_seq;
    event_images->imgs = head;
    event_images->top = e->top;
    event_images->height = e->height;
    event_images->left = e->left;
    event_images->width = e->width;
    event_images->detect_collisions = e->detect_collisions;
    event_images->shift_direction = e->shift_direction;
    event_images->event = event;
    return true;
}

static CachedEventRun *build_cached_event_runs(const RenderContext *state, int *out_n)
{
    int n_runs = (int) state->text_info.n_bitmaps;
    *out_n = n_runs;
    if (n_runs <= 0)
        return NULL;
    CachedEventRun *runs = malloc((size_t) n_runs * sizeof(*runs));
    if (!runs)
        return NULL;
    for (int i = 0; i < n_runs; i++) {
        const CombinedBitmapInfo *ci = &state->text_info.combined_bitmaps[i];
        ass_cache_inc_ref(ci->image);
        runs[i] = (CachedEventRun) {
            .image = ci->image,
            .x = ci->x,
            .y = ci->y,
            .effect_type = ci->effect_type,
            .effect_timing_static = ci->effect_timing,
            .k_tm_start = ci->k_tm_start,
            .k_tm_end = ci->k_tm_end,
            .k_x_start = ci->k_x_start,
            .k_x_end = ci->k_x_end,
            .k_origin_pos_x = ci->k_origin_pos_x,
            .leftmost_x = ci->leftmost_x,
            .k_rtl_fill = ci->k_rtl_fill,
            .k_has_timing = ci->k_has_timing,
            .filter_flags = ci->filter.flags,
            .has_nonzero_shadow = ci->has_nonzero_shadow,
            .color_only_split = ci->color_only_split,
            .color_ops_start = ci->color_ops_start,
            .color_ops_count = ci->color_ops_count,
            .c0_x = ci->c0_x,
            .c0_y = ci->c0_y,
            .qr0_x = ci->qr0_x,
            .qr0_y = ci->qr0_y,
            .has_anchor = ci->has_anchor,
        };
        memcpy(runs[i].base_c, ci->base_c, sizeof(runs[i].base_c));
    }
    return runs;
}

static void event_cache_store(ASS_Renderer *priv, const EventCacheKey *k,
                              const RenderContext *state,
                              const EventImages *event_images)
{
    bool run_mode = (state->event_cache_kind == EVENT_CACHE_KARAOKE ||
                     state->event_cache_kind == EVENT_CACHE_COLOR_T ||
                     state->event_cache_kind == EVENT_CACHE_TRANSLATE);

    if (run_mode) {
        if (state->clip_drawing_text.str || state->border_style == 4)
            return;
        if (state->text_info.n_bitmaps > EVENT_CACHE_MAX_RUNS)
            return;
    }

    int n_imgs = 0;
    if (!run_mode) {
        for (ASS_Image *img = event_images->imgs; img; img = img->next) {
            ASS_ImagePriv *ip = (ASS_ImagePriv *) img;
            if (!ip->source && !ip->buffer && !ip->shared_buf && img->w > 0 && img->h > 0)
                return;
            if (++n_imgs > EVENT_CACHE_MAX_IMGS)
                return;
        }
    }

    // For EVENT_CACHE_COLOR_T, compute valid time window if any run merged mismatched ops
    long long valid_t_min = LLONG_MIN;
    long long valid_t_max = LLONG_MAX;
    if (state->event_cache_kind == EVENT_CACHE_COLOR_T) {
        long long tm_now = priv->time - state->event->Start;
        bool any_mismatch = false;
        for (unsigned r = 0; r < state->text_info.n_bitmaps; r++) {
            if (state->text_info.combined_bitmaps[r].anim_merged_mismatch) {
                any_mismatch = true;
                break;
            }
        }
        if (any_mismatch) {
            for (int o = 0; o < state->event_color_ops_len; o++) {
                const ColorAnimOp *op = &state->event_color_ops[o];
                if (op->op >= 3)
                    continue;
                int32_t eff_t2 = op->t2 < op->t1 ? op->t1 : op->t2;
                if (op->t1 > tm_now) {
                    if (op->t1 < valid_t_max)
                        valid_t_max = op->t1;
                } else if (eff_t2 <= tm_now) {
                    if (eff_t2 > valid_t_min)
                        valid_t_min = eff_t2;
                }
            }
            const TextInfo *ti = &state->text_info;
            const GlyphInfo *run_head = NULL;
            for (int g = 0; g < ti->length; g++) {
                const GlyphInfo *gi = &ti->glyphs[g];
                if (gi->starts_new_run)
                    run_head = NULL;
                if (gi->skip)
                    continue;
                if (!run_head) {
                    run_head = gi;
                    continue;
                }
                if (gi->color_ops_start != run_head->color_ops_start ||
                    gi->color_ops_count != run_head->color_ops_count) {
                    const ColorAnimOp *ops_a = state->event_color_ops + run_head->color_ops_start;
                    const ColorAnimOp *ops_b = state->event_color_ops + gi->color_ops_start;
                    int na = run_head->color_ops_count;
                    int nb = gi->color_ops_count;
                    int common = 0;
                    while (common < na && common < nb &&
                           memcmp(&ops_a[common], &ops_b[common], sizeof(ColorAnimOp)) == 0)
                        common++;
                    bool has_static_after = false;
                    for (int o = common; o < na; o++)
                        if (ops_a[o].op >= 3)
                            has_static_after = true;
                    for (int o = common; o < nb; o++)
                        if (ops_b[o].op >= 3)
                            has_static_after = true;
                    int start_o = has_static_after ? 0 : common;
                    for (int o = start_o; o < na; o++) {
                        if (ops_a[o].op < 3 && ops_a[o].t1 <= tm_now && tm_now < ops_a[o].t2)
                            return;
                    }
                    for (int o = start_o; o < nb; o++) {
                        if (ops_b[o].op < 3 && ops_b[o].t1 <= tm_now && tm_now < ops_b[o].t2)
                            return;
                    }
                }
            }
            if (valid_t_min >= valid_t_max)
                return;
        }
    }

    if (!priv->event_cache) {
        priv->event_cache = calloc(EVENT_RENDER_CACHE_SIZE,
                                   sizeof(*priv->event_cache));
        if (!priv->event_cache)
            return;
    }

    unsigned base = ((unsigned) k->key_hash & (EVENT_RENDER_CACHE_SIZE - 1)) & ~3u;
    EventRenderCacheEntry *dst = NULL;
    EventRenderCacheEntry *empty = NULL;
    EventRenderCacheEntry *stale = NULL;
    for (unsigned w = 0; w < 4; w++) {
        EventRenderCacheEntry *cand = &priv->event_cache[base + w];
        if (event_cache_key_matches(cand, k)) {
            dst = cand;
            break;
        }
        if (!empty && cand->kind == EVENT_CACHE_NONE)
            empty = cand;
        if (!stale && priv->frame_seq > 1 && cand->last_frame < priv->frame_seq - 1)
            stale = cand;
    }

    // Fast path: append/update a subpixel phase on an existing EVENT_CACHE_TRANSLATE entry
    if (state->event_cache_kind == EVENT_CACHE_TRANSLATE && dst &&
        dst->kind == EVENT_CACHE_TRANSLATE && dst->translate &&
        dst->cached_fade_zero == (state->fade == 0)) {
        dst->last_frame = priv->frame_seq;
        TranslateCacheData *tr = dst->translate;
        // Avoid pinning additional subpixel phases once composite_cache nears its cap
        // so already-cached phases stay resident without LRU thrashing.
        size_t soft_cap = priv->cache.composite_max_size -
                          (priv->cache.composite_max_size >> 4);
        if (tr->n_phases >= 1 &&
            ass_cache_size(priv->cache.composite_cache) >= soft_cap)
            return;
        int n_runs = 0;
        CachedEventRun *runs = build_cached_event_runs(state, &n_runs);
        if (n_runs > 0 && !runs)
            return;
        int left_margin = priv->settings.left_margin;
        double dx_scr = (state->cached_dev_x - left_margin) * priv->par_scale_x + left_margin;
        double dy_scr = state->cached_dev_y;
        double x64 = dx_scr * 64.0;
        bool x_d6_safe = fabs((x64 - floor(x64)) - 0.5) >= 1e-6;
        int slot;
        if (tr->n_phases < TRANSLATE_MAX_PHASES) {
            slot = tr->n_phases++;
        } else {
            slot = 0;
            for (int p = 1; p < tr->n_phases; p++) {
                if (tr->phases[p].last_frame < tr->phases[slot].last_frame)
                    slot = p;
            }
            translate_phase_release(&tr->phases[slot]);
        }
        tr->phases[slot] = (TranslatePhase) {
            .dx_scr = dx_scr,
            .dy_scr = dy_scr,
            .d6_x = double_to_d6(dx_scr),
            .d6_y = double_to_d6(dy_scr),
            .x_d6_safe = x_d6_safe,
            .last_frame = priv->frame_seq,
            .n_runs = n_runs,
            .runs = runs,
        };
        return;
    }

    CachedEventImg *imgs = NULL;
    size_t shared_bytes = 0;
    CachedEventRun *runs = NULL;
    ColorAnimOp *color_ops = NULL;
    TranslateCacheData *translate = NULL;
    int n_runs = 0;
    int n_color_ops = 0;

    if (state->event_cache_kind == EVENT_CACHE_TRANSLATE) {
        translate = calloc(1, sizeof(*translate));
        if (!translate)
            return;
        int ph_n_runs = 0;
        CachedEventRun *ph_runs = build_cached_event_runs(state, &ph_n_runs);
        if (ph_n_runs > 0 && !ph_runs) {
            free(translate);
            return;
        }
        int left_margin = priv->settings.left_margin;
        double dx_scr = (state->cached_dev_x - left_margin) * priv->par_scale_x + left_margin;
        double dy_scr = state->cached_dev_y;
        double x64 = dx_scr * 64.0;
        translate->translate_flags = (state->has_move_tag ? 1 : 0) |
                                     ((state->evt_type & EVENT_HSCROLL) ? 2 : 0) |
                                     ((state->evt_type & EVENT_VSCROLL) ? 4 : 0);
        translate->scroll_dir = (uint8_t) state->scroll_direction;
        translate->explicit_flag = (uint8_t) (state->explicit != 0);
        translate->move_x1 = state->move_x1;
        translate->move_y1 = state->move_y1;
        translate->move_x2 = state->move_x2;
        translate->move_y2 = state->move_y2;
        translate->move_t1 = state->move_t1;
        translate->move_t2 = state->move_t2;
        translate->scroll_delay_x = state->scroll_delay_x;
        translate->scroll_delay_y = state->scroll_delay_y;
        translate->scroll_y0 = state->scroll_y0;
        translate->scroll_y1 = state->scroll_y1;
        translate->cached_dev_x = state->cached_dev_x;
        translate->cached_dev_y = state->cached_dev_y;
        translate->base_x = state->cached_base_x;
        translate->base_y = state->cached_base_y;
        translate->bbox_w = state->cached_bbox_w;
        translate->bbox_y_min = state->cached_bbox_y_min;
        translate->bbox_y_max = state->cached_bbox_y_max;
        translate->top_offset = state->cached_top_offset;
        translate->left_offset = state->cached_left_offset;
        translate->n_phases = 1;
        translate->phases[0] = (TranslatePhase) {
            .dx_scr = dx_scr,
            .dy_scr = dy_scr,
            .d6_x = double_to_d6(dx_scr),
            .d6_y = double_to_d6(dy_scr),
            .x_d6_safe = fabs((x64 - floor(x64)) - 0.5) >= 1e-6,
            .last_frame = priv->frame_seq,
            .n_runs = ph_n_runs,
            .runs = ph_runs,
        };
    } else if (run_mode) {
        runs = build_cached_event_runs(state, &n_runs);
        if (n_runs > 0 && !runs)
            return;
        if (state->event_cache_kind == EVENT_CACHE_COLOR_T &&
            state->event_color_ops_len > 0) {
            n_color_ops = state->event_color_ops_len;
            color_ops = malloc((size_t) n_color_ops * sizeof(*color_ops));
            if (!color_ops) {
                for (int i = 0; i < n_runs; i++)
                    ass_cache_dec_ref(runs[i].image);
                free(runs);
                return;
            }
            memcpy(color_ops, state->event_color_ops,
                   (size_t) n_color_ops * sizeof(*color_ops));
        }
    } else if (n_imgs > 0) {
        imgs = malloc((size_t) n_imgs * sizeof(*imgs));
        if (!imgs)
            return;
        int idx = 0;
        for (ASS_Image *img = event_images->imgs; img; img = img->next) {
            ASS_ImagePriv *ip = (ASS_ImagePriv *) img;
            SharedBitmapBuf *sb = NULL;
            if (!ip->source && (ip->buffer || ip->shared_buf)) {
                sb = shared_buf_adopt(ip);
                if (!sb) {
                    for (int j = 0; j < idx; j++) {
                        ass_cache_dec_ref(imgs[j].source);
                        shared_buf_dec(imgs[j].shared_buf);
                    }
                    free(imgs);
                    return;
                }
                shared_buf_inc(sb);
                shared_bytes += sb->bytes;
            }
            ass_cache_inc_ref(ip->source);
            imgs[idx++] = (CachedEventImg) {
                .source = ip->source,
                .shared_buf = sb,
                .bitmap = (ip->source || sb) ? img->bitmap : NULL,
                .w = img->w,
                .h = img->h,
                .stride = img->stride,
                .dst_x = img->dst_x,
                .dst_y = img->dst_y,
                .color = img->color,
                .base_color = ip->base_color,
                .type = img->type,
            };
        }
    }

    if (!dst)
        dst = empty ? empty :
              stale ? stale :
              &priv->event_cache[base + (priv->event_cache_evict++ & 3u)];

    event_cache_entry_release(priv, dst);
    dst->key_hash = k->key_hash;
    dst->style_fp = k->style_fp;
    dst->text_hash = k->text_hash;
    dst->text_head = k->text_head;
    dst->text_tail = k->text_tail;
    dst->effect_hash = k->effect_hash;
    dst->last_frame = priv->frame_seq;
    dst->text_len = k->text_len;
    dst->effect_len = k->effect_len;
    dst->shared_bytes = shared_bytes;
    priv->event_cache_shared_bytes += shared_bytes;
    dst->start = k->start;
    dst->duration = k->duration;
    dst->margin_l = k->margin_l;
    dst->margin_r = k->margin_r;
    dst->margin_v = k->margin_v;
    dst->top = event_images->top;
    dst->height = event_images->height;
    dst->left = event_images->left;
    dst->width = event_images->width;
    dst->detect_collisions = event_images->detect_collisions;
    dst->shift_direction = event_images->shift_direction;
    dst->kind = state->event_cache_kind;
    dst->has_fade = state->event_has_fade;
    dst->cached_fade_zero = (state->fade == 0);
    dst->fade_a1 = state->fade_a1;
    dst->fade_a2 = state->fade_a2;
    dst->fade_a3 = state->fade_a3;
    dst->fade_t1 = state->fade_t1;
    dst->fade_t2 = state->fade_t2;
    dst->fade_t3 = state->fade_t3;
    dst->fade_t4 = state->fade_t4;
    dst->n_imgs = n_imgs;
    dst->imgs = imgs;
    dst->clip_x0 = state->clip_x0;
    dst->clip_y0 = state->clip_y0;
    dst->clip_x1 = state->clip_x1;
    dst->clip_y1 = state->clip_y1;
    dst->clip_mode = state->clip_mode;
    dst->border_style = state->border_style;
    dst->n_runs = n_runs;
    dst->runs = runs;
    memcpy(dst->color_init_c, state->color_init_c, sizeof(dst->color_init_c));
    dst->n_color_ops = n_color_ops;
    dst->color_ops = color_ops;
    dst->valid_t_min = valid_t_min;
    dst->valid_t_max = valid_t_max;
    dst->translate = translate;
}

/**
 * \brief Main ass rendering function, glues everything together
 * \param event event to render
 * \param event_images struct containing resulting images, will also be initialized
 * Process event, appending resulting ASS_Image's to images_root.
 */
static bool
ass_render_event(RenderContext *state, ASS_Event *event,
                 EventImages *event_images)
{
    ASS_Renderer *render_priv = state->renderer;
    if (event->Style < 0 || event->Style >= render_priv->track->n_styles) {
        ass_msg(render_priv->library, MSGL_WARN, "No style found");
        return false;
    }
    if (!event->Text) {
        ass_msg(render_priv->library, MSGL_WARN, "Empty event");
        return false;
    }

    EventCacheKey cache_key = {0};
    uint64_t style_fp = 0;
    bool have_cache_key = false;
    bool can_use_cache = !render_priv->glyph_run_callback &&
                         render_priv->cache.composite_max_size >= MEGABYTE;
    if (can_use_cache) {
        style_fp = get_style_fingerprint(render_priv, event->Style);
        if (!style_fp) {
            can_use_cache = false;
        } else if (render_priv->event_cache) {
            compute_event_cache_key(render_priv, event, style_fp, &cache_key);
            have_cache_key = true;
            if (event_cache_replay(render_priv, event, &cache_key, event_images))
                return true;
        }
    }

    free_render_context(state);
    init_render_context(state, event);

    if (!parse_events(state, event))
        return false;

    TextInfo *text_info = &state->text_info;
    if (text_info->length == 0) {
        // no valid symbols in the event; this can be smth like {comment}
        free_render_context(state);
        return false;
    }

    split_style_runs(state);

    // Find shape runs and shape text
    ass_shaper_set_base_direction(state->shaper,
            ass_resolve_base_direction(state->font_encoding));
    ass_shaper_find_runs(state->shaper, render_priv, text_info->glyphs,
            text_info->length);
    if (render_priv->fonts_deferred) {
        free_render_context(state);
        return false;
    }
    if (!ass_shaper_shape(state->shaper, text_info)) {
        ass_msg(render_priv->library, MSGL_ERR, "Failed to shape text");
        free_render_context(state);
        return false;
    }

    retrieve_glyphs(state);

    preliminary_layout(state);

    int valign = state->alignment & 12;

    int MarginL =
        (event->MarginL) ? event->MarginL : state->style->MarginL;
    int MarginR =
        (event->MarginR) ? event->MarginR : state->style->MarginR;
    int MarginV =
        (event->MarginV) ? event->MarginV : state->style->MarginV;

    // calculate max length of a line
    double max_text_width =
        x2scr_right(state, render_priv->track->PlayResX - MarginR) -
        x2scr_left(state, MarginL);

    // wrap lines
    wrap_lines_smart(state, max_text_width);

    // depends on glyph x coordinates being monotonous within runs, so it should be done before reorder
    ass_process_karaoke_effects(state);

    reorder_text(state);

    align_lines(state, max_text_width);

    // determine text bounding box
    ASS_DRect bbox;
    compute_string_bbox(text_info, &bbox);

    apply_baseline_shear(state);

    // determine device coordinates for text
    double device_x = 0;
    double device_y = 0;

    // handle positioned events first: an event can be both positioned and
    // scrolling, and the scrolling effect overrides the position on one axis
    state->cached_base_x = 0;
    state->cached_base_y = 0;
    state->cached_bbox_w = bbox.x_max - bbox.x_min;
    state->cached_bbox_y_min = bbox.y_min;
    state->cached_bbox_y_max = bbox.y_max;
    if (state->evt_type & EVENT_POSITIONED) {
        double base_x = 0;
        double base_y = 0;
        get_base_point(&bbox, state->alignment, &base_x, &base_y);
        state->cached_base_x = base_x;
        state->cached_base_y = base_y;
        device_x =
            x2scr_pos(render_priv, state->pos_x) - base_x;
        device_y =
            y2scr_pos(render_priv, state->pos_y) - base_y;
    }

    // x coordinate
    if (state->evt_type & EVENT_HSCROLL) {
        if (state->scroll_direction == SCROLL_RL)
            device_x =
                x2scr_pos(render_priv,
                      render_priv->track->PlayResX -
                      state->scroll_shift);
        else if (state->scroll_direction == SCROLL_LR)
            device_x =
                x2scr_pos(render_priv, state->scroll_shift) -
                (bbox.x_max - bbox.x_min);
    } else if (!(state->evt_type & EVENT_POSITIONED)) {
        device_x = x2scr_left(state, MarginL);
    }

    // y coordinate
    if (state->evt_type & EVENT_VSCROLL) {
        if (state->scroll_direction == SCROLL_TB)
            device_y =
                y2scr(state,
                      state->scroll_y0 +
                      state->scroll_shift) -
                bbox.y_max;
        else if (state->scroll_direction == SCROLL_BT)
            device_y =
                y2scr(state,
                      state->scroll_y1 -
                      state->scroll_shift) -
                bbox.y_min;
    } else if (!(state->evt_type & EVENT_POSITIONED)) {
        if (valign == VALIGN_TOP) {     // toptitle
            device_y =
                y2scr_top(state,
                          MarginV) + text_info->lines[0].asc;
        } else if (valign == VALIGN_CENTER) {   // midtitle
            double scr_y =
                y2scr(state, render_priv->track->PlayResY / 2.0);
            device_y = scr_y - (bbox.y_max + bbox.y_min) / 2.0;
        } else {                // subtitle
            double line_pos = state->explicit ?
                0 : render_priv->settings.line_position;
            double scr_top, scr_bottom, scr_y0;
            if (valign != VALIGN_SUB)
                ass_msg(render_priv->library, MSGL_V,
                       "Invalid valign, assuming 0 (subtitle)");
            scr_bottom =
                y2scr_sub(state,
                          render_priv->track->PlayResY - MarginV);
            scr_top = y2scr_top(state, 0); //xxx not always 0?
            device_y = scr_bottom + (scr_top - scr_bottom) * line_pos / 100.0;
            device_y -= text_info->height;
            device_y += text_info->lines[0].asc;
            // clip to top to avoid confusion if line_position is very high,
            // turning the subtitle into a toptitle
            // also, don't change behavior if line_position is not used
            scr_y0 = scr_top + text_info->lines[0].asc;
            if (device_y < scr_y0 && line_pos > 0) {
                device_y = scr_y0;
            }
        }
    }

    // fix clip coordinates
    if (state->explicit || !render_priv->settings.use_margins) {
        state->clip_x0 =
            lround(x2scr_pos_scaled(render_priv, state->clip_x0));
        state->clip_x1 =
            lround(x2scr_pos_scaled(render_priv, state->clip_x1));
        state->clip_y0 =
            lround(y2scr_pos(render_priv, state->clip_y0));
        state->clip_y1 =
            lround(y2scr_pos(render_priv, state->clip_y1));

        if (state->explicit) {
            // we still need to clip against screen boundaries
            int zx = render_priv->settings.left_margin;
            int zy = render_priv->settings.top_margin;
            int sx = zx + render_priv->frame_content_width;
            int sy = zy + render_priv->frame_content_height;

            state->clip_x0 = FFMAX(state->clip_x0, zx);
            state->clip_y0 = FFMAX(state->clip_y0, zy);
            state->clip_x1 = FFMIN(state->clip_x1, sx);
            state->clip_y1 = FFMIN(state->clip_y1, sy);
        }
    } else {
        // no \clip (explicit==0) and use_margins => only clip to screen with margins
        state->clip_x0 = 0;
        state->clip_y0 = 0;
        state->clip_x1 = render_priv->settings.frame_width;
        state->clip_y1 = render_priv->settings.frame_height;
    }

    if (state->evt_type & EVENT_VSCROLL) {
        int y0 = lround(y2scr_pos(render_priv, state->scroll_y0));
        int y1 = lround(y2scr_pos(render_priv, state->scroll_y1));

        state->clip_y0 = FFMAX(state->clip_y0, y0);
        state->clip_y1 = FFMIN(state->clip_y1, y1);
    }

    calculate_rotation_params(state, &bbox, device_x, device_y);

    if (render_priv->glyph_run_callback) {
        int device_x_d6 = double_to_d6(device_x);
        int device_y_d6 = double_to_d6(device_y);
        for (int i = 0; i < text_info->length; i++) {
            GlyphInfo *info = text_info->glyphs + i;
            if (info->skip)
                continue;
            for (GlyphInfo *cur = info; cur; cur = cur->next) {
                render_priv->glyph_run_callback(
                    render_priv->glyph_run_callback_user_data,
                    event,
                    i,
                    cur->font->hb_fonts[cur->face_index],
                    cur->face_index,
                    cur->glyph_index,
                    d6_to_double(cur->pos.x + device_x_d6),
                    d6_to_double(cur->pos.y + device_y_d6),
                    d6_to_double(cur->cluster_advance.x),
                    d6_to_double(cur->cluster_advance.y),
                    cur->font->faces[cur->face_index]->units_per_EM ?
                        cur->font_size * cur->scale_x /
                            cur->font->faces[cur->face_index]->units_per_EM :
                        0.0,
                    cur->font->faces[cur->face_index]->units_per_EM ?
                        cur->font_size * cur->scale_y /
                            cur->font->faces[cur->face_index]->units_per_EM :
                        0.0,
                    cur->c[0],
                    cur->c[2],
                    cur->c[3],
                    cur->border_x,
                    cur->border_y,
                    cur->shadow_x,
                    cur->shadow_y,
                    cur->blur);
            }
        }
    }

    state->cached_dev_x = device_x;
    state->cached_dev_y = device_y;
    state->cached_top_offset = -text_info->lines[0].asc - text_info->border_top;
    state->cached_left_offset = bbox.x_min * render_priv->par_scale_x - text_info->border_x + 0.5;
    if (state->evt_type & (EVENT_HSCROLL | EVENT_VSCROLL)) {
        if (state->event_cache_kind == EVENT_CACHE_STATIC ||
            state->event_cache_kind == EVENT_CACHE_FAD_ONLY ||
            state->event_cache_kind == EVENT_CACHE_TRANSLATE)
            state->event_cache_kind = EVENT_CACHE_TRANSLATE;
        else
            state->event_cache_kind = EVENT_CACHE_NONE;
    }
    if (state->event_cache_kind == EVENT_CACHE_TRANSLATE) {
        for (int i = 0; i < text_info->length; i++) {
            const GlyphInfo *gi = &text_info->glyphs[i];
            if (gi->frx != 0.0 || gi->fry != 0.0 ||
                (state->have_origin &&
                 (gi->frz != 0.0 || gi->fax != 0.0 || gi->fay != 0.0))) {
                state->event_cache_kind = EVENT_CACHE_NONE;
                break;
            }
        }
    }

    render_and_combine_glyphs(state, event_images->repeated_text, device_x, device_y);

    memset(event_images, 0, sizeof(*event_images));
    // VSFilter does *not* shift lines with a border > margin to be within the
    // frame, so negative values for top and left may occur
    event_images->top = device_y - text_info->lines[0].asc - text_info->border_top;
    event_images->height =
        text_info->height + text_info->border_bottom + text_info->border_top;
    event_images->left =
        (device_x + bbox.x_min) * render_priv->par_scale_x - text_info->border_x + 0.5;
    event_images->width =
        (bbox.x_max - bbox.x_min) * render_priv->par_scale_x
        + 2 * text_info->border_x + 0.5;
    event_images->detect_collisions = state->detect_collisions;
    event_images->shift_direction = (valign == VALIGN_SUB) ? -1 : 1;
    event_images->event = event;
    unsigned prev_batch_events = render_priv->batch ? render_priv->batch->n_events : 0;
    render_event_bitmaps(state, event_images);

    if (state->border_style == 4)
        add_background(state, event_images);

    bool batch_deferred = render_priv->batch &&
                          render_priv->batch->n_events > prev_batch_events;
    if (can_use_cache && !batch_deferred &&
        state->event_cache_kind != EVENT_CACHE_NONE) {
        if (!have_cache_key)
            compute_event_cache_key(render_priv, event, style_fp, &cache_key);
        event_cache_store(render_priv, &cache_key, state, event_images);
    }

    ass_shaper_cleanup(state->shaper, text_info);
    free_render_context(state);

    return true;
}

/**
 * \brief Check cache limits and reset cache if they are exceeded
 */
static void check_cache_limits(ASS_Renderer *priv, CacheStore *cache)
{
    ass_cache_cut(cache->composite_cache, cache->composite_max_size);
    if (ass_cache_size(cache->composite_cache) > cache->composite_max_size ||
        priv->event_cache_shared_bytes > cache->composite_max_size / 2)
        ass_event_cache_prune_stale(priv);
    if (ass_cache_size(cache->composite_cache) > cache->composite_max_size ||
        priv->event_cache_shared_bytes > cache->composite_max_size) {
        ass_event_cache_clear(priv);
        ass_cache_cut(cache->composite_cache, cache->composite_max_size);
    }
    ass_cache_cut(cache->bitmap_cache, cache->bitmap_max_size);
    ass_cache_cut(cache->outline_cache, cache->glyph_max);
}

static void setup_shaper(ASS_Shaper *shaper, ASS_Renderer *render_priv)
{
    ASS_Track *track = render_priv->track;

    ass_shaper_set_kerning(shaper, track->Kerning);
    ass_shaper_set_language(shaper, track->Language);
    ass_shaper_set_level(shaper, render_priv->settings.shaper);
#ifdef USE_FRIBIDI_EX_API
    ass_shaper_set_bidi_brackets(shaper,
            track->parser_priv->feature_flags & FEATURE_MASK(ASS_FEATURE_BIDI_BRACKETS));
#endif
    ass_shaper_set_whole_text_layout(shaper,
            track->parser_priv->feature_flags & FEATURE_MASK(ASS_FEATURE_WHOLE_TEXT_LAYOUT));
}

/**
 * \brief Start a new frame
 */
static bool
ass_start_frame(ASS_Renderer *render_priv, ASS_Track *track,
                long long now)
{
    if (!render_priv->settings.frame_width
        && !render_priv->settings.frame_height)
        return false;               // library not initialized

    if (!render_priv->frame_content_width || !render_priv->frame_content_height)
        return false;               // invalid video rectangle

    if (!render_priv->fontselect)
        return false;

    if (render_priv->library != track->library)
        return false;

    if (track->n_events == 0)
        return false;               // nothing to do

    render_priv->track = track;
    render_priv->time = now;

    ass_lazy_track_init(render_priv->library, render_priv->track);

    if (render_priv->library->num_fontdata != render_priv->num_emfonts) {
        assert(render_priv->library->num_fontdata > render_priv->num_emfonts);
        render_priv->num_emfonts = ass_update_embedded_fonts(
            render_priv->fontselect, render_priv->num_emfonts);
    }

    setup_shaper(render_priv->state.shaper, render_priv);

    // PAR correction
    double par = render_priv->settings.par;
    bool lr_track = track->LayoutResX > 0 && track->LayoutResY > 0;
    if (par == 0. || lr_track) {
        if (render_priv->frame_content_width && render_priv->frame_content_height && (lr_track ||
                (render_priv->settings.storage_width && render_priv->settings.storage_height))) {
            double dar = ((double) render_priv->frame_content_width) /
                         render_priv->frame_content_height;
            ASS_Vector layout_res = ass_layout_res(render_priv);
            double sar = ((double) layout_res.x) / layout_res.y;
            par = dar / sar;
        } else
            par = 1.0;
    }
    render_priv->par_scale_x = par;

    render_priv->frame_seq++;
    uint64_t state_hash = compute_frame_state_hash(render_priv, track);
    if (state_hash != render_priv->event_cache_state_hash) {
        ass_event_cache_clear(render_priv);
        render_priv->event_cache_state_hash = state_hash;
    }
    render_priv->frame_state_hash = state_hash;

    render_priv->prev_images_root = render_priv->images_root;
    render_priv->images_root = NULL;
    render_priv->prev_clip_cursor = render_priv->prev_images_root;

    check_cache_limits(render_priv, &render_priv->cache);

    return true;
}

static int cmp_event_layer(const void *p1, const void *p2)
{
    ASS_Event *e1 = ((EventImages *) p1)->event;
    ASS_Event *e2 = ((EventImages *) p2)->event;
    if (e1->Layer < e2->Layer)
        return -1;
    if (e1->Layer > e2->Layer)
        return 1;
    if (e1->ReadOrder < e2->ReadOrder)
        return -1;
    if (e1->ReadOrder > e2->ReadOrder)
        return 1;
    return 0;
}

static ASS_RenderPriv *get_render_priv(ASS_Renderer *render_priv,
                                       ASS_Event *event)
{
    if (!event->render_priv) {
        event->render_priv = calloc(1, sizeof(ASS_RenderPriv));
        if (!event->render_priv)
            return NULL;
    }
    unsigned layout_epoch = render_priv->track->parser_priv->layout_epoch;
    if (render_priv->render_id != event->render_priv->render_id ||
            layout_epoch != event->render_priv->layout_epoch) {
        memset(event->render_priv, 0, sizeof(ASS_RenderPriv));
        event->render_priv->render_id = render_priv->render_id;
        event->render_priv->layout_epoch = layout_epoch;
    }

    return event->render_priv;
}

static int overlap(Rect *s1, Rect *s2)
{
    if (s1->y0 >= s2->y1 || s2->y0 >= s1->y1 ||
        s1->x0 >= s2->x1 || s2->x0 >= s1->x1)
        return 0;
    return 1;
}

static int cmp_rect_y0(const void *p1, const void *p2)
{
    return ((Rect *) p1)->y0 - ((Rect *) p2)->y0;
}

static void
shift_event(ASS_Renderer *render_priv, EventImages *ei, int shift)
{
    ASS_Image *cur = ei->imgs;
    while (cur) {
        cur->dst_y += shift;
        // clip top and bottom
        if (cur->dst_y < 0) {
            int clip = -cur->dst_y;
            cur->h -= clip;
            cur->bitmap += clip * cur->stride;
            cur->dst_y = 0;
        }
        if (cur->dst_y + cur->h >= render_priv->height) {
            int clip = cur->dst_y + cur->h - render_priv->height;
            cur->h -= clip;
        }
        if (cur->h <= 0) {
            cur->h = 0;
            cur->dst_y = 0;
        }
        cur = cur->next;
    }
    ei->top += shift;
}

// dir: 1 - move down
//      -1 - move up
static int fit_rect(Rect *s, Rect *fixed, int *cnt, int dir)
{
    int i;
    int shift = 0;
    int n = *cnt;

    if (dir == 1) {             // move down
        for (i = 0; i < n; ++i) {
            if (fixed[i].y0 >= s->y1 + shift)
                break;
            if (s->y0 + shift >= fixed[i].y1 ||
                s->x1 <= fixed[i].x0 || s->x0 >= fixed[i].x1)
                continue;
            shift = fixed[i].y1 - s->y0;
        }
    } else {                    // dir == -1, move up
        int lo = 0, hi = n;
        while (lo < hi) {
            int mid = lo + ((hi - lo) >> 1);
            if (fixed[mid].y0 < s->y1)
                lo = mid + 1;
            else
                hi = mid;
        }
        for (i = lo - 1; i >= 0; --i) {
            if (s->y1 + shift <= fixed[i].y0 || s->y0 + shift >= fixed[i].y1 ||
                s->x1 <= fixed[i].x0 || s->x0 >= fixed[i].x1)
                continue;
            shift = fixed[i].y0 - s->y1;
        }
    }

    // fixed[] is sorted by y0, insert after any entries with equal y0;
    // the order among equal y0 does not affect the shifts computed above
    Rect r = {
        .x0 = s->x0, .y0 = s->y0 + shift,
        .x1 = s->x1, .y1 = s->y1 + shift,
    };
    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (fixed[mid].y0 <= r.y0)
            lo = mid + 1;
        else
            hi = mid;
    }
    memmove(fixed + lo + 1, fixed + lo, (n - lo) * sizeof(*fixed));
    fixed[lo] = r;
    (*cnt)++;

    return shift;
}

/**
 * \brief Return room for the placed rectangles of the colliding events in
 * imgs[0..cnt), or NULL if there are none or allocation fails.
 */
static Rect *get_collision_scratch(ASS_Renderer *render_priv,
                                   EventImages *imgs, int cnt)
{
    int participants = 0;
    for (int i = 0; i < cnt; i++) {
        if (imgs[i].detect_collisions && imgs[i].height && imgs[i].width)
            participants++;
    }
    if (!participants)
        return NULL;

    if (participants > render_priv->collision_scratch_size) {
        Rect *scratch = ass_realloc_array(render_priv->collision_scratch,
                                          participants, sizeof(*scratch));
        if (!scratch)
            return NULL;
        render_priv->collision_scratch = scratch;
        render_priv->collision_scratch_size = participants;
    }
    return render_priv->collision_scratch;
}

/**
 * \brief Place colliding events as fix_collisions places them on a track
 * without placement history, without reading or writing event render_priv.
 */
static void
fix_collisions_fresh(ASS_Renderer *render_priv, EventImages *imgs, int cnt)
{
    Rect *used = get_collision_scratch(render_priv, imgs, cnt);
    if (!used)
        return;

    int cnt_used = 0;
    for (int i = 0; i < cnt; ++i) {
        if (!imgs[i].detect_collisions || !imgs[i].height || !imgs[i].width)
            continue;
        Rect s;
        s.y0 = imgs[i].top;
        s.y1 = imgs[i].top + imgs[i].height;
        s.x0 = imgs[i].left;
        s.x1 = imgs[i].left + imgs[i].width;
        int shift = fit_rect(&s, used, &cnt_used, imgs[i].shift_direction);
        if (shift)
            shift_event(render_priv, imgs + i, shift);
    }
}

static inline int floor_div32(int v)
{
    return v >= 0 ? (v / 32) : -(((-1 - v) / 32) + 1);
}

static void
fix_collisions(ASS_Renderer *render_priv, EventImages *imgs, int cnt)
{
    Rect *used = get_collision_scratch(render_priv, imgs, cnt);
    if (!used)
        return;

    int cnt_used = 0;
    int i, j;

    // fill used[] with fixed events; use 128 modular Y-strip buckets when cnt > 32
    enum { COLL_BUCKETS = 128 };
    int bhead[COLL_BUCKETS];
    int *bnext = NULL;
    int *bidx = NULL;
    size_t bcap = 0, blen = 0;
    bool use_buckets = (cnt > 32);
    if (use_buckets) {
        for (int b = 0; b < COLL_BUCKETS; b++)
            bhead[b] = -1;
        bcap = (size_t) cnt * 2;
        bnext = malloc(bcap * sizeof(*bnext));
        bidx = malloc(bcap * sizeof(*bidx));
        if (!bnext || !bidx) {
            free(bnext);
            free(bidx);
            bnext = bidx = NULL;
            use_buckets = false;
        }
    }

    for (i = 0; i < cnt; ++i) {
        ASS_RenderPriv *priv;
        // VSFilter considers events colliding if their intersections area is non-zero,
        // zero-area events are therefore effectively fixed as well
        if (!imgs[i].detect_collisions || !imgs[i].height  || !imgs[i].width)
            continue;
        priv = get_render_priv(render_priv, imgs[i].event);
        if (priv && priv->height > 0) { // it's a fixed event
            Rect s;
            s.y0 = priv->top;
            s.y1 = priv->top + priv->height;
            s.x0 = priv->left;
            s.x1 = priv->left + priv->width;
            if (priv->height != imgs[i].height) {       // no, it's not
                ass_msg(render_priv->library, MSGL_WARN,
                        "Event height has changed");
                priv->top = 0;
                priv->height = 0;
                priv->left = 0;
                priv->width = 0;
            }
            if (priv->height > 0) {
                if (use_buckets) {
                    int b0 = floor_div32(s.y0);
                    int b1 = floor_div32(s.y1 - 1);
                    unsigned span = (unsigned) b1 - (unsigned) b0;
                    if (span >= COLL_BUCKETS) {
                        b0 = 0;
                        span = COLL_BUCKETS - 1;
                    }
                    bool hit = false;
                    for (unsigned d = 0; d <= span && !hit; d++) {
                        unsigned b = ((unsigned) b0 + d) & (COLL_BUCKETS - 1);
                        for (int node = bhead[b]; node != -1; node = bnext[node]) {
                            if (overlap(&s, used + bidx[node])) {
                                priv->top = 0;
                                priv->height = 0;
                                priv->left = 0;
                                priv->width = 0;
                                hit = true;
                                break;
                            }
                        }
                    }
                } else {
                    for (j = 0; j < cnt_used; ++j) {
                        if (overlap(&s, used + j)) {    // no, it's not
                            priv->top = 0;
                            priv->height = 0;
                            priv->left = 0;
                            priv->width = 0;
                            break;
                        }
                    }
                }
            }
            if (priv->height > 0) {     // still a fixed event
                int uidx = cnt_used;
                used[uidx].y0 = priv->top;
                used[uidx].y1 = priv->top + priv->height;
                used[uidx].x0 = priv->left;
                used[uidx].x1 = priv->left + priv->width;
                cnt_used++;
                if (use_buckets) {
                    int b0 = floor_div32(used[uidx].y0);
                    int b1 = floor_div32(used[uidx].y1 - 1);
                    unsigned span = (unsigned) b1 - (unsigned) b0;
                    if (span >= COLL_BUCKETS) {
                        b0 = 0;
                        span = COLL_BUCKETS - 1;
                    }
                    for (unsigned d = 0; d <= span; d++) {
                        unsigned b = ((unsigned) b0 + d) & (COLL_BUCKETS - 1);
                        if (blen >= bcap) {
                            size_t ncap = bcap * 2;
                            int *nn = ncap > bcap ? realloc(bnext, ncap * sizeof(*nn)) : NULL;
                            int *ni = ncap > bcap ? realloc(bidx, ncap * sizeof(*ni)) : NULL;
                            if (!nn || !ni) {
                                free(nn ? nn : bnext);
                                free(ni ? ni : bidx);
                                bnext = bidx = NULL;
                                use_buckets = false;
                                break;
                            }
                            bnext = nn;
                            bidx = ni;
                            bcap = ncap;
                        }
                        bidx[blen] = uidx;
                        bnext[blen] = bhead[b];
                        bhead[b] = (int) blen++;
                    }
                }
                shift_event(render_priv, imgs + i, priv->top - imgs[i].top);
            }
        }
    }
    free(bnext);
    free(bidx);
    qsort(used, cnt_used, sizeof(*used), cmp_rect_y0);

    // try to fit other events in free spaces
    for (i = 0; i < cnt; ++i) {
        ASS_RenderPriv *priv;
        if (!imgs[i].detect_collisions || !imgs[i].height  || !imgs[i].width)
            continue;
        priv = get_render_priv(render_priv, imgs[i].event);
        if (priv && priv->height == 0) {        // not a fixed event
            int shift;
            Rect s;
            s.y0 = imgs[i].top;
            s.y1 = imgs[i].top + imgs[i].height;
            s.x0 = imgs[i].left;
            s.x1 = imgs[i].left + imgs[i].width;
            shift = fit_rect(&s, used, &cnt_used, imgs[i].shift_direction);
            if (shift)
                shift_event(render_priv, imgs + i, shift);
            // make it fixed
            priv->top = imgs[i].top;
            priv->height = imgs[i].height;
            priv->left = imgs[i].left;
            priv->width = imgs[i].width;
        }

    }
}

/**
 * \brief compare two images
 * \param i1 first image
 * \param i2 second image
 * \return 0 if identical, 1 if different positions, 2 if different content
 */
static int ass_image_compare(ASS_Image *i1, ASS_Image *i2)
{
    if (i1->w != i2->w)
        return 2;
    if (i1->h != i2->h)
        return 2;
    if (i1->stride != i2->stride)
        return 2;
    if (i1->color != i2->color)
        return 2;
    if (i1->bitmap != i2->bitmap)
        return 2;
    if (i1->dst_x != i2->dst_x)
        return 1;
    if (i1->dst_y != i2->dst_y)
        return 1;
    return 0;
}

/**
 * \brief compare current and previous image list
 * \param priv library handle
 * \return 0 if identical, 1 if different positions, 2 if different content
 */
static int ass_detect_change(ASS_Renderer *priv)
{
    ASS_Image *img, *img2;
    int diff;

    img = priv->prev_images_root;
    img2 = priv->images_root;
    diff = 0;
    while (img && diff < 2) {
        ASS_Image *next, *next2;
        next = img->next;
        if (img2) {
            int d = ass_image_compare(img, img2);
            if (d > diff)
                diff = d;
            next2 = img2->next;
        } else {
            // previous list is shorter
            diff = 2;
            break;
        }
        img = next;
        img2 = next2;
    }

    // is the previous list longer?
    if (img2)
        diff = 2;

    return diff;
}

/**
 * \brief release a single image.
 * \param render_priv renderer whose pool receives the freed node
 * \param img image as returned by ass_render_frame().
 *        Drops img's bitmap and cache reference and returns the node
 *        to the renderer's pool. The rest of the list is not released.
 * \return img->next
 * Should not be called outside of ass_frame_unref
 * once the image list's refcounting is set up.
 */
static ASS_Image *ass_free_image(ASS_Renderer *render_priv, ASS_Image *img) {
    ASS_Image *next = img->next;

    ASS_ImagePriv *priv = (ASS_ImagePriv *) img;
    // Image nodes go back to the event shard that allocates them
    render_priv = priv->owner;
    ass_cache_dec_ref(priv->source);
    ass_aligned_free(priv->buffer);
    shared_buf_dec(priv->shared_buf);
    priv->shared_buf = NULL;
    priv->result.next = (ASS_Image *) render_priv->image_pool;
    render_priv->image_pool = priv;
    ASAN_POISON_MEMORY_REGION(priv, sizeof(*priv));

    return next;
}

#define EVENT_SORT_MIN_EVENTS (EVENT_BLOCK_SIZE * 4)

static inline bool event_start_less(const ASS_Event *events, int a, int b)
{
    long long sa = events[a].Start;
    long long sb = events[b].Start;
    return sa != sb ? sa < sb : a < b;
}

static void sift_down_eids_by_start(const ASS_Event *events, int *eids,
                                    size_t root, size_t n)
{
    int v = eids[root];
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= n)
            break;
        if (child + 1 < n && event_start_less(events, eids[child], eids[child + 1]))
            child++;
        if (!event_start_less(events, v, eids[child]))
            break;
        eids[root] = eids[child];
        root = child;
    }
    eids[root] = v;
}

static void sort_eids_by_start(const ASS_Event *events, int *eids, int count)
{
    if (count < 2)
        return;

    bool fits_u32 = count >= 256;
    if (fits_u32) {
        for (int i = 0; i < count; i++) {
            long long s = events[eids[i]].Start;
            if (s < 0 || s > 0xFFFFFFFFLL) {
                fits_u32 = false;
                break;
            }
        }
    }

    if (fits_u32) {
        int *tmp = malloc((size_t) count * sizeof(*tmp));
        if (tmp) {
            int *src = eids;
            int *dst = tmp;
            for (int shift = 0; shift < 32; shift += 8) {
                size_t hist[256] = {0};
                for (int i = 0; i < count; i++)
                    hist[((uint32_t) events[src[i]].Start >> shift) & 0xFFu]++;
                bool single_bucket = false;
                for (int b = 0; b < 256; b++) {
                    if (hist[b] == (size_t) count) {
                        single_bucket = true;
                        break;
                    }
                }
                if (single_bucket)
                    continue;
                size_t sum = 0;
                for (int b = 0; b < 256; b++) {
                    size_t c = hist[b];
                    hist[b] = sum;
                    sum += c;
                }
                for (int i = 0; i < count; i++) {
                    uint32_t bucket = ((uint32_t) events[src[i]].Start >> shift) & 0xFFu;
                    dst[hist[bucket]++] = src[i];
                }
                int *swap = src;
                src = dst;
                dst = swap;
            }
            if (src != eids)
                memcpy(eids, src, (size_t) count * sizeof(*eids));
            free(tmp);
            return;
        }
    }

    size_t n = (size_t) count;
    for (size_t i = n / 2; i-- > 0;)
        sift_down_eids_by_start(events, eids, i, n);
    for (size_t end = n - 1; end > 0; end--) {
        int top = eids[0];
        eids[0] = eids[end];
        eids[end] = top;
        sift_down_eids_by_start(events, eids, 0, end);
    }
}

static void sort_active_eids(int *eids, int n)
{
    if (n < 2)
        return;
    if (n <= 32) {
        for (int i = 1; i < n; i++) {
            int v = eids[i];
            int j = i;
            while (j > 0 && eids[j - 1] > v) {
                eids[j] = eids[j - 1];
                j--;
            }
            eids[j] = v;
        }
        return;
    }
    size_t sz = (size_t) n;
    for (size_t i = sz / 2; i-- > 0;) {
        size_t root = i;
        int v = eids[root];
        for (;;) {
            size_t child = 2 * root + 1;
            if (child >= sz)
                break;
            if (child + 1 < sz && eids[child + 1] > eids[child])
                child++;
            if (eids[child] <= v)
                break;
            eids[root] = eids[child];
            root = child;
        }
        eids[root] = v;
    }
    for (size_t end = sz - 1; end > 0; end--) {
        int top = eids[0];
        eids[0] = eids[end];
        eids[end] = top;
        size_t root = 0;
        int v = eids[0];
        for (;;) {
            size_t child = 2 * root + 1;
            if (child >= end)
                break;
            if (child + 1 < end && eids[child + 1] > eids[child])
                child++;
            if (eids[child] <= v)
                break;
            eids[root] = eids[child];
            root = child;
        }
        eids[root] = v;
    }
}

static bool ensure_event_blocks_cap(ASS_ParserPriv *parser_priv, int n_blocks)
{
    if (n_blocks <= parser_priv->event_block_cap)
        return true;
    int doubled = parser_priv->event_block_cap <= INT_MAX / 2
                      ? parser_priv->event_block_cap * 2
                      : INT_MAX;
    int new_cap = FFMAX(n_blocks, doubled);
    long long *start = ass_realloc_array(parser_priv->event_block_start,
                                         new_cap, sizeof(*start));
    if (!start)
        return false;
    parser_priv->event_block_start = start;
    long long *end = ass_realloc_array(parser_priv->event_block_end,
                                       new_cap, sizeof(*end));
    if (!end)
        return false;
    parser_priv->event_block_end = end;
    long long *min_end = ass_realloc_array(parser_priv->event_block_min_end,
                                           new_cap, sizeof(*min_end));
    if (!min_end)
        return false;
    parser_priv->event_block_min_end = min_end;
    long long *pmax = ass_realloc_array(parser_priv->event_block_prefix_max_end,
                                        new_cap, sizeof(*pmax));
    if (!pmax)
        return false;
    parser_priv->event_block_prefix_max_end = pmax;
    parser_priv->event_block_cap = new_cap;
    return true;
}

/**
 * \brief Bring the per-block event timing summaries up to date.
 * Sorted tracks without long-duration outliers stay on the O(N) direct path
 * with O(log N) binary-search bounds (and abs_eid indexing for O(1) prefix
 * pruning). Unsorted, interleaved, or watermark-bearing tracks build a
 * Start-sorted index with outliers partitioned out.
 * \return false if the summaries could not be allocated
 */
bool ass_update_event_blocks(ASS_Track *track)
{
    ASS_ParserPriv *parser_priv = track->parser_priv;
    int head = ass_events_head_offset(track);
    int n_events = track->n_events;
    if (n_events <= 0) {
        parser_priv->event_blocks_sorted = 0;
        parser_priv->event_blocks_valid = head;
        return true;
    }
    // keep block arithmetic and skipping in ass_render_frame within int
    if (n_events > INT_MAX - EVENT_BLOCK_SIZE - head)
        return false;
    int abs_end = head + n_events;

    if (!parser_priv->event_blocks_sorted &&
            parser_priv->event_blocks_valid == abs_end)
        return true;

    if (parser_priv->event_blocks_sorted &&
            parser_priv->event_blocks_valid == parser_priv->event_sorted_total) {
        if (n_events == parser_priv->event_sorted_total)
            return true;
        if (n_events > parser_priv->event_sorted_total) {
            int tail = n_events - parser_priv->event_sorted_total;
            if (tail < FFMAX(EVENT_SORT_MIN_EVENTS, parser_priv->event_sorted_total >> 3))
                return true;
        }
    }

    int b0 = head >> EVENT_BLOCK_SHIFT;
    int n_blocks = (abs_end + EVENT_BLOCK_SIZE - 1) >> EVENT_BLOCK_SHIFT;
    if (!ensure_event_blocks_cap(parser_priv, n_blocks))
        return false;

    // Small tracks or direct-mode check: keep O(N) zero-overhead path when sorted
    // without long-duration outliers.
    if (n_events < EVENT_SORT_MIN_EVENTS || !parser_priv->event_blocks_sorted) {
        int valid = parser_priv->event_blocks_sorted ?
            head : FFMAX(head, FFMIN(parser_priv->event_blocks_valid, abs_end));
        int start_b = valid >> EVENT_BLOCK_SHIFT;
        long long run_max = start_b > b0 ?
            parser_priv->event_block_prefix_max_end[start_b - 1] : LLONG_MIN;
        ASS_Event *base = head ? parser_priv->events_alloc_base : track->events;

        for (int b = start_b; b < n_blocks; b++) {
            int first = FFMAX(b << EVENT_BLOCK_SHIFT, head);
            int last = FFMIN((b + 1) << EVENT_BLOCK_SHIFT, abs_end);
            long long min_start = LLONG_MAX, max_end = LLONG_MIN, min_end_v = LLONG_MAX;
            for (int i = first; i < last; i++) {
                ASS_Event *event = base + i;
                long long end = event->Start + event->Duration;
                min_start = FFMIN(min_start, event->Start);
                max_end = FFMAX(max_end, end);
                min_end_v = FFMIN(min_end_v, end);
            }
            parser_priv->event_block_start[b] = min_start;
            parser_priv->event_block_end[b] = max_end;
            parser_priv->event_block_min_end[b] = min_end_v;
            run_max = FFMAX(run_max, max_end);
            parser_priv->event_block_prefix_max_end[b] = run_max;
        }

        bool mono = true;
        long long global_min_start = parser_priv->event_block_start[b0];
        long long global_max_end = parser_priv->event_block_end[b0];
        for (int b = b0 + 1; b < n_blocks; b++) {
            if (parser_priv->event_block_start[b] < parser_priv->event_block_start[b - 1])
                mono = false;
            global_min_start = FFMIN(global_min_start, parser_priv->event_block_start[b]);
            global_max_end = FFMAX(global_max_end, parser_priv->event_block_end[b]);
        }

        bool need_sorted = false;
        if (n_events >= EVENT_SORT_MIN_EVENTS) {
            if (!mono) {
                need_sorted = true;
            } else if (global_max_end > global_min_start) {
                uint64_t track_span =
                    (uint64_t) global_max_end - (uint64_t) global_min_start;
                uint64_t wide_thresh = track_span / 8;
                if (wide_thresh > 0) {
                    for (int b = b0; b < n_blocks; b++) {
                        long long bs = parser_priv->event_block_start[b];
                        long long be = parser_priv->event_block_end[b];
                        if (be > bs &&
                                ((uint64_t) be - (uint64_t) bs) > wide_thresh) {
                            need_sorted = true;
                            break;
                        }
                    }
                }
            }
        }

        if (!need_sorted) {
            parser_priv->event_blocks_sorted = 0;
            parser_priv->event_blocks_mono = mono ? 1 : 0;
            parser_priv->event_sorted_count = 0;
            parser_priv->event_sorted_total = 0;
            parser_priv->event_outlier_count = 0;
            parser_priv->event_blocks_valid = abs_end;
            return true;
        }
    }

    // Build Start-sorted index with long-duration outliers partitioned out.
    long long global_min_start = LLONG_MAX;
    long long global_max_end = LLONG_MIN;
    for (int i = 0; i < n_events; i++) {
        ASS_Event *event = track->events + i;
        long long end = event->Start + event->Duration;
        global_min_start = FFMIN(global_min_start, event->Start);
        global_max_end = FFMAX(global_max_end, end);
    }

    uint64_t track_span = (global_max_end > global_min_start) ?
        ((uint64_t) global_max_end - (uint64_t) global_min_start) : 0;
    uint64_t outlier_thresh = (track_span >= 16) ? (track_span / 16) : UINT64_MAX;

    int n_outliers = 0;
    if (outlier_thresh != UINT64_MAX) {
        for (int i = 0; i < n_events; i++) {
            long long dur = track->events[i].Duration;
            if (dur > 0 && (uint64_t) dur > outlier_thresh)
                n_outliers++;
        }
    }
    if (n_outliers > (n_events >> 3))
        n_outliers = 0;

    int n_sorted = n_events - n_outliers;
    if (n_sorted > parser_priv->event_sorted_cap) {
        int *arr = ass_realloc_array(parser_priv->event_sorted_eids,
                                     n_sorted, sizeof(*arr));
        if (!arr)
            return false;
        parser_priv->event_sorted_eids = arr;
        parser_priv->event_sorted_cap = n_sorted;
    }
    if (n_outliers > parser_priv->event_outlier_cap) {
        int *arr = ass_realloc_array(parser_priv->event_outlier_eids,
                                     n_outliers, sizeof(*arr));
        if (!arr)
            return false;
        parser_priv->event_outlier_eids = arr;
        parser_priv->event_outlier_cap = n_outliers;
    }

    int si = 0, oi = 0;
    for (int i = 0; i < n_events; i++) {
        long long dur = track->events[i].Duration;
        if (n_outliers > 0 && dur > 0 && (uint64_t) dur > outlier_thresh)
            parser_priv->event_outlier_eids[oi++] = i;
        else
            parser_priv->event_sorted_eids[si++] = i;
    }
    sort_eids_by_start(track->events, parser_priv->event_sorted_eids, si);

    int sorted_blocks = (si + EVENT_BLOCK_SIZE - 1) >> EVENT_BLOCK_SHIFT;
    if (sorted_blocks > 0 && !ensure_event_blocks_cap(parser_priv, sorted_blocks))
        return false;

    long long run_max = LLONG_MIN;
    for (int b = 0; b < sorted_blocks; b++) {
        int first = b << EVENT_BLOCK_SHIFT;
        int last = FFMIN(first + EVENT_BLOCK_SIZE, si);
        long long min_start = LLONG_MAX, max_end = LLONG_MIN, min_end_v = LLONG_MAX;
        for (int j = first; j < last; j++) {
            ASS_Event *event = track->events + parser_priv->event_sorted_eids[j];
            long long end = event->Start + event->Duration;
            min_start = FFMIN(min_start, event->Start);
            max_end = FFMAX(max_end, end);
            min_end_v = FFMIN(min_end_v, end);
        }
        parser_priv->event_block_start[b] = min_start;
        parser_priv->event_block_end[b] = max_end;
        parser_priv->event_block_min_end[b] = min_end_v;
        run_max = FFMAX(run_max, max_end);
        parser_priv->event_block_prefix_max_end[b] = run_max;
    }

    parser_priv->event_blocks_sorted = 1;
    parser_priv->event_blocks_mono = 1;
    parser_priv->event_sorted_count = si;
    parser_priv->event_outlier_count = oi;
    parser_priv->event_sorted_total = n_events;
    parser_priv->event_blocks_valid = n_events;
    return true;
}

static inline int find_first_active_block(const long long *prefix_max_end,
                                          int lo, int hi, long long now)
{
    while (lo < hi) {
        int mid = lo + ((hi - lo) >> 1);
        if (prefix_max_end[mid] <= now)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static inline int find_end_active_block(const long long *block_start,
                                        int lo, int n_blocks, long long now)
{
    int hi = n_blocks;
    while (lo < hi) {
        int mid = lo + ((hi - lo) >> 1);
        if (block_start[mid] <= now)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static inline bool push_active_eid(ASS_Renderer *priv, int *n_active, int eid)
{
    if (*n_active >= priv->active_eids_cap) {
        int cap = priv->active_eids_cap ? priv->active_eids_cap * 2 : 256;
        if (!ASS_REALLOC_ARRAY(priv->active_eids, cap))
            return false;
        priv->active_eids_cap = cap;
    }
    priv->active_eids[(*n_active)++] = eid;
    return true;
}

/*
 * Event-level parallelism.
 *
 * With a frame dispatcher set, the events of an expensive frame are spread
 * over "shards". A shard is a renderer of its own: it has its own caches,
 * shaper, rasterizer, event cache and FT_Library/FT_Faces, and renders events
 * from start to finish without any locking. Only the main renderer, which is
 * shard 0, opens fonts, and only the thread calling ass_render_frame() uses it,
 * as its fonts read from files and font providers. The others have their fonts in
 * memory. They are created when they are first needed.
 *
 * An event stays with the shard that rendered it last, so caches remain as
 * effective as with one renderer. A shard without work left takes events from
 * the others. Sorting, collision handling and change detection work on all
 * events together afterwards, in the same order as without shards.
 */
#include "ass_atomic.h"
#if HAVE_ATOMICS && (!defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__))
#define ENABLE_SHARDS 1
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif
#else
#define ENABLE_SHARDS 0
#endif

#define MAX_SHARDS 8
#define SHARD_MIN_EVENTS 3          // fewer events use intra-event batches
#define SHARD_MIN_COST 3000         // us of work in the last frame
#define SHARD_FONT_ROUNDS 3         // times to go on in parallel after opening a font
#define SHARD_MAX_PROBE 5000        // us, always use all threads for longer frames
#define SHARD_USELESS_FRAMES 8      // go back to one thread after this many
#define SHARD_PROBE_FRAMES 64       // or, to compare again, after this many
#define SHARD_NEW_EVENTS 16         // start right away with this many new events

/**
 * \brief Grow priv->eimg to cnt entries
 */
static bool reserve_event_images(ASS_Renderer *priv, int cnt)
{
    if (cnt <= priv->eimg_size)
        return true;
    int eimg_size = FFMAX(100, priv->eimg_size);
    while (eimg_size < cnt)
        eimg_size = eimg_size > INT_MAX / 2 ? cnt : 2 * eimg_size;
    if (!ASS_REALLOC_ARRAY(priv->eimg, eimg_size)) {
        ass_msg(priv->library, MSGL_ERR, "Failed to allocate event images");
        return false;
    }
    priv->eimg_size = eimg_size;
    return true;
}

static int render_serial(ASS_Renderer *priv, const int *eids, int n)
{
    int cnt = 0;
    for (int i = 0; i < n; i++) {
        priv->eimg[cnt].repeated_text = priv->eimg[i].repeated_text;
        if (ass_render_event(&priv->state, priv->track->events + eids[i],
                             priv->eimg + cnt))
            cnt++;
    }
    return cnt;
}

#if ENABLE_SHARDS

typedef enum {
    EVENT_EMPTY,
    EVENT_RENDERED,
    EVENT_DEFERRED,     // needs a font that only the main renderer can open
} EventResult;

#ifdef _WIN32
typedef DWORD ThreadId;
static ThreadId current_thread(void)
{
    return GetCurrentThreadId();
}
#else
typedef const void *ThreadId;
static ThreadId current_thread(void)
{
    static __thread char id;
    return &id;
}
#endif

typedef struct event_shards {
    int n_threads;
    ThreadId main_thread;
    ASS_Renderer *shard[MAX_SHARDS];    // [0] is the main renderer
    AtomicUint in_use[MAX_SHARDS];     // a thread renders with the shard
    AtomicUint next[MAX_SHARDS];       // next entry of each queue
    unsigned end[MAX_SHARDS];
    unsigned queued;                    // shards taking part in this frame
    const int *eids;
    int *todo;                          // indices into eids
    int *order;                         // the same, grouped by shard
    uint8_t *result;                    // EventResult of each
    int order_cap;
    uint8_t *owner;                     // shard of each event of the track, +1
    int owner_cap;
    bool parallel;                      // the last frame used all threads
    long long cost;                     // us spent on events without threads
    int useless_frames, short_frames;   // since the last frame without threads
    int last_count;
} EventShards;

static long long time_us(void)
{
#ifdef _WIN32
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return now.QuadPart / freq.QuadPart * 1000000 +
           now.QuadPart % freq.QuadPart * 1000000 / freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
#endif
}

static void shard_empty_caches(ASS_Renderer *shard, bool fonts)
{
    ass_event_cache_clear(shard);
    ass_cache_empty(shard->cache.composite_cache);
    ass_cache_empty(shard->cache.bitmap_cache);
    ass_cache_empty(shard->cache.outline_cache);
    if (fonts) {
        ass_cache_empty(shard->cache.font_cache);
        ass_cache_empty(shard->cache.metrics_cache);
    }
}

/**
 * \brief Release everything shards hold of the current font selector
 */
void ass_shards_drop_fonts(ASS_Renderer *priv)
{
    EventShards *shards = priv->shards;
    if (shards)
        for (int i = 1; i < MAX_SHARDS; i++)
            if (shards->shard[i])
                shard_empty_caches(shards->shard[i], true);
    ass_fonts_unshare(priv);
}

static void shards_done(ASS_Renderer *priv)
{
    EventShards *shards = priv->shards;
    if (!shards)
        return;
    for (int i = 1; i < MAX_SHARDS; i++) {
        ASS_Renderer *shard = shards->shard[i];
        if (!shard)
            continue;
        // These belong to the main renderer
        shard->fontselect = NULL;
        memset(&shard->settings, 0, sizeof(shard->settings));
        shard->user_override_style.FontName = NULL;
        ass_renderer_done(shard);
    }
    ass_fonts_unshare(priv);
    free(shards->todo);
    free(shards->order);
    free(shards->result);
    free(shards->owner);
    free(shards);
    priv->shards = NULL;
}

/**
 * \brief Get shard i ready for the frame the main renderer has started
 */
static bool shard_start_frame(ASS_Renderer *priv, int i, int n)
{
    EventShards *shards = priv->shards;
    ASS_Renderer *shard = shards->shard[i];
    if (!shard) {
        shard = ass_renderer_init(priv->library);
        if (!shard)
            return false;
        shard->shard_parent = priv;
        shard->render_id = priv->render_id;
        shards->shard[i] = shard;
    }

    if (shard->render_id != priv->render_id) {
        shard_empty_caches(shard, false);
        shard->render_id = priv->render_id;
    }

    shard->fontselect = priv->fontselect;
    shard->num_emfonts = priv->num_emfonts;
    shard->settings = priv->settings;
    shard->user_override_style = priv->user_override_style;
    shard->width = priv->width;
    shard->height = priv->height;
    shard->frame_content_width = priv->frame_content_width;
    shard->frame_content_height = priv->frame_content_height;
    shard->fit_width = priv->fit_width;
    shard->fit_height = priv->fit_height;
    shard->track = priv->track;
    shard->time = priv->time;
    shard->par_scale_x = priv->par_scale_x;
    shard->frame_seq = priv->frame_seq;
    shard->frame_state_hash = priv->frame_state_hash;
    if (shard->event_cache_state_hash != priv->frame_state_hash) {
        ass_event_cache_clear(shard);
        shard->event_cache_state_hash = priv->frame_state_hash;
    }
    shard->prev_clip_cursor = priv->prev_images_root;

    // The configured limits apply to all shards together
    shard->cache.glyph_max = priv->cache.glyph_max;
    shard->cache.bitmap_max_size = priv->cache.bitmap_max_size / n;
    shard->cache.composite_max_size = priv->cache.composite_max_size / n;
    shard->cache.tags_max_size = TAGS_CACHE_MAX_SIZE / n;

    setup_shaper(shard->state.shaper, shard);
    check_cache_limits(shard, &shard->cache);
    return true;
}

static void render_position(ASS_Renderer *priv, ASS_Renderer *shard, unsigned index, int pos)
{
    EventShards *shards = priv->shards;
    int eid = shards->eids[pos];
    shards->owner[eid] = index + 1;
    shard->fonts_deferred = false;
    bool rendered = ass_render_event(&shard->state, priv->track->events + eid,
                                     priv->eimg + pos);
    shards->result[pos] = shard->fonts_deferred ? EVENT_DEFERRED :
        rendered ? EVENT_RENDERED : EVENT_EMPTY;
}

static void render_queue(ASS_Renderer *priv, ASS_Renderer *shard, unsigned index, unsigned q)
{
    EventShards *shards = priv->shards;
    unsigned i;
    while (atomic_get(&shards->next[q]) < shards->end[q] &&
           (i = atomic_next(&shards->next[q])) < shards->end[q])
        render_position(priv, shard, index, shards->order[i]);
}

static bool take_shard(EventShards *shards, unsigned i)
{
    if (!i && shards->main_thread != current_thread())
        return false;
    return atomic_try_lock(&shards->in_use[i]);
}

static void leave_shard(EventShards *shards, unsigned i)
{
    atomic_unlock(&shards->in_use[i]);
}

static void run_shards(void *data, unsigned index)
{
    ASS_Renderer *priv = data;
    EventShards *shards = priv->shards;

    // Shards are not bound to a thread. Render whole queues with the shard that
    // has the events in its cache, also those of threads that did not wake up yet.
    for (unsigned k = 0; k < shards->queued; k++) {
        unsigned q = (index + k) % shards->queued;
        if (take_shard(shards, q)) {
            render_queue(priv, shards->shard[q], q, q);
            leave_shard(shards, q);
        }
    }

    // Then take single events from the queues that are left
    for (unsigned k = 0; k < shards->queued; k++) {
        unsigned i = (index + k) % shards->queued;
        if (!take_shard(shards, i))
            continue;
        for (unsigned q = 0; q < shards->queued; q++)
            render_queue(priv, shards->shard[i], i, q);
        leave_shard(shards, i);
        break;
    }
}

static bool reserve_shard_queues(EventShards *shards, int n, int n_events)
{
    if (n > shards->order_cap) {
        int cap = FFMAX(n, 256);
        if (cap <= INT_MAX / 2)
            cap = FFMAX(cap, FFMIN(2 * (long long) shards->order_cap, INT_MAX));
        if (!ASS_REALLOC_ARRAY(shards->order, cap) ||
            !ASS_REALLOC_ARRAY(shards->todo, cap) ||
            !ASS_REALLOC_ARRAY(shards->result, cap))
            return false;
        shards->order_cap = cap;
    }
    if (n_events > shards->owner_cap) {
        int cap = FFMAX(n_events, FFMIN(2 * (long long) shards->owner_cap, INT_MAX));
        if (!ASS_REALLOC_ARRAY(shards->owner, cap))
            return false;
        memset(shards->owner + shards->owner_cap, 0, cap - shards->owner_cap);
        shards->owner_cap = cap;
    }
    return true;
}

/**
 * \brief Find new events with far more text than the others
 * \param large in order, room for MAX_SHARDS
 */
static int find_large_events(ASS_Renderer *priv, int n, int *large)
{
    const EventShards *shards = priv->shards;
    size_t total = 0;
    for (int i = 0; i < n; i++) {
        const char *text = priv->track->events[shards->eids[shards->todo[i]]].Text;
        total += text ? strlen(text) : 0;
    }
    size_t min = FFMAX(4 * (total / n), 1000);
    int count = 0;
    for (int i = 0; i < n && count < MAX_SHARDS && total >= min; i++) {
        int eid = shards->eids[shards->todo[i]];
        const char *text = priv->track->events[eid].Text;
        if (!shards->owner[eid] && text && strlen(text) >= min)
            large[count++] = i;
    }
    return count;
}

/**
 * \brief Render the n events in todo with n_shards shards
 */
static void render_todo(ASS_Renderer *priv, const FrameBatch *batch,
                        int n, int n_shards, bool parallel)
{
    EventShards *shards = priv->shards;
    const int *todo = shards->todo, *eids = shards->eids;

    // A large drawing can need as much time as all other events of a shard.
    // Start with these, each on another shard.
    int large[MAX_SHARDS], n_large = parallel ? find_large_events(priv, n, large) : 0;
    for (int i = 0; i < n_large; i++)
        shards->owner[eids[todo[large[i]]]] = i % n_shards + 1;

    // Events without an owner are spread in contiguous runs, as neighbours
    // are likely to have glyphs and clips in common.
    unsigned count[MAX_SHARDS + 1] = {0};
    for (int i = 0; i < n; i++) {
        uint8_t *owner = &shards->owner[eids[todo[i]]];
        if (!*owner || *owner > n_shards)
            *owner = parallel ? (long long) i * n_shards / n + 1 : 1;
        count[*owner]++;
    }
    for (int i = 0; i < n_shards; i++) {
        count[i + 1] += count[i];
        atomic_set(&shards->next[i], count[i]);
        shards->end[i] = count[i + 1];
    }
    for (int i = 0; i < n_large; i++)
        shards->order[count[shards->owner[eids[todo[large[i]]]] - 1]++] = todo[large[i]];
    for (int i = 0, k = 0; i < n; i++) {
        if (k < n_large && i == large[k])
            k++;
        else
            shards->order[count[shards->owner[eids[todo[i]]] - 1]++] = todo[i];
    }
    shards->queued = n_shards;

    ass_fonts_share(priv);
    for (int i = 0; i < n_shards; i++)
        shards->shard[i]->defer_fonts = true;
    if (!parallel) {
        for (int i = 0; i < n_shards; i++)
            render_queue(priv, shards->shard[i], i, i);
    } else if (batch->dispatch(batch->opaque, run_shards, priv, n_shards)) {
        // Nothing is left to do for shards that did run
        for (int i = 0; i < n_shards; i++)
            run_shards(priv, i);
    }
    priv->defer_fonts = false;
}

/**
 * \brief Render events on all shards
 * \param parallel false to only use the caches of the shards, on this thread
 * \return number of events in priv->eimg, or -1 if none was rendered
 */
static int render_sharded(ASS_Renderer *priv, const int *eids, int n, bool parallel)
{
    EventShards *shards = priv->shards;
    int n_shards = parallel ? FFMIN(shards->n_threads, n) : 1;
    if (!reserve_shard_queues(shards, n, priv->track->n_events))
        return -1;
    if (!parallel)
        for (int i = 0; i < n; i++)
            n_shards = FFMAX(n_shards, shards->owner[eids[i]]);
    n_shards = FFMIN(n_shards, shards->n_threads);
    for (int i = 1; i < n_shards; i++) {
        if (!shard_start_frame(priv, i, n_shards)) {
            n_shards = i;
            break;
        }
    }
    if (n_shards < 2) {
        for (int i = 0; !parallel && i < n; i++)
            shards->owner[eids[i]] = 1;
        return -1;
    }

    long long start = time_us();
    shards->eids = eids;
    shards->main_thread = current_thread();
    for (int i = 0; i < n; i++)
        shards->todo[i] = i;
    FrameBatch *batch = priv->batch;
    priv->batch = NULL;     // no batches within events, they refer to eimg
    size_t tags_max_size = priv->cache.tags_max_size;
    priv->cache.tags_max_size = TAGS_CACHE_MAX_SIZE / n_shards;

    // Shards do not open fonts. The main renderer does, in the order of events:
    // a font uses the first of its faces that has a glyph, so events that did not
    // need a new one look the same as if all had been rendered in order.
    int left = n;
    for (int round = 0;; round++) {
        render_todo(priv, batch, left, n_shards, parallel);
        int deferred = 0;
        for (int i = 0; i < left; i++)
            if (shards->result[shards->todo[i]] == EVENT_DEFERRED)
                shards->todo[deferred++] = shards->todo[i];
        left = deferred;
        if (!left)
            break;

        // The next ones often need the same font
        bool retry = left > SHARD_MIN_EVENTS && round < SHARD_FONT_ROUNDS;
        int count = retry ? 1 : left;
        for (int i = 0; i < count; i++)
            render_position(priv, priv, 0, shards->todo[i]);
        if (!retry)
            break;
        left--;
        memmove(shards->todo, shards->todo + 1, left * sizeof(*shards->todo));
    }
    priv->cache.tags_max_size = tags_max_size;
    priv->batch = batch;

    if (parallel) {
        // More threads can also be slower, as each fills its own caches. Short
        // frames go back to one thread from time to time to compare.
        long long time = time_us() - start;
        shards->parallel = true;
        if (time < SHARD_MAX_PROBE) {
            if (4 * time > 3 * shards->cost)
                shards->useless_frames++;
            if (++shards->short_frames >= SHARD_PROBE_FRAMES ||
                    shards->useless_frames >= SHARD_USELESS_FRAMES) {
                shards->parallel = false;
                shards->cost = 0;
            }
        }
    }

    int cnt = 0;
    for (int i = 0; i < n; i++) {
        if (shards->result[i] != EVENT_RENDERED)
            continue;
        if (cnt != i)
            priv->eimg[cnt] = priv->eimg[i];
        cnt++;
    }
    return cnt;
}

static int render_active_events(ASS_Renderer *priv, const int *eids, int n)
{
    if (!reserve_event_images(priv, n))
        return 0;

    mark_repeated_text(priv, eids, n);
    EventShards *shards = priv->shards;
    if (!priv->batch || !shards || shards->n_threads < 2 ||
            priv->glyph_run_callback ||
            priv->library->font_diagnostics.glyph_missing ||
            priv->library->font_diagnostics.glyph_simulated)
        return render_serial(priv, eids, n);

    // Events stay with the shard that has them in its cache, also when the
    // frame is not worth other threads
    bool many_new = n - shards->last_count >= SHARD_NEW_EVENTS;
    bool costly = shards->parallel || shards->cost >= SHARD_MIN_COST;
    shards->last_count = n;
    if (n >= SHARD_MIN_EVENTS && (many_new || costly)) {
        int cnt = render_sharded(priv, eids, n, true);
        if (cnt >= 0)
            return cnt;
    }

    long long start = time_us();
    int cnt = costly ? -1 : render_sharded(priv, eids, n, false);
    if (cnt < 0)
        cnt = render_serial(priv, eids, n);
    shards->cost = time_us() - start;
    shards->parallel = false;
    shards->useless_frames = shards->short_frames = 0;
    return cnt;
}

void ass_set_frame_threads(ASS_Renderer *priv, int threads)
{
    threads = FFMINMAX(threads, 1, MAX_SHARDS);
    if (!priv->shards) {
        if (threads == 1)
            return;
        EventShards *shards = calloc(1, sizeof(*shards));
        if (!shards)
            return;
        shards->shard[0] = priv;
        priv->shards = shards;
    }
    priv->shards->n_threads = threads;
}

#else

void ass_shards_drop_fonts(ASS_Renderer *priv)
{
    ass_fonts_unshare(priv);
}

static void shards_done(ASS_Renderer *priv) {}
void ass_set_frame_threads(ASS_Renderer *priv, int threads) {}

static int render_active_events(ASS_Renderer *priv, const int *eids, int n)
{
    if (!reserve_event_images(priv, n))
        return 0;
    mark_repeated_text(priv, eids, n);
    return render_serial(priv, eids, n);
}

#endif

typedef enum {
    COLLISIONS_NONE,
    COLLISIONS_FRESH,   // as on a track without placement history
    COLLISIONS_TRACKED, // keep and update the placement in event render_priv
} CollisionMode;

/**
 * \brief Place, sort and link the cnt rendered events in priv->eimg into
 * the frame's image list and release the previous frame.
 */
static ASS_Image *finish_frame(ASS_Renderer *priv, int cnt,
                               CollisionMode collisions, int *detect_change)
{
    flush_events(priv);
    flush_clips(priv->batch);

    // sort by layer
    if (cnt > 0)
        qsort(priv->eimg, cnt, sizeof(EventImages), cmp_event_layer);

    // place each group of events with the same layer
    if (collisions != COLLISIONS_NONE) {
        void (*fix)(ASS_Renderer *, EventImages *, int) =
            collisions == COLLISIONS_TRACKED ? fix_collisions : fix_collisions_fresh;
        EventImages *last = priv->eimg;
        for (int i = 1; i < cnt; i++)
            if (last->event->Layer != priv->eimg[i].event->Layer) {
                fix(priv, last, priv->eimg + i - last);
                last = priv->eimg + i;
            }
        if (cnt > 0)
            fix(priv, last, priv->eimg + cnt - last);
    }

    // concat lists, removing fully transparent bitmaps
    ASS_Image **tail = &priv->images_root;
    for (int i = 0; i < cnt; i++) {
        ASS_Image *cur = priv->eimg[i].imgs;
        while (cur) {
            if (_a(cur->color) == 0xFF) {
                cur = ass_free_image(priv, cur);
                continue;
            }

            *tail = cur;
            tail = &cur->next;
            cur = cur->next;
        }
    }

    // If the last image was skipped in the above loop, *tail may not be NULL and needs to be set to NULL.
    *tail = NULL;

    ass_frame_ref(priv->images_root);

    if (detect_change)
        *detect_change = ass_detect_change(priv);

    priv->prev_clip_cursor = NULL;

    // free the previous image list
    ass_frame_unref(priv, priv->prev_images_root);
    priv->prev_images_root = NULL;

    return priv->images_root;
}

/**
 * \brief render a frame
 * \param priv library handle
 * \param track track
 * \param now current video timestamp (ms)
 * \param detect_change a value describing how the new images differ from the previous ones will be written here:
 *        0 if identical, 1 if different positions, 2 if different content.
 *        Can be NULL, in that case no detection is performed.
 */
ASS_Image *ass_render_frame(ASS_Renderer *priv, ASS_Track *track,
                            long long now, int *detect_change)
{
    // init frame
    if (!ass_start_frame(priv, track, now)) {
        if (detect_change)
            *detect_change = 2;
        return NULL;
    }

    // render events separately
    ASS_ParserPriv *parser_priv = track->parser_priv;
    bool use_blocks = ass_update_event_blocks(track);
    int head = ass_events_head_offset(track);
    int abs_end = head + track->n_events;
    int b0 = head >> EVENT_BLOCK_SHIFT;
    int n_blocks = (abs_end + EVENT_BLOCK_SIZE - 1) >> EVENT_BLOCK_SHIFT;
    ASS_Event *base = head ? parser_priv->events_alloc_base : track->events;
    int n_active = 0;
    bool ok = true;
    if (use_blocks && parser_priv->event_blocks_sorted) {
        int n_sorted = parser_priv->event_sorted_count;
        int sorted_blocks = (n_sorted + EVENT_BLOCK_SIZE - 1) >> EVENT_BLOCK_SHIFT;
        int b_start = find_first_active_block(
            parser_priv->event_block_prefix_max_end, 0, sorted_blocks, now);
        int b_end = find_end_active_block(
            parser_priv->event_block_start, b_start, sorted_blocks, now);

        for (int b = b_start; b < b_end && ok; b++) {
            if (parser_priv->event_block_start[b] > now ||
                    parser_priv->event_block_end[b] <= now)
                continue;
            int first = b << EVENT_BLOCK_SHIFT;
            int last = FFMIN(first + EVENT_BLOCK_SIZE, n_sorted);
            for (int j = first; j < last; j++) {
                int eid = parser_priv->event_sorted_eids[j];
                ASS_Event *event = track->events + eid;
                if ((event->Start <= now) &
                        (now < (event->Start + event->Duration))) {
                    if (!push_active_eid(priv, &n_active, eid)) {
                        ok = false;
                        break;
                    }
                }
            }
        }
        for (int j = 0; j < parser_priv->event_outlier_count && ok; j++) {
            int eid = parser_priv->event_outlier_eids[j];
            ASS_Event *event = track->events + eid;
            if ((event->Start <= now) &
                    (now < (event->Start + event->Duration))) {
                if (!push_active_eid(priv, &n_active, eid)) {
                    ok = false;
                    break;
                }
            }
        }
        for (int eid = parser_priv->event_sorted_total;
                eid < track->n_events && ok; eid++) {
            ASS_Event *event = track->events + eid;
            if ((event->Start <= now) &
                    (now < (event->Start + event->Duration))) {
                if (!push_active_eid(priv, &n_active, eid)) {
                    ok = false;
                    break;
                }
            }
        }
        sort_active_eids(priv->active_eids, n_active);
    } else if (use_blocks && track->n_events > 0) {
        int b_start = find_first_active_block(
            parser_priv->event_block_prefix_max_end, b0, n_blocks, now);
        int b_end = parser_priv->event_blocks_mono ?
            find_end_active_block(parser_priv->event_block_start, b_start, n_blocks, now) :
            n_blocks;
        for (int b = b_start; b < b_end && ok; b++) {
            if (parser_priv->event_block_start[b] > now ||
                    parser_priv->event_block_end[b] <= now)
                continue;
            int first = FFMAX(b << EVENT_BLOCK_SHIFT, head);
            int last = FFMIN((b + 1) << EVENT_BLOCK_SHIFT, abs_end);
            for (int i = first; i < last; i++) {
                ASS_Event *event = base + i;
                if ((event->Start <= now) &
                        (now < (event->Start + event->Duration))) {
                    if (!push_active_eid(priv, &n_active, i - head)) {
                        ok = false;
                        break;
                    }
                }
            }
        }
    } else {
        for (int i = 0; i < track->n_events; i++) {
            ASS_Event *event = track->events + i;
            if ((event->Start <= now) &
                    (now < (event->Start + event->Duration))) {
                if (!push_active_eid(priv, &n_active, i))
                    break;
            }
        }
    }

    int cnt = render_active_events(priv, priv->active_eids, n_active);

    ASS_Image *images = finish_frame(priv, cnt, COLLISIONS_TRACKED, detect_change);

    if (track->parser_priv->prune_delay >= 0) {
        long long deadline = now - track->parser_priv->prune_delay;
        if (deadline > parser_priv->prune_next_ts) {
            ass_prune_events(track, deadline);
        }
    }

    return images;
}

ASS_Image *ass_render_events(ASS_Renderer *priv, ASS_Track *track,
                             const int *eids, int n_eids, long long now,
                             int flags, int *detect_change)
{
    if (n_eids < 0 || (n_eids && !eids) ||
            (flags & ~ASS_RENDER_EVENTS_NO_COLLISIONS) ||
            !ass_start_frame(priv, track, now)) {
        if (detect_change)
            *detect_change = 2;
        return NULL;
    }

    int n_active = 0;
    for (int i = 0; i < n_eids; i++) {
        if (eids[i] < 0 || eids[i] >= track->n_events)
            continue;
        ASS_Event *event = track->events + eids[i];
        if (event->Start <= now && now < event->Start + event->Duration) {
            if (!push_active_eid(priv, &n_active, eids[i]))
                break;
        }
    }
    int cnt = render_active_events(priv, priv->active_eids, n_active);

    return finish_frame(priv, cnt,
                        flags & ASS_RENDER_EVENTS_NO_COLLISIONS ?
                            COLLISIONS_NONE : COLLISIONS_FRESH,
                        detect_change);
}

/**
 * \brief Add reference to a frame image list.
 * \param image_list image list returned by ass_render_frame()
 */
void ass_frame_ref(ASS_Image *img)
{
    if (!img)
        return;
    ((ASS_ImagePriv *) img)->ref_count++;
}

/**
 * \brief Release reference to a frame image list.
 * \param priv renderer that produced the list; freed nodes return to its pool
 * \param img image list returned by ass_render_frame()
 */
void ass_frame_unref(ASS_Renderer *priv, ASS_Image *img)
{
    if (!img || --((ASS_ImagePriv *) img)->ref_count)
        return;
    do {
        img = ass_free_image(priv, img);
    } while (img);
}
