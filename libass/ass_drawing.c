/*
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

#include "config.h"
#include "ass_compat.h"

#include <math.h>
#include <stdbool.h>
#include <limits.h>
#include <string.h>

#include "ass_utils.h"
#include "ass_drawing.h"
#include "ass_font.h"

#define DRAWING_INITIAL_POINTS 100
#define DRAWING_INITIAL_SEGMENTS 100

static inline bool fast_str_to_d6(const char **str, int32_t *out)
{
    const char *p = *str;
    while (*p == ' ' || *p == '\t' || *p == '\n' ||
           *p == '\r' || *p == '\v' || *p == '\f')
        p++;
    const char *start = p;

    bool neg = false;
    if (*p == '-') {
        neg = true;
        p++;
    } else if (*p == '+') {
        p++;
    }

    uint32_t iv = 0;
    int idigits = 0;
    while ((unsigned) (*p - '0') < 10u) {
        if (idigits < 7)
            iv = iv * 10u + (uint32_t) (*p - '0');
        idigits++;
        p++;
    }
    if (idigits > 0 && idigits <= 7 && *p != '.' && *p != 'e' && *p != 'E') {
        int32_t v = (int32_t) (iv << 6);
        *out = neg ? -v : v;
        *str = p;
        return true;
    }
    if (*p == '.' && idigits <= 7) {
        const char *dp = p + 1;
        uint32_t fv = 0;
        int fdigits = 0;
        while ((unsigned) (*dp - '0') < 10u) {
            if (fdigits < 4)
                fv = fv * 10u + (uint32_t) (*dp - '0');
            fdigits++;
            dp++;
        }
        if ((idigits + fdigits) > 0 && fdigits <= 4 && *dp != 'e' && *dp != 'E') {
            uint32_t q;
            if (fdigits == 1) {
                static const uint8_t lut1[10] = { 0, 6, 13, 19, 26, 32, 38, 45, 51, 58 };
                q = lut1[fv];
            } else if (fdigits == 0) {
                q = 0;
            } else {
                static const uint32_t p10[5] = { 1, 10, 100, 1000, 10000 };
                static const uint32_t mul[5] = { 0, 0, 42949673u, 4294968u, 429497u };
                uint32_t denom = p10[fdigits];
                uint32_t num = fv << 6;
                q = (uint32_t) (((uint64_t) num * mul[fdigits]) >> 32);
                uint32_t r = num - q * denom;
                uint32_t half = denom >> 1;
                if (r > half || (r == half && (q & 1u)))
                    q++;
            }
            int32_t v = (int32_t) ((iv << 6) + q);
            *out = neg ? -v : v;
            *str = dp;
            return true;
        }
    }

    char *end = NULL;
    double d = ass_strtod(start, &end);
    if (end == start)
        return false;
    *out = double_to_d6(d);
    *str = end;
    return true;
}

static inline bool fast_get_point(const char **str, ASS_Vector *pt)
{
    return fast_str_to_d6(str, &pt->x) && fast_str_to_d6(str, &pt->y);
}

static inline bool outline_reserve(ASS_Outline *ol, size_t extra_pts, size_t extra_segs)
{
    if (ol->n_points + extra_pts > ol->max_points) {
        size_t ns = ol->max_points;
        do {
            if (ns > SIZE_MAX / 2)
                return false;
            ns *= 2;
        } while (ns < ol->n_points + extra_pts);
        if (!ASS_REALLOC_ARRAY(ol->points, ns))
            return false;
        ol->max_points = ns;
    }
    if (ol->n_segments + extra_segs > ol->max_segments) {
        size_t ns = ol->max_segments;
        do {
            if (ns > SIZE_MAX / 2)
                return false;
            ns *= 2;
        } while (ns < ol->n_segments + extra_segs);
        if (!ASS_REALLOC_ARRAY(ol->segments, ns))
            return false;
        ol->max_segments = ns;
    }
    return true;
}

static inline bool emit_curve(ASS_Outline *ol, ASS_Rect *cbox,
                              const ASS_Vector src[4], bool spline, bool started)
{
    ASS_Vector p[4];
    for (int i = 0; i < 4; i++) {
        p[i] = src[i];
        rectangle_update(cbox, p[i].x, p[i].y, p[i].x, p[i].y);
    }

    if (spline) {
        int x01 = (p[1].x - p[0].x) / 3;
        int y01 = (p[1].y - p[0].y) / 3;
        int x12 = (p[2].x - p[1].x) / 3;
        int y12 = (p[2].y - p[1].y) / 3;
        int x23 = (p[3].x - p[2].x) / 3;
        int y23 = (p[3].y - p[2].y) / 3;

        p[0].x = p[1].x + ((x12 - x01) >> 1);
        p[0].y = p[1].y + ((y12 - y01) >> 1);
        p[3].x = p[2].x + ((x23 - x12) >> 1);
        p[3].y = p[2].y + ((y23 - y12) >> 1);
        p[1].x += x12;
        p[1].y += y12;
        p[2].x -= x12;
        p[2].y -= y12;
    }

    if (!outline_reserve(ol, 4, 1))
        return false;
    if (!started) {
        if (!vec_in_range(p[0], OUTLINE_MAX))
            return false;
        ol->points[ol->n_points++] = p[0];
    }
    if (!vec_in_range(p[1], OUTLINE_MAX) ||
        !vec_in_range(p[2], OUTLINE_MAX) ||
        !vec_in_range(p[3], OUTLINE_MAX))
        return false;

    size_t np = ol->n_points;
    ol->points[np + 0] = p[1];
    ol->points[np + 1] = p[2];
    ol->points[np + 2] = p[3];
    ol->n_points = np + 3;
    ol->segments[ol->n_segments++] = OUTLINE_CUBIC_SPLINE;
    return true;
}

/*
 * \brief Single-pass parser converting drawing commands directly to ASS_Outline.
 *
 * Preserves exact VSFilter / libass token semantics (m, n, l, b, s, p, c)
 * without allocating a per-token linked list.
 */
bool ass_drawing_parse(ASS_Outline *outline, ASS_Rect *cbox,
                       const char *text, ASS_Library *lib)
{
    size_t slen = strlen(text);
    size_t init_pts = slen > 800 ? slen / 10 : DRAWING_INITIAL_POINTS;
    size_t init_segs = slen > 2400 ? slen / 30 : DRAWING_INITIAL_SEGMENTS;
    if (!ass_outline_alloc(outline, init_pts, init_segs))
        return false;
    rectangle_reset(cbox);

    const char *p = text;
    bool has_root = false;
    bool m_seen = false;
    bool started = false;
    bool in_spline = false;
    size_t n_tokens = 0;
    ASS_Vector pen = {0, 0};
    ASS_Vector ring[4] = {{0}};
    ASS_Vector spline_start[3] = {{0}};

#define PUSH_TOK(pt) do { \
    ring[0] = ring[1]; \
    ring[1] = ring[2]; \
    ring[2] = ring[3]; \
    ring[3] = (pt); \
    n_tokens++; \
} while (0)

    while (*p) {
        char cmd = *p++;
        /* VSFilter compat:
         * All known commands except 'n' are ignored before a root node exists.
         * If 'n' receives a valid point before any 'm' was seen, the entire
         * drawing is rejected (empty outline). If an invalid 'm' preceded 'n',
         * 'n' becomes the root node. 'p' requires at least 3 prior nodes.
         */
        switch (cmd) {
        case 'm':
            m_seen = true;
            while (*p) {
                ASS_Vector pt;
                if (!fast_get_point(&p, &pt))
                    break;
                has_root = true;
                PUSH_TOK(pt);
                pen = pt;
                rectangle_update(cbox, pen.x, pen.y, pen.x, pen.y);
                if (started) {
                    if (!ass_outline_add_segment(outline, OUTLINE_LINE_SEGMENT))
                        goto error;
                    ass_outline_close_contour(outline);
                    started = false;
                }
            }
            break;
        case 'n':
            if (!has_root) {
                ASS_Vector pt;
                if (!fast_get_point(&p, &pt))
                    continue;
                if (!m_seen)
                    goto done;
                has_root = true;
                PUSH_TOK(pt);
                pen = pt;
                rectangle_update(cbox, pen.x, pen.y, pen.x, pen.y);
            }
            while (*p) {
                ASS_Vector pt;
                if (!fast_get_point(&p, &pt))
                    break;
                PUSH_TOK(pt);
                pen = pt;
                rectangle_update(cbox, pen.x, pen.y, pen.x, pen.y);
            }
            break;
        case 'l':
            if (!has_root)
                continue;
            while (*p) {
                ASS_Vector to;
                if (!fast_get_point(&p, &to))
                    break;
                PUSH_TOK(to);
                rectangle_update(cbox, to.x, to.y, to.x, to.y);
                if (!outline_reserve(outline, 2, 1))
                    goto error;
                if (!started) {
                    if (!vec_in_range(pen, OUTLINE_MAX))
                        goto error;
                    outline->points[outline->n_points++] = pen;
                    started = true;
                }
                if (!vec_in_range(to, OUTLINE_MAX))
                    goto error;
                outline->points[outline->n_points++] = to;
                outline->segments[outline->n_segments++] = OUTLINE_LINE_SEGMENT;
            }
            break;
        case 'b':
            if (!has_root)
                continue;
            while (*p) {
                ASS_Vector b[3];
                if (!fast_get_point(&p, &b[0]) ||
                    !fast_get_point(&p, &b[1]) ||
                    !fast_get_point(&p, &b[2]))
                    break;
                ASS_Vector cv[4] = { ring[3], b[0], b[1], b[2] };
                PUSH_TOK(b[0]);
                PUSH_TOK(b[1]);
                PUSH_TOK(b[2]);
                if (!emit_curve(outline, cbox, cv, false, started))
                    goto error;
                started = true;
            }
            break;
        case 's': {
            if (!has_root)
                continue;
            ASS_Vector b[3];
            if (!fast_get_point(&p, &b[0]) ||
                !fast_get_point(&p, &b[1]) ||
                !fast_get_point(&p, &b[2])) {
                in_spline = false;
                break;
            }
            in_spline = true;
            spline_start[0] = ring[3];
            spline_start[1] = b[0];
            spline_start[2] = b[1];
            ASS_Vector cv[4] = { ring[3], b[0], b[1], b[2] };
            PUSH_TOK(b[0]);
            PUSH_TOK(b[1]);
            PUSH_TOK(b[2]);
            if (!emit_curve(outline, cbox, cv, true, started))
                goto error;
            started = true;
        } //-fallthrough
        case 'p':
            if (n_tokens < 3)
                continue;
            while (*p) {
                ASS_Vector pt;
                if (!fast_get_point(&p, &pt))
                    break;
                PUSH_TOK(pt);
                if (!emit_curve(outline, cbox, ring, true, started))
                    goto error;
                started = true;
            }
            break;
        case 'c':
            if (!in_spline)
                continue;
            for (int i = 0; i < 3; i++) {
                ASS_Vector pt = spline_start[i];
                PUSH_TOK(pt);
                if (!emit_curve(outline, cbox, ring, true, started))
                    goto error;
                started = true;
            }
            in_spline = false;
            break;
        default:
            break;
        }
    }

    // Close the last contour
    if (started) {
        if (!ass_outline_add_segment(outline, OUTLINE_LINE_SEGMENT))
            goto error;
        ass_outline_close_contour(outline);
    }

done:
    if (lib)
        ass_msg(lib, MSGL_V,
                "Parsed drawing with %zu points and %zu segments",
                outline->n_points, outline->n_segments);
    return true;

error:
    ass_outline_free(outline);
    return false;
#undef PUSH_TOK
}
