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

#ifndef LIBASS_PRIV_H
#define LIBASS_PRIV_H

#include <stdbool.h>
#include <stdint.h>

#include "ass_shaper.h"

typedef enum {
    PST_UNKNOWN = 0,
    PST_INFO,
    PST_STYLES,
    PST_EVENTS,
    PST_FONTS
} ParserState;

typedef enum {
    SINFO_LANGUAGE     = 1 << 0,
    SINFO_PLAYRESX     = 1 << 1,
    SINFO_PLAYRESY     = 1 << 2,
    SINFO_TIMER        = 1 << 3,
    SINFO_WRAPSTYLE    = 1 << 4,
    SINFO_SCALEDBORDER = 1 << 5,
    SINFO_COLOURMATRIX = 1 << 6,
    SINFO_KERNING      = 1 << 7,
    SINFO_SCRIPTTYPE   = 1 << 8,
    SINFO_LAYOUTRESX   = 1 << 9,
    SINFO_LAYOUTRESY   = 1 << 10,
    // for legacy detection
    GENBY_FFMPEG       = 1 << 14
    // max 32 enumerators
} ScriptInfo;

struct parser_priv {
    ParserState state;
    char *fontname;
    char *fontdata;
    size_t fontdata_size;
    size_t fontdata_used;

    // contains bitmap of ReadOrder IDs of all read events
    uint32_t *read_order_bitmap;
    int read_order_elems; // size in uint32_t units of read_order_bitmap
    int check_readorder;

    // tracks [Script Info] headers set by the script
    uint32_t header_flags;

    uint32_t feature_flags;

    long long prune_delay;
    long long prune_next_ts;
    int prune_deferred;

    // [min Start, max Start + Duration] of each block of EVENT_BLOCK_SIZE
    // consecutive events (in track order, or in event_sorted_eids order when
    // event_blocks_sorted is set), used by ass_render_frame to skip inactive events
    long long *event_block_start;
    long long *event_block_end;
    long long *event_block_prefix_max_end;
    int event_block_cap;    // allocated size in blocks
    int event_blocks_valid; // summaries are current for events [0, valid)
    int *event_sorted_eids; // non-outlier event indices sorted by Start
    int event_sorted_cap;
    int event_sorted_count; // number of events in event_sorted_eids
    int event_sorted_total; // total events [0, total) covered by sorted+outlier
    int *event_outlier_eids;// long-duration outlier event indices
    int event_outlier_cap;
    int event_outlier_count;
    int event_blocks_sorted;// 1 if using event_sorted_eids + event_outlier_eids
    int event_blocks_mono;  // 1 if event_block_start[] is non-decreasing

    // lazy open-addressed style name -> last sid hash table
    int *style_hash;
    size_t style_hash_cap;
    int style_hash_built_n;

    // bumped by ass_track_reset_layout_state; event render_priv from an
    // older epoch is treated as absent (no collision placement history)
    unsigned layout_epoch;
};

#endif /* LIBASS_PRIV_H */
