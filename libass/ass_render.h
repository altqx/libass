/*
 * Copyright (C) 2006 Evgeniy Stepanov <eugeni.stepanov@gmail.com>
 * Copyright (C) 2009 Grigori Goronzy <greg@geekmind.org>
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

#ifndef LIBASS_RENDER_H
#define LIBASS_RENDER_H

#include <inttypes.h>
#include <stdbool.h>
#include <fribidi.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_GLYPH_H
#include FT_SYNTHESIS_H
#include <hb.h>

#include "ass.h"
#include "ass_font.h"
#include "ass_bitmap.h"
#include "ass_cache.h"
#include "ass_utils.h"
#include "ass_fontselect.h"
#include "ass_library.h"
#include "ass_drawing.h"
#include "ass_bitmap.h"
#include "ass_rasterizer.h"
#include "ass_atlas.h"

#define GLYPH_CACHE_MAX 10000
#define MEGABYTE (1024 * 1024)
#define BITMAP_CACHE_MAX_SIZE (128 * MEGABYTE)
#define COMPOSITE_CACHE_RATIO 2
#define COMPOSITE_CACHE_MAX_SIZE (BITMAP_CACHE_MAX_SIZE / COMPOSITE_CACHE_RATIO)
// Budget for compiled override tags. Typeset frames go through all their blocks
// in the same order every frame, so an LRU cache smaller than that set never
// hits. It is divided between the event shards of a renderer.
#define TAGS_CACHE_MAX_SIZE (32 * MEGABYTE)
// Largest single tag block in the cache, in text bytes and in token bytes.
#define TAGS_CACHE_MAX_BLOCK MEGABYTE

#define PARSED_FADE (1<<0)
#define PARSED_A    (1<<1)

#define EVENT_CACHE_NONE      0
#define EVENT_CACHE_STATIC    1
#define EVENT_CACHE_FAD_ONLY  2
#define EVENT_CACHE_KARAOKE   3
#define EVENT_CACHE_COLOR_T   4
#define EVENT_CACHE_TRANSLATE 5
#define EVENT_RENDER_CACHE_SIZE 8192

#define MAX_COLOR_ANIM_OPS 32
typedef struct {
    int32_t t1, t2;
    double accel;
    uint32_t val;
    uint8_t op;      // 0=color, 1=alpha_n, 2=alpha_all, 3=static_color, 4=static_alpha_n, 5=static_alpha_all
    uint8_t channel; // 0..3
} ColorAnimOp;

typedef struct {
    size_t ref_count;
    uint8_t *data;
    size_t bytes;
} SharedBitmapBuf;

typedef struct {
    ASS_Image result;
    ASS_Renderer *owner;        // (shard) renderer whose caches and pool it uses
    CompositeHashValue *source;
    unsigned char *buffer;
    SharedBitmapBuf *shared_buf;
    size_t ref_count;
    uint64_t composite_id, mask_id;
    uintptr_t source_pixels, mask_pixels;
    int clip_atop, clip_aleft, clip_w, clip_h;
    uint8_t clip_mode;
    uint32_t base_color;
} ASS_ImagePriv;

typedef struct {
    int frame_width;
    int frame_height;
    int storage_width;          // video width before any rescaling
    int storage_height;         // video height before any rescaling
    double font_size_coeff;     // font size multiplier
    double line_spacing;        // additional line spacing (in frame pixels)
    double line_position;       // vertical position for subtitles, 0-100 (0 = no change)
    int top_margin;             // height of top margin. Video frame is shifted down by top_margin.
    int bottom_margin;          // height of bottom margin. (frame_height - top_margin - bottom_margin) is original video height.
    int left_margin;
    int right_margin;
    int use_margins;            // 0 - place all subtitles inside original frame
    // 1 - place subtitles (incl. toptitles) in full display frame incl. margins
    double par;                 // user defined pixel aspect ratio (0 = unset)
    ASS_Hinting hinting;
    ASS_ShapingLevel shaper;
    int selective_style_overrides; // ASS_OVERRIDE_* flags

    char *default_font;
    char *default_family;
} ASS_Settings;

// a rendered event
typedef struct {
    ASS_Image *imgs;
    int top, height, left, width;
    int detect_collisions;
    int shift_direction;
    ASS_Event *event;
    bool repeated_text;         // see mark_repeated_text()
} EventImages;

typedef enum {
    EF_NONE = 0,
    EF_KARAOKE,
    EF_KARAOKE_KF,
    EF_KARAOKE_KO
} Effect;

// describes a combined bitmap
typedef struct {
    FilterDesc filter;
    uint32_t c[4];              // colors (with fade applied)
    uint32_t base_c[4];         // colors before fade
    Effect effect_type;

    // during render_and_combine_glyphs: distance in subpixels from the karaoke origin.
    // after render_and_combine_glyphs: screen coordinate in pixels.
    // part of the glyph to the left of it is displayed in a different color.
    int32_t effect_timing;

    // karaoke origin: screen coordinate of leftmost post-transform control point x in subpixels
    int32_t leftmost_x;

    size_t bitmap_count;
    size_t first_bitmap;        // index of first BitmapRef in TextInfo.bitmap_refs

    int x, y;
    CompositeHashValue *image;

    // Karaoke replay metadata
    long long k_tm_start, k_tm_end;
    int32_t k_x_start, k_x_end;
    int32_t k_origin_pos_x;
    bool k_rtl_fill;
    bool k_has_timing;

    // Color \t replay metadata
    int color_ops_start;
    int color_ops_count;
    bool anim_merged_mismatch;
    bool has_nonzero_shadow;
    bool color_only_split;

    // Translate subpixel anchor metadata
    double c0_x, c0_y;
    int32_t qr0_x, qr0_y;
    bool has_anchor;
} CombinedBitmapInfo;

typedef struct {
    ASS_DVector scale, offset;
} ASS_Transform;

// describes a glyph
// GlyphInfo and TextInfo are used for text centering and word-wrapping operations
typedef struct glyph_info {
    unsigned symbol;
    bool skip;                  // skip glyph when layouting text
    bool is_trimmed_whitespace;
    ASS_Font *font;
    int face_index;
    int glyph_index;
    hb_script_t script;
    double font_size;
    ASS_StringView drawing_text;
    int drawing_scale;
    int drawing_pbo;
    OutlineHashValue *outline;
    ASS_Transform transform;
    ASS_Rect bbox;
    ASS_Vector pos;
    ASS_Vector offset;
    char linebreak;             // the first (leading) glyph of some line ?
    bool starts_new_run;
    uint32_t c[4];              // colors
    ASS_Vector advance;         // 26.6
    ASS_Vector cluster_advance;
    Effect effect_type;
    int32_t effect_timing;          // time duration of current karaoke word
    // after ass_process_karaoke_effects: distance in subpixels from the karaoke origin.
    // part of the glyph to the left of it is displayed in a different color.
    int32_t effect_skip_timing;     // delay after the end of last karaoke word
    bool reset_effect;
    long long k_tm_start, k_tm_end;
    int32_t k_x_start, k_x_end;
    int32_t k_origin_pos_x;
    bool k_rtl_fill;
    bool k_swapped;
    bool k_has_timing;
    int color_ops_start;
    int color_ops_count;
    bool color_only_split;
    int asc, desc;              // font max ascender and descender
    int be;                     // blur edges
    double blur;                // gaussian blur
    double shadow_x;
    double shadow_y;
    double frx, fry, frz;       // rotation
    double fax, fay;            // text shearing
    double scale_x, scale_y;
    // amount of scale_x,y change due to fix_glyph_scaling
    // scale_fix = before / after
    double scale_fix;
    int border_style;
    double border_x, border_y;
    double hspacing;
    int hspacing_scaled;        // 26.6
    unsigned italic;
    unsigned bold;
    int flags;
    int fade;

    int shape_run_id;

    ASS_Vector shift;
    Bitmap *bm, *bm_o;

    // next glyph in this cluster
    struct glyph_info *next;
} GlyphInfo;

typedef struct {
    double asc, desc;
} LineInfo;

typedef struct {
    GlyphInfo *glyphs;
    FriBidiChar *event_text;
    char *breaks;
    int length;
    LineInfo *lines;
    int n_lines;
    CombinedBitmapInfo *combined_bitmaps;
    unsigned n_bitmaps;
    double height;
    int border_top;
    int border_bottom;
    int border_x;
    int max_glyphs;
    int max_lines;
    unsigned max_bitmaps;
    BitmapRef *bitmap_refs;     // glyph bitmaps of all combined bitmaps, contiguous per run
    size_t max_bitmap_refs;
} TextInfo;

#include "ass_shaper.h"

// Renderer state.
// Values like current font face, color, screen position, clipping and so on are stored here.
struct render_context {
    ASS_Renderer *renderer;
    TextInfo text_info;
    ASS_Shaper *shaper;
    RasterizerData rasterizer;
    BlurContext blur_ctx;

    ASS_Event *event;
    ASS_Style *style;

    ASS_Font *font;
    double font_size;
    int parsed_tags;
    unsigned grapheme_pending[32];
    int grapheme_pending_len;
    int grapheme_pending_pos;
    int flags;                  // decoration flags (underline/strike-through)

    int alignment;              // alignment overrides go here; if zero, style value will be used
    int justify;                // justify instructions
    double frx, fry, frz;
    double fax, fay;            // text shearing
    double pos_x, pos_y;        // position
    double org_x, org_y;        // origin
    double scale_x, scale_y;
    double hspacing;            // distance between letters, in pixels
    double border_x;            // outline width
    double border_y;
    enum {
        EVENT_NORMAL = 0,       // "normal" top-, sub- or mid- title
        EVENT_POSITIONED = 1,   // happens after \pos or \move, margins are ignored
        EVENT_HSCROLL = 2,      // "Banner" transition effect, text_width is unlimited
        EVENT_VSCROLL = 4       // "Scroll up", "Scroll down" transition effects
    } evt_type;
    int border_style;
    uint32_t c[4];              // colors(Primary, Secondary, so on) in RGBA
    int clip_x0, clip_y0, clip_x1, clip_y1;
    char have_origin;           // origin is explicitly defined; if 0, get_base_point() is used
    char clip_mode;             // 1 = iclip
    char detect_collisions;
    char be;                    // blur edges
    int fade;                   // alpha from \fad
    double blur;                // gaussian blur
    double shadow_x;
    double shadow_y;
    double pbo;                 // drawing baseline offset
    ASS_StringView clip_drawing_text;
    OutlineHashValue *clip_drawing_outline;

    // used to store RenderContext.style when doing selective style overrides
    ASS_Style override_style_temp_storage;

    int drawing_scale;          // currently reading: regular text if 0, drawing otherwise
    int clip_drawing_scale;
    int clip_drawing_mode;      // 0 = regular clip, 1 = inverse clip

    Effect effect_type;
    int32_t effect_timing;
    int32_t effect_skip_timing;
    bool reset_effect;

    enum {
        SCROLL_LR,              // left-to-right
        SCROLL_RL,
        SCROLL_TB,              // top-to-bottom
        SCROLL_BT
    } scroll_direction;         // for EVENT_HSCROLL, EVENT_VSCROLL
    double scroll_shift;
    int scroll_y0, scroll_y1;

    // face properties
    ASS_StringView family;
    unsigned bold;
    unsigned italic;
    int treat_family_as_pattern;
    int wrap_style;
    int font_encoding;

    // combination of ASS_OVERRIDE_BIT_* flags that apply right now
    unsigned overrides;
    // whether to apply font_scale
    int apply_font_scale;
    // whether this is assumed to be explicitly positioned
    int explicit;

    double screen_scale_x;
    double screen_scale_y;
    double border_scale_x;
    double border_scale_y;
    double blur_scale_x;
    double blur_scale_y;

    uint8_t event_cache_kind;
    bool event_has_fade;
    bool has_move_tag;
    double move_x1, move_y1, move_x2, move_y2;
    int32_t move_t1, move_t2;
    double scroll_delay_x, scroll_delay_y;
    double cached_dev_x, cached_dev_y;
    double cached_base_x, cached_base_y;
    double cached_bbox_w, cached_bbox_y_min, cached_bbox_y_max;
    double cached_top_offset, cached_left_offset;
    int32_t fade_a1, fade_a2, fade_a3;
    int32_t fade_t1, fade_t2, fade_t3, fade_t4;
    int32_t cur_t_t1, cur_t_t2;
    double cur_t_accel;
    uint32_t color_init_c[4];
    ColorAnimOp color_ops[MAX_COLOR_ANIM_OPS];
    int n_color_ops;
    bool color_ops_dirty;
    int last_color_ops_start;
    // Storage for all glyphs' op sequences in the current event
    ColorAnimOp *event_color_ops;
    int event_color_ops_len;
    int event_color_ops_cap;
};

typedef struct render_context RenderContext;

typedef struct {
    Cache *font_cache;
    Cache *outline_cache;
    Cache *bitmap_cache;
    Cache *composite_cache;
    Cache *face_size_metrics_cache;
    Cache *metrics_cache;
    Cache *tags_cache;
    size_t glyph_max;
    size_t bitmap_max_size;
    size_t composite_max_size;
    size_t tags_max_size;
} CacheStore;

typedef struct {
    int x0;
    int y0;
    int x1;
    int y1;
} Rect;

struct ass_renderer {
    ASS_Library *library;
    FT_Library ftlibrary;
    ASS_FontSelector *fontselect;
    size_t num_emfonts;
    ASS_Settings settings;
    int render_id;

    ASS_Image *images_root;     // rendering result is stored here
    ASS_Image *prev_images_root;
    ASS_Image *prev_clip_cursor;

    EventImages *eimg;          // temporary buffer for sorting rendered events
    int eimg_size;              // allocated buffer size
    int *active_eids;           // scratch buffer for sorted active event ids
    int active_eids_cap;        // allocated buffer size
    Rect *collision_scratch;    // temporary buffer for collision placement
    int collision_scratch_size; // allocated buffer size
    ASS_ImagePriv *image_pool;  // released image nodes, linked via result.next;
                                // grow-only: holds at most the peak number of
                                // live images, freed in ass_renderer_done

    // frame-global data
    int width, height;          // screen dimensions (the whole frame from ass_set_frame_size)
    int frame_content_height;   // content frame height ( = screen height - API margins )
    int frame_content_width;    // content frame width ( = screen width - API margins )
    double fit_height;          // content frame height without zoom & pan (fit to screen & letterboxed)
    double fit_width;           // content frame width without zoom & pan (fit to screen & letterboxed)
    ASS_Track *track;
    long long time;             // frame's timestamp, ms
    double par_scale_x;        // x scale applied to all glyphs to preserve text aspect ratio

    RenderContext state;
    CacheStore cache;

    BitmapEngine engine;
    struct frame_batch *batch;

    ASS_GlyphRunCallback glyph_run_callback;
    void *glyph_run_callback_user_data;

    ASS_Style user_override_style;

    AtlasState *atlas;          // ass_frame_pack_atlas() state, lazily allocated

    struct event_render_cache_entry *event_cache;
    size_t event_cache_shared_bytes;
    unsigned event_cache_evict;
    uint64_t event_cache_state_hash;
    uint64_t frame_state_hash;
    uint64_t frame_seq;
    uint64_t *style_fp;
    uint64_t *style_fp_frame;
    int style_fp_cap;

    // Event-level parallelism, see render_sharded()
    struct event_shards *shards;    // only in the main renderer
    ASS_Renderer *shard_parent;     // only in a shard
    struct font_file *font_files;   // files opened by shards, in the main renderer
    ASS_Font *fonts;                // opened fonts, in the main renderer
    bool defer_fonts;               // other threads are rendering, do not open fonts
    bool fonts_deferred;            // the event needs a font that is not open yet
};

void ass_shards_drop_fonts(ASS_Renderer *priv);


void ass_event_cache_clear(ASS_Renderer *priv);

typedef struct render_priv {
    int top, height, left, width;
    int render_id;
    unsigned layout_epoch;
} RenderPriv;

void ass_reset_render_context(RenderContext *state, ASS_Style *style);
void ass_frame_ref(ASS_Image *img);
void ass_frame_unref(ASS_Renderer *priv, ASS_Image *img);
ASS_Vector ass_layout_res(ASS_Renderer *render_priv);

// XXX: this is actually in ass.c, includes should be fixed later on
void ass_lazy_track_init(ASS_Library *lib, ASS_Track *track);

#endif /* LIBASS_RENDER_H */
