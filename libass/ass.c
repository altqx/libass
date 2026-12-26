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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <inttypes.h>

#ifdef CONFIG_ICONV
#include <iconv.h>
#endif

#include "ass.h"
#include "ass_utils.h"
#include "ass_library.h"
#include "ass_priv.h"
#include "ass_shaper.h"
#include "ass_string.h"

#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

#define ass_atof(STR) (ass_strtod((STR),NULL))

static const char *const ass_style_format =
        "Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, "
        "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
        "Alignment, MarginL, MarginR, MarginV, Encoding";
static const char *const ass_event_format =
        "Layer, Start, End, Style, Name, "
        "MarginL, MarginR, MarginV, Effect, Text";
static const char *const ssa_style_format =
        "Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "TertiaryColour, BackColour, Bold, Italic, BorderStyle, Outline, "
        "Shadow, Alignment, MarginL, MarginR, MarginV, AlphaLevel, Encoding";
static const char *const ssa_event_format =
        "Marked, Start, End, Style, Name, "
        "MarginL, MarginR, MarginV, Effect, Text";

#define ASS_STYLES_ALLOC 20

int ass_library_version(void)
{
    return LIBASS_VERSION;
}

void ass_free_track(ASS_Track *track)
{
    int i;
    ASS_Event *events_base;

    if (!track)
        return;

    events_base = ass_events_are_managed(track)
                      ? track->parser_priv->events_alloc_base
                      : track->events;
    if (track->parser_priv) {
        free(track->parser_priv->read_order_bitmap);
        free(track->parser_priv->ro_hash_keys);
        free(track->parser_priv->ro_hash_state);
        free(track->parser_priv->fontname);
        free(track->parser_priv->fontdata);
        free(track->parser_priv->event_block_start);
        free(track->parser_priv->event_block_end);
        free(track->parser_priv->event_block_min_end);
        free(track->parser_priv->event_block_prefix_max_end);
        free(track->parser_priv->event_sorted_eids);
        free(track->parser_priv->event_outlier_eids);
        free(track->parser_priv->style_hash);
        free(track->parser_priv->compiled_event_format_str);
        free(track->parser_priv->event_field_ids);
        free(track->parser_priv->compiled_style_format_str);
        free(track->parser_priv->style_field_ids);
        free(track->parser_priv);
        track->parser_priv = NULL;
    }
    free(track->style_format);
    free(track->event_format);
    free(track->Language);
    if (track->styles) {
        for (i = 0; i < track->n_styles; ++i)
            ass_free_style(track, i);
    }
    free(track->styles);
    if (track->events) {
        for (i = 0; i < track->n_events; ++i)
            ass_free_event(track, i);
    }
    free(events_base);
    free(track->name);
    free(track);
}

/// \brief Allocate a new style struct
/// \param track track
/// \return style id or negative value on failure
int ass_alloc_style(ASS_Track *track)
{
    int sid;

    assert(track->n_styles <= track->max_styles);

    if (track->n_styles == track->max_styles) {
        int lim = FFMIN(SIZE_MAX, INT_MAX);
        if (track->max_styles >= lim - ASS_STYLES_ALLOC)
            return -1;
        int new_max = track->max_styles < (lim - ASS_STYLES_ALLOC) / 2
                          ? track->max_styles * 2 + ASS_STYLES_ALLOC
                          : lim;
        if (!ASS_REALLOC_ARRAY(track->styles, new_max))
            return -1;
        track->max_styles = new_max;
    }

    sid = track->n_styles++;
    memset(track->styles + sid, 0, sizeof(ASS_Style));
    ass_style_hash_invalidate(track);
    return sid;
}

static void compact_events_to_base(ASS_Track *track)
{
    ASS_ParserPriv *pp = track->parser_priv;
    if (!ass_events_head_offset(track))
        return;
    if (track->n_events > 0)
        memmove(pp->events_alloc_base, track->events,
                (size_t) track->n_events * sizeof(ASS_Event));
    track->events = pp->events_alloc_base;
    track->max_events = pp->events_alloc_cap;
    pp->events_head_offset = 0;
    pp->event_blocks_valid = 0;
    pp->event_blocks_sorted = 0;
    pp->event_sorted_count = 0;
    pp->event_sorted_total = 0;
    pp->event_outlier_count = 0;
}

/// \brief Allocate a new event struct
/// \param track track
/// \return event id or negative value on failure
int ass_alloc_event(ASS_Track *track)
{
    int eid;
    ASS_ParserPriv *pp = track->parser_priv;

    assert(track->n_events <= track->max_events);

    if (track->n_events == track->max_events) {
        bool compacted = false;
        if (ass_events_head_offset(track) > 0) {
            compact_events_to_base(track);
            compacted = true;
        }
        // Grow when still full, or when compaction reclaimed < 25% capacity
        // (avoids O(N^2) ping-pong on interleaved single-event prune + alloc).
        if (track->n_events == track->max_events ||
            (compacted && track->n_events >= track->max_events - track->max_events / 4)) {
            if (track->max_events >= FFMIN(SIZE_MAX, INT_MAX) / 2) {
                if (track->n_events == track->max_events)
                    return -1;
            } else {
                int new_max = track->max_events * 2 + 1;
                if (!ASS_REALLOC_ARRAY(track->events, new_max)) {
                    if (track->n_events == track->max_events)
                        return -1;
                } else {
                    track->max_events = new_max;
                    if (pp) {
                        pp->events_alloc_base = track->events;
                        pp->events_alloc_cap = new_max;
                        pp->events_head_offset = 0;
                    }
                }
            }
        }
    }

    eid = track->n_events++;
    memset(track->events + eid, 0, sizeof(ASS_Event));
    // the slot may have been in use before n_events was lowered
    ass_track_events_modified(track, eid);
    return eid;
}

static inline void clear_read_order_bit(ASS_Track *track, int id);

void ass_free_event(ASS_Track *track, int eid)
{
    ASS_Event *event = track->events + eid;

    if (track->parser_priv && track->parser_priv->read_order_indexed)
        clear_read_order_bit(track, event->ReadOrder);
    free(event->Name);
    free(event->Effect);
    free(event->Text);
    free(event->render_priv);
    // ids from eid on are about to be reused or refilled
    ass_track_events_modified(track, eid);
}

void ass_free_style(ASS_Track *track, int sid)
{
    ASS_Style *style = track->styles + sid;

    free(style->Name);
    free(style->FontName);
    ass_style_hash_invalidate(track);
}

static inline uint32_t ro_hash32(int32_t id)
{
    uint32_t x = (uint32_t) id;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static bool ro_hash_rehash(ASS_ParserPriv *pp, size_t min_cap)
{
    if (min_cap > SIZE_MAX / (2 * sizeof(int32_t)))
        return false;
    size_t cap = 64;
    while (cap < min_cap)
        cap <<= 1;
    int32_t *keys = malloc(cap * sizeof(int32_t));
    uint8_t *state = calloc(cap, sizeof(uint8_t));
    if (!keys || !state) {
        free(keys);
        free(state);
        return false;
    }
    size_t mask = cap - 1;
    for (size_t i = 0; i < pp->ro_hash_cap; i++) {
        if (pp->ro_hash_state[i] == 1) {
            int32_t k = pp->ro_hash_keys[i];
            size_t pos = ro_hash32(k) & mask;
            while (state[pos] == 1)
                pos = (pos + 1) & mask;
            keys[pos] = k;
            state[pos] = 1;
        }
    }
    free(pp->ro_hash_keys);
    free(pp->ro_hash_state);
    pp->ro_hash_keys = keys;
    pp->ro_hash_state = state;
    pp->ro_hash_cap = cap;
    pp->ro_hash_used = pp->ro_hash_count;
    return true;
}

static int ro_hash_test_and_set(ASS_ParserPriv *pp, int32_t id)
{
    if (pp->ro_hash_cap == 0 || (pp->ro_hash_used + 1) * 10 >= pp->ro_hash_cap * 7) {
        size_t need = (pp->ro_hash_count + 1) * 2;
        if (!ro_hash_rehash(pp, need < 64 ? 64 : need))
            return -1;
    }
    size_t mask = pp->ro_hash_cap - 1;
    size_t pos = ro_hash32(id) & mask;
    size_t first_tomb = (size_t) -1;
    while (1) {
        uint8_t st = pp->ro_hash_state[pos];
        if (st == 0) {
            size_t dst = first_tomb != (size_t) -1 ? first_tomb : pos;
            if (first_tomb == (size_t) -1)
                pp->ro_hash_used++;
            pp->ro_hash_keys[dst] = id;
            pp->ro_hash_state[dst] = 1;
            pp->ro_hash_count++;
            return 0;
        }
        if (st == 1 && pp->ro_hash_keys[pos] == id)
            return 1;
        if (st == 2 && first_tomb == (size_t) -1)
            first_tomb = pos;
        pos = (pos + 1) & mask;
    }
}

static void ro_hash_clear(ASS_ParserPriv *pp, int32_t id)
{
    if (!pp->ro_hash_cap)
        return;
    size_t mask = pp->ro_hash_cap - 1;
    size_t pos = ro_hash32(id) & mask;
    while (1) {
        uint8_t st = pp->ro_hash_state[pos];
        if (st == 0)
            return;
        if (st == 1 && pp->ro_hash_keys[pos] == id) {
            pp->ro_hash_state[pos] = 2;
            pp->ro_hash_count--;
            return;
        }
        pos = (pos + 1) & mask;
    }
}

static void reset_read_order_index(ASS_ParserPriv *pp)
{
    free(pp->read_order_bitmap);
    pp->read_order_bitmap = NULL;
    pp->read_order_elems = 0;
    free(pp->ro_hash_keys);
    free(pp->ro_hash_state);
    pp->ro_hash_keys = NULL;
    pp->ro_hash_state = NULL;
    pp->ro_hash_cap = 0;
    pp->ro_hash_count = 0;
    pp->ro_hash_used = 0;
    pp->read_order_indexed = false;
}

#define RO_BITMAP_MAX_ID (1024 * 1024)

static inline bool ro_use_bitmap(ASS_Track *track, int id)
{
    if (id < 0 || id >= RO_BITMAP_MAX_ID)
        return false;
    ASS_ParserPriv *pp = track->parser_priv;
    if (id < pp->read_order_elems * 32)
        return true;
    int sparse_limit = track->n_events >= RO_BITMAP_MAX_ID / 4
                           ? RO_BITMAP_MAX_ID
                           : FFMAX(4096, track->n_events * 4);
    return id <= sparse_limit;
}

static int resize_read_order_bitmap(ASS_Track *track, int max_id)
{
    ASS_ParserPriv *pp = track->parser_priv;
    if (max_id < 0 || max_id >= RO_BITMAP_MAX_ID)
        return -1;
    assert(pp->read_order_bitmap || !pp->read_order_elems);
    if (max_id >= pp->read_order_elems * 32) {
        int oldelems = pp->read_order_elems;
        int elems = ((max_id + 31) / 32 + 1) * 2;
        if (elems > RO_BITMAP_MAX_ID / 32)
            elems = RO_BITMAP_MAX_ID / 32;
        assert(elems >= oldelems);
        void *new_bitmap =
            realloc(pp->read_order_bitmap, (size_t) elems * 4);
        if (!new_bitmap)
            return -1;
        pp->read_order_bitmap = new_bitmap;
        pp->read_order_elems = elems;
        memset(pp->read_order_bitmap + oldelems, 0,
               (size_t) (elems - oldelems) * 4);

        // Migrate any hash-set keys now covered by [0, elems * 32) into the
        // bitmap so each indexed id lives in exactly one structure.
        if (pp->ro_hash_count > 0) {
            int limit = elems * 32;
            for (size_t i = 0; i < pp->ro_hash_cap; i++) {
                if (pp->ro_hash_state[i] == 1) {
                    int32_t k = pp->ro_hash_keys[i];
                    if (k >= 0 && k < limit) {
                        pp->read_order_bitmap[k >> 5] |= 1u << (k & 0x1F);
                        pp->ro_hash_state[i] = 2;
                        pp->ro_hash_count--;
                    }
                }
            }
            if (pp->ro_hash_count == 0) {
                memset(pp->ro_hash_state, 0, pp->ro_hash_cap);
                pp->ro_hash_used = 0;
            }
        }
    }
    return 0;
}

static int test_and_set_read_order_bit(ASS_Track *track, int id)
{
    ASS_ParserPriv *pp = track->parser_priv;
    if (ro_use_bitmap(track, id) && resize_read_order_bitmap(track, id) == 0) {
        int index = id >> 5;
        uint32_t bit = 1u << (id & 0x1F);
        if (pp->read_order_bitmap[index] & bit)
            return 1;
        pp->read_order_bitmap[index] |= bit;
        return 0;
    }
    return ro_hash_test_and_set(pp, id);
}

static inline void clear_read_order_bit(ASS_Track *track, int id)
{
    ASS_ParserPriv *pp = track->parser_priv;
    if (id >= 0) {
        int index = id >> 5;
        if (index < pp->read_order_elems) {
            uint32_t mask = ~(1u << (id & 0x1F));
            pp->read_order_bitmap[index] &= mask;
            return;
        }
    }
    if (pp->ro_hash_count)
        ro_hash_clear(pp, id);
}

static inline void update_prune_ts(ASS_Track *track, const long long ts)
{
    if (ts < track->parser_priv->prune_next_ts)
        track->parser_priv->prune_next_ts = ts;
}

// ==============================================================================================

/**
 * \brief Set up default style
 * \param style style to edit to defaults
 * The parameters are mostly taken directly from VSFilter source for
 * best compatibility.
 */
static void set_default_style(ASS_Style *style)
{
    style->Name             = strdup("Default");
    style->FontName         = strdup("Arial");
    style->FontSize         = 18;
    style->PrimaryColour    = 0xffffff00;
    style->SecondaryColour  = 0x00ffff00;
    style->OutlineColour    = 0x00000000;
    style->BackColour       = 0x00000080;
    style->Bold             = 200;
    style->ScaleX           = 1.0;
    style->ScaleY           = 1.0;
    style->Spacing          = 0;
    style->BorderStyle      = 1;
    style->Outline          = 2;
    style->Shadow           = 3;
    style->Alignment        = 2;
    style->MarginL = style->MarginR = style->MarginV = 20;
}

static inline bool parse_scnd32(const char **pp, int32_t *out)
{
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v')
        p++;
    int neg = 0;
    if (*p == '-') {
        neg = 1;
        p++;
    } else if (*p == '+') {
        p++;
    }
    unsigned d = (unsigned) ((unsigned char) *p - (unsigned char) '0');
    if (d > 9u)
        return false;
    uint32_t v = d;
    p++;
    while ((d = (unsigned) ((unsigned char) *p - (unsigned char) '0')) <= 9u) {
        v = v * 10u + d;
        p++;
    }
    *out = neg ? (int32_t) (0u - v) : (int32_t) v;
    *pp = p;
    return true;
}

static long long string2timecode(ASS_Library *library, char *p)
{
    int32_t h, m, s, ms;
    const char *q = p;
    if (!parse_scnd32(&q, &h) || *q++ != ':' ||
        !parse_scnd32(&q, &m) || *q++ != ':' ||
        !parse_scnd32(&q, &s) || *q++ != '.' ||
        !parse_scnd32(&q, &ms)) {
        ass_msg(library, MSGL_WARN, "Bad timestamp");
        return 0;
    }
    return ((h * 60LL + m) * 60 + s) * 1000 + ms * 10LL;
}

static int read_digits(char **str, unsigned base, uint32_t *res)
{
    char *p = *str;
    char *start = p;
    uint32_t val = 0;

    while (1) {
        unsigned digit;
        if (*p >= '0' && *p < FFMIN(base, 10) + '0')
            digit = *p - '0';
        else if (*p >= 'a' && *p < base - 10 + 'a')
            digit = *p - 'a' + 10;
        else if (*p >= 'A' && *p < base - 10 + 'A')
            digit = *p - 'A' + 10;
        else
            break;
        val = val * base + digit;
        ++p;
    }

    *res = val;
    *str = p;
    return p != start;
}

/**
 * \brief Convert a string to an integer reduced modulo 2**32
 * Follows the rules for strtoul but reduces the number modulo 2**32
 * instead of saturating it to 2**32 - 1.
 */
static int mystrtou32_modulo(char **p, unsigned base, uint32_t *res)
{
    // This emulates scanf with %d or %x format as it works on
    // Windows, because that's what is used by VSFilter. In practice,
    // scanf works the same way on other platforms too, but
    // the standard leaves its behavior on overflow undefined.

    // Unlike scanf and like strtoul, produce 0 for invalid inputs.

    char *start = *p;
    int sign = 1;

    skip_spaces(p);

    if (**p == '+')
        ++*p;
    else if (**p == '-')
        sign = -1, ++*p;

    if (base == 16 && !ass_strncasecmp(*p, "0x", 2))
        *p += 2;

    if (read_digits(p, base, res)) {
        *res *= sign;
        return 1;
    } else {
        *p = start;
        return 0;
    }
}

static int32_t parse_int_header(char *str)
{
    // Fast path for plain non-negative ASCII decimal integers (99.9% of Layer/Margin values)
    unsigned char c0 = (unsigned char) str[0];
    if ((unsigned) (c0 - (unsigned char) '0') <= 9u &&
        !(c0 == '0' && (str[1] == 'x' || str[1] == 'X'))) {
        uint32_t val = (uint32_t) (c0 - (unsigned char) '0');
        const char *p = str + 1;
        unsigned d;
        while ((d = (unsigned) ((unsigned char) *p - (unsigned char) '0')) <= 9u) {
            val = val * 10u + d;
            p++;
        }
        return (int32_t) val;
    }

    uint32_t val = 0;
    unsigned base;

    if (!ass_strncasecmp(str, "&h", 2) || !ass_strncasecmp(str, "0x", 2)) {
        str += 2;
        base = 16;
    } else
        base = 10;

    mystrtou32_modulo(&str, base, &val);
    return val;
}

static uint32_t parse_color_header(char *str)
{
    uint32_t color = parse_int_header(str);
    return ass_bswap32(color);
}

// Return a boolean value for a string
static char parse_bool(char *str)
{
    skip_spaces(&str);
    return !ass_strncasecmp(str, "yes", 3) || strtol(str, NULL, 10) > 0;
}

static int parse_ycbcr_matrix(char *str)
{
    skip_spaces(&str);
    if (*str == '\0')
        return YCBCR_DEFAULT;

    char *end = str + strlen(str);
    rskip_spaces(&end, str);

    // Trim a local copy of the input that we know is safe to
    // modify. The buffer is larger than any valid string + NUL,
    // so we can simply chop off the rest of the input.
    char buffer[16];
    size_t n = FFMIN(end - str, sizeof buffer - 1);
    memcpy(buffer, str, n);
    buffer[n] = '\0';

    if (!ass_strcasecmp(buffer, "none"))
        return YCBCR_NONE;
    if (!ass_strcasecmp(buffer, "tv.601"))
        return YCBCR_BT601_TV;
    if (!ass_strcasecmp(buffer, "pc.601"))
        return YCBCR_BT601_PC;
    if (!ass_strcasecmp(buffer, "tv.709"))
        return YCBCR_BT709_TV;
    if (!ass_strcasecmp(buffer, "pc.709"))
        return YCBCR_BT709_PC;
    if (!ass_strcasecmp(buffer, "tv.240m"))
        return YCBCR_SMPTE240M_TV;
    if (!ass_strcasecmp(buffer, "pc.240m"))
        return YCBCR_SMPTE240M_PC;
    if (!ass_strcasecmp(buffer, "tv.fcc"))
        return YCBCR_FCC_TV;
    if (!ass_strcasecmp(buffer, "pc.fcc"))
        return YCBCR_FCC_PC;
    return YCBCR_UNKNOWN;
}

#define NEXT(str,token,rtrim) \
    token = next_token(&str, rtrim); \
    if (!token) break;
#define NEXTNAME(str,token) NEXT(str, token, true)
#define NEXTVAL(str,token) NEXT(str, token, false)


#define ALIAS(alias,name) \
        if (ass_strcasecmp(tname, #alias) == 0) {tname = #name;}

/* One section started with PARSE_START and PARSE_END parses a single token
 * (contained in the variable named token) for the header indicated by the
 * variable tname. It does so by chaining a number of else-if statements, each
 * of which checks if the tname variable indicates that this header should be
 * parsed. The first parameter of the macro gives the name of the header.
 *
 * The string that is passed is in str. str is advanced to the next token if
 * a header could be parsed. The parsed results are stored in the variable
 * target, which has the type ASS_Style* or ASS_Event*.
 */
#define PARSE_START if (0) {
#define PARSE_END   }

#define ANYVAL(name,func) \
    } else if (ass_strcasecmp(tname, #name) == 0) { \
        target->name = func(token);

#define STRVAL(name) \
    } else if (ass_strcasecmp(tname, #name) == 0) { \
        char *new_str = strdup(token); \
        if (new_str) { \
            free(target->name); \
            target->name = new_str; \
        }

#define STARREDSTRVAL(name) \
    } else if (ass_strcasecmp(tname, #name) == 0) { \
        while (*token == '*') ++token; \
        char *new_str = strdup(token); \
        if (new_str) { \
            free(target->name); \
            target->name = new_str; \
        }

#define COLORVAL(name) ANYVAL(name,parse_color_header)
#define INTVAL(name) ANYVAL(name,parse_int_header)
#define FPVAL(name) ANYVAL(name,ass_atof)
#define TIMEVAL(name) \
    } else if (ass_strcasecmp(tname, #name) == 0) { \
        target->name = string2timecode(track->library, token);

#define STYLEVAL(name) \
    } else if (ass_strcasecmp(tname, #name) == 0) { \
        target->name = ass_lookup_style(track, token);

// skip spaces in str beforehand, or trim leading spaces afterwards
static inline void advance_token_pos(const char **const str,
                                     const char **const start,
                                     const char **const end)
{
    *start = *str;
    *end   = *start;
    while (**end != '\0' && **end != ',') ++*end;
    *str = *end + (**end == ',');
}

static char *next_token(char **str, bool rtrim)
{
    char *p;
    char *start;
    skip_spaces(str);
    if (**str == '\0') {
        return 0;
    }

    advance_token_pos((const char**)str,
                      (const char**)&start,
                      (const char**)&p);

    if (rtrim)
        rskip_spaces(&p, start);
    *p = '\0';
    return start;
}

enum {
    EF_UNKNOWN = 0,
    EF_LAYER,
    EF_START,
    EF_END,
    EF_STYLE,
    EF_NAME,
    EF_MARGINL,
    EF_MARGINR,
    EF_MARGINV,
    EF_EFFECT,
    EF_TEXT
};

static bool compile_event_format(ASS_Track *track)
{
    ASS_ParserPriv *pp = track->parser_priv;
    const char *fmt = track->event_format;
    if (pp->compiled_event_format_ptr == fmt && pp->event_field_ids)
        return true;
    if (pp->compiled_event_format_str && strcmp(pp->compiled_event_format_str, fmt) == 0) {
        pp->compiled_event_format_ptr = fmt;
        return true;
    }

    char *copy = strdup(fmt);
    if (!copy)
        return false;
    char *saved = strdup(fmt);
    if (!saved) {
        free(copy);
        return false;
    }

    int cap = 16, n = 0;
    uint8_t *ids = malloc((size_t) cap);
    if (!ids) {
        free(copy);
        free(saved);
        return false;
    }

    char *q = copy;
    char *tname;
    while ((tname = next_token(&q, true)) != NULL) {
        if (n == cap) {
            cap *= 2;
            uint8_t *nids = realloc(ids, (size_t) cap);
            if (!nids) {
                free(ids);
                free(copy);
                free(saved);
                return false;
            }
            ids = nids;
        }
        uint8_t id = EF_UNKNOWN;
        if (ass_strcasecmp(tname, "Text") == 0)
            id = EF_TEXT;
        else if (ass_strcasecmp(tname, "Layer") == 0)
            id = EF_LAYER;
        else if (ass_strcasecmp(tname, "Start") == 0)
            id = EF_START;
        else if (ass_strcasecmp(tname, "End") == 0 || ass_strcasecmp(tname, "Duration") == 0)
            id = EF_END;
        else if (ass_strcasecmp(tname, "Style") == 0)
            id = EF_STYLE;
        else if (ass_strcasecmp(tname, "Name") == 0 || ass_strcasecmp(tname, "Actor") == 0)
            id = EF_NAME;
        else if (ass_strcasecmp(tname, "MarginL") == 0)
            id = EF_MARGINL;
        else if (ass_strcasecmp(tname, "MarginR") == 0)
            id = EF_MARGINR;
        else if (ass_strcasecmp(tname, "MarginV") == 0)
            id = EF_MARGINV;
        else if (ass_strcasecmp(tname, "Effect") == 0)
            id = EF_EFFECT;
        ids[n++] = id;
    }
    free(copy);

    free(pp->compiled_event_format_str);
    free(pp->event_field_ids);
    pp->compiled_event_format_str = saved;
    pp->compiled_event_format_ptr = fmt;
    pp->event_field_ids = ids;
    pp->n_event_fields = n;
    pp->event_format_is_std_ass =
        (n == 10 &&
         ids[0] == EF_LAYER && ids[1] == EF_START && ids[2] == EF_END &&
         ids[3] == EF_STYLE && ids[4] == EF_NAME && ids[5] == EF_MARGINL &&
         ids[6] == EF_MARGINR && ids[7] == EF_MARGINV && ids[8] == EF_EFFECT &&
         ids[9] == EF_TEXT);
    return true;
}

static inline char *dup_rtrimmed_text(const char *p)
{
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\t' || p[len - 1] == ' '))
        len--;
    char *dst = malloc(len + 1);
    if (dst) {
        if (len)
            memcpy(dst, p, len);
        dst[len] = '\0';
    }
    return dst;
}

static inline char *dup_token_str(const char *token, char **field)
{
    char *new_str = strdup(token);
    if (new_str) {
        free(*field);
        *field = new_str;
    }
    return new_str;
}

/**
 * \brief Parse the tail of Dialogue line
 * \param track track
 * \param event parsed data goes here
 * \param str string to parse, zero-terminated
 * \param n_ignored number of format options to skip at the beginning
*/
static int process_event_tail(ASS_Track *track, ASS_Event *event,
                              char *str, int n_ignored)
{
    char *token;
    char *p = str;

    if (!compile_event_format(track))
        return -1;

    ASS_ParserPriv *pp = track->parser_priv;
    const uint8_t *fields = pp->event_field_ids;
    int n_fields = pp->n_event_fields;

    // Straight-line fast path for standard ASS format (99.9% of scripts & Matroska chunks)
    if (pp->event_format_is_std_ass && (n_ignored == 0 || n_ignored == 3)) {
        do {
            if (n_ignored == 0) {
                NEXTVAL(p, token); event->Layer = parse_int_header(token);
                NEXTVAL(p, token); event->Start = string2timecode(track->library, token);
                NEXTVAL(p, token); event->Duration = string2timecode(track->library, token);
            }
            NEXTVAL(p, token); event->Style = ass_lookup_style(track, token);
            NEXTVAL(p, token); dup_token_str(token, &event->Name);
            NEXTVAL(p, token); event->MarginL = parse_int_header(token);
            NEXTVAL(p, token); event->MarginR = parse_int_header(token);
            NEXTVAL(p, token); event->MarginV = parse_int_header(token);
            NEXTVAL(p, token); dup_token_str(token, &event->Effect);
            event->Text = dup_rtrimmed_text(p);
            event->Duration -= event->Start;
            return event->Text ? 0 : -1;
        } while (0);
        return 1;
    }

    for (int i = n_ignored; i < n_fields; i++) {
        uint8_t fid = fields[i];
        if (fid == EF_TEXT) {
            event->Text = dup_rtrimmed_text(p);
            event->Duration -= event->Start;
            return event->Text ? 0 : -1;
        }
        NEXTVAL(p, token);
        switch (fid) {
        case EF_LAYER:   event->Layer = parse_int_header(token); break;
        case EF_STYLE:   event->Style = ass_lookup_style(track, token); break;
        case EF_NAME:    dup_token_str(token, &event->Name); break;
        case EF_EFFECT:  dup_token_str(token, &event->Effect); break;
        case EF_MARGINL: event->MarginL = parse_int_header(token); break;
        case EF_MARGINR: event->MarginR = parse_int_header(token); break;
        case EF_MARGINV: event->MarginV = parse_int_header(token); break;
        case EF_START:   event->Start = string2timecode(track->library, token); break;
        case EF_END:     event->Duration = string2timecode(track->library, token); break;
        default: break;
        }
    }
    return 1;
}

static void set_style_alpha(ASS_Style *style, int32_t front_alpha, int32_t back_alpha)
{
        front_alpha  = FFMAX(FFMIN(front_alpha, 0xFF), 0);
        back_alpha = FFMAX(FFMIN(back_alpha, 0xFF), 0);
        style->PrimaryColour   = (style->PrimaryColour   & 0xFFFFFF00) | front_alpha;
        style->SecondaryColour = (style->SecondaryColour & 0xFFFFFF00) | front_alpha;
        style->OutlineColour   = (style->OutlineColour   & 0xFFFFFF00) | front_alpha;
        style->BackColour      = (style->BackColour      & 0xFFFFFF00) | back_alpha;
}

/**
 * \brief Apply command line style overrides (--ass-force-style option)
 * \param track track to apply overrides to
 * \param only_sid apply only the overrides for this style, or all overrides
 *        (including the [Script Info] ones) if negative
 * The format for overrides is [StyleName.]Field=Value
 */
static void process_force_style(ASS_Track *track, int only_sid)
{
    char **fs, *eq, *dt, *style, *tname, *token;
    ASS_Style *target;
    int sid;
    char **list = track->library->style_overrides;
    int first_sid = only_sid < 0 ? 0 : only_sid;
    int end_sid = only_sid < 0 ? track->n_styles : only_sid + 1;

    if (!list)
        return;

    for (fs = list; *fs; ++fs) {
        eq = strrchr(*fs, '=');
        if (!eq)
            continue;
        *eq = '\0';
        token = eq + 1;

        if (only_sid >= 0) {
            // [Script Info] overrides were applied when the track was read
        } else if (!ass_strcasecmp(*fs, "PlayResX"))
            track->PlayResX = parse_int_header(token);
        else if (!ass_strcasecmp(*fs, "PlayResY"))
            track->PlayResY = parse_int_header(token);
        else if (!ass_strcasecmp(*fs, "LayoutResX"))
            track->LayoutResX = parse_int_header(token);
        else if (!ass_strcasecmp(*fs, "LayoutResY"))
            track->LayoutResY = parse_int_header(token);
        else if (!ass_strcasecmp(*fs, "Timer"))
            track->Timer = ass_atof(token);
        else if (!ass_strcasecmp(*fs, "WrapStyle"))
            track->WrapStyle = parse_int_header(token);
        else if (!ass_strcasecmp(*fs, "ScaledBorderAndShadow"))
            track->ScaledBorderAndShadow = parse_bool(token);
        else if (!ass_strcasecmp(*fs, "Kerning"))
            track->Kerning = parse_bool(token);
        else if (!ass_strcasecmp(*fs, "YCbCr Matrix"))
            track->YCbCrMatrix = parse_ycbcr_matrix(token);

        dt = strrchr(*fs, '.');
        if (dt) {
            *dt = '\0';
            style = *fs;
            tname = dt + 1;
        } else {
            style = NULL;
            tname = *fs;
        }
        for (sid = first_sid; sid < end_sid; ++sid) {
            if (style == NULL
                || ass_strcasecmp(track->styles[sid].Name, style) == 0) {
                target = track->styles + sid;
                PARSE_START
                    STRVAL(FontName)
                    COLORVAL(PrimaryColour)
                    COLORVAL(SecondaryColour)
                    COLORVAL(OutlineColour)
                    COLORVAL(BackColour)
                    } else if (ass_strcasecmp(tname, "AlphaLevel") == 0) {
                        int32_t alpha = parse_int_header(token);
                        set_style_alpha(target, alpha, alpha);
                    FPVAL(FontSize)
                    INTVAL(Bold)
                    INTVAL(Italic)
                    INTVAL(Underline)
                    INTVAL(StrikeOut)
                    FPVAL(Spacing)
                    FPVAL(Angle)
                    INTVAL(BorderStyle)
                    INTVAL(Alignment)
                    INTVAL(Justify)
                    INTVAL(MarginL)
                    INTVAL(MarginR)
                    INTVAL(MarginV)
                    INTVAL(Encoding)
                    FPVAL(ScaleX)
                    FPVAL(ScaleY)
                    FPVAL(Outline)
                    FPVAL(Shadow)
                    FPVAL(Blur)
                PARSE_END
            }
        }
        *eq = '=';
        if (dt)
            *dt = '.';
    }
}

/**
 * \brief Parse command line style overrides (--ass-force-style option)
 * \param track track to apply overrides to
 * The format for overrides is [StyleName.]Field=Value
 */
void ass_process_force_style(ASS_Track *track)
{
    process_force_style(track, -1);
}

/**
 * \brief Parse the Style line
 * \param track track
 * \param str string to parse, zero-terminated
 * Allocates a new style struct.
*/
enum {
    SF_UNKNOWN = 0,
    SF_NAME, SF_FONTNAME, SF_PRIMARY, SF_SECONDARY, SF_OUTLINE_COL, SF_BACK,
    SF_ALPHALEVEL, SF_FONTSIZE, SF_BOLD, SF_ITALIC, SF_UNDERLINE, SF_STRIKEOUT,
    SF_SPACING, SF_ANGLE, SF_BORDERSTYLE, SF_ALIGNMENT, SF_MARGINL, SF_MARGINR,
    SF_MARGINV, SF_ENCODING, SF_SCALEX, SF_SCALEY, SF_OUTLINE, SF_SHADOW
};

static bool compile_style_format(ASS_Track *track)
{
    ASS_ParserPriv *pp = track->parser_priv;
    const char *fmt = track->style_format;
    if (pp->compiled_style_format_ptr == fmt && pp->style_field_ids)
        return true;
    if (pp->compiled_style_format_str && strcmp(pp->compiled_style_format_str, fmt) == 0) {
        pp->compiled_style_format_ptr = fmt;
        return true;
    }

    char *copy = strdup(fmt);
    if (!copy)
        return false;
    char *saved = strdup(fmt);
    if (!saved) {
        free(copy);
        return false;
    }

    int cap = 32, n = 0;
    uint8_t *ids = malloc((size_t) cap);
    if (!ids) {
        free(copy);
        free(saved);
        return false;
    }

    char *q = copy;
    char *tname;
    while ((tname = next_token(&q, true)) != NULL) {
        if (n == cap) {
            cap *= 2;
            uint8_t *nids = realloc(ids, (size_t) cap);
            if (!nids) {
                free(ids);
                free(copy);
                free(saved);
                return false;
            }
            ids = nids;
        }
        uint8_t id = SF_UNKNOWN;
        if (!ass_strcasecmp(tname, "Name")) id = SF_NAME;
        else if (!ass_strcasecmp(tname, "Fontname")) id = SF_FONTNAME;
        else if (!ass_strcasecmp(tname, "PrimaryColour")) id = SF_PRIMARY;
        else if (!ass_strcasecmp(tname, "SecondaryColour")) id = SF_SECONDARY;
        else if (!ass_strcasecmp(tname, "OutlineColour")) id = SF_OUTLINE_COL;
        else if (!ass_strcasecmp(tname, "BackColour")) id = SF_BACK;
        else if (!ass_strcasecmp(tname, "AlphaLevel")) id = SF_ALPHALEVEL;
        else if (!ass_strcasecmp(tname, "Fontsize")) id = SF_FONTSIZE;
        else if (!ass_strcasecmp(tname, "Bold")) id = SF_BOLD;
        else if (!ass_strcasecmp(tname, "Italic")) id = SF_ITALIC;
        else if (!ass_strcasecmp(tname, "Underline")) id = SF_UNDERLINE;
        else if (!ass_strcasecmp(tname, "StrikeOut")) id = SF_STRIKEOUT;
        else if (!ass_strcasecmp(tname, "Spacing")) id = SF_SPACING;
        else if (!ass_strcasecmp(tname, "Angle")) id = SF_ANGLE;
        else if (!ass_strcasecmp(tname, "BorderStyle")) id = SF_BORDERSTYLE;
        else if (!ass_strcasecmp(tname, "Alignment")) id = SF_ALIGNMENT;
        else if (!ass_strcasecmp(tname, "MarginL")) id = SF_MARGINL;
        else if (!ass_strcasecmp(tname, "MarginR")) id = SF_MARGINR;
        else if (!ass_strcasecmp(tname, "MarginV")) id = SF_MARGINV;
        else if (!ass_strcasecmp(tname, "Encoding")) id = SF_ENCODING;
        else if (!ass_strcasecmp(tname, "ScaleX")) id = SF_SCALEX;
        else if (!ass_strcasecmp(tname, "ScaleY")) id = SF_SCALEY;
        else if (!ass_strcasecmp(tname, "Outline")) id = SF_OUTLINE;
        else if (!ass_strcasecmp(tname, "Shadow")) id = SF_SHADOW;
        ids[n++] = id;
    }
    free(copy);

    free(pp->compiled_style_format_str);
    free(pp->style_field_ids);
    pp->compiled_style_format_str = saved;
    pp->compiled_style_format_ptr = fmt;
    pp->style_field_ids = ids;
    pp->n_style_fields = n;
    return true;
}

static int process_style(ASS_Track *track, char *str)
{
    char *token;
    char *p = str;
    int sid;
    ASS_Style *style;
    ASS_Style *target;

    if (!track->style_format) {
        // no style format header
        // probably an ancient script version
        track->parser_priv->compiled_style_format_ptr = NULL;
        if (track->track_type == TRACK_TYPE_SSA)
            track->style_format = strdup(ssa_style_format);
        else
            track->style_format = strdup(ass_style_format);
        if (!track->style_format)
            return -1;
    }

    if (!compile_style_format(track))
        return -1;

    ass_msg(track->library, MSGL_V, "[%p] Style: %s", track, str);

    sid = ass_alloc_style(track);
    if (sid < 0)
        return -1;

    style = track->styles + sid;
    target = style;

    // fill style with some default values
    style->ScaleX = 100.;
    style->ScaleY = 100.;

    int32_t ssa_alpha = 0;
    const uint8_t *fields = track->parser_priv->style_field_ids;
    int n_fields = track->parser_priv->n_style_fields;

    for (int fi = 0; fi < n_fields; fi++) {
        NEXTVAL(p, token);
        switch (fields[fi]) {
        case SF_NAME:
            while (*token == '*') ++token;
            if (!dup_token_str(token, &target->Name))
                goto fail;
            break;
        case SF_FONTNAME: dup_token_str(token, &target->FontName); break;
        case SF_PRIMARY: target->PrimaryColour = parse_color_header(token); break;
        case SF_SECONDARY: target->SecondaryColour = parse_color_header(token); break;
        case SF_OUTLINE_COL: target->OutlineColour = parse_color_header(token); break;
        case SF_BACK:
            target->BackColour = parse_color_header(token);
            // SSA uses BackColour for both outline and shadow
            // this will destroy SSA's TertiaryColour, but i'm not going to use it anyway
            if (track->track_type == TRACK_TYPE_SSA)
                target->OutlineColour = target->BackColour;
            break;
        case SF_ALPHALEVEL: ssa_alpha = parse_int_header(token); break;
        case SF_FONTSIZE: target->FontSize = ass_atof(token); break;
        case SF_BOLD: target->Bold = parse_int_header(token); break;
        case SF_ITALIC: target->Italic = parse_int_header(token); break;
        case SF_UNDERLINE: target->Underline = parse_int_header(token); break;
        case SF_STRIKEOUT: target->StrikeOut = parse_int_header(token); break;
        case SF_SPACING: target->Spacing = ass_atof(token); break;
        case SF_ANGLE: target->Angle = ass_atof(token); break;
        case SF_BORDERSTYLE: target->BorderStyle = parse_int_header(token); break;
        case SF_ALIGNMENT:
            target->Alignment = parse_int_header(token);
            if (track->track_type == TRACK_TYPE_ASS)
                target->Alignment = numpad2align(target->Alignment);
            // VSFilter compatibility
            else if (target->Alignment == 8)
                target->Alignment = 3;
            else if (target->Alignment == 4)
                target->Alignment = 11;
            break;
        case SF_MARGINL: target->MarginL = parse_int_header(token); break;
        case SF_MARGINR: target->MarginR = parse_int_header(token); break;
        case SF_MARGINV: target->MarginV = parse_int_header(token); break;
        case SF_ENCODING: target->Encoding = parse_int_header(token); break;
        case SF_SCALEX: target->ScaleX = ass_atof(token); break;
        case SF_SCALEY: target->ScaleY = ass_atof(token); break;
        case SF_OUTLINE: target->Outline = ass_atof(token); break;
        case SF_SHADOW: target->Shadow = ass_atof(token); break;
        default: break;
        }
    }

    // VSF compat: always set BackColour Alpha to 0x80 in SSA
    if (track->track_type == TRACK_TYPE_SSA)
        set_style_alpha(style, ssa_alpha, 0x80);
    style->ScaleX = FFMAX(style->ScaleX, 0.) / 100.;
    style->ScaleY = FFMAX(style->ScaleY, 0.) / 100.;
    style->Spacing = FFMAX(style->Spacing, 0.);
    style->Outline = FFMAX(style->Outline, 0.);
    style->Shadow = FFMAX(style->Shadow, 0.);
    style->Bold = !!style->Bold;
    style->Italic = !!style->Italic;
    style->Underline = !!style->Underline;
    style->StrikeOut = !!style->StrikeOut;
    if (!style->Name || !*style->Name) {
        free(style->Name);
        style->Name = strdup("Default");
    }
    if (!style->FontName)
        style->FontName = strdup("Arial");
    if (!style->Name || !style->FontName)
        goto fail;
    if (strcmp(target->Name, "Default") == 0)
        track->default_style = sid;
    ass_style_hash_invalidate(track);
    return 0;

fail:
    ass_free_style(track, sid);
    track->n_styles--;
    return -1;
}

static bool format_line_compare(const char *fmt1, const char *fmt2)
{
#define TOKEN_ALIAS1(token, name, alias) \
    if (token ## _end - token ## _start == sizeof( #alias ) - 1 &&     \
            !strncmp(token ## _start, #alias, sizeof( #alias ) - 1)) { \
        token ## _start = #name;                                       \
        token ## _end = token ## _start + sizeof( #name ) - 1;         \
    }
#define TOKEN_ALIAS(name, alias) TOKEN_ALIAS1(tk1, name, alias) TOKEN_ALIAS1(tk2, name, alias)

    while (true) {
        const char *tk1_start, *tk2_start;
        const char *tk1_end, *tk2_end;

        skip_spaces((char**)&fmt1);
        skip_spaces((char**)&fmt2);
        if (!*fmt1 || !*fmt2)
            break;

        advance_token_pos(&fmt1, &tk1_start, &tk1_end);
        advance_token_pos(&fmt2, &tk2_start, &tk2_end);
        rskip_spaces((char**)&tk1_end, (char*)tk1_start);
        rskip_spaces((char**)&tk2_end, (char*)tk2_start);

        TOKEN_ALIAS(Name, Actor)
        if ((tk1_end-tk1_start) != (tk2_end-tk2_start))
            return false;
        if (ass_strncasecmp(tk1_start, tk2_start, tk1_end-tk1_start))
            return false;
    }
    return *fmt1 == *fmt2;

#undef TOKEN_ALIAS
#undef TOKEN_ALIAS1
}


/**
 * \brief Set SBAS=1 if not set explicitly in case of custom format line
 * \param track track
 * \param fmt   format line of file
 * \param std   standard format line
 *
 * As of writing libass is the only renderer accepting custom format lines.
 * For years libass defaulted SBAS to yes instead of no.
 * To avoid breaking released scripts with custom format lines,
 * keep SBAS=1 default for custom format files.
 */
static void custom_format_line_compatibility(ASS_Track *const track,
                                             const char *const fmt,
                                             const char *const std)
{
    if (!(track->parser_priv->header_flags & SINFO_SCALEDBORDER)
        && !format_line_compare(fmt, std)) {
        ass_msg(track->library, MSGL_INFO,
               "Track has custom format line(s). "
                "'ScaledBorderAndShadow' will default to 'yes'.");
        track->ScaledBorderAndShadow = 1;
    }
}

static int process_styles_line(ASS_Track *track, char *str)
{
    int ret = 0;
    if (!strncmp(str, "Format:", 7)) {
        char *p = str + 7;
        skip_spaces(&p);
        track->parser_priv->compiled_style_format_ptr = NULL;
        free(track->style_format);
        track->style_format = strdup(p);
        if (!track->style_format)
            return -1;
        ass_msg(track->library, MSGL_DBG2, "Style format: %s",
               track->style_format);
        if (track->track_type == TRACK_TYPE_ASS)
            custom_format_line_compatibility(track, p, ass_style_format);
        else
            custom_format_line_compatibility(track, p, ssa_style_format);
    } else if (!strncmp(str, "Style:", 6)) {
        char *p = str + 6;
        skip_spaces(&p);
        ret = process_style(track, p);
    }
    return ret;
}

int ass_track_set_style(ASS_Track *track, int sid, const char *line, size_t len)
{
    // styles[0] is libass's built-in default style; no script line sets it
    if (!track || !track->parser_priv || sid <= 0 || sid >= track->n_styles ||
            (!line && len) || len == SIZE_MAX)
        return -1;

    char *buf = malloc(len + 1);
    if (!buf)
        return -1;
    if (len)
        memcpy(buf, line, len);
    buf[len] = '\0';

    // take the first line, as process_text and process_line would
    char *p = buf;
    while (1) {
        if ((*p == '\r') || (*p == '\n'))
            ++p;
        else if (p[0] == '\xef' && p[1] == '\xbb' && p[2] == '\xbf')
            p += 3;         // U+FFFE (BOM)
        else
            break;
    }
    p[strcspn(p, "\r\n")] = '\0';
    skip_spaces(&p);

    int ret = -1;
    int old_n_styles = track->n_styles;
    int old_default_style = track->default_style;
    if (strncmp(p, "Style:", 6) || !track->style_format)
        goto done;
    p += 6;
    skip_spaces(&p);

    // parse into a new style at the end, then move it into place
    if (process_style(track, p) < 0 || track->n_styles != old_n_styles + 1)
        goto done;
    ASS_Style *parsed = track->styles + old_n_styles;
    if (strcmp(parsed->Name, track->styles[sid].Name)) {
        // events refer to styles by the index their name resolved to at parse time
        ass_free_style(track, old_n_styles);
    } else {
        ass_free_style(track, sid);
        track->styles[sid] = *parsed;
        ret = 0;
    }
    track->n_styles = old_n_styles;
    // unchanged: the last style named "Default" keeps its name and index
    track->default_style = old_default_style;
    ass_style_hash_invalidate(track);

    if (!ret) {
        process_force_style(track, sid);
        ass_track_reset_layout_state(track);
    }

done:
    free(buf);
    return ret;
}

static inline void parse_script_type(ASS_Track *track, const char *str)
{
    // VSF compat: don't check for leading 'v' and
    // parse value from the last non-space backwards
    const char *p = str + strlen(str);
    rskip_spaces((char **) &p, (char *) str);
    size_t len = p - str;
    if (len < 4) // rskip_spaces stops _at_ last space
        return;

    int ver = TRACK_TYPE_SSA;
    if (*(p-1) == '+') {
        ver = TRACK_TYPE_ASS;
        --len; --p;
    }

    if (len >= 4 && !strncmp(p-4, "4.00", 4))
        track->track_type = ver;
}

static inline void check_duplicate_info_line(const ASS_Track *const track,
                                             const ScriptInfo si,
                                             const char *const name)
{
    if (track->parser_priv->header_flags & si)
        ass_msg(track->library, MSGL_WARN,
            "Duplicate Script Info Header '%s'. Previous value overwritten!",
            name);
    else
        track->parser_priv->header_flags |= si;
}

static int process_info_line(ASS_Track *track, char *str)
{
    if (!strncmp(str, "PlayResX:", 9)) {
        check_duplicate_info_line(track, SINFO_PLAYRESX, "PlayResX");
        track->PlayResX = parse_int_header(str + 9);
    } else if (!strncmp(str, "PlayResY:", 9)) {
        check_duplicate_info_line(track, SINFO_PLAYRESY, "PlayResY");
        track->PlayResY = parse_int_header(str + 9);
    } else if (!strncmp(str, "LayoutResX:", 11)) {
        check_duplicate_info_line(track, SINFO_LAYOUTRESX, "LayoutResX");
        track->LayoutResX = parse_int_header(str + 11);
    } else if (!strncmp(str, "LayoutResY:", 11)) {
        check_duplicate_info_line(track, SINFO_LAYOUTRESY, "LayoutResY");
        track->LayoutResY = parse_int_header(str + 11);
    } else if (!strncmp(str, "Timer:", 6)) {
        check_duplicate_info_line(track, SINFO_TIMER, "Timer");
        track->Timer = ass_atof(str + 6);
    } else if (!strncmp(str, "WrapStyle:", 10)) {
        check_duplicate_info_line(track, SINFO_WRAPSTYLE, "WrapStyle");
        track->WrapStyle = parse_int_header(str + 10);
    } else if (!strncmp(str, "ScaledBorderAndShadow:", 22)) {
        check_duplicate_info_line(track, SINFO_SCALEDBORDER,
                                    "ScaledBorderAndShadow");
        track->ScaledBorderAndShadow = parse_bool(str + 22);
    } else if (!strncmp(str, "Kerning:", 8)) {
        check_duplicate_info_line(track, SINFO_KERNING, "Kerning");
        track->Kerning = parse_bool(str + 8);
    } else if (!strncmp(str, "YCbCr Matrix:", 13)) {
        check_duplicate_info_line(track, SINFO_COLOURMATRIX, "YCbCr Matrix");
        track->YCbCrMatrix = parse_ycbcr_matrix(str + 13);
    } else if (!strncmp(str, "Language:", 9)) {
        check_duplicate_info_line(track, SINFO_LANGUAGE, "Language");
        char *p = str + 9;
        while (*p && ass_isspace(*p)) p++;
        free(track->Language);
        track->Language = strndup(p, 2);
    } else if (!strncmp(str, "ScriptType:", 11)) {
        check_duplicate_info_line(track, SINFO_SCRIPTTYPE, "ScriptType");
        parse_script_type(track, str + 11);
    } else if (!strncmp(str, "; Script generated by ", 22)) {
        if (!strncmp(str + 22,"FFmpeg/Lavc", 11))
            track->parser_priv->header_flags |= GENBY_FFMPEG;
    }
    return 0;
}

static void event_format_fallback(ASS_Track *track)
{
    track->parser_priv->state = PST_EVENTS;
    track->parser_priv->compiled_event_format_ptr = NULL;
    if (track->track_type == TRACK_TYPE_SSA)
        track->event_format = strdup(ssa_event_format);
    else
        track->event_format = strdup(ass_event_format);
    ass_msg(track->library, MSGL_V,
            "No event format found, using fallback");
}

/**
 * \brief Return if track is post-signature and pre-SBAS ffmpeg track
 * \param track track
*/
static bool detect_legacy_conv_subs(ASS_Track *track)
{
    /*
     * FFmpeg and libav convert srt subtitles to ass.
     * In legacy versions, they did not set the 'ScaledBorderAndShadow' header,
     * but expected it to default to yes (which libass did).
     * To avoid breaking them, we try to detect these
     * converted subs by common properties of ffmpeg/libav's converted subs.
     * Since files with custom format lines (-2014.10.11) default to SBAS=1
     * regardless of being ffmpeg generated or not, we are only concerned with
     * post-signature and pre-SBAS ffmpeg-files (2014.10.11-2020.04.17).
     * We want to avoid matching modified ffmpeg files though.
     *
     * Relevant ffmpeg commits are:
     *  2c77c90684e24ef16f7e7c4462e011434cee6a98  2010.12.29
     *    Initial conversion format.
     *    Style "Format:" line is mix of SSA and ASS
     *    Event "Format:" line
     *     "Format: Layer, Start, End, Text\r\n"
     *    Only Header in ScriptInfo is "ScriptType: v4.00+"
     *  0e7782c08ec77739edb0b98ba5d896b45e98235f  2012.06.15
     *    Adds 'Style' to Event "Format:" line
     *  5039aadf68deb9ad6dd0737ea11259fe53d3727b  2014.06.18
     *    Adds PlayerRes(X|Y) (384x288)
     *    (moved below ScriptType: a few minutes later)
     *  40b9f28641b696c6bb73ce49dc97c2ce2700cbdb  2014.10.11 14:31:23 +0200
     *    Regular full ASS Event and Style "Format:" lines
     *  52b0a0ecaa02e17f7e01bead8c3f215f1cfd48dc  2014.10.11 18:37:43 +0200 <==
     *    Signature comment
     *  56bc0a6736cdc7edab837ff8f304661fd16de0e4  2015.02.08
     *    Allow custom PlayRes(X|Y)
     *  a8ba2a2c1294a330a0e79ae7f0d3a203a7599166  2020.04.17
     *    Set 'ScaledBorderAndShadow: yes'
     *
     * libav outputs initial ffmpeg format. (no longer maintained)
     */

    // GENBY_FFMPEG and exact ffmpeg headers required
    if (track->parser_priv->header_flags
            != (SINFO_SCRIPTTYPE | SINFO_PLAYRESX | SINFO_PLAYRESY | GENBY_FFMPEG))
        return false;

    // Legacy ffmpeg only ever has one style
    // Check 2 not 1 because libass also adds a def style
    if (track->n_styles != 2
        || strncmp(track->styles[1].Name, "Default", 7))
        return false;

    return true;
}


static int process_events_line(ASS_Track *track, char *str)
{
    if (!strncmp(str, "Format:", 7)) {
        char *p = str + 7;
        skip_spaces(&p);
        track->parser_priv->compiled_event_format_ptr = NULL;
        free(track->event_format);
        track->event_format = strdup(p);
        if (!track->event_format)
            return -1;
        ass_msg(track->library, MSGL_DBG2, "Event format: %s", track->event_format);
        if (track->track_type == TRACK_TYPE_ASS)
            custom_format_line_compatibility(track, p, ass_event_format);
        else
            custom_format_line_compatibility(track, p, ssa_event_format);

        // Guess if we are dealing with legacy ffmpeg subs and change accordingly
        // If file has no event format it was probably not created by ffmpeg/libav
        if (detect_legacy_conv_subs(track)) {
            track->ScaledBorderAndShadow = 1;
            ass_msg(track->library, MSGL_INFO,
                    "Track treated as legacy ffmpeg sub.");
        }
    } else if (!strncmp(str, "Dialogue:", 9)) {
        // This should never be reached for embedded subtitles.
        // They have slightly different format and are parsed in ass_process_chunk,
        // called directly from demuxer
        int eid;
        ASS_Event *event;

        // We can't parse events without event_format
        if (!track->event_format) {
            event_format_fallback(track);
            if (!track->event_format)
                return -1;
        }

        str += 9;
        skip_spaces(&str);

        eid = ass_alloc_event(track);
        if (eid < 0)
            return -1;
        event = track->events + eid;

        int ret = process_event_tail(track, event, str, 0);
        if (!ret) {
            update_prune_ts(track, event->Start + event->Duration);
            return 0;
        }
        // If something went wrong, discard the useless Event
        ass_free_event(track, eid);
        track->n_events--;
        return ret;
    } else if (!strncmp(str, "Comment:", 8)) {
        // Ignore Comments
    } else {
        ass_msg(track->library, MSGL_V, "Not understood: '%.30s'", str);
    }
    return 0;
}

static unsigned char *decode_chars(const unsigned char *src,
                                   unsigned char *dst, size_t cnt_in)
{
    uint32_t value = 0;
    for (size_t i = 0; i < cnt_in; i++)
        value |= (uint32_t) ((src[i] - 33u) & 63) << 6 * (3 - i);

    *dst++ = value >> 16;
    if (cnt_in >= 3)
        *dst++ = value >> 8 & 0xff;
    if (cnt_in >= 4)
        *dst++ = value & 0xff;
    return dst;
}

static void reset_embedded_font_parsing(ASS_ParserPriv *parser_priv)
{
    free(parser_priv->fontname);
    free(parser_priv->fontdata);
    parser_priv->fontname = NULL;
    parser_priv->fontdata = NULL;
    parser_priv->fontdata_size = 0;
    parser_priv->fontdata_used = 0;
}

static void free_font_buf_cb(void *opaque)
{
    free(opaque);
}

static int decode_font(ASS_Track *track)
{
    size_t size = track->parser_priv->fontdata_used;

    ass_msg(track->library, MSGL_V, "Font: %zu bytes encoded data", size);
    if (!track->library->extract_fonts || size % 4 == 1) {
        if (size % 4 == 1)
            ass_msg(track->library, MSGL_ERR, "Bad encoded data size");
        reset_embedded_font_parsing(track->parser_priv);
        return 0;
    }

    // Decode in-place: 4 encoded bytes -> 3 decoded bytes, so q <= p always holds.
    unsigned char *buf = (unsigned char *) track->parser_priv->fontdata;
    if (!buf && size > 0) {
        reset_embedded_font_parsing(track->parser_priv);
        return 0;
    }
    unsigned char *p = buf;
    unsigned char *q = buf;
    size_t quads = size >> 2;
    for (size_t i = 0; i < quads; i++, p += 4, q += 3) {
        uint32_t v = ((uint32_t) ((p[0] - 33u) & 63u) << 18) |
                     ((uint32_t) ((p[1] - 33u) & 63u) << 12) |
                     ((uint32_t) ((p[2] - 33u) & 63u) <<  6) |
                     ((uint32_t) ((p[3] - 33u) & 63u));
        q[0] = (unsigned char) (v >> 16);
        q[1] = (unsigned char) (v >> 8);
        q[2] = (unsigned char) v;
    }
    if ((size & 3) == 2) {
        q = decode_chars(p, q, 2);
    } else if ((size & 3) == 3) {
        q = decode_chars(p, q, 3);
    }
    size_t dsize = (size_t) (q - buf);
    assert(dsize == size / 4 * 3 + FFMAX(size % 4, 1) - 1);

    if (dsize > 0 && dsize <= (size_t) INT_MAX) {
        // Zero-copy handoff of decoded buffer to library font store.
        char *handoff = track->parser_priv->fontdata;
        track->parser_priv->fontdata = NULL;
        track->parser_priv->fontdata_size = 0;
        track->parser_priv->fontdata_used = 0;
        ass_add_font_ref(track->library, track->parser_priv->fontname,
                         handoff, dsize, free_font_buf_cb, handoff);
    }

    reset_embedded_font_parsing(track->parser_priv);
    return 0;
}

static int process_fonts_line_len(ASS_Track *track, const char *str, size_t len)
{
    if (len >= 9 && !memcmp(str, "fontname:", 9)) {
        const char *p = str + 9;
        const char *end = str + len;
        while (p < end && (*p == ' ' || *p == '\t'))
            p++;
        if (track->parser_priv->fontname)
            decode_font(track);
        if (!track->library->extract_fonts)
            return 0;
        size_t nlen = (size_t) (end - p);
        char *fn = malloc(nlen + 1);
        if (!fn)
            return -1;
        if (nlen)
            memcpy(fn, p, nlen);
        fn[nlen] = '\0';
        track->parser_priv->fontname = fn;
        ass_msg(track->library, MSGL_V, "Fontname: %s", fn);
        return 0;
    }

    if (!track->library->extract_fonts)
        return 0;

    if (!track->parser_priv->fontname) {
        ass_msg(track->library, MSGL_V, "Not understood: '%.*s'", (int) len, str);
        return 1;
    }

    if (track->parser_priv->fontdata_used >=
        SIZE_MAX - FFMAX(len, (size_t) 100 * 1024)) {
        goto mem_fail;
    } else if (track->parser_priv->fontdata_used + len >
               track->parser_priv->fontdata_size) {
        size_t need = track->parser_priv->fontdata_used + len;
        size_t doubled = track->parser_priv->fontdata_size <= SIZE_MAX / 2
                             ? track->parser_priv->fontdata_size * 2
                             : SIZE_MAX;
        size_t new_size = FFMAX(FFMAX(need, doubled), (size_t) 128 * 1024);
        if (!ASS_REALLOC_ARRAY(track->parser_priv->fontdata, new_size))
            goto mem_fail;
        track->parser_priv->fontdata_size = new_size;
    }
    if (!track->parser_priv->fontdata)
        return 0;
    if (len)
        memcpy(track->parser_priv->fontdata + track->parser_priv->fontdata_used,
               str, len);
    track->parser_priv->fontdata_used += len;
    return 0;

mem_fail:
    reset_embedded_font_parsing(track->parser_priv);
    return -1;
}

static int process_fonts_line(ASS_Track *track, char *str)
{
    return process_fonts_line_len(track, str, strlen(str));
}

/**
 * \brief Parse a header line
 * \param track track
 * \param str string to parse, zero-terminated
*/
static int process_line(ASS_Track *track, char *str)
{
    skip_spaces(&str);
    if (*str == '[') {
        if (!ass_strncasecmp(str, "[Script Info]", 13)) {
            track->parser_priv->state = PST_INFO;
            return 0;
        } else if (!ass_strncasecmp(str, "[V4 Styles]", 11)) {
            track->parser_priv->state = PST_STYLES;
            track->track_type = TRACK_TYPE_SSA;
            return 0;
        } else if (!ass_strncasecmp(str, "[V4+ Styles]", 12)) {
            track->parser_priv->state = PST_STYLES;
            track->track_type = TRACK_TYPE_ASS;
            return 0;
        } else if (!ass_strncasecmp(str, "[Events]", 8)) {
            track->parser_priv->state = PST_EVENTS;
            return 0;
        } else if (!ass_strncasecmp(str, "[Fonts]", 7)) {
            track->parser_priv->state = PST_FONTS;
            return 0;
        }
    }
    switch (track->parser_priv->state) {
    case PST_INFO:
        process_info_line(track, str);
        break;
    case PST_STYLES:
        process_styles_line(track, str);
        break;
    case PST_EVENTS:
        process_events_line(track, str);
        break;
    case PST_FONTS:
        process_fonts_line(track, str);
        break;
    default:
        break;
    }
    return 0;
}

static inline const char *find_line_end_bounded(const char *p, const char *end)
{
#ifdef __wasm_simd128__
    const v128_t v_nl = wasm_i8x16_splat('\n');
    const v128_t v_cr = wasm_i8x16_splat('\r');
    const v128_t v_z  = wasm_i8x16_splat('\0');
    while (p + 16 <= end) {
        v128_t v = wasm_v128_load(p);
        v128_t m = wasm_v128_or(wasm_v128_or(wasm_i8x16_eq(v, v_nl),
                                             wasm_i8x16_eq(v, v_cr)),
                                wasm_i8x16_eq(v, v_z));
        int mask = wasm_i8x16_bitmask(m);
        if (mask)
            return p + __builtin_ctz((unsigned) mask);
        p += 16;
    }
#endif
    while (p < end && *p != '\0' && *p != '\r' && *p != '\n')
        ++p;
    return p;
}

static int process_text_const(ASS_Track *track, const char *buf, size_t bufsize)
{
    const char *p = buf;
    const char *end = buf + bufsize;
    char stack_line[1024];
    char *heap_line = NULL;
    size_t heap_cap = 0;

    while (p < end) {
        while (p < end) {
            if (*p == '\r' || *p == '\n')
                ++p;
            else if (end - p >= 3 && p[0] == '\xef' && p[1] == '\xbb' && p[2] == '\xbf')
                p += 3;
            else
                break;
        }
        if (p >= end || *p == '\0')
            break;

        const char *q = find_line_end_bounded(p, end);
        size_t len = (size_t) (q - p);
        if (len == 0)
            break;

        const char *s = p;
        while (s < q && (*s == ' ' || *s == '\t'))
            s++;
        size_t slen = (size_t) (q - s);

        if (track->parser_priv->state == PST_FONTS && (slen == 0 || *s != '[')) {
            if (track->library->extract_fonts)
                process_fonts_line_len(track, s, slen);
        } else if (track->parser_priv->state == PST_EVENTS &&
                   slen >= 8 && !memcmp(s, "Comment:", 8)) {
            // Skip comments with zero copy
        } else {
            char *line;
            if (slen < sizeof(stack_line)) {
                line = stack_line;
            } else {
                if (slen + 1 > heap_cap) {
                    size_t doubled = heap_cap <= SIZE_MAX / 2 ? heap_cap * 2 : SIZE_MAX;
                    size_t ncap = FFMAX(slen + 1, doubled);
                    char *nb = realloc(heap_line, ncap);
                    if (!nb)
                        break;
                    heap_line = nb;
                    heap_cap = ncap;
                }
                line = heap_line;
            }
            if (slen)
                memcpy(line, s, slen);
            line[slen] = '\0';
            process_line(track, line);
        }

        if (q >= end || *q == '\0')
            break;
        p = q + 1;
    }
    free(heap_line);
    // there is no explicit end-of-font marker in ssa/ass
    if (track->parser_priv->fontname)
        decode_font(track);
    return 0;
}

static int process_text(ASS_Track *track, char *str)
{
    char *p = str;
    while (1) {
        char *q;
        while (1) {
            if ((*p == '\r') || (*p == '\n'))
                ++p;
            else if (p[0] == '\xef' && p[1] == '\xbb' && p[2] == '\xbf')
                p += 3;         // U+FFFE (BOM)
            else
                break;
        }
        for (q = p; ((*q != '\0') && (*q != '\r') && (*q != '\n')); ++q) {
        };
        if (q == p)
            break;
        if (*q != '\0')
            *(q++) = '\0';
        process_line(track, p);
        if (*q == '\0')
            break;
        p = q;
    }
    // there is no explicit end-of-font marker in ssa/ass
    if (track->parser_priv->fontname)
        decode_font(track);
    return 0;
}

/**
 * \brief Process a chunk of subtitle stream data.
 * \param track track
 * \param data string to parse
 * \param size length of data
*/
void ass_process_data(ASS_Track *track, const char *data, int size)
{
    if (!data || size <= 0)
        return;

    ass_msg(track->library, MSGL_V, "Event: %.*s", size, data);
    process_text_const(track, data, (size_t) size);
}

/**
 * \brief Process CodecPrivate section of subtitle stream
 * \param track track
 * \param data string to parse
 * \param size length of data
 CodecPrivate section contains [Stream Info] and [V4+ Styles] ([V4 Styles] for SSA) sections
*/
void ass_process_codec_private(ASS_Track *track, const char *data, int size)
{
    ass_process_data(track, data, size);

    // probably an mkv produced by ancient mkvtoolnix
    // such files don't have [Events] and Format: headers
    if (!track->event_format)
        event_format_fallback(track);

    ass_process_force_style(track);
}

static int check_duplicate_event(ASS_Track *track, int ReadOrder)
{
    ASS_ParserPriv *pp = track->parser_priv;
    if (pp->read_order_indexed) {
        int r = test_and_set_read_order_bit(track, ReadOrder);
        if (r >= 0)
            return r > 0;
        // Allocation failure: drop the incomplete index so subsequent calls
        // don't miss events inserted via the linear fallback.
        reset_read_order_index(pp);
    }
    for (int i = 0; i < track->n_events; i++)
        if (track->events[i].ReadOrder == ReadOrder)
            return 1;
    return 0;
}

void ass_set_check_readorder(ASS_Track *track, int check_readorder)
{
    int enabled = check_readorder == 1;
    if (track->parser_priv->check_readorder != enabled) {
        track->parser_priv->check_readorder = enabled;
        reset_read_order_index(track->parser_priv);
    }
}

/**
 * \brief Process a chunk of subtitle stream data. In Matroska, this contains exactly 1 event (or a commentary).
 * \param track track
 * \param data string to parse
 * \param size length of data
 * \param timecode starting time of the event (milliseconds)
 * \param duration duration of the event (milliseconds)
*/
void ass_process_chunk(ASS_Track *track, const char *data, int size,
                       long long timecode, long long duration)
{
    char stack_buf[1024];
    char *str = NULL;
    int eid;
    char *p;
    char *token;
    ASS_Event *event;
    ASS_ParserPriv *pp = track->parser_priv;
    int check_readorder = pp->check_readorder;

    if (check_readorder && !pp->read_order_indexed) {
        bool ok = true;
        for (int i = 0; i < track->n_events; i++) {
            if (test_and_set_read_order_bit(track, track->events[i].ReadOrder) < 0) {
                ok = false;
                break;
            }
        }
        if (ok)
            pp->read_order_indexed = true;
        else
            reset_read_order_index(pp);
    }

    if (!track->event_format) {
        ass_msg(track->library, MSGL_WARN, "Event format header missing");
        return;
    }

    if (!data || size <= 0)
        return;

    // Copy small chunks onto the stack, parse ReadOrder and reject duplicates
    // before allocating an event slot or invalidating event block summaries.
    str = ((size_t) size < sizeof(stack_buf)) ? stack_buf : malloc((size_t) size + 1);
    if (!str)
        return;
    memcpy(str, data, (size_t) size);
    str[size] = '\0';
    ass_msg(track->library, MSGL_V, "Event at %" PRId64 ", +%" PRId64 ": %s",
           (int64_t) timecode, (int64_t) duration, str);

    p = str;
    token = next_token(&p, false);
    if (!token)
        goto cleanup;
    int read_order = atoi(token);
    if (check_readorder && check_duplicate_event(track, read_order))
        goto cleanup;

    eid = ass_alloc_event(track);
    if (eid < 0) {
        if (check_readorder && pp->read_order_indexed)
            clear_read_order_bit(track, read_order);
        goto cleanup;
    }
    event = track->events + eid;
    event->ReadOrder = read_order;

    do {
        NEXTVAL(p, token);
        event->Layer = parse_int_header(token);

        if (process_event_tail(track, event, p, 3))
            break;

        event->Start = timecode;
        event->Duration = duration;
        update_prune_ts(track, event->Start + event->Duration);
        goto cleanup;
    } while (0);
    // some error (ass_free_event clears the ReadOrder entry if indexed)
    ass_free_event(track, eid);
    track->n_events--;

cleanup:
    if (str != stack_buf)
        free(str);
}

/**
 * \brief Flush buffered events.
 * \param track track
*/
void ass_flush_events(ASS_Track *track)
{
    ASS_ParserPriv *pp = track->parser_priv;
    if (pp)
        reset_read_order_index(pp);
    if (track->events) {
        int eid;
        for (eid = 0; eid < track->n_events; eid++)
            ass_free_event(track, eid);
        track->n_events = 0;
        if (ass_events_are_managed(track)) {
            track->events = pp->events_alloc_base;
            track->max_events = pp->events_alloc_cap;
            pp->events_head_offset = 0;
        }
    }
    if (pp) {
        pp->event_blocks_valid = 0;
        pp->event_blocks_sorted = 0;
        pp->event_sorted_count = 0;
        pp->event_sorted_total = 0;
        pp->event_outlier_count = 0;
    }
}

void ass_track_events_modified(ASS_Track *track, int first_eid)
{
    ASS_ParserPriv *parser_priv = track->parser_priv;
    if (!parser_priv)
        return;
    if (parser_priv->event_blocks_sorted) {
        parser_priv->event_blocks_sorted = 0;
        parser_priv->event_sorted_count = 0;
        parser_priv->event_sorted_total = 0;
        parser_priv->event_outlier_count = 0;
        parser_priv->event_blocks_valid = 0;
        return;
    }
    int head = ass_events_head_offset(track);
    int abs_eid = head + FFMAX(first_eid, 0);
    if (abs_eid < parser_priv->event_blocks_valid)
        parser_priv->event_blocks_valid = abs_eid;
}

void ass_track_reset_layout_state(ASS_Track *track)
{
    if (track && track->parser_priv)
        track->parser_priv->layout_epoch++;
}

/**
 * \brief Parse one line of ass_track_splice_events input.
 * Does what process_line and process_events_line do with a "Dialogue:" line
 * in the [Events] section. Every other line, including Format lines and
 * section headers, yields no event and leaves the track unchanged.
 * \param str zero-terminated line, modified in place
 * \param event filled in if the line yields an event
 * \return 1 if event was filled in, 0 if the line yields no event,
 *         -1 on allocation failure
 */
static int parse_splice_line(ASS_Track *track, char *str, ASS_Event *event)
{
    skip_spaces(&str);
    if (strncmp(str, "Dialogue:", 9))
        return 0;
    str += 9;
    skip_spaces(&str);

    memset(event, 0, sizeof(*event));
    int ret = process_event_tail(track, event, str, 0);
    if (!ret)
        return 1;
    free(event->Name);
    free(event->Effect);
    free(event->Text);
    return ret < 0 ? -1 : 0;
}

int ass_track_splice_events(ASS_Track *track, int first_eid, int n_remove,
                            const char *lines, size_t len)
{
    if (!track || !track->parser_priv || !track->event_format ||
            first_eid < 0 || n_remove < 0 || first_eid > track->n_events ||
            n_remove > track->n_events - first_eid ||
            (!lines && len) || len == SIZE_MAX)
        return -1;

    char *buf = malloc(len + 1);
    if (!buf)
        return -1;
    if (len)
        memcpy(buf, lines, len);
    buf[len] = '\0';

    // parse into a separate array first, so that failures leave the track as is
    ASS_Event *added = NULL;
    int n_added = 0, max_added = 0;
    char *p = buf;
    while (1) {
        // split lines exactly as process_text does
        char *q;
        while (1) {
            if ((*p == '\r') || (*p == '\n'))
                ++p;
            else if (p[0] == '\xef' && p[1] == '\xbb' && p[2] == '\xbf')
                p += 3;         // U+FFFE (BOM)
            else
                break;
        }
        for (q = p; ((*q != '\0') && (*q != '\r') && (*q != '\n')); ++q) {
        };
        if (q == p)
            break;
        if (*q != '\0')
            *(q++) = '\0';

        if (n_added == max_added) {
            if (max_added >= INT_MAX / 4)
                goto fail;
            int new_max = max_added * 2 + 8;
            if (!ASS_REALLOC_ARRAY(added, new_max))
                goto fail;
            max_added = new_max;
        }
        int ret = parse_splice_line(track, p, added + n_added);
        if (ret < 0)
            goto fail;
        n_added += ret;

        if (*q == '\0')
            break;
        p = q;
    }

    int n_kept = track->n_events - n_remove;
    if (n_added > INT_MAX / 2 - n_kept)
        goto fail;
    int new_n = n_kept + n_added;
    if (new_n > track->max_events) {
        compact_events_to_base(track);
        if (new_n > track->max_events) {
            int new_max = FFMIN(FFMAX(new_n, track->max_events * 2 + 1), INT_MAX / 2);
            if (!ASS_REALLOC_ARRAY(track->events, new_max))
                goto fail;
            track->max_events = new_max;
            track->parser_priv->events_alloc_base = track->events;
            track->parser_priv->events_alloc_cap = new_max;
            track->parser_priv->events_head_offset = 0;
        }
    }

    // the duplicate check index no longer matches; ass_process_chunk rebuilds it
    reset_read_order_index(track->parser_priv);

    // ass_free_event also marks the event index from first_eid on as changed
    for (int i = first_eid; i < first_eid + n_remove; i++)
        ass_free_event(track, i);
    int n_tail = track->n_events - first_eid - n_remove;
    if (n_added != n_remove && n_tail > 0)
        memmove(track->events + first_eid + n_added,
                track->events + first_eid + n_remove,
                (size_t) n_tail * sizeof(*track->events));
    if (n_added)
        memcpy(track->events + first_eid, added,
               (size_t) n_added * sizeof(*track->events));
    track->n_events = new_n;

    if (new_n == 0)
        compact_events_to_base(track);

    // number events like parse_memory: external subs have no ReadOrder field;
    // later events keep theirs unless their ids moved
    int renumber_end = n_added != n_remove ? new_n : first_eid + n_added;
    for (int i = first_eid; i < renumber_end; i++)
        track->events[i].ReadOrder = i;
    for (int i = first_eid; i < first_eid + n_added; i++)
        update_prune_ts(track, track->events[i].Start + track->events[i].Duration);

    ass_track_events_modified(track, first_eid);
    ass_track_reset_layout_state(track);

    free(added);
    free(buf);
    return n_added;

fail:
    for (int i = 0; i < n_added; i++) {
        free(added[i].Name);
        free(added[i].Effect);
        free(added[i].Text);
    }
    free(added);
    free(buf);
    return -1;
}

void ass_configure_prune(ASS_Track *track, long long delay)
{
    track->parser_priv->prune_delay = delay;
}

static inline void free_event_fields_only(ASS_Event *event)
{
    free(event->Name);
    free(event->Effect);
    free(event->Text);
    free(event->render_priv);
}

static void recompute_head_block(ASS_Track *track)
{
    ASS_ParserPriv *pp = track->parser_priv;
    int head = pp->events_head_offset;
    int hb = head >> EVENT_BLOCK_SHIFT;
    int hlast = FFMIN((hb + 1) << EVENT_BLOCK_SHIFT, head + track->n_events);
    ASS_Event *base = pp->events_alloc_base;
    long long ms = LLONG_MAX, me = LLONG_MIN, mine = LLONG_MAX;
    for (int i = head; i < hlast; i++) {
        long long e = base[i].Start + base[i].Duration;
        ms = FFMIN(ms, base[i].Start);
        me = FFMAX(me, e);
        mine = FFMIN(mine, e);
    }
    pp->event_block_start[hb] = ms;
    pp->event_block_end[hb] = me;
    pp->event_block_min_end[hb] = mine;
    if (hb + 1 < ((pp->event_blocks_valid + EVENT_BLOCK_SIZE - 1) >> EVENT_BLOCK_SHIFT) &&
        ms > pp->event_block_start[hb + 1]) {
        pp->event_blocks_mono = 0;
    }
}

void ass_prune_events(ASS_Track *track, long long deadline)
{
    ASS_ParserPriv *pp = track->parser_priv;
    if (deadline <= pp->prune_next_ts)
        return;

    pp->prune_deferred = 0;
    const bool check_readorder = pp->check_readorder && pp->read_order_indexed;
    const int old_n_events = track->n_events;
    if (old_n_events <= 0) {
        pp->prune_next_ts = LLONG_MAX;
        return;
    }

    ASS_Event *events = track->events;
    bool can_prefix_shift = ass_events_are_managed(track);

    // Block-accelerated path for large tracks (>= 256 events, direct-order blocks)
    if (old_n_events >= 256 && ass_update_event_blocks(track) && !pp->event_blocks_sorted) {
        int head = can_prefix_shift ? pp->events_head_offset : 0;
        int abs_end = head + old_n_events;
        int b0 = head >> EVENT_BLOCK_SHIFT;
        int n_blocks = (abs_end + EVENT_BLOCK_SIZE - 1) >> EVENT_BLOCK_SHIFT;
        ASS_Event *base = head ? pp->events_alloc_base : events;

        int b = b0;
        int abs_k = head;

        // 1. Skip & free completely expired leading blocks
        while (b < n_blocks && pp->event_block_end[b] < deadline) {
            int last = FFMIN((b + 1) << EVENT_BLOCK_SHIFT, abs_end);
            for (; abs_k < last; abs_k++) {
                if (check_readorder)
                    clear_read_order_bit(track, base[abs_k].ReadOrder);
                free_event_fields_only(base + abs_k);
            }
            b++;
        }

        // 2. Free any leading expired events in the first mixed block
        if (b < n_blocks && pp->event_block_min_end[b] < deadline) {
            int last = FFMIN((b + 1) << EVENT_BLOCK_SHIFT, abs_end);
            while (abs_k < last && base[abs_k].Start + base[abs_k].Duration < deadline) {
                if (check_readorder)
                    clear_read_order_bit(track, base[abs_k].ReadOrder);
                free_event_fields_only(base + abs_k);
                abs_k++;
            }
        }

        int prefix_drop = abs_k - head;

        // 3. Check if any out-of-order expired event exists after abs_k
        long long next_ts = LLONG_MAX;
        int first_hole_abs = -1;
        if (abs_k < abs_end) {
            int cur_block_end = FFMIN((b + 1) << EVENT_BLOCK_SHIFT, abs_end);
            for (int i = abs_k; i < cur_block_end; i++) {
                long long ts = base[i].Start + base[i].Duration;
                if (ts < deadline) {
                    first_hole_abs = i;
                    break;
                }
                if (ts < next_ts)
                    next_ts = ts;
            }
            if (first_hole_abs < 0) {
                for (int br = b + 1; br < n_blocks; br++) {
                    long long m = pp->event_block_min_end[br];
                    if (m < deadline) {
                        first_hole_abs = br << EVENT_BLOCK_SHIFT;
                        break;
                    }
                    if (m < next_ts)
                        next_ts = m;
                }
            }
        }

        // 4a. Pure prefix drop (99.9% of chronological/streaming tracks)
        if (first_hole_abs < 0) {
            pp->prune_next_ts = next_ts;
            if (prefix_drop > 0) {
                if (can_prefix_shift) {
                    track->events += prefix_drop;
                    track->n_events -= prefix_drop;
                    track->max_events -= prefix_drop;
                    pp->events_head_offset += prefix_drop;
                    if (track->n_events == 0 ||
                        pp->events_head_offset >= pp->events_alloc_cap / 2) {
                        compact_events_to_base(track);
                    } else if (pp->events_head_offset & (EVENT_BLOCK_SIZE - 1)) {
                        // Recompute only the single partial head block; all other blocks stay valid.
                        recompute_head_block(track);
                    }
                } else {
                    int rem = old_n_events - prefix_drop;
                    if (rem > 0)
                        memmove(events, events + prefix_drop, (size_t) rem * sizeof(*events));
                    track->n_events = rem;
                    pp->event_blocks_valid = 0;
                }
            }
            return;
        }

        // 4b. Out-of-order expired event at first_hole_abs
        int k_start;
        int n_kept;
        int rem_n;
        int mod_rel;
        if (can_prefix_shift) {
            if (prefix_drop > 0) {
                track->events += prefix_drop;
                track->n_events -= prefix_drop;
                track->max_events -= prefix_drop;
                pp->events_head_offset += prefix_drop;
                events = track->events;
                head = pp->events_head_offset;
            }
            k_start = first_hole_abs - head;
            n_kept = k_start;
            rem_n = track->n_events;
            mod_rel = k_start;
        } else {
            // head == 0 for unmanaged external track->events buffers
            k_start = first_hole_abs;
            n_kept = first_hole_abs - prefix_drop;
            if (prefix_drop > 0 && n_kept > 0)
                memmove(events, events + prefix_drop, (size_t) n_kept * sizeof(*events));
            rem_n = old_n_events;
            mod_rel = prefix_drop > 0 ? 0 : first_hole_abs;
        }

        pp->prune_next_ts = next_ts;
        for (int k = k_start; k < rem_n;) {
            for (; k < rem_n && events[k].Start + events[k].Duration < deadline; k++) {
                if (check_readorder)
                    clear_read_order_bit(track, events[k].ReadOrder);
                free_event_fields_only(events + k);
            }
            int move_from = k;
            for (long long ts; k < rem_n && (ts = events[k].Start + events[k].Duration) >= deadline; k++)
                update_prune_ts(track, ts);
            if (move_from < k) {
                int cnt = k - move_from;
                if (n_kept != move_from)
                    memmove(events + n_kept, events + move_from, (size_t) cnt * sizeof(*events));
                n_kept += cnt;
            }
        }
        track->n_events = n_kept;
        if (can_prefix_shift &&
            (track->n_events == 0 || pp->events_head_offset >= pp->events_alloc_cap / 2)) {
            compact_events_to_base(track);
        } else {
            ass_track_events_modified(track, mod_rel);
            if (can_prefix_shift && prefix_drop > 0 &&
                (pp->events_head_offset & (EVENT_BLOCK_SIZE - 1)) &&
                (pp->events_head_offset >> EVENT_BLOCK_SHIFT) <
                    (pp->event_blocks_valid >> EVENT_BLOCK_SHIFT)) {
                recompute_head_block(track);
            }
        }
        return;
    }

    int n_kept = 0;
    int first_modified = old_n_events;

    pp->prune_next_ts = LLONG_MAX;
    for (int k = 0; k < old_n_events;) {
        // discardable sequence
        for (; k < old_n_events && events[k].Start + events[k].Duration < deadline; k++) {
            if (k < first_modified)
                first_modified = k;
            if (check_readorder)
                clear_read_order_bit(track, events[k].ReadOrder);
            free_event_fields_only(events + k);
        }

        // to-be-kept sequence
        int move_from = k;
        for (long long ts; k < old_n_events && (ts = events[k].Start + events[k].Duration) >= deadline; k++)
            update_prune_ts(track, ts);

        // Relocate kept events (avoid no-op self-memmove!)
        if (move_from < k) {
            int cnt = k - move_from;
            if (n_kept != move_from)
                memmove(events + n_kept, events + move_from, (size_t) cnt * sizeof(*events));
            n_kept += cnt;
        }
    }
    track->n_events = n_kept;
    if (track->n_events == 0 && can_prefix_shift && pp->events_head_offset > 0)
        compact_events_to_base(track);
    else if (first_modified < old_n_events)
        ass_track_events_modified(track, first_modified);
}

#ifdef CONFIG_ICONV
static bool is_valid_utf8_fast(const unsigned char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        // Fast word-at-a-time ASCII skip (8 bytes per iteration)
        while (i + 8 <= len) {
            uint64_t w;
            memcpy(&w, s + i, 8);
            if (w & 0x8080808080808080ULL)
                break;
            i += 8;
        }
        while (i < len && s[i] < 0x80)
            i++;
        if (i >= len)
            break;
        unsigned char c = s[i];
        if (c < 0xC2 || c > 0xF4)
            return false;
        if (c < 0xE0) {
            if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80)
                return false;
            i += 2;
        } else if (c < 0xF0) {
            if (i + 2 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80)
                return false;
            if ((c == 0xE0 && s[i + 1] < 0xA0) || (c == 0xED && s[i + 1] >= 0xA0))
                return false;
            i += 3;
        } else {
            if (i + 3 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80 ||
                (s[i + 3] & 0xC0) != 0x80)
                return false;
            if ((c == 0xF0 && s[i + 1] < 0x90) || (c == 0xF4 && s[i + 1] >= 0x90))
                return false;
            i += 4;
        }
    }
    return true;
}

/** \brief recode buffer to utf-8
 * constraint: codepage != 0
 * \param data pointer to text buffer
 * \param size buffer size
 * \return a pointer to recoded buffer, caller is responsible for freeing it
**/
static char *sub_recode(ASS_Library *library, char *data, size_t size,
                        const char *codepage)
{
    iconv_t icdsc;
    char *tocp = "UTF-8";
    char *outbuf = NULL;
    assert(codepage);

    if (size < SIZE_MAX &&
        (!ass_strcasecmp(codepage, "UTF-8") || !ass_strcasecmp(codepage, "UTF8"))) {
        if (is_valid_utf8_fast((const unsigned char *) data, size)) {
            outbuf = malloc(size + 1);
            if (!outbuf)
                return NULL;
            if (size)
                memcpy(outbuf, data, size);
            outbuf[size] = '\0';
            return outbuf;
        }
    }

    if ((icdsc = iconv_open(tocp, codepage)) != (iconv_t) (-1)) {
        ass_msg(library, MSGL_V, "Opened iconv descriptor");
    } else {
        ass_msg(library, MSGL_ERR, "Error opening iconv descriptor");
        return NULL;
    }

    if (size == SIZE_MAX)
        goto out;

    {
        size_t osize = size + 1;
        size_t ileft = size;
        size_t oleft = size;
        char *ip;
        char *op;
        size_t rc;
        int clear = 0;

        outbuf = malloc(osize);
        if (!outbuf)
            goto out;
        ip = data;
        op = outbuf;

        while (1) {
            if (ileft)
                rc = iconv(icdsc, &ip, &ileft, &op, &oleft);
            else {              // clear the conversion state and leave
                clear = 1;
                rc = iconv(icdsc, NULL, NULL, &op, &oleft);
            }
            if (rc == (size_t) (-1)) {
                if (errno == E2BIG) {
                    size_t offset = op - outbuf;
                    char *nbuf = NULL;
                    if (size <= SIZE_MAX - osize)
                        nbuf = realloc(outbuf, osize + size);
                    if (!nbuf) {
                        free(outbuf);
                        outbuf = 0;
                        goto out;
                    }
                    outbuf = nbuf;
                    op = outbuf + offset;
                    osize += size;
                    oleft += size;
                } else {
                    ass_msg(library, MSGL_WARN, "Error recoding file");
                    free(outbuf);
                    outbuf = NULL;
                    goto out;
                }
            } else if (clear)
                break;
        }
        outbuf[osize - oleft - 1] = 0;
    }

out:
    if (icdsc != (iconv_t) (-1)) {
        (void) iconv_close(icdsc);
        ass_msg(library, MSGL_V, "Closed iconv descriptor");
    }

    return outbuf;
}
#endif                          // ICONV

/**
 * \brief read file contents into newly allocated buffer
 * \param fname file name
 * \param hint file name origin
 * \param bufsize out: file size
 * \return pointer to file contents. Caller is responsible for its deallocation.
 */
char *ass_load_file(ASS_Library *library, const char *fname, FileNameSource hint, size_t *bufsize)
{
    int res;
    long sz;
    long bytes_read;
    char *buf;

    FILE *fp = ass_open_file(fname, hint);
    if (!fp) {
        ass_msg(library, MSGL_WARN,
                "ass_read_file(%s): fopen failed", fname);
        return 0;
    }
    res = fseek(fp, 0, SEEK_END);
    if (res == -1) {
        ass_msg(library, MSGL_WARN,
                "ass_read_file(%s): fseek failed", fname);
        fclose(fp);
        return 0;
    }

    sz = ftell(fp);
    rewind(fp);

    ass_msg(library, MSGL_V, "File size: %ld", sz);

    buf = sz < SIZE_MAX ? malloc(sz + 1) : NULL;
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    assert(buf);
    bytes_read = 0;
    do {
        res = fread(buf + bytes_read, 1, sz - bytes_read, fp);
        if (res <= 0) {
            ass_msg(library, MSGL_INFO, "Read failed, %d: %s", errno,
                    strerror(errno));
            fclose(fp);
            free(buf);
            return 0;
        }
        bytes_read += res;
    } while (sz - bytes_read > 0);
    buf[sz] = '\0';
    fclose(fp);

    if (bufsize)
        *bufsize = sz;
    return buf;
}

/*
 * \param buf pointer to subtitle text in utf-8
 */
static ASS_Track *parse_memory(ASS_Library *library, char *buf)
{
    ASS_Track *track;
    int i;

    track = ass_new_track(library);
    if (!track)
        return NULL;

    // process header
    process_text(track, buf);

    // external SSA/ASS subs does not have ReadOrder field
    for (i = 0; i < track->n_events; ++i)
        track->events[i].ReadOrder = i;

    if (track->track_type == TRACK_TYPE_UNKNOWN) {
        ass_free_track(track);
        return 0;
    }

    ass_process_force_style(track);

    return track;
}

static ASS_Track *parse_memory_const(ASS_Library *library, const char *buf, size_t bufsize)
{
    ASS_Track *track;
    int i;

    track = ass_new_track(library);
    if (!track)
        return NULL;

    // process header
    process_text_const(track, buf, bufsize);

    // external SSA/ASS subs does not have ReadOrder field
    for (i = 0; i < track->n_events; ++i)
        track->events[i].ReadOrder = i;

    if (track->track_type == TRACK_TYPE_UNKNOWN) {
        ass_free_track(track);
        return 0;
    }

    ass_process_force_style(track);

    return track;
}

/**
 * \brief Read subtitles from memory.
 * \param library libass library object
 * \param buf pointer to subtitles text
 * \param bufsize size of buffer
 * \param codepage recode buffer contents from given codepage
 * \return newly allocated track
*/
ASS_Track *ass_read_memory(ASS_Library *library, char *buf,
                           size_t bufsize, const char *codepage)
{
    ASS_Track *track;

    if (!buf)
        return 0;

#ifdef CONFIG_ICONV
    if (codepage) {
        if (bufsize < SIZE_MAX &&
            (!ass_strcasecmp(codepage, "UTF-8") || !ass_strcasecmp(codepage, "UTF8")) &&
            is_valid_utf8_fast((const unsigned char *) buf, bufsize)) {
            track = parse_memory_const(library, buf, bufsize);
        } else {
            char *recoded = sub_recode(library, buf, bufsize, codepage);
            if (!recoded)
                return 0;
            track = parse_memory(library, recoded);
            free(recoded);
        }
    } else
#endif
    {
        if (bufsize == SIZE_MAX)
            return 0;
        track = parse_memory_const(library, buf, bufsize);
    }
    if (!track)
        return 0;

    ass_msg(library, MSGL_INFO, "Added subtitle file: "
            "<memory> (%d styles, %d events)",
            track->n_styles, track->n_events);
    return track;
}

static char *read_file_recode(ASS_Library *library, const char *fname,
                              const char *codepage, size_t *size)
{
    char *buf;
    size_t bufsize;

    buf = ass_load_file(library, fname, FN_EXTERNAL, &bufsize);
    if (!buf)
        return 0;
#ifdef CONFIG_ICONV
    if (codepage) {
        char *tmpbuf = sub_recode(library, buf, bufsize, codepage);
        free(buf);
        buf = tmpbuf;
    }
    if (!buf)
        return 0;
#endif
    *size = bufsize;
    return buf;
}

/**
 * \brief Read subtitles from file.
 * \param library libass library object
 * \param fname file name
 * \param codepage recode buffer contents from given codepage
 * \return newly allocated track
*/
ASS_Track *ass_read_file(ASS_Library *library, const char *fname,
                         const char *codepage)
{
    char *buf;
    ASS_Track *track;
    size_t bufsize;

    buf = read_file_recode(library, fname, codepage, &bufsize);
    if (!buf)
        return 0;
    track = parse_memory(library, buf);
    free(buf);
    if (!track)
        return 0;

    track->name = strdup(fname);

    ass_msg(library, MSGL_INFO,
            "Added subtitle file: '%s' (%d styles, %d events)",
            fname, track->n_styles, track->n_events);

    return track;
}

/**
 * \brief read styles from file into already initialized track
 */
int ass_read_styles(ASS_Track *track, const char *fname, const char *codepage)
{
    char *buf;
    ParserState old_state;
    size_t sz;

    buf = ass_load_file(track->library, fname, FN_EXTERNAL, &sz);
    if (!buf)
        return 1;
#ifdef CONFIG_ICONV
    if (codepage) {
        char *tmpbuf;
        tmpbuf = sub_recode(track->library, buf, sz, codepage);
        free(buf);
        buf = tmpbuf;
    }
    if (!buf)
        return 1;
#endif

    old_state = track->parser_priv->state;
    track->parser_priv->state = PST_STYLES;
    process_text(track, buf);
    free(buf);
    track->parser_priv->state = old_state;

    return 0;
}

long long ass_step_sub(ASS_Track *track, long long now, int movement)
{
    int i;
    ASS_Event *best = NULL;
    long long target = now;
    int direction = (movement > 0 ? 1 : -1) * !!movement;

    if (track->n_events == 0)
        return 0;

    do {
        ASS_Event *closest = NULL;
        long long closest_time = now;
        for (i = 0; i < track->n_events; i++) {
            if (direction < 0) {
                long long end =
                    track->events[i].Start + track->events[i].Duration;
                if (end < target) {
                    if (!closest || end > closest_time) {
                        closest = &track->events[i];
                        closest_time = end;
                    }
                }
            } else if (direction > 0) {
                long long start = track->events[i].Start;
                if (start > target) {
                    if (!closest || start < closest_time) {
                        closest = &track->events[i];
                        closest_time = start;
                    }
                }
            } else {
                long long start = track->events[i].Start;
                if (start < target) {
                    if (!closest || start >= closest_time) {
                        closest = &track->events[i];
                        closest_time = start;
                    }
                }
            }
        }
        target = closest_time + direction;
        movement -= direction;
        if (closest)
            best = closest;
    } while (movement);

    return best ? best->Start - now : 0;
}

ASS_Track *ass_new_track(ASS_Library *library)
{
    int def_sid = -1;
    ASS_Track *track = calloc(1, sizeof(ASS_Track));
    if (!track)
        goto fail;
    track->library = library;
    track->ScaledBorderAndShadow = 0;
    track->parser_priv = calloc(1, sizeof(ASS_ParserPriv));
    if (!track->parser_priv)
        goto fail;
    def_sid = ass_alloc_style(track);
    if (def_sid < 0)
        goto fail;
    set_default_style(track->styles + def_sid);
    track->default_style = def_sid;
    if (!track->styles[def_sid].Name || !track->styles[def_sid].FontName)
        goto fail;
    track->parser_priv->check_readorder = 1;
    track->parser_priv->prune_delay = -1;
    track->parser_priv->prune_next_ts = LLONG_MAX;
    track->parser_priv->last_style_sid = -1;
    return track;

fail:
    if (track) {
        if (def_sid >= 0) {
            ass_free_style(track, def_sid);
            free(track->styles);
        }
        free(track->parser_priv);
        free(track);
    }
    return NULL;
}

int ass_track_set_feature(ASS_Track *track, ASS_Feature feature, int enable)
{
    if (feature >= sizeof(track->parser_priv->feature_flags) * CHAR_BIT || feature < 0)
        return -1;

    // all supported non-meta features
    static const uint32_t supported =
#ifdef USE_FRIBIDI_EX_API
        FEATURE_MASK(ASS_FEATURE_BIDI_BRACKETS) |
#endif
#ifdef CONFIG_UNIBREAK
        FEATURE_MASK(ASS_FEATURE_WRAP_UNICODE) |
#endif
        FEATURE_MASK(ASS_FEATURE_WHOLE_TEXT_LAYOUT) |
        0;
    uint32_t requested = 0;

    switch (feature) {
    case ASS_FEATURE_INCOMPATIBLE_EXTENSIONS:
        requested = supported;
        break;
    default:
        if (!(FEATURE_MASK(feature) & supported))
            return -1;
        requested = FEATURE_MASK(feature);
    }

    if (enable)
        track->parser_priv->feature_flags |= requested;
    else
        track->parser_priv->feature_flags &= ~requested;

    return 0;
}

/**
 * \brief Prepare track for rendering
 */
void ass_lazy_track_init(ASS_Library *lib, ASS_Track *track)
{
    if (track->PlayResX > 0 && track->PlayResY > 0)
        return;
    if (track->PlayResX <= 0 && track->PlayResY <= 0) {
        ass_msg(lib, MSGL_WARN,
               "Neither PlayResX nor PlayResY defined. Assuming 384x288");
        track->PlayResX = 384;
        track->PlayResY = 288;
    } else {
        if (track->PlayResY <= 0 && track->PlayResX == 1280) {
            track->PlayResY = 1024;
            ass_msg(lib, MSGL_WARN,
                   "PlayResY undefined, setting to %d", track->PlayResY);
        } else if (track->PlayResY <= 0) {
            // overflow-safe `* 3/4`
            track->PlayResY = FFMAX(1, (track->PlayResX - 1u) - (track->PlayResX - 1u) / 4u);
            ass_msg(lib, MSGL_WARN,
                   "PlayResY undefined, setting to %d", track->PlayResY);
        } else if (track->PlayResX <= 0 && track->PlayResY == 1024) {
            track->PlayResX = 1280;
            ass_msg(lib, MSGL_WARN,
                   "PlayResX undefined, setting to %d", track->PlayResX);
        } else if (track->PlayResX <= 0) {
            track->PlayResX = FFMIN(track->PlayResY + track->PlayResY / 3u, (unsigned) INT_MAX);
            ass_msg(lib, MSGL_WARN,
                   "PlayResX undefined, setting to %d", track->PlayResX);
        }
    }
}
