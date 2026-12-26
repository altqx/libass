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

#include "ass.h"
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
    bool read_order_indexed; // bitmap + hash set are initialized for track->events

    // open-addressed hash set for ReadOrder values outside bitmap range (negative, >=1M, or sparse)
    int32_t *ro_hash_keys;
    uint8_t *ro_hash_state; // 0 = empty, 1 = occupied, 2 = tombstone
    size_t ro_hash_cap;
    size_t ro_hash_count;
    size_t ro_hash_used;

    // tracks [Script Info] headers set by the script
    uint32_t header_flags;

    uint32_t feature_flags;

    long long prune_delay;
    long long prune_next_ts;
    int prune_deferred;

    // Prefix-pruning support for track->events:
    // When track->events == events_alloc_base + events_head_offset, prefix
    // prunes advance track->events in O(1) without memmove until half-full.
    ASS_Event *events_alloc_base;
    int events_head_offset;
    int events_alloc_cap;

    // [min Start, max Start + Duration, min Start + Duration] of each block
    // of EVENT_BLOCK_SIZE consecutive events (indexed by abs_eid = head_offset + eid
    // when !event_blocks_sorted, or by 0-based event_sorted_eids index when
    // event_blocks_sorted is set).
    long long *event_block_start;
    long long *event_block_end;
    long long *event_block_min_end;
    long long *event_block_prefix_max_end;
    int event_block_cap;    // allocated size in blocks
    int event_blocks_valid; // direct: abs_eid [head_offset, valid); sorted: event_sorted_total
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
    int last_style_sid;

    // compiled event_format / style_format column tables
    const char *compiled_event_format_ptr;
    char *compiled_event_format_str;
    uint8_t *event_field_ids;
    int n_event_fields;
    bool event_format_is_std_ass;

    const char *compiled_style_format_ptr;
    char *compiled_style_format_str;
    uint8_t *style_field_ids;
    int n_style_fields;

    // bumped by ass_track_reset_layout_state; event render_priv from an
    // older epoch is treated as absent (no collision placement history)
    unsigned layout_epoch;
};

#define EVENT_BLOCK_SHIFT 6
#define EVENT_BLOCK_SIZE (1 << EVENT_BLOCK_SHIFT)

static inline bool ass_events_are_managed(const ASS_Track *track)
{
    const ASS_ParserPriv *pp = track->parser_priv;
    if (!pp || !pp->events_alloc_base)
        return false;
    return track->events == (pp->events_head_offset
                                 ? pp->events_alloc_base + pp->events_head_offset
                                 : pp->events_alloc_base);
}

static inline int ass_events_head_offset(const ASS_Track *track)
{
    const ASS_ParserPriv *pp = track->parser_priv;
    if (pp && pp->events_alloc_base && pp->events_head_offset > 0 &&
        track->events == pp->events_alloc_base + pp->events_head_offset)
        return pp->events_head_offset;
    return 0;
}

bool ass_update_event_blocks(ASS_Track *track);

#endif /* LIBASS_PRIV_H */
