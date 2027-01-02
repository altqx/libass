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
 * Tests for the fork's editing and rendering API extensions.
 *
 * Every edit made through the API is checked against ass_read_memory of the
 * edited script: the event fields must be equal and every rendered frame must
 * be pixel-identical when both tracks are rendered at the same times with the
 * same renderer.
 *
 * usage: fork_api [source-dir]
 * The source directory defaults to $srcdir (set by make check) or ".".
 * It must contain compare/test and compare/fork-test. Exits with 77 (skip)
 * if the fixtures are missing, e.g. in a release tarball.
 */

#include "config.h"

#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "ass.h"

#define FRAME_W 640
#define FRAME_H 360

static int failures;
static int frames_compared, frames_with_images;
static const char *srcdir = ".";

#define CHECK(cond, ...)                                                \
    do {                                                                \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

static void msg_callback(int level, const char *fmt, va_list va, void *data)
{
    (void) data;
    if (level > 1)
        return;
    fprintf(stderr, "libass: ");
    vfprintf(stderr, fmt, va);
    fputc('\n', stderr);
}

static void *xmalloc(size_t size)
{
    void *p = malloc(size ? size : 1);
    if (!p) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    return p;
}

static void *xrealloc(void *ptr, size_t size)
{
    void *p = realloc(ptr, size ? size : 1);
    if (!p) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    return p;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

static char *read_file(const char *dir, const char *name, size_t *size)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    while (1) {
        if (cap - len < 65536) {
            cap = cap * 2 + 65536;
            buf = xrealloc(buf, cap + 1);
        }
        size_t n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (!n)
            break;
    }
    fclose(f);
    buf[len] = '\0';
    *size = len;
    return buf;
}

// xorshift64*, so that every platform runs the same edit sequences
static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;

static uint32_t rnd(uint32_t n)
{
    rng_state ^= rng_state >> 12;
    rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return n ? (uint32_t) ((rng_state * 0x2545F4914F6CDD1DULL) >> 33) % n : 0;
}

/* Frame hash: the fields and pixels that harness/dumpframes.c hashes */
#define K1 0x9E3779B97F4A7C15ULL
#define K2 0xC2B2AE3D27D4EB4FULL

static uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v * K2;
    h = (h << 31) | (h >> 33);
    return h * K1;
}

static uint64_t hash_frame(const ASS_Image *img)
{
    uint64_t h = 0x243F6A8885A308D3ULL;
    for (; img; img = img->next) {
        h = mix(h, (uint32_t) img->type);
        h = mix(h, ((uint64_t) (uint32_t) img->dst_x << 32) | (uint32_t) img->dst_y);
        h = mix(h, ((uint64_t) (uint32_t) img->w << 32) | (uint32_t) img->h);
        h = mix(h, img->color);
        for (int y = 0; y < img->h; y++) {
            const unsigned char *row = img->bitmap + (ptrdiff_t) y * img->stride;
            for (int x = 0; x < img->w; x++)
                h = mix(h, row[x]);
        }
    }
    return h;
}

static uint64_t render_hash(ASS_Renderer *renderer, ASS_Track *track, long long t)
{
    return hash_frame(ass_render_frame(renderer, track, t, NULL));
}

static ASS_Library *library;
static ASS_Renderer *renderer;

static const char *const font_files[] = {
    "compare/test/font1.ttf",
    "compare/test/font2.otf",
    "compare/fork-test/noto-sans-subset.ttf",
    "compare/fork-test/noto-sans-devanagari-subset.ttf",
    "compare/fork-test/noto-sans-thai-subset.ttf",
    "compare/fork-test/noto-sans-cjk-kr-subset.otf",
    "compare/fork-test/forktest-emoji.ttf",
    "compare/fork-test/forktest-bits.ttf",
    "compare/fork-test/forktest-arabic.ttf",
    "compare/fork-test/forktest-sym0020.ttf",
    "compare/fork-test/forktest-symf020.ttf",
    "compare/fork-test/forktest-symf120.ttf",
};

static int load_fonts(ASS_Library *lib)
{
    for (size_t i = 0; i < sizeof(font_files) / sizeof(*font_files); i++) {
        size_t size;
        char *data = read_file(srcdir, font_files[i], &size);
        if (!data)
            return 0;
        ass_add_font(lib, font_files[i], data, (int) size);
        free(data);
    }
    return 1;
}

static ASS_Renderer *new_renderer(ASS_Library *lib)
{
    ASS_Renderer *r = ass_renderer_init(lib);
    if (!r) {
        fprintf(stderr, "ass_renderer_init failed\n");
        exit(1);
    }
    ass_set_frame_size(r, FRAME_W, FRAME_H);
    ass_set_storage_size(r, FRAME_W, FRAME_H);
    ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_NONE, NULL, 0);
    return r;
}

static ASS_Track *parse(const char *text, size_t len)
{
    ASS_Track *track = ass_read_memory(library, (char *) text, len, NULL);
    if (!track) {
        fprintf(stderr, "ass_read_memory failed\n");
        exit(1);
    }
    return track;
}

static int str_equal(const char *a, const char *b)
{
    if (!a || !b)
        return a == b;
    return !strcmp(a, b);
}

/* compare everything that parsing sets, except render_priv */
static int events_equal(const ASS_Track *a, const ASS_Track *b, const char *what)
{
    if (a->n_events != b->n_events) {
        CHECK(0, "%s: n_events %d != %d", what, a->n_events, b->n_events);
        return 0;
    }
    for (int i = 0; i < a->n_events; i++) {
        const ASS_Event *x = a->events + i, *y = b->events + i;
        if (x->Start != y->Start || x->Duration != y->Duration ||
                x->ReadOrder != y->ReadOrder || x->Layer != y->Layer ||
                x->Style != y->Style || x->MarginL != y->MarginL ||
                x->MarginR != y->MarginR || x->MarginV != y->MarginV ||
                !str_equal(x->Name, y->Name) || !str_equal(x->Effect, y->Effect) ||
                !str_equal(x->Text, y->Text)) {
            CHECK(0, "%s: event %d differs", what, i);
            return 0;
        }
    }
    return 1;
}

static int styles_equal(const ASS_Track *a, const ASS_Track *b, const char *what)
{
    if (a->n_styles != b->n_styles || a->default_style != b->default_style) {
        CHECK(0, "%s: n_styles %d/%d default_style %d/%d", what,
              a->n_styles, b->n_styles, a->default_style, b->default_style);
        return 0;
    }
    for (int i = 0; i < a->n_styles; i++) {
        const ASS_Style *x = a->styles + i, *y = b->styles + i;
        if (!str_equal(x->Name, y->Name) || !str_equal(x->FontName, y->FontName) ||
                x->FontSize != y->FontSize || x->PrimaryColour != y->PrimaryColour ||
                x->SecondaryColour != y->SecondaryColour ||
                x->OutlineColour != y->OutlineColour || x->BackColour != y->BackColour ||
                x->Bold != y->Bold || x->Italic != y->Italic ||
                x->Underline != y->Underline || x->StrikeOut != y->StrikeOut ||
                x->ScaleX != y->ScaleX || x->ScaleY != y->ScaleY ||
                x->Spacing != y->Spacing || x->Angle != y->Angle ||
                x->BorderStyle != y->BorderStyle || x->Outline != y->Outline ||
                x->Shadow != y->Shadow || x->Alignment != y->Alignment ||
                x->MarginL != y->MarginL || x->MarginR != y->MarginR ||
                x->MarginV != y->MarginV || x->Encoding != y->Encoding ||
                x->treat_fontname_as_pattern != y->treat_fontname_as_pattern ||
                x->Blur != y->Blur || x->Justify != y->Justify) {
            CHECK(0, "%s: style %d differs", what, i);
            return 0;
        }
    }
    return 1;
}

/*
 * A script split into the text before the first Dialogue/Comment line of
 * [Events] (header) and the lines after it. Each line remembers whether a
 * fresh parse turns it into an event.
 */
typedef struct {
    char *text;
    int is_event;
} Line;

typedef struct {
    char *header;
    Line *lines;
    int n_lines, max_lines;
    char **style_names;
    int n_style_names;
    long long max_end;
} Script;

static int line_is_event(const char *header, const char *line)
{
    size_t hl = strlen(header), ll = strlen(line);
    char *buf = xmalloc(hl + ll + 2);
    memcpy(buf, header, hl);
    memcpy(buf + hl, line, ll);
    buf[hl + ll] = '\n';
    ASS_Track *t = parse(buf, hl + ll + 1);
    int n = t->n_events;
    ass_free_track(t);
    free(buf);
    return n;
}

static void script_insert(Script *s, int at, const char *text)
{
    if (s->n_lines == s->max_lines) {
        s->max_lines = s->max_lines * 2 + 16;
        s->lines = xrealloc(s->lines, s->max_lines * sizeof(*s->lines));
    }
    memmove(s->lines + at + 1, s->lines + at, (s->n_lines - at) * sizeof(*s->lines));
    s->lines[at].text = xstrdup(text);
    s->lines[at].is_event = line_is_event(s->header, text);
    s->n_lines++;
}

static void script_remove(Script *s, int at, int n)
{
    for (int i = at; i < at + n; i++)
        free(s->lines[i].text);
    if (s->n_lines - at - n)
        memmove(s->lines + at, s->lines + at + n, (s->n_lines - at - n) * sizeof(*s->lines));
    s->n_lines -= n;
}

static int script_eid(const Script *s, int line)
{
    int eid = 0;
    for (int i = 0; i < line; i++)
        eid += s->lines[i].is_event;
    return eid;
}

static int script_count(const Script *s, int line, int n)
{
    int count = 0;
    for (int i = line; i < line + n; i++)
        count += s->lines[i].is_event;
    return count;
}

static char *script_text(const Script *s, size_t *len)
{
    size_t total = strlen(s->header);
    for (int i = 0; i < s->n_lines; i++)
        total += strlen(s->lines[i].text) + 1;
    char *buf = xmalloc(total + 1), *p = buf;
    size_t hl = strlen(s->header);
    memcpy(p, s->header, hl);
    p += hl;
    for (int i = 0; i < s->n_lines; i++) {
        size_t n = strlen(s->lines[i].text);
        memcpy(p, s->lines[i].text, n);
        p += n;
        *p++ = '\n';
    }
    *p = '\0';
    *len = p - buf;
    return buf;
}

static void script_free(Script *s)
{
    free(s->header);
    script_remove(s, 0, s->n_lines);
    free(s->lines);
    for (int i = 0; i < s->n_style_names; i++)
        free(s->style_names[i]);
    free(s->style_names);
}

static void script_init(Script *s, const char *text)
{
    memset(s, 0, sizeof(*s));
    const char *p = text, *events = NULL;
    while (*p) {
        const char *q = p;
        while (*q && *q != '\n' && *q != '\r')
            q++;
        if (!strncmp(p, "Dialogue:", 9) || !strncmp(p, "Comment:", 8)) {
            events = p;
            break;
        }
        if (!strncmp(p, "Style:", 6)) {
            const char *n = p + 6, *e;
            while (*n == ' ')
                n++;
            for (e = n; *e != ',' && e < q; e++)
                ;
            s->style_names = xrealloc(s->style_names,
                                      (s->n_style_names + 1) * sizeof(char *));
            char *name = xmalloc(e - n + 1);
            memcpy(name, n, e - n);
            name[e - n] = '\0';
            s->style_names[s->n_style_names++] = name;
        }
        p = q;
        while (*p == '\n' || *p == '\r')
            p++;
    }
    if (!events)
        events = p;
    s->header = xmalloc(events - text + 1);
    memcpy(s->header, text, events - text);
    s->header[events - text] = '\0';

    p = events;
    while (*p) {
        const char *q = p;
        while (*q && *q != '\n' && *q != '\r')
            q++;
        if (q > p) {
            char *line = xmalloc(q - p + 1);
            memcpy(line, p, q - p);
            line[q - p] = '\0';
            script_insert(s, s->n_lines, line);
            free(line);
        }
        p = q;
        while (*p == '\n' || *p == '\r')
            p++;
    }

    size_t len;
    char *full = script_text(s, &len);
    ASS_Track *t = parse(full, len);
    for (int i = 0; i < t->n_events; i++) {
        long long end = t->events[i].Start + t->events[i].Duration;
        if (end > s->max_end)
            s->max_end = end;
    }
    ass_free_track(t);
    free(full);
}

static void format_time(char *buf, size_t size, long long ms)
{
    if (ms < 0)
        ms = 0;
    snprintf(buf, size, "%lld:%02lld:%02lld.%02lld", ms / 3600000,
             ms / 60000 % 60, ms / 1000 % 60, ms / 10 % 100);
}

static void prepend(char *text, size_t size, const char *prefix)
{
    size_t pl = strlen(prefix), tl = strlen(text);
    if (pl >= size)
        return;
    if (pl + tl >= size)
        tl = size - pl - 1;
    memmove(text + pl, text, tl);
    text[pl + tl] = '\0';
    memcpy(text, prefix, pl);
}

/*
 * Return a changed copy of a Dialogue/Comment line (or a new line when src is
 * NULL), in one of the ways an editor or a broken file changes lines.
 */
static char *mutate_line(const Script *s, const char *src)
{
    char fields[9][256];
    char text[2048];
    const char *body = NULL;
    int n = 0;
    if (src) {
        body = strchr(src, ':');
        body = body ? body + 1 : src;
        while (*body == ' ')
            body++;
        for (; n < 9; n++) {
            const char *c = strchr(body, ',');
            if (!c)
                break;
            size_t l = c - body;
            if (l > 255)
                l = 255;
            memcpy(fields[n], body, l);
            fields[n][l] = '\0';
            body = c + 1;
        }
    }
    if (n < 9) {
        long long start = rnd((uint32_t) (s->max_end + 1));
        char ts[32], te[32];
        format_time(ts, sizeof(ts), start);
        format_time(te, sizeof(te), start + 300 + rnd(3000));
        snprintf(fields[0], 256, "%u", rnd(2));
        snprintf(fields[1], 256, "%s", ts);
        snprintf(fields[2], 256, "%s", te);
        snprintf(fields[3], 256, "%s", s->n_style_names ?
                 s->style_names[rnd(s->n_style_names)] : "Default");
        snprintf(fields[4], 256, "%s", "");
        for (int i = 5; i < 8; i++)
            snprintf(fields[i], 256, "0");
        fields[8][0] = '\0';
        body = "New line";
    }
    snprintf(text, sizeof(text), "%s", body);

    const char *kind = "Dialogue";
    char *out = xmalloc(8192);
    switch (rnd(12)) {
    case 0:
        strncat(text, "a", sizeof(text) - strlen(text) - 1);
        break;
    case 1:
        strncat(text, "\\Nsecond row", sizeof(text) - strlen(text) - 1);
        break;
    case 2: {
        long long start = rnd((uint32_t) (s->max_end + 1));
        format_time(fields[1], 256, start);
        format_time(fields[2], 256, start + 200 + rnd(4000));
        break;
    }
    case 3:
        snprintf(fields[0], 256, "%u", rnd(3));
        break;
    case 4:
        snprintf(fields[3], 256, "%s", s->n_style_names && rnd(4) ?
                 s->style_names[rnd(s->n_style_names)] : "NoSuchStyle");
        break;
    case 5:
        kind = "Comment";
        break;
    case 6:
        // too few fields: dropped by the parser
        snprintf(out, 8192, "Dialogue: %s,%s", fields[0], fields[1]);
        return out;
    case 7: {
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "{\\an%u}", 1 + rnd(9));
        prepend(text, sizeof(text), tmp);
        break;
    }
    case 8: {
        char tmp[96];
        unsigned w = 20 + rnd(200), h = 10 + rnd(100);
        snprintf(tmp, sizeof(tmp), "{\\p1}m 0 0 l %u 0 %u %u 0 %u{\\p0}", w, w, h, h);
        prepend(text, sizeof(text), tmp);
        break;
    }
    case 9:
        // trailing white space is trimmed by the parser
        strncat(text, " \t ", sizeof(text) - strlen(text) - 1);
        break;
    case 10: {
        char tmp[48];
        snprintf(tmp, sizeof(tmp), "{\\pos(%u,%u)}", rnd(FRAME_W), rnd(FRAME_H));
        prepend(text, sizeof(text), tmp);
        break;
    }
    default:
        snprintf(fields[7], 256, "%u", rnd(80));
        break;
    }
    snprintf(out, 8192, "%s%s: %s,%s,%s,%s,%s,%s,%s,%s,%s,%s",
             rnd(8) ? "" : "  ", kind, fields[0], fields[1], fields[2], fields[3],
             fields[4], fields[5], fields[6], fields[7], fields[8], text);
    return out;
}

/*
 * Render live and fresh at the same times, in the same order, and require
 * identical frames. Times include the midpoints of the events in [eid, eid+n).
 */
static void compare_frames(ASS_Track *live, ASS_Track *fresh, const Script *s,
                           int eid, int n, const char *what)
{
    long long times[16];
    int nt = 0;
    for (int i = eid; i < eid + n && i < live->n_events && nt < 8; i++)
        times[nt++] = live->events[i].Start + live->events[i].Duration / 2;
    while (nt < 12)
        times[nt++] = rnd((uint32_t) (s->max_end + 1));
    for (int i = 0; i < nt; i++) {
        uint64_t a = render_hash(renderer, live, times[i]);
        uint64_t b = render_hash(renderer, fresh, times[i]);
        CHECK(a == b, "%s: frame at %lld ms differs from a fresh parse", what, times[i]);
        frames_compared++;
        frames_with_images += a != hash_frame(NULL);
    }
}

/* make the generated collision script: overlapping, staggered events */
static char *collide_script(void)
{
    size_t cap = 1 << 16, len = 0;
    char *buf = xmalloc(cap);
    len += snprintf(buf + len, cap - len,
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
        "WrapStyle: 0\nScaledBorderAndShadow: yes\n\n[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, "
        "MarginR, MarginV, Encoding\n"
        "Style: Default,Aileron,24,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n"
        "Style: Top,Aileron,20,&H0000FFFF,&H000000FF,&H00000000,&H00000000,"
        "0,0,0,0,100,100,0,0,1,1,0,8,10,10,10,1\n"
        "Style: Default,Aileron,26,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, "
        "MarginV, Effect, Text\n");
    for (int g = 0; g < 40; g++) {
        for (int k = 0; k < 5; k++) {
            char ts[32], te[32];
            long long start = g * 1500LL + k * 250;
            format_time(ts, sizeof(ts), start);
            format_time(te, sizeof(te), start + 1200 + (k % 3) * 700);
            if (cap - len < 512) {
                cap *= 2;
                buf = xrealloc(buf, cap);
            }
            len += snprintf(buf + len, cap - len,
                            "Dialogue: %d,%s,%s,%s,,0,0,0,,Group %d line %d%s\n",
                            k == 4, ts, te, k % 2 ? "Top" : "Default", g, k,
                            k == 2 ? "\\Nwith a second row" : "");
        }
    }
    return buf;
}

static char *load_script(const char *name, size_t *len)
{
    if (!strcmp(name, "collide")) {
        char *s = collide_script();
        *len = strlen(s);
        return s;
    }
    return read_file(srcdir, name, len);
}

static const char *const scripts[] = {
    "collide",
    "compare/test/sub1.ass",
    "compare/test/sub2.ass",
    "compare/fork-test/grapheme.ass",
    "compare/fork-test/cmap.ass",
};
#define N_SCRIPTS (sizeof(scripts) / sizeof(*scripts))

static void test_splice_arguments(void)
{
    size_t len;
    char *text = load_script("collide", &len);
    ASS_Track *track = parse(text, len);
    ASS_Track *ref = parse(text, len);
    int n = track->n_events;
    const char *line = "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,x";

    CHECK(ass_track_splice_events(track, -1, 0, line, strlen(line)) == -1, "negative first_eid");
    CHECK(ass_track_splice_events(track, n + 1, 0, line, strlen(line)) == -1, "first_eid > n_events");
    CHECK(ass_track_splice_events(track, 0, -1, line, strlen(line)) == -1, "negative n_remove");
    CHECK(ass_track_splice_events(track, n - 1, 2, line, strlen(line)) == -1, "range past the end");
    CHECK(ass_track_splice_events(track, 0, 0, NULL, 5) == -1, "NULL lines with a length");
    CHECK(ass_track_splice_events(NULL, 0, 0, line, strlen(line)) == -1, "NULL track");
    events_equal(track, ref, "after rejected splices");

    // no-op splices
    CHECK(ass_track_splice_events(track, 0, 0, NULL, 0) == 0, "empty splice");
    CHECK(ass_track_splice_events(track, n, 0, "Comment: x\r\n\r\n", 14) == 0, "comment only");
    events_equal(track, ref, "after empty splices");

    // a track without an event format cannot be spliced
    const char *header_only = "[Script Info]\nScriptType: v4.00+\n";
    ASS_Track *bare = parse(header_only, strlen(header_only));
    CHECK(ass_track_splice_events(bare, 0, 0, line, strlen(line)) == -1, "no event format");
    CHECK(bare->n_events == 0, "no event format: track changed");
    ass_free_track(bare);

    // parsing stops at NUL, like ass_read_memory
    const char nul_lines[] = "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,a\n"
                             "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,b\0"
                             "\nDialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,c";
    CHECK(ass_track_splice_events(track, 0, 0, nul_lines, sizeof(nul_lines) - 1) == 2,
          "NUL ends the input");

    // remove everything, then add back
    CHECK(ass_track_splice_events(track, 0, track->n_events, NULL, 0) == 0, "remove all");
    CHECK(track->n_events == 0, "remove all: %d left", track->n_events);
    CHECK(ass_track_splice_events(track, 0, 0, line, strlen(line)) == 1, "add to empty");
    CHECK(track->n_events == 1 && track->events[0].ReadOrder == 0, "add to empty: state");

    ass_free_track(ref);
    ass_free_track(track);
    free(text);
}

static void test_splice_script(const char *name, int n_ops)
{
    size_t len;
    char *text = load_script(name, &len);
    if (!text) {
        CHECK(0, "cannot read %s", name);
        return;
    }
    Script s;
    script_init(&s, text);
    free(text);

    char *full = script_text(&s, &len);
    ASS_Track *live = parse(full, len);
    free(full);

    for (int op = 0; op < n_ops; op++) {
        char what[256];
        snprintf(what, sizeof(what), "%s op %d", name, op);

        // render the live track first so that it has placement history
        for (int i = 0; i < 3; i++)
            render_hash(renderer, live, rnd((uint32_t) (s.max_end + 1)));

        int at = s.n_lines ? rnd(s.n_lines + 1) : 0;
        int n_remove = 0, n_insert = 0;
        switch (rnd(4)) {
        case 0: // replace one line
            if (at == s.n_lines)
                at = s.n_lines ? s.n_lines - 1 : 0;
            n_remove = s.n_lines ? 1 : 0;
            n_insert = 1;
            break;
        case 1: // insert lines
            n_insert = 1 + rnd(3);
            break;
        case 2: // delete lines
            n_remove = rnd(s.n_lines - at + 1);
            if (n_remove > 4)
                n_remove = 4;
            break;
        default: // replace a range with a different number of lines
            n_remove = rnd(s.n_lines - at + 1);
            if (n_remove > 3)
                n_remove = 3;
            n_insert = rnd(4);
            break;
        }

        char **inserted = xmalloc((n_insert + 1) * sizeof(char *));
        for (int i = 0; i < n_insert; i++) {
            const char *src = NULL;
            if (n_remove && i < n_remove)
                src = s.lines[at + i].text;
            else if (s.n_lines && rnd(2))
                src = s.lines[rnd(s.n_lines)].text;
            inserted[i] = mutate_line(&s, src);
        }

        int first_eid = script_eid(&s, at);
        int remove_events = script_count(&s, at, n_remove);
        script_remove(&s, at, n_remove);
        size_t blen = 0;
        for (int i = 0; i < n_insert; i++)
            blen += strlen(inserted[i]) + 2;
        char *block = xmalloc(blen + 1), *p = block;
        const char *sep = rnd(2) ? "\n" : "\r\n";
        for (int i = 0; i < n_insert; i++) {
            size_t l = strlen(inserted[i]);
            memcpy(p, inserted[i], l);
            p += l;
            if (i + 1 < n_insert || rnd(2)) {
                memcpy(p, sep, strlen(sep));
                p += strlen(sep);
            }
            script_insert(&s, at + i, inserted[i]);
            free(inserted[i]);
        }
        free(inserted);
        int expected = script_count(&s, at, n_insert);

        int ret = ass_track_splice_events(live, first_eid, remove_events,
                                          block, p - block);
        free(block);
        CHECK(ret == expected, "%s: splice returned %d, expected %d", what, ret, expected);

        full = script_text(&s, &len);
        ASS_Track *fresh = parse(full, len);
        free(full);
        if (events_equal(live, fresh, what))
            compare_frames(live, fresh, &s, first_eid, ret > 0 ? ret : 1, what);
        ass_free_track(fresh);
    }

    // one last full pass over the whole script, without the placement
    // history of the renders above
    ass_track_reset_layout_state(live);
    full = script_text(&s, &len);
    ASS_Track *fresh = parse(full, len);
    free(full);
    for (long long t = 0; t <= s.max_end; t += 250) {
        uint64_t a = render_hash(renderer, live, t);
        uint64_t b = render_hash(renderer, fresh, t);
        CHECK(a == b, "%s: final pass: frame at %lld ms differs", name, t);
    }
    ass_free_track(fresh);
    ass_free_track(live);
    script_free(&s);
}

static void test_splice(void)
{
    test_splice_arguments();
    for (size_t i = 0; i < N_SCRIPTS; i++)
        test_splice_script(scripts[i], i ? 60 : 300);
}

/* find the n-th Style line in the header: returns its start, *len its length */
static char *find_style_line(const Script *s, int n, size_t *len)
{
    char *p = s->header;
    while ((p = strstr(p, "Style:"))) {
        if (p == s->header || p[-1] == '\n' || p[-1] == '\r' ||
                (p - s->header == 3 && !memcmp(s->header, "\xef\xbb\xbf", 3))) {
            if (!n--) {
                *len = strcspn(p, "\r\n");
                return p;
            }
        }
        p++;
    }
    return NULL;
}

static void replace_style_line(Script *s, int n, const char *line)
{
    size_t old_len = 0;
    char *at = find_style_line(s, n, &old_len);
    if (!at)
        return;
    size_t off = at - s->header, hl = strlen(s->header), nl = strlen(line);
    char *h = xmalloc(hl - old_len + nl + 1);
    memcpy(h, s->header, off);
    memcpy(h + off, line, nl);
    memcpy(h + off + nl, s->header + off + old_len, hl - off - old_len + 1);
    free(s->header);
    s->header = h;
}

/* Style line with one field (not the name) changed */
static char *mutate_style(const char *src, size_t len)
{
    static const char *const fonts[] = {
        "Aileron", "Noto Sans", "Pixel Operator Mono", "ForkTest Bits", "NoSuchFont"
    };
    char fields[23][256];
    int n = 0;
    const char *p = src + 6;
    const char *end = src + len;
    while (*p == ' ')
        p++;
    while (n < 23) {
        const char *c = memchr(p, ',', end - p);
        size_t l = (c ? c : end) - p;
        if (l > 255)
            l = 255;
        memcpy(fields[n], p, l);
        fields[n][l] = '\0';
        n++;
        if (!c)
            break;
        p = c + 1;
    }
    int f = 1 + rnd(n > 1 ? n - 1 : 1);
    if (f < n) {
        switch (f) {
        case 1:  snprintf(fields[f], 256, "%s", fonts[rnd(5)]); break;
        case 2:  snprintf(fields[f], 256, "%u", 8 + rnd(60)); break;
        case 3: case 4: case 5: case 6:
            snprintf(fields[f], 256, "&H%08X", (unsigned) rnd(0x7FFFFFFF) * 2u + rnd(2));
            break;
        case 7: case 8: case 9: case 10:
            snprintf(fields[f], 256, "%d", rnd(3) ? (int) rnd(2) : -1);
            break;
        case 11: case 12: snprintf(fields[f], 256, "%u", 50 + rnd(150)); break;
        case 13: snprintf(fields[f], 256, "%u", rnd(6)); break;
        case 14: snprintf(fields[f], 256, "%d", (int) rnd(90) - 45); break;
        case 15: snprintf(fields[f], 256, "%u", rnd(2) ? 1 : 3); break;
        case 16: case 17: snprintf(fields[f], 256, "%u.%u", rnd(6), rnd(10)); break;
        case 18: snprintf(fields[f], 256, "%u", 1 + rnd(9)); break;
        case 19: case 20: case 21: snprintf(fields[f], 256, "%u", rnd(120)); break;
        default: snprintf(fields[f], 256, "%u", rnd(3)); break;
        }
    }
    char *out = xmalloc(23 * 257 + 16);
    char *o = out;
    o += sprintf(o, "Style: %s%s", rnd(5) ? "" : "*", fields[0]);
    for (int i = 1; i < n; i++)
        o += sprintf(o, ",%s", fields[i]);
    return out;
}

static void test_set_style_script(const char *name, int n_ops)
{
    size_t len;
    char *text = load_script(name, &len);
    if (!text) {
        CHECK(0, "cannot read %s", name);
        return;
    }
    Script s;
    script_init(&s, text);
    free(text);

    char *full = script_text(&s, &len);
    ASS_Track *live = parse(full, len);
    free(full);
    int n_style_lines = live->n_styles - 1;

    for (int op = 0; op < n_ops && n_style_lines > 0; op++) {
        char what[256];
        snprintf(what, sizeof(what), "%s style op %d", name, op);
        for (int i = 0; i < 3; i++)
            render_hash(renderer, live, rnd((uint32_t) (s.max_end + 1)));

        int n = rnd(n_style_lines);
        size_t old_len = 0;
        const char *old = find_style_line(&s, n, &old_len);
        if (!old) {
            CHECK(0, "%s: no Style line %d in the header", what, n);
            break;
        }
        char *line = mutate_style(old, old_len);
        replace_style_line(&s, n, line);
        // a trailing line break and following text are ignored
        size_t ll = strlen(line);
        if (rnd(2)) {
            line = xrealloc(line, ll + 32);
            strcpy(line + ll, "\r\nStyle: Other,x");
        }
        int ret = ass_track_set_style(live, n + 1, line, strlen(line));
        free(line);
        CHECK(ret == 0, "%s: ass_track_set_style returned %d", what, ret);

        full = script_text(&s, &len);
        ASS_Track *fresh = parse(full, len);
        free(full);
        if (styles_equal(live, fresh, what) && events_equal(live, fresh, what))
            compare_frames(live, fresh, &s, 0, live->n_events < 8 ? live->n_events : 8, what);
        ass_free_track(fresh);
    }
    ass_free_track(live);
    script_free(&s);
}

static void test_set_style(void)
{
    size_t len;
    char *text = load_script("collide", &len);
    ASS_Track *track = parse(text, len);
    ASS_Track *ref = parse(text, len);
    const char *good = "Style: Top,Aileron,30,&H0000FFFF,&H000000FF,&H00000000,"
                       "&H00000000,0,0,0,0,100,100,0,0,1,1,0,8,10,10,10,1";
    const char *renamed = "Style: Topp,Aileron,30,&H0000FFFF,&H000000FF,&H00000000,"
                          "&H00000000,0,0,0,0,100,100,0,0,1,1,0,8,10,10,10,1";
    CHECK(ass_track_set_style(track, 0, good, strlen(good)) == -1, "built-in style 0");
    CHECK(ass_track_set_style(track, track->n_styles, good, strlen(good)) == -1, "sid too large");
    CHECK(ass_track_set_style(track, 2, NULL, 4) == -1, "NULL line");
    CHECK(ass_track_set_style(track, 2, good + 7, strlen(good + 7)) == -1, "no Style: prefix");
    CHECK(ass_track_set_style(track, 2, renamed, strlen(renamed)) == -1, "renamed style");
    CHECK(ass_track_set_style(track, 1, good, strlen(good)) == -1, "other style's name");
    CHECK(ass_track_set_style(track, 2, "Style:", 6) == -1, "empty Style line");
    CHECK(ass_track_set_style(NULL, 2, good, strlen(good)) == -1, "NULL track");
    styles_equal(track, ref, "after rejected style edits");
    CHECK(ass_track_set_style(track, 2, good, strlen(good)) == 0, "valid style edit");
    CHECK(track->styles[2].FontSize == 30, "valid style edit: FontSize %g",
          track->styles[2].FontSize);
    CHECK(track->n_styles == ref->n_styles, "valid style edit: n_styles changed");
    ass_free_track(ref);
    ass_free_track(track);
    free(text);

    for (size_t i = 0; i < N_SCRIPTS; i++)
        test_set_style_script(scripts[i], 40);

    // style overrides are applied to the new style as a fresh parse applies them
    char *overrides[] = { "Default.Outline=4", "FontSize=18", "Top.PrimaryColour=&H00FF0000", NULL };
    ass_set_style_overrides(library, overrides);
    test_set_style_script("collide", 20);
    test_set_style_script("compare/fork-test/grapheme.ass", 20);
    ass_set_style_overrides(library, NULL);
}

static uint64_t render_events_hash(ASS_Track *track, const int *eids, int n,
                                   long long t, int flags)
{
    return hash_frame(ass_render_events(renderer, track, eids, n, t, flags, NULL));
}

/* parse the header plus the given event lines of a script */
static ASS_Track *parse_subset(const Script *s, const int *line_ids, int n)
{
    Script sub = *s;
    Line *lines = xmalloc((n + 1) * sizeof(*lines));
    for (int i = 0; i < n; i++)
        lines[i] = s->lines[line_ids[i]];
    sub.lines = lines;
    sub.n_lines = n;
    size_t len;
    char *text = script_text(&sub, &len);
    ASS_Track *track = parse(text, len);
    free(text);
    free(lines);
    return track;
}

static void test_render_events_script(const char *name)
{
    size_t len;
    char *text = load_script(name, &len);
    if (!text) {
        CHECK(0, "cannot read %s", name);
        return;
    }
    Script s;
    script_init(&s, text);
    ASS_Track *track = parse(text, len);
    ASS_Track *other = parse(text, len);
    free(text);

    int *line_of = xmalloc((track->n_events + 1) * sizeof(int));
    for (int i = 0, e = 0; i < s.n_lines; i++)
        if (s.lines[i].is_event)
            line_of[e++] = i;

    // a single event renders as ass_render_frame renders a track with only that event
    for (int e = 0; e < track->n_events; e++) {
        const ASS_Event *ev = track->events + e;
        long long t = ev->Start + ev->Duration / 2;
        ASS_Track *single = parse_subset(&s, line_of + e, 1);
        uint64_t ref = render_hash(renderer, single, t);
        ass_free_track(single);
        CHECK(render_events_hash(track, &e, 1, t, 0) == ref,
              "%s: event %d alone differs from a one-event track", name, e);
        CHECK(render_events_hash(track, &e, 1, t, ASS_RENDER_EVENTS_NO_COLLISIONS) == ref,
              "%s: event %d alone (no collisions) differs from a one-event track", name, e);
        frames_compared += 2;
        frames_with_images += 2 * (ref != hash_frame(NULL));
    }

    // a subset renders as ass_render_frame renders a fresh track with only those events,
    // and does not change what ass_render_frame produces on the full track
    int *eids = xmalloc((track->n_events + 1) * sizeof(int));
    int *lines = xmalloc((track->n_events + 1) * sizeof(int));
    for (int k = 0; k < 60; k++) {
        long long t = rnd((uint32_t) (s.max_end + 1));
        CHECK(render_hash(renderer, track, t) == render_hash(renderer, other, t),
              "%s: ass_render_events changed a later ass_render_frame at %lld ms", name, t);

        int n = 0;
        for (int e = 0; e < track->n_events; e++)
            if (rnd(3)) {
                eids[n] = e;
                lines[n] = line_of[e];
                n++;
            }
        long long t2 = rnd(4) ? t : (long long) rnd((uint32_t) (s.max_end + 1));
        ASS_Track *subset = parse_subset(&s, lines, n);
        uint64_t ref = render_hash(renderer, subset, t2);
        ass_free_track(subset);
        // shuffle: the order of eids does not matter
        for (int i = n - 1; i > 0; i--) {
            int j = rnd(i + 1), tmp = eids[i];
            eids[i] = eids[j];
            eids[j] = tmp;
        }
        CHECK(render_events_hash(track, eids, n, t2, 0) == ref,
              "%s: subset of %d events at %lld ms differs from a fresh subset track",
              name, n, t2);
        frames_compared++;
        frames_with_images += ref != hash_frame(NULL);
    }
    free(eids);
    free(lines);
    free(line_of);
    ass_free_track(other);
    ass_free_track(track);
    script_free(&s);
}

static void test_render_events(void)
{
    size_t len;
    char *text = load_script("collide", &len);
    ASS_Track *track = parse(text, len);
    free(text);
    int all[1024], n = track->n_events < 1024 ? track->n_events : 1024;
    for (int i = 0; i < n; i++)
        all[i] = i;
    int change = -1;

    CHECK(!ass_render_events(renderer, track, all, n, 1000, 2, &change) && change == 2,
          "unknown flags");
    change = -1;
    CHECK(!ass_render_events(renderer, track, all, -1, 1000, 0, &change) && change == 2,
          "negative n_eids");
    change = -1;
    CHECK(!ass_render_events(renderer, track, NULL, 3, 1000, 0, &change) && change == 2,
          "NULL eids");

    // detect_change compares with the previous call of either function
    ASS_Image *a = ass_render_events(renderer, track, all, n, 1000, 0, &change);
    CHECK(a, "all events at 1000 ms: no images");
    ass_render_events(renderer, track, all, n, 1000, 0, &change);
    CHECK(change == 0, "same events twice: detect_change %d", change);
    ass_render_frame(renderer, track, 1000, &change);
    CHECK(change == 0, "ass_render_frame after the same events: detect_change %d", change);
    int bad[] = { -1, n, 1 << 30 };
    CHECK(!ass_render_events(renderer, track, bad, 3, 1000, 0, &change) && change == 2,
          "only invalid ids: images or detect_change %d", change);
    CHECK(!ass_render_events(renderer, track, NULL, 0, 1000, 0, &change) && change == 0,
          "no events after an empty frame: detect_change %d", change);
    ass_free_track(track);

    for (size_t i = 0; i < N_SCRIPTS; i++)
        test_render_events_script(scripts[i]);
}

typedef struct {
    char *data;
    size_t size;
    int released;
} FontRef;

static void release_font(void *opaque)
{
    FontRef *ref = opaque;
    ref->released++;
    // freeing the bytes lets ASan catch any later read by libass
    free(ref->data);
    ref->data = NULL;
}

#define N_FONTS (sizeof(font_files) / sizeof(*font_files))

static void add_fonts_by_ref(ASS_Library *lib, FontRef *refs, size_t from, size_t to)
{
    for (size_t i = from; i < to; i++) {
        refs[i].data = read_file(srcdir, font_files[i], &refs[i].size);
        refs[i].released = 0;
        ass_add_font_ref(lib, font_files[i], refs[i].data, refs[i].size,
                         release_font, refs + i);
    }
}

static int count_released(const FontRef *refs, int expected)
{
    int ok = 1;
    for (size_t i = 0; i < N_FONTS; i++)
        ok &= refs[i].released == expected;
    return ok;
}

/* render the font-sensitive scripts with renderer r and compare with expected[] */
static void render_with_library(ASS_Library *lib, ASS_Renderer *r,
                                const uint64_t *expected, uint64_t *out,
                                const char *what)
{
    static const char *const names[] = {
        "compare/test/sub1.ass", "compare/test/sub2.ass",
        "compare/fork-test/grapheme.ass", "compare/fork-test/cmap.ass",
    };
    int k = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        size_t len;
        char *text = read_file(srcdir, names[i], &len);
        ASS_Track *track = ass_read_memory(lib, text, len, NULL);
        free(text);
        if (!track) {
            CHECK(0, "%s: cannot parse %s", what, names[i]);
            return;
        }
        for (int e = 0; e < track->n_events && k < 64; e++, k++) {
            const ASS_Event *ev = track->events + e;
            uint64_t h = render_hash(r, track, ev->Start + ev->Duration / 2);
            if (out)
                out[k] = h;
            if (expected)
                CHECK(h == expected[k], "%s: %s event %d differs from copied fonts",
                      what, names[i], e);
        }
        ass_free_track(track);
    }
}

static void test_add_font_ref(void)
{
    uint64_t expected[64];
    render_with_library(library, renderer, NULL, expected, "copied fonts");

    FontRef refs[N_FONTS], refs2[N_FONTS];
    ASS_Library *lib = ass_library_init();
    ass_set_message_cb(lib, msg_callback, NULL);
    add_fonts_by_ref(lib, refs, 0, N_FONTS);
    ASS_Renderer *r = new_renderer(lib);
    render_with_library(lib, r, expected, NULL, "fonts by reference");
    CHECK(count_released(refs, 0), "fonts released while in use");

    // ass_clear_fonts in the middle of a session, after the renderers that
    // used the fonts are gone; the last frame is still referenced by r
    ass_renderer_done(r);
    CHECK(count_released(refs, 0), "fonts released by ass_renderer_done");
    ass_clear_fonts(lib);
    CHECK(count_released(refs, 1), "ass_clear_fonts did not release every font exactly once");

    // a second set, half of it added after the renderer exists
    add_fonts_by_ref(lib, refs2, 0, N_FONTS / 2);
    r = new_renderer(lib);
    add_fonts_by_ref(lib, refs2, N_FONTS / 2, N_FONTS);
    render_with_library(lib, r, expected, NULL, "fonts by reference after ass_clear_fonts");

    // teardown with the last frame still referenced by the renderer
    ass_renderer_done(r);
    CHECK(count_released(refs2, 0), "fonts released before ass_library_done");
    ass_library_done(lib);
    CHECK(count_released(refs2, 1), "ass_library_done did not release every font exactly once");
    CHECK(count_released(refs, 1), "first font set released again");

    // fonts that cannot be added are released at once
    lib = ass_library_init();
    ass_set_message_cb(lib, msg_callback, NULL);
    FontRef bad[4];
    memset(bad, 0, sizeof(bad));
    for (int i = 0; i < 4; i++)
        bad[i].data = xmalloc(16);
    ass_add_font_ref(lib, NULL, bad[0].data, 16, release_font, bad + 0);
    ass_add_font_ref(lib, "x", NULL, 16, release_font, bad + 1);
    free(bad[1].data);
    bad[1].data = NULL;
    ass_add_font_ref(lib, "x", bad[2].data, 0, release_font, bad + 2);
    ass_add_font_ref(lib, "x", bad[3].data, (size_t) INT_MAX + 1, release_font, bad + 3);
    for (int i = 0; i < 4; i++)
        CHECK(bad[i].released == 1, "rejected font %d released %d times", i, bad[i].released);

    // without release, libass neither frees nor touches the caller's bytes
    static const char not_a_font[] = "not a font";
    ass_add_font_ref(lib, "static", not_a_font, sizeof(not_a_font), NULL, NULL);
    ass_add_font_ref(lib, NULL, not_a_font, sizeof(not_a_font), NULL, NULL);
    ass_library_done(lib);
}

typedef struct {
    unsigned calls;
    int fail;
} DispatchProbe;

static int reverse_dispatch(void *opaque, ASS_FrameJob job, void *jobs, unsigned count)
{
    DispatchProbe *probe = opaque;
    probe->calls++;
    CHECK(count > 1, "empty or singleton batch");
    while (count) {
        job(jobs, --count);
        if (probe->fail)
            return -1;
    }
    return 0;
}

static int same_images(const ASS_Image *a, const ASS_Image *b)
{
    for (; a && b; a = a->next, b = b->next) {
        if (a->type != b->type || a->color != b->color ||
            a->dst_x != b->dst_x || a->dst_y != b->dst_y ||
            a->w != b->w || a->h != b->h || a->stride != b->stride)
            return 0;
        for (int y = 0; y < a->h; y++) {
            ptrdiff_t offset = (ptrdiff_t) y * a->stride;
            if (memcmp(a->bitmap + offset, b->bitmap + offset, a->w))
                return 0;
        }
    }
    return !a && !b;
}

static void test_frame_dispatch(void)
{
    char *script = collide_script();
    ASS_Track *a = parse(script, strlen(script));
    ASS_Track *b = parse(script, strlen(script));
    free(script);
    for (int i = 0; i < 48; i++) {
        char line[512];
        int len = snprintf(line, sizeof(line),
            "Dialogue: %d,0:00:00.25,0:00:02.00,Default,,0,0,0,,"
            "{\\move(100,180,330,220)\\shad3\\blur2\\frz%d\\fad(100,100)"
            "\\%sclip(m 30 70 l 620 80 590 300 40 280)}Mask %d with text",
            i % 3, i, i % 11 ? "" : "i", i);
        CHECK(ass_track_splice_events(a, i, 0, line, len) == 1, "insert serial event");
        CHECK(ass_track_splice_events(b, i, 0, line, len) == 1, "insert parallel event");
    }
    char runs[4096] = "Dialogue: 2,0:00:00.25,0:00:02.00,Default,,0,0,0,,";
    for (int i = 0; i < 80; i++)
        strcat(runs, i % 2 ? "{\\c&HFF&}a" : "{\\c&HFFFF&}b");
    CHECK(ass_track_splice_events(a, 39, 0, runs, strlen(runs)) == 1, "insert long serial event");
    CHECK(ass_track_splice_events(b, 39, 0, runs, strlen(runs)) == 1, "insert long parallel event");
    const char duplicate[] = "Dialogue: 1,0:00:00.25,0:00:02.00,Top,,0,0,0,,{\\blur2}shared";
    for (int i = 0; i < 64; i++) {
        CHECK(ass_track_splice_events(a, 49, 0, duplicate, strlen(duplicate)) == 1, "serial repeat");
        CHECK(ass_track_splice_events(b, 49, 0, duplicate, strlen(duplicate)) == 1, "parallel repeat");
    }
    ASS_Renderer *serial = new_renderer(library);
    ASS_Renderer *parallel = new_renderer(library);
    ass_set_cache_limits(serial, 100, 1);
    ass_set_cache_limits(parallel, 100, 1);
    DispatchProbe probe = {0};
    ass_set_frame_dispatch(parallel, reverse_dispatch, &probe);
    const int times[] = {249, 250, 350, 350, 351, 352, 1999, 2000, 1100, 0, 700};
    for (int pass = 0; pass < 3; pass++) {
        probe.calls = 0;
        probe.fail = pass == 1;
        if (pass == 2)
            ass_set_frame_dispatch(parallel, NULL, NULL);
        for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
            int ca, cb;
            ASS_Image *ia = ass_render_frame(serial, a, times[i], &ca);
            ASS_Image *ib = ass_render_frame(parallel, b, times[i], &cb);
            CHECK(ca == cb && same_images(ia, ib), "dispatch pass %d at %d", pass, times[i]);
            if (times[i] == 350)
                CHECK(ass_frame_pack_atlas(parallel, ib, 2048, 1, 8), "retain frame");
        }
        CHECK(pass == 2 ? !probe.calls : probe.calls > 0, "dispatcher calls on pass %d", pass);
        probe.calls = 0;
        int ids[32], ca, cb;
        for (int i = 0; i < 32; i++)
            ids[i] = 31 - i;
        ASS_Image *ia = ass_render_events(serial, a, ids, 32, 500, 0, &ca);
        ASS_Image *ib = ass_render_events(parallel, b, ids, 32, 500, 0, &cb);
        CHECK(ca == cb && same_images(ia, ib), "subset dispatch pass %d", pass);
        CHECK(pass == 2 ? !probe.calls : probe.calls > 0, "subset calls on pass %d", pass);
    }
    ass_renderer_done(parallel);
    ass_renderer_done(serial);
    ass_free_track(a);
    ass_free_track(b);
}

// Whole events on several threads, with fonts that are first needed in the middle
// of a frame. The dispatcher runs the jobs in reverse, so an event that depends on
// the ones rendered before it would look different.
static void test_frame_threads(void)
{
    static const char *const texts[] = {
        "Plain", "\xCE\xB1\xCE\xB2\xCE\xB3", "\xD0\x96\xD1\x8F", "\xE0\xB8\x81\xE0\xB8\xB2",
        "\xE2\x86\x92\xE2\x88\x91", "\xE4\xB8\x80\xE4\xBA\x8C", "{\\fnNo Such Font}Other",
        "{\\blur2\\clip(0,0,320,180)}Clip", "{\\b1\\fnLiberation Sans}Bold \xD7\x90",
    };
    size_t cap = 32768, len;
    char *script = xmalloc(cap);
    len = snprintf(script, cap,
        "[Script Info]\nPlayResX: 640\nPlayResY: 360\n[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, OutlineColour, BackColour, "
        "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Noto Sans,24,&H00FFFFFF,&H00000000,&H80000000,1,2,1,7,0,0,0,1\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
    for (int i = 0; i < 90; i++)
        len += snprintf(script + len, cap - len,
            "Dialogue: %d,0:00:0%d.00,0:00:0%d.%s,Default,,0,0,0,,{\\pos(%d,%d)}%s %d\n",
            i % 3, i / 30, i / 30 + 1, i % 2 ? "50" : "00", i * 37 % 560, i * 53 % 330,
            texts[i * 5 % (sizeof(texts) / sizeof(texts[0]))], i);

    const int threads[] = {1, 2, 8};
    for (size_t k = 0; k < sizeof(threads) / sizeof(threads[0]); k++)
        for (int fail = 0; fail < 2; fail++) {
            ASS_Track *a = parse(script, len), *b = parse(script, len);
            ASS_Renderer *serial = new_renderer(library), *parallel = new_renderer(library);
            DispatchProbe probe = { .fail = fail };
            ass_set_frame_dispatch(parallel, reverse_dispatch, &probe);
            ass_set_frame_threads(parallel, threads[k]);
            for (int t = 0; t < 3500; t += 125) {
                int ca, cb;
                ASS_Image *ia = ass_render_frame(serial, a, t, &ca);
                ASS_Image *ib = ass_render_frame(parallel, b, t, &cb);
                CHECK(same_images(ia, ib), "%d frame threads at %d", threads[k], t);
                if (t == 1500) {    // drops all opened fonts
                    ass_set_fonts(parallel, NULL, "sans-serif", ASS_FONTPROVIDER_NONE, NULL, 1);
                    ass_set_fonts(serial, NULL, "sans-serif", ASS_FONTPROVIDER_NONE, NULL, 1);
                }
            }
            ass_renderer_done(serial);
            ass_renderer_done(parallel);
            ass_free_track(a);
            ass_free_track(b);
        }
    free(script);
}

#ifdef _WIN32

typedef struct {
    ASS_FrameJob job;
    void *jobs;
    unsigned index;
} ThreadJob;

static DWORD WINAPI run_thread_job(void *opaque)
{
    ThreadJob *t = opaque;
    t->job(t->jobs, t->index);
    return 0;
}

static int thread_dispatch(void *opaque, ASS_FrameJob job, void *jobs, unsigned count)
{
    DispatchProbe *probe = opaque;
    HANDLE threads[8] = {0};
    ThreadJob args[8];
    if (count > 8) {
        for (unsigned i = 0; i < count; i++)
            job(jobs, i);
        return 0;
    }
    probe->calls++;
    for (unsigned i = 1; i < count; i++) {
        args[i] = (ThreadJob) { job, jobs, i };
        threads[i] = CreateThread(NULL, 0, run_thread_job, &args[i], 0, NULL);
    }
    job(jobs, 0);
    for (unsigned i = 1; i < count; i++) {
        if (threads[i]) {
            WaitForSingleObject(threads[i], INFINITE);
            CloseHandle(threads[i]);
        } else {
            job(jobs, i);
        }
    }
    return 0;
}

// Fonts of the system, which DirectWrite reads, on threads that run at the same time
static void test_system_fonts_on_threads(void)
{
    static const char *const fonts[] = {
        "Arial", "Times New Roman", "Courier New", "Segoe UI", "Consolas", "Yu Gothic",
    };
    size_t cap = 65536, len;
    char *script = xmalloc(cap);
    len = snprintf(script, cap,
        "[Script Info]\nPlayResX: 640\nPlayResY: 360\n[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, OutlineColour, BackColour, "
        "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Arial,24,&H00FFFFFF,&H00000000,&H80000000,1,2,1,7,0,0,0,1\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
    for (int i = 0; i < 120; i++)
        len += snprintf(script + len, cap - len,
            "Dialogue: %d,0:00:0%d.00,0:00:0%d.50,Default,,0,0,0,,"
            "{\\pos(%d,%d)\\fn%s\\b%d\\t(\\fs%d\\frz%d)}Glyphs \xD0\x96 \xE4\xB8\x80 %d\n",
            i % 3, i / 60, i / 60 + 1, i * 37 % 560, i * 53 % 330,
            fonts[i % (sizeof(fonts) / sizeof(fonts[0]))], i / 6 % 2, 20 + i % 30, i * 7, i);

    ASS_Renderer *r[2];
    ASS_Track *t[2];
    DispatchProbe probe = {0};
    ASS_Library *system = ass_library_init();
    ass_set_message_cb(system, msg_callback, NULL);
    for (int i = 0; i < 2; i++) {
        r[i] = ass_renderer_init(system);
        ass_set_frame_size(r[i], FRAME_W, FRAME_H);
        ass_set_fonts(r[i], NULL, "Arial", ASS_FONTPROVIDER_AUTODETECT, NULL, 1);
        char *copy = xstrdup(script);
        t[i] = ass_read_memory(system, copy, len, NULL);
        free(copy);
    }
    ass_set_frame_dispatch(r[1], thread_dispatch, &probe);
    ass_set_frame_threads(r[1], 8);
    int drawn = 0;
    for (int ms = 0; ms < 2500; ms += 50) {
        ASS_Image *serial = ass_render_frame(r[0], t[0], ms, NULL);
        ASS_Image *threaded = ass_render_frame(r[1], t[1], ms, NULL);
        drawn += !!serial;
        CHECK(same_images(serial, threaded), "system fonts on threads at %d", ms);
    }
    CHECK(probe.calls > 0, "no events were rendered on threads");
    printf("system fonts on threads: %d frames with images, %u dispatches\n", drawn, probe.calls);
    for (int i = 0; i < 2; i++) {
        ass_renderer_done(r[i]);
        ass_free_track(t[i]);
    }
    ass_library_done(system);
    free(script);
}

#endif

static void test_core_perf_invariants(void)
{
    // 1. Event render cache: STATIC, FAD_ONLY (including fade==0 crossing),
    //    colliding \an2, in-place event/style mutations, resize, and track/renderer
    //    destruction order.
    const char *script =
        "[Script Info]\nPlayResX: 320\nPlayResY: 240\nScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Noto Sans,24,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,1,2,10,10,10,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:04.00,Default,,0,0,0,,{\\an7\\pos(10,10)}Static line\n"
        "Dialogue: 0,0:00:00.00,0:00:04.00,Default,,0,0,0,,{\\an7\\pos(10,50)\\fad(1000,1000)}Fade crosses zero\n"
        "Dialogue: 0,0:00:00.00,0:00:04.00,Default,,0,0,0,,{\\an2\\fad(1000,1000)}Colliding A\n"
        "Dialogue: 0,0:00:00.00,0:00:04.00,Default,,0,0,0,,{\\an2\\fad(1000,1000)}Colliding B\n"
        "Dialogue: 0,0:00:00.00,0:00:04.00,Default,,0,0,0,,{\\an7\\pos(10,100)}Mutable text\n";

    ASS_Track *ta = ass_read_memory(library, (char *) script, strlen(script), NULL);
    ASS_Track *tb = ass_read_memory(library, (char *) script, strlen(script), NULL);
    ASS_Renderer *ra = new_renderer(library);
    ASS_Renderer *rb = new_renderer(library);
    CHECK(ta && tb && ra && rb, "perf invariants setup");
    // Disable event cache on rb via tiny cache limit (< 1 MiB) so rb serves as
    // uncached ground truth.
    ass_set_cache_limits(rb, 100, 1);

    const long long times[] = { 0, 500, 1000, 1500, 2500, 3500, 1500 };
    for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
        ASS_Image *ia = ass_render_frame(ra, ta, times[i], NULL);
        ASS_Image *ib = ass_render_frame(rb, tb, times[i], NULL);
        CHECK(same_images(ia, ib), "event cache parity at t=%lld", times[i]);
    }

    // In-place event Text mutation
    free(ta->events[4].Text);
    free(tb->events[4].Text);
    ta->events[4].Text = strdup("{\\an7\\pos(10,100)}Mutated text!");
    tb->events[4].Text = strdup("{\\an7\\pos(10,100)}Mutated text!");
    CHECK(same_images(ass_render_frame(ra, ta, 1500, NULL),
                      ass_render_frame(rb, tb, 1500, NULL)),
          "event cache in-place Text edit");

    // In-place style mutation
    ta->styles[ta->events[0].Style].PrimaryColour = 0x00FF0000;
    tb->styles[tb->events[0].Style].PrimaryColour = 0x00FF0000;
    CHECK(same_images(ass_render_frame(ra, ta, 1500, NULL),
                      ass_render_frame(rb, tb, 1500, NULL)),
          "event cache in-place Style edit");

    // Canvas resize
    ass_set_frame_size(ra, 160, 120);
    ass_set_frame_size(rb, 160, 120);
    CHECK(same_images(ass_render_frame(ra, ta, 1500, NULL),
                      ass_render_frame(rb, tb, 1500, NULL)),
          "event cache resize");

    // Free track BEFORE renderer (ra) and renderer BEFORE track (rb)
    ass_free_track(ta);
    ass_renderer_done(ra);
    ass_renderer_done(rb);
    ass_free_track(tb);

    // 2. Style lookup hash (>16 styles, duplicate name -> last-style-wins)
    size_t cap = 65536;
    char *sbuf = malloc(cap);
    size_t pos = (size_t) snprintf(sbuf, cap,
        "[Script Info]\nPlayResX: 320\nPlayResY: 240\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n");
    for (int i = 0; i < 40; i++) {
        pos += (size_t) snprintf(sbuf + pos, cap - pos,
            "Style: S%d,Noto Sans,20,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n", i);
    }
    // Duplicate S5 with a distinct color: last-style-wins must pick this one!
    pos += (size_t) snprintf(sbuf + pos, cap - pos,
        "Style: S5,Noto Sans,20,&H0000FF00,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,S5,,0,0,0,,{\\rS5}DupStyle\n");
    ASS_Track *ts = ass_read_memory(library, sbuf, pos, NULL);
    CHECK(ts != NULL && ts->n_events == 1, "style hash parse");
    if (ts && ts->n_events == 1) {
        int sid = ts->events[0].Style;
        CHECK(sid == ts->n_styles - 1 && ts->styles[sid].PrimaryColour == 0x00FF0000,
              "style hash last-style-wins (sid=%d, n=%d, clr=0x%08x)",
              sid, ts->n_styles, ts->styles[sid].PrimaryColour);
    }
    ass_free_track(ts);
    free(sbuf);
}

typedef struct {
    int missing_count;
    int face_opened_count;
    char last_path[1024];
    int last_stage;
} FontDiagProbe;

static void diag_on_selected(void *data, const ASS_FontSelection *sel)
{
    FontDiagProbe *p = data;
    p->last_stage = sel->stage;
    if (sel->path)
        snprintf(p->last_path, sizeof(p->last_path), "%s", sel->path);
    else if (sel->display_name)
        snprintf(p->last_path, sizeof(p->last_path), "%s", sel->display_name);
    else
        p->last_path[0] = '\0';
}

static void diag_on_face_opened(void *data, int uid, long face_index, long num_faces,
                                const char *ps_name, int n_coords, const double *coords)
{
    (void) uid; (void) face_index; (void) num_faces;
    (void) ps_name; (void) n_coords; (void) coords;
    FontDiagProbe *p = data;
    p->face_opened_count++;
}

static void diag_on_glyph_missing(void *data, uint32_t code, const char *family,
                                  unsigned bold, unsigned italic)
{
    (void) code; (void) family; (void) bold; (void) italic;
    FontDiagProbe *p = data;
    p->missing_count++;
}

static int write_file_bytes(const char *path, const char *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return 0;
    size_t n = fwrite(data, 1, size, f);
    fclose(f);
    return n == size;
}

#ifndef _WIN32
static void bump_mtime(const char *path, long step)
{
    static long base_sec = 0;
    struct stat st;
    if (stat(path, &st) != 0)
        return;
    if (!base_sec)
        base_sec = (long) st.st_mtime - 200;
    base_sec += step;
    struct timeval tv[2];
    tv[0].tv_sec = base_sec;
    tv[0].tv_usec = 0;
    tv[1].tv_sec = base_sec;
    tv[1].tv_usec = 0;
    (void) utimes(path, tv);
}
#endif

static void test_fontselect_and_faces(void)
{
    // 1. Shared FT_Face / hb_font_t across 24 styles + default_font path + cmap/symbol fonts
    {
        size_t f1_sz = 0;
        char *f1 = read_file(srcdir, "compare/test/font1.ttf", &f1_sz);
        CHECK(f1 != NULL, "read font1.ttf");

        char def_path[4096];
        snprintf(def_path, sizeof(def_path), "%s/compare/test/font1.ttf", srcdir);

        ASS_Library *lib = ass_library_init();
        ass_set_message_cb(lib, msg_callback, NULL);
        CHECK(load_fonts(lib), "load_fonts for shared face test");

        ASS_Renderer *r = ass_renderer_init(lib);
        ass_set_frame_size(r, FRAME_W, FRAME_H);
        ass_set_storage_size(r, FRAME_W, FRAME_H);
        ass_set_fonts(r, def_path, "Noto Sans", ASS_FONTPROVIDER_NONE, NULL, 0);

        size_t cap = 32768;
        char *buf = xmalloc(cap);
        size_t pos = (size_t) snprintf(buf, cap,
            "[Script Info]\nPlayResX: 640\nPlayResY: 360\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n");
        for (int i = 0; i < 24; i++) {
            const char *fn = (i % 3 == 0) ? "Noto Sans" :
                             (i % 3 == 1) ? "nOtO sAnS" : "NoSuchFallbackFamily";
            pos += (size_t) snprintf(buf + pos, cap - pos,
                "Style: St%d,%s,%d,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
                "%d,%d,0,0,100,100,0,0,1,1,0,7,10,10,10,1\n",
                i, fn, 16 + (i % 5) * 4, (i % 2) ? -1 : 0, (i % 4 >= 2) ? -1 : 0);
        }
        pos += (size_t) snprintf(buf + pos, cap - pos,
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
        for (int i = 0; i < 24; i++) {
            pos += (size_t) snprintf(buf + pos, cap - pos,
                "Dialogue: 0,0:00:00.00,0:00:02.00,St%d,,0,0,0,,{\\pos(%d,%d)}SharedFace %d\n",
                i, 10 + (i % 4) * 150, 10 + (i / 4) * 55, i);
        }

        ASS_Track *tr = ass_read_memory(lib, buf, pos, NULL);
        CHECK(tr != NULL, "parse multi-style shared face script");
        uint64_t h1 = render_hash(r, tr, 500);
        CHECK(h1 != hash_frame(NULL), "multi-style shared face rendered non-empty frame");

        // Re-init default_font path to NULL and back to def_path (exercises uid==0 shared slot reset)
        ass_set_fonts(r, NULL, "Noto Sans", ASS_FONTPROVIDER_NONE, NULL, 0);
        uint64_t h_null_def = render_hash(r, tr, 500);
        CHECK(h_null_def != hash_frame(NULL), "render after clearing default_font");
        ass_set_fonts(r, def_path, "Noto Sans", ASS_FONTPROVIDER_NONE, NULL, 0);
        uint64_t h2 = render_hash(r, tr, 500);
        CHECK(h1 == h2, "shared face re-init parity");

        // Also check symbol/arabic cmap parity across repeated renders (matching new_renderer's NULL defaults)
        ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_NONE, NULL, 0);
        uint64_t expected[64];
        render_with_library(library, renderer, NULL, expected, "ref cmap");
        render_with_library(lib, r, expected, NULL, "shared face cmap pass 1");
        render_with_library(lib, r, expected, NULL, "shared face cmap pass 2");

        ass_free_track(tr);
        ass_renderer_done(r);
        ass_library_done(lib);
        free(buf);
        free(f1);
    }

    // 2. Incremental ass_set_fonts after ass_add_font AND full-rebuild fallback after ass_clear_fonts
    {
        uint64_t expected[64];
        render_with_library(library, renderer, NULL, expected, "all fonts upfront");

        ASS_Library *lib = ass_library_init();
        ass_set_message_cb(lib, msg_callback, NULL);
        ASS_Renderer *r = ass_renderer_init(lib);
        ass_set_frame_size(r, FRAME_W, FRAME_H);
        ass_set_storage_size(r, FRAME_W, FRAME_H);
        ass_set_fonts(r, NULL, "Noto Sans CJK KR", ASS_FONTPROVIDER_NONE, NULL, 0);

        // Add fonts incrementally one by one, calling ass_set_fonts after each
        for (size_t i = 0; i < N_FONTS; i++) {
            size_t sz = 0;
            char *data = read_file(srcdir, font_files[i], &sz);
            CHECK(data != NULL, "read %s", font_files[i]);
            ass_add_font(lib, font_files[i], data, (int) sz);
            free(data);
            ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_NONE, NULL, 0);
        }
        render_with_library(lib, r, expected, NULL, "incremental ass_set_fonts wave");

        // Now clear fonts and add ONLY font1.ttf -> fontdata_generation must trigger full rebuild
        const char *test_sub =
            "[Script Info]\nPlayResX: 320\nPlayResY: 240\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: S,Noto Sans,24,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:02.00,S,,0,0,0,,Hello Clear\n";
        ASS_Track *tr = ass_read_memory(lib, (char *) test_sub, strlen(test_sub), NULL);
        uint64_t h_before_clear = render_hash(r, tr, 500);

        ass_clear_fonts(lib);
        // Add N_FONTS copies of font1.ttf so num_fontdata == old num_emfonts, proving
        // fontdata_generation (not just num_fontdata < num_emfonts) forces rebuild!
        size_t f1_sz = 0;
        char *f1 = read_file(srcdir, "compare/test/font1.ttf", &f1_sz);
        for (size_t i = 0; i < N_FONTS; i++)
            ass_add_font(lib, "only_font1.ttf", f1, (int) f1_sz);
        free(f1);
        ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_NONE, NULL, 0);
        uint64_t h_after_clear = render_hash(r, tr, 500);

        // Compare against a fresh renderer with only font1.ttf
        ASS_Library *lib_ref = ass_library_init();
        ass_set_message_cb(lib_ref, msg_callback, NULL);
        f1 = read_file(srcdir, "compare/test/font1.ttf", &f1_sz);
        ass_add_font(lib_ref, "only_font1.ttf", f1, (int) f1_sz);
        free(f1);
        ASS_Renderer *r_ref = new_renderer(lib_ref);
        ASS_Track *tr_ref = ass_read_memory(lib_ref, (char *) test_sub, strlen(test_sub), NULL);
        uint64_t h_ref = render_hash(r_ref, tr_ref, 500);

        CHECK(h_before_clear != h_after_clear, "ass_clear_fonts must drop old Noto Sans");
        CHECK(h_after_clear == h_ref, "ass_clear_fonts full-rebuild parity");

        ass_free_track(tr_ref);
        ass_renderer_done(r_ref);
        ass_library_done(lib_ref);
        ass_free_track(tr);
        ass_renderer_done(r);
        ass_library_done(lib);
    }

    // 3. Growable missing-glyph hash set (>600 unique missing CJK codepoints + epoch reset)
    {
        ASS_Library *lib = ass_library_init();
        ass_set_message_cb(lib, msg_callback, NULL);
        FontDiagProbe probe = {0};
        ASS_FontDiagnostics diag = {
            .version = ASS_FONT_DIAGNOSTICS_VERSION,
            .glyph_missing = diag_on_glyph_missing,
        };
        ass_set_font_diagnostics(lib, &diag, &probe);

        size_t noto_sz = 0;
        char *noto = read_file(srcdir, "compare/fork-test/noto-sans-subset.ttf", &noto_sz);
        ass_add_font(lib, "noto-sans-subset.ttf", noto, (int) noto_sz);
        free(noto);

        ASS_Renderer *r = ass_renderer_init(lib);
        ass_set_frame_size(r, FRAME_W, FRAME_H);
        ass_set_storage_size(r, FRAME_W, FRAME_H);
        ass_set_fonts(r, NULL, "Noto Sans CJK KR", ASS_FONTPROVIDER_NONE, NULL, 0);

        // Build script with 600 unique CJK codepoints U+4E00..U+5057 (plus Hangul U+AC00 present in CJK KR subset)
        size_t cap = 16384;
        char *sbuf = xmalloc(cap);
        size_t pos = (size_t) snprintf(sbuf, cap,
            "[Script Info]\nPlayResX: 320\nPlayResY: 240\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Noto Sans,20,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,");
        // 600 unique missing CJK codepoints
        for (int c = 0; c < 600; c++) {
            uint32_t cp = 0x4E00u + (uint32_t) c;
            sbuf[pos++] = (char) (0xE0 | (cp >> 12));
            sbuf[pos++] = (char) (0x80 | ((cp >> 6) & 0x3F));
            sbuf[pos++] = (char) (0x80 | (cp & 0x3F));
        }
        // Plus Hangul 한 (U+D55C) which is in noto-sans-cjk-kr-subset.otf
        uint32_t hangul = 0xD55Cu;
        sbuf[pos++] = (char) (0xE0 | (hangul >> 12));
        sbuf[pos++] = (char) (0x80 | ((hangul >> 6) & 0x3F));
        sbuf[pos++] = (char) (0x80 | (hangul & 0x3F));
        sbuf[pos++] = '\n';
        sbuf[pos] = '\0';

        ASS_Track *tr = ass_read_memory(lib, sbuf, pos, NULL);
        CHECK(tr != NULL, "parse 600 missing CJK script");

        // Frame 1: cold misses populate growable set (>512 -> grows to 1024+)
        probe.missing_count = 0;
        ass_render_frame(r, tr, 500, NULL);
        int miss1 = probe.missing_count;
        CHECK(miss1 >= 600, "expected >=600 missing glyphs on frame 1, got %d", miss1);

        // Force re-shape via resize -> Frame 2 hits cached missing set (must still report same misses!)
        ass_set_frame_size(r, 320, 240);
        probe.missing_count = 0;
        ass_render_frame(r, tr, 500, NULL);
        int miss2 = probe.missing_count;
        CHECK(miss2 == miss1, "missing_cache hit parity: frame1=%d frame2=%d", miss1, miss2);

        // Now add CJK KR font WITHOUT calling ass_set_fonts -> epoch bump must clear missing_cache
        // so Hangul U+AC00 is found on next render!
        size_t cjk_sz = 0;
        char *cjk = read_file(srcdir, "compare/fork-test/noto-sans-cjk-kr-subset.otf", &cjk_sz);
        ass_add_font(lib, "noto-sans-cjk-kr-subset.otf", cjk, (int) cjk_sz);
        free(cjk);
        ass_set_frame_size(r, FRAME_W, FRAME_H);
        probe.missing_count = 0;
        ass_render_frame(r, tr, 500, NULL);
        CHECK(probe.missing_count < miss1,
              "epoch reset did not clear missing_cache after adding CJK font (before=%d after=%d)",
              miss1, probe.missing_count);

        ass_free_track(tr);
        ass_renderer_done(r);
        ass_library_done(lib);
        free(sbuf);
    }

    // 4. O(1) font-name hash tie-breaking parity & case-insensitive lookup
    {
        ASS_Library *lib = ass_library_init();
        ass_set_message_cb(lib, msg_callback, NULL);
        FontDiagProbe probe = {0};
        ASS_FontDiagnostics diag = {
            .version = ASS_FONT_DIAGNOSTICS_VERSION,
            .selected = diag_on_selected,
            .face_opened = diag_on_face_opened,
        };
        ass_set_font_diagnostics(lib, &diag, &probe);

        // Add font1.ttf twice, then font2.otf, then noto-sans-subset.ttf
        size_t f1_sz = 0, f2_sz = 0, noto_sz = 0;
        char *f1 = read_file(srcdir, "compare/test/font1.ttf", &f1_sz);
        char *f2 = read_file(srcdir, "compare/test/font2.otf", &f2_sz);
        char *noto = read_file(srcdir, "compare/fork-test/noto-sans-subset.ttf", &noto_sz);
        for (int i = 0; i < 16; i++) {
            char nm[64];
            snprintf(nm, sizeof(nm), "dup_f1_%d.ttf", i);
            ass_add_font(lib, nm, f1, (int) f1_sz);
        }
        ass_add_font(lib, "font2.otf", f2, (int) f2_sz);
        ass_add_font(lib, "noto.ttf", noto, (int) noto_sz);
        free(f1);
        free(f2);
        free(noto);

        ASS_Renderer *r = ass_renderer_init(lib);
        ass_set_frame_size(r, FRAME_W, FRAME_H);
        ass_set_storage_size(r, FRAME_W, FRAME_H);
        ass_set_fonts(r, NULL, "Noto Sans CJK KR", ASS_FONTPROVIDER_NONE, NULL, 0);
        const char *ci_script =
            "[Script Info]\nPlayResX: 320\nPlayResY: 240\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: A,NOTO SANS,24,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n"
            "Style: B,noto sans,24,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:02.00,A,,0,0,0,,CaseTest\n"
            "Dialogue: 0,0:00:02.00,0:00:04.00,B,,0,0,0,,CaseTest\n";
        ASS_Track *tr = ass_read_memory(lib, (char *) ci_script, strlen(ci_script), NULL);
        uint64_t ha = render_hash(r, tr, 500);
        uint64_t hb = render_hash(r, tr, 2500);
        CHECK(ha == hb && ha != hash_frame(NULL), "case-insensitive hash lookup parity");
        CHECK(probe.face_opened_count >= 2, "face_opened diagnostic fired for shared faces");

        ass_free_track(tr);
        ass_renderer_done(r);
        ass_library_done(lib);
    }

#ifndef _WIN32
    // 5. Incremental Fontconfig: new file, subdir file, modified file fallback, deleted file fallback, new subdir fallback
    {
        ASS_DefaultFontProvider *provs = NULL;
        size_t n_provs = 0;
        int has_fc = 0;
        ass_get_available_font_providers(library, &provs, &n_provs);
        for (size_t i = 0; i < n_provs; i++)
            if (provs[i] == ASS_FONTPROVIDER_FONTCONFIG)
                has_fc = 1;
        free(provs);

        if (has_fc) {
            char tmpl[] = "/tmp/libass_fc_test_XXXXXX";
            char *root = mkdtemp(tmpl);
            CHECK(root != NULL, "mkdtemp for fontconfig test");
            if (root) {
                char dir_a[256], dir_sub[280], dir_newsub[280], conf_path[280];
                char p_f1[320], p_f2[320], p_noto[320], p_newsub_noto[320];
                snprintf(dir_a, sizeof(dir_a), "%s/fonts", root);
                snprintf(dir_sub, sizeof(dir_sub), "%s/sub", dir_a);
                snprintf(dir_newsub, sizeof(dir_newsub), "%s/newsub", dir_a);
                snprintf(conf_path, sizeof(conf_path), "%s/fonts.conf", root);
                snprintf(p_f1, sizeof(p_f1), "%s/f1.ttf", dir_a);
                snprintf(p_f2, sizeof(p_f2), "%s/f2.otf", dir_a);
                snprintf(p_noto, sizeof(p_noto), "%s/noto.ttf", dir_sub);
                snprintf(p_newsub_noto, sizeof(p_newsub_noto), "%s/noto2.ttf", dir_newsub);

                CHECK(mkdir(dir_a, 0700) == 0 && mkdir(dir_sub, 0700) == 0,
                      "mkdir fc temp dirs");

                // Point cachedir at a non-writable/non-existent path so Fontconfig scans
                // live directory contents without same-second disk-cache staleness.
                char conf_xml[2048];
                snprintf(conf_xml, sizeof(conf_xml),
                    "<?xml version=\"1.0\"?>\n"
                    "<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n"
                    "<fontconfig>\n"
                    "  <dir>%s</dir>\n"
                    "  <dir>%s</dir>\n"
                    "  <cachedir>%s/nonexistent_cache/nested</cachedir>\n"
                    "</fontconfig>\n",
                    dir_sub, dir_a, root);
                CHECK(write_file_bytes(conf_path, conf_xml, strlen(conf_xml)), "write fonts.conf");

                size_t f1_sz = 0, f2_sz = 0, noto_sz = 0;
                char *f1 = read_file(srcdir, "compare/test/font1.ttf", &f1_sz);
                char *f2 = read_file(srcdir, "compare/test/font2.otf", &f2_sz);
                char *noto = read_file(srcdir, "compare/fork-test/noto-sans-subset.ttf", &noto_sz);
                CHECK(write_file_bytes(p_f1, f1, f1_sz), "write initial f1.ttf");

                ASS_Library *lib = ass_library_init();
                ass_set_message_cb(lib, msg_callback, NULL);
                ASS_Renderer *r = ass_renderer_init(lib);
                ass_set_frame_size(r, FRAME_W, FRAME_H);
                ass_set_storage_size(r, FRAME_W, FRAME_H);
                ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_FONTCONFIG, conf_path, 1);

                const char *fc_sub =
                    "[Script Info]\nPlayResX: 320\nPlayResY: 240\n"
                    "[V4+ Styles]\n"
                    "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
                    "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
                    "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
                    "MarginL, MarginR, MarginV, Encoding\n"
                    "Style: S,Noto Sans,24,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
                    "0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,1\n"
                    "[Events]\n"
                    "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                    "Dialogue: 0,0:00:00.00,0:00:02.00,S,,0,0,0,,Fontconfig Test\n";
                ASS_Track *tr = ass_read_memory(lib, (char *) fc_sub, strlen(fc_sub), NULL);
                uint64_t h_only_f1 = render_hash(r, tr, 500);

                // 5a. Add f2.otf incrementally in dir_a
                CHECK(write_file_bytes(p_f2, f2, f2_sz), "write f2.otf");
                bump_mtime(dir_a, 2);
                ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_FONTCONFIG, conf_path, 1);

                // 5b. Add noto.ttf incrementally in subdir dir_sub
                CHECK(write_file_bytes(p_noto, noto, noto_sz), "write noto.ttf in subdir");
                bump_mtime(dir_sub, 2);
                ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_FONTCONFIG, conf_path, 1);
                uint64_t h_with_noto = render_hash(r, tr, 500);
                CHECK(h_with_noto != h_only_f1, "incremental fc add in subdir must pick up Noto Sans");

                // Verify parity vs fresh Fontconfig renderer
                {
                    ASS_Library *lref = ass_library_init();
                    ass_set_message_cb(lref, msg_callback, NULL);
                    ASS_Renderer *rref = ass_renderer_init(lref);
                    ass_set_frame_size(rref, FRAME_W, FRAME_H);
                    ass_set_storage_size(rref, FRAME_W, FRAME_H);
                    ass_set_fonts(rref, NULL, NULL, ASS_FONTPROVIDER_FONTCONFIG, conf_path, 1);
                    ASS_Track *tref = ass_read_memory(lref, (char *) fc_sub, strlen(fc_sub), NULL);
                    CHECK(render_hash(rref, tref, 500) == h_with_noto,
                          "incremental fc add parity vs fresh fc renderer");
                    ass_free_track(tref);
                    ass_renderer_done(rref);
                    ass_library_done(lref);
                }

                // 5c. Overwrite noto.ttf with f1.ttf (different size -> triggers full rebuild fallback)
                CHECK(write_file_bytes(p_noto, f1, f1_sz), "overwrite noto.ttf with f1");
                bump_mtime(dir_sub, 2);
                ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_FONTCONFIG, conf_path, 1);
                uint64_t h_after_mod = render_hash(r, tr, 500);
                CHECK(h_after_mod != h_with_noto, "modified fc file must trigger full rebuild");

                // 5d. Delete f2.otf and noto.ttf -> triggers full rebuild fallback
                unlink(p_f2);
                unlink(p_noto);
                bump_mtime(dir_a, 2);
                bump_mtime(dir_sub, 2);
                ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_FONTCONFIG, conf_path, 1);
                uint64_t h_after_del = render_hash(r, tr, 500);
                CHECK(h_after_del == h_only_f1, "deleted fc files must match initial state");

                // 5e. Create new subdirectory + add noto2.ttf -> triggers full rebuild fallback
                CHECK(mkdir(dir_newsub, 0700) == 0, "mkdir newsub");
                CHECK(write_file_bytes(p_newsub_noto, noto, noto_sz), "write noto2.ttf in newsub");
                bump_mtime(dir_a, 2);
                bump_mtime(dir_newsub, 2);
                ass_set_fonts(r, NULL, NULL, ASS_FONTPROVIDER_FONTCONFIG, conf_path, 1);
                uint64_t h_after_newsub = render_hash(r, tr, 500);
                CHECK(h_after_newsub == h_with_noto, "new subdir in fc must trigger full rebuild");

                ass_free_track(tr);
                ass_renderer_done(r);
                ass_library_done(lib);
                free(f1);
                free(f2);
                free(noto);

                unlink(p_newsub_noto);
                rmdir(dir_newsub);
                unlink(p_f1);
                rmdir(dir_sub);
                rmdir(dir_a);
                unlink(conf_path);
                // Clean any fontconfig cache files inside dir_cache before rmdir
                char rm_cmd[768];
                snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", root);
                (void) system(rm_cmd);
            }
        }
    }
#endif
}

static void test_readorder_hybrid_set(void)
{
    const char *hdr =
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Aileron,24,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";

    ASS_Track *t = ass_new_track(library);
    ass_process_codec_private(t, hdr, (int) strlen(hdr));
    ass_set_check_readorder(t, 1);

    // 1. Sparse ReadOrder goes into hash set first, then bitmap grows past it
    //    and migrates it; replaying the sparse ID must still be detected as duplicate!
    const char *sparse_10k = "10000,0,Default,,0,0,0,,Sparse10k";
    ass_process_chunk(t, sparse_10k, (int) strlen(sparse_10k), 1000, 1000);
    CHECK(t->n_events == 1, "ro sparse insert: n=%d", t->n_events);
    ass_process_chunk(t, sparse_10k, (int) strlen(sparse_10k), 1000, 1000);
    CHECK(t->n_events == 1, "ro sparse immediate dup: n=%d", t->n_events);

    char chunk[256];
    for (int i = 0; i < 3000; i++) {
        int n = snprintf(chunk, sizeof(chunk), "%d,0,Default,,0,0,0,,Seq %d", i, i);
        ass_process_chunk(t, chunk, n, (long long) i * 100, 500);
    }
    // Trigger bitmap expansion past 10000 (n_events > 3000 => sparse_limit > 12000)
    const char *id_11k = "11000,0,Default,,0,0,0,,Id11k";
    ass_process_chunk(t, id_11k, (int) strlen(id_11k), 500000, 1000);
    CHECK(t->n_events == 3002, "ro after bitmap growth: n=%d", t->n_events);
    // Replay 10000 after migration to bitmap
    ass_process_chunk(t, sparse_10k, (int) strlen(sparse_10k), 1000, 1000);
    CHECK(t->n_events == 3002, "ro migrated 10000 dup missed: n=%d", t->n_events);

    // 2. Negative and >= 80M ReadOrders + INT_MIN + duplicate replays
    const int special_ids[] = { -1, -999999, INT_MIN, 80000000, 123456789, INT_MAX };
    for (size_t i = 0; i < sizeof(special_ids) / sizeof(special_ids[0]); i++) {
        int n = snprintf(chunk, sizeof(chunk), "%d,0,Default,,0,0,0,,Spec %zu",
                         special_ids[i], i);
        ass_process_chunk(t, chunk, n, 600000 + (long long) i * 100, 1000);
    }
    CHECK(t->n_events == 3008, "ro special ids insert: n=%d", t->n_events);
    for (size_t i = 0; i < sizeof(special_ids) / sizeof(special_ids[0]); i++) {
        int n = snprintf(chunk, sizeof(chunk), "%d,0,Default,,0,0,0,,Spec %zu",
                         special_ids[i], i);
        ass_process_chunk(t, chunk, n, 600000 + (long long) i * 100, 1000);
    }
    CHECK(t->n_events == 3008, "ro special ids dup replay: n=%d", t->n_events);

    // 3. Malformed chunk must NOT poison the ReadOrder set
    const char *bad_chunk = "77777777,0,Default";
    ass_process_chunk(t, bad_chunk, (int) strlen(bad_chunk), 700000, 1000);
    CHECK(t->n_events == 3008, "ro malformed chunk accepted: n=%d", t->n_events);
    const char *good_same_ro = "77777777,0,Default,,0,0,0,,GoodAfterBad";
    ass_process_chunk(t, good_same_ro, (int) strlen(good_same_ro), 700000, 1000);
    CHECK(t->n_events == 3009, "ro good chunk after malformed rejected: n=%d", t->n_events);

    // 4. Long chunk (> 1024 byte stack buffer)
    char *long_chunk = xmalloc(2200);
    int lp = snprintf(long_chunk, 2200, "90000001,0,Default,,0,0,0,,");
    memset(long_chunk + lp, 'A', 1500);
    long_chunk[lp + 1500] = '\0';
    ass_process_chunk(t, long_chunk, lp + 1500, 800000, 1000);
    CHECK(t->n_events == 3010 && (int) strlen(t->events[3009].Text) == 1500,
          "ro long chunk: n=%d", t->n_events);
    ass_process_chunk(t, long_chunk, lp + 1500, 800000, 1000);
    CHECK(t->n_events == 3010, "ro long chunk dup: n=%d", t->n_events);
    free(long_chunk);

    // 5. Prune sparse/negative/migrated IDs and verify they can be re-inserted
    ass_prune_events(t, 600300);
    ass_process_chunk(t, sparse_10k, (int) strlen(sparse_10k), 900000, 1000);
    int n_after_reinsert = t->n_events;
    ass_process_chunk(t, sparse_10k, (int) strlen(sparse_10k), 900000, 1000);
    CHECK(t->n_events == n_after_reinsert, "ro re-inserted 10000 dup check");

    // 6. Repeated sparse insert + prune rounds (exercises tombstone reclamation)
    for (int round = 0; round < 6; round++) {
        for (int i = 0; i < 120; i++) {
            int ro = -(1000 + round * 200 + i);
            int n = snprintf(chunk, sizeof(chunk), "%d,0,Default,,0,0,0,,T%d", ro, i);
            ass_process_chunk(t, chunk, n, 1000000 + round * 10000LL + i, 50);
        }
        ass_prune_events(t, 1000000 + round * 10000LL + 5000);
    }

    // 7. Flush resets index; toggling check_readorder rebuilds index cleanly
    ass_flush_events(t);
    CHECK(t->n_events == 0, "ro flush: n=%d", t->n_events);
    ass_process_chunk(t, sparse_10k, (int) strlen(sparse_10k), 100, 500);
    CHECK(t->n_events == 1, "ro re-add after flush");
    ass_set_check_readorder(t, 0);
    ass_process_chunk(t, sparse_10k, (int) strlen(sparse_10k), 100, 500);
    CHECK(t->n_events == 2, "ro dup allowed when check=0");
    ass_set_check_readorder(t, 1);
    ass_process_chunk(t, sparse_10k, (int) strlen(sparse_10k), 100, 500);
    CHECK(t->n_events == 2, "ro dup blocked after re-enabling check=1");

    ass_free_track(t);
}

static void test_prune_events_prefix_and_holes(void)
{
    // Build a 512-event chronological track (>= 256 to exercise block-accelerated path)
    size_t cap = 1 << 17, len = 0;
    char *buf = xmalloc(cap);
    len += snprintf(buf + len, cap - len,
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
        "ScaledBorderAndShadow: yes\n[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Aileron,24,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
    for (int i = 0; i < 512; i++) {
        char ts[32], te[32];
        format_time(ts, sizeof(ts), i * 1000LL);
        format_time(te, sizeof(te), i * 1000LL + 800);
        len += snprintf(buf + len, cap - len,
                        "Dialogue: 0,%s,%s,Default,,0,0,0,,Line %d\n", ts, te, i);
    }

    // 1. Step-by-step prefix pruning across partial blocks, full blocks, compaction, and empty
    ASS_Track *live = parse(buf, len);
    ASS_Track *ref = parse(buf, len);
    const int steps[] = { 10, 64, 70, 190, 300, 450, 512 };
    for (size_t s = 0; s < sizeof(steps) / sizeof(steps[0]); s++) {
        long long deadline = (long long) steps[s] * 1000LL;
        ass_prune_events(live, deadline);
        CHECK(live->n_events == 512 - steps[s],
              "prefix prune step %zu: got %d, expected %d",
              s, live->n_events, 512 - steps[s]);
        if (live->n_events > 0) {
            CHECK(live->events[0].Start == (long long) steps[s] * 1000LL,
                  "prefix prune step %zu: first Start %lld", s, live->events[0].Start);
            long long probe = live->events[0].Start + 200;
            CHECK(render_hash(renderer, live, probe) == render_hash(renderer, ref, probe),
                  "prefix prune step %zu: render parity at %lld", s, probe);
        }
    }
    ass_free_track(live);

    // 2. Interleaved single-event prefix prune + ass_alloc_event + splice + free with head_offset > 0
    live = parse(buf, len);
    ass_prune_events(live, 100000); // head_offset = 100
    CHECK(live->n_events == 412, "shifted track n=%d", live->n_events);
    for (int k = 0; k < 200; k++) {
        int eid = ass_alloc_event(live);
        CHECK(eid >= 0, "alloc on shifted track");
        live->events[eid].Start = (512 + k) * 1000LL;
        live->events[eid].Duration = 800;
        live->events[eid].Text = xstrdup("Added");
        ass_prune_events(live, (101 + k) * 1000LL);
    }
    const char *ins = "Dialogue: 0,0:06:00.00,0:06:01.00,Default,,0,0,0,,Spliced\n";
    CHECK(ass_track_splice_events(live, 5, 2, ins, strlen(ins)) == 1,
          "splice on shifted track");
    // Free while head_offset > 0 (ASan catches any invalid-free of interior pointer!)
    ass_prune_events(live, 320000);
    ass_free_track(live);

    // 3. Out-of-order holes in large managed track (prefix + hole in block 1 + hole in block 4)
    live = parse(buf, len);
    for (int i = 0; i < 512; i++) {
        live->events[i].Start = 500000;
        live->events[i].Duration = 100000;
    }
    for (int i = 0; i < 20; i++) { live->events[i].Start = 0; live->events[i].Duration = 500; }
    for (int i = 80; i < 86; i++) { live->events[i].Start = 0; live->events[i].Duration = 500; }
    for (int i = 260; i < 270; i++) { live->events[i].Start = 0; live->events[i].Duration = 500; }
    ass_track_events_modified(live, 0);
    ass_prune_events(live, 1000);
    CHECK(live->n_events == 512 - 20 - 6 - 10, "managed holes prune: n=%d", live->n_events);
    // Verify render parity and second prune at 600001 clears all remaining
    CHECK(render_hash(renderer, live, 550000) != hash_frame(NULL), "managed holes render");
    ass_prune_events(live, 600001);
    CHECK(live->n_events == 0, "managed holes second prune: n=%d", live->n_events);
    ass_free_track(live);

    // 4. Tail-only expired events (tests tail self-memmove guard)
    live = parse(buf, len);
    for (int i = 0; i < 500; i++) { live->events[i].Start = 500000; live->events[i].Duration = 100000; }
    for (int i = 500; i < 512; i++) { live->events[i].Start = 0; live->events[i].Duration = 500; }
    ass_track_events_modified(live, 0);
    ass_prune_events(live, 1000);
    CHECK(live->n_events == 500, "tail-only prune: n=%d", live->n_events);
    ass_free_track(live);

    // 5. Unmanaged external track->events pointer: prefix + out-of-order hole
    live = parse(buf, len);
    ASS_Event *ext = xmalloc((size_t) live->max_events * sizeof(ASS_Event));
    memcpy(ext, live->events, (size_t) live->n_events * sizeof(ASS_Event));
    free(live->events);
    live->events = ext;
    for (int i = 0; i < 512; i++) { live->events[i].Start = 500000; live->events[i].Duration = 100000; }
    for (int i = 0; i < 10; i++) { live->events[i].Start = 0; live->events[i].Duration = 500; }
    for (int i = 25; i < 31; i++) { live->events[i].Start = 0; live->events[i].Duration = 500; }
    ass_track_events_modified(live, 0);
    ass_prune_events(live, 1000);
    CHECK(live->n_events == 512 - 10 - 6, "external pointer holes prune: n=%d", live->n_events);
    ass_free_track(live);

    // 6. Auto-prune via ass_configure_prune + ass_render_frame
    live = parse(buf, len);
    ass_configure_prune(live, 500);
    for (int i = 0; i < 400; i += 25) {
        long long t = i * 1000LL + 400;
        CHECK(render_hash(renderer, live, t) == render_hash(renderer, ref, t),
              "auto-prune render parity at %lld", t);
    }
    CHECK(live->n_events < 200, "auto-prune reduced events: n=%d", live->n_events);
    ass_free_track(live);
    ass_free_track(ref);
    free(buf);
}

static char *uu_encode_font(const unsigned char *data, size_t len, size_t *out_len)
{
    size_t max_out = ((len + 2) / 3) * 4 + (len / 40) + 16;
    char *out = xmalloc(max_out);
    size_t pos = 0, col = 0;
    for (size_t i = 0; i < len; i += 3) {
        size_t rem = len - i;
        uint32_t b0 = data[i];
        uint32_t b1 = rem > 1 ? data[i + 1] : 0;
        uint32_t b2 = rem > 2 ? data[i + 2] : 0;
        uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        size_t nchars = rem >= 3 ? 4 : rem + 1;
        for (size_t c = 0; c < nchars; c++) {
            out[pos++] = (char) (((v >> (18 - 6 * c)) & 63) + 33);
            if (++col == 80) {
                out[pos++] = '\n';
                col = 0;
            }
        }
    }
    if (col)
        out[pos++] = '\n';
    out[pos] = '\0';
    *out_len = pos;
    return out;
}

static void test_embedded_fonts_uu_decode(void)
{
    size_t fsize = 0;
    char *fdata = read_file(srcdir, "compare/test/font2.otf", &fsize);
    CHECK(fdata && fsize > 0, "read font2.otf for UU test");
    if (!fdata)
        return;

    size_t uulen = 0;
    char *uu = uu_encode_font((const unsigned char *) fdata, fsize, &uulen);
    const char *head =
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Aileron,36,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n"
        "[Fonts]\nfontname: font2.otf\n";
    const char *tail =
        "fontname: badsize.ttf\nA\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,Embedded Font Test\n";

    size_t slen = strlen(head) + uulen + strlen(tail);
    char *script = xmalloc(slen + 1);
    memcpy(script, head, strlen(head));
    memcpy(script + strlen(head), uu, uulen);
    memcpy(script + strlen(head) + uulen, tail, strlen(tail) + 1);

    // Reference library using ass_add_font directly
    ASS_Library *lib_ref = ass_library_init();
    ass_set_message_cb(lib_ref, msg_callback, NULL);
    ass_add_font(lib_ref, "font2.otf", fdata, (int) fsize);
    ASS_Renderer *r_ref = new_renderer(lib_ref);
    ASS_Track *t_ref = ass_read_memory(lib_ref, script, slen, NULL);
    uint64_t h_ref = render_hash(r_ref, t_ref, 1000);
    CHECK(h_ref != hash_frame(NULL), "embedded font ref produced image");

    // Library with extract_fonts = 1 (zero-copy in-place UU decode + ass_add_font_ref)
    ASS_Library *lib_ex = ass_library_init();
    ass_set_message_cb(lib_ex, msg_callback, NULL);
    ass_set_extract_fonts(lib_ex, 1);
    ASS_Track *t_ex = ass_read_memory(lib_ex, script, slen, NULL);
    ASS_Renderer *r_ex = new_renderer(lib_ex);
    CHECK(t_ex && t_ex->n_events == 1, "extract=1 parsed events after [Fonts]");
    uint64_t h_ex = render_hash(r_ex, t_ex, 1000);
    CHECK(h_ex == h_ref, "extract=1 pixel parity with ass_add_font");

    // Library with extract_fonts = 0 (skip UU buffering/decoding, still parses [Events])
    ASS_Library *lib_no = ass_library_init();
    ass_set_message_cb(lib_no, msg_callback, NULL);
    ass_set_extract_fonts(lib_no, 0);
    ASS_Track *t_no = ass_read_memory(lib_no, script, slen, NULL);
    CHECK(t_no && t_no->n_events == 1, "extract=0 parsed events after [Fonts]");

    ass_free_track(t_no);
    ass_library_done(lib_no);
    ass_free_track(t_ex);
    ass_renderer_done(r_ex);
    ass_library_done(lib_ex);
    ass_free_track(t_ref);
    ass_renderer_done(r_ref);
    ass_library_done(lib_ref);
    free(script);
    free(uu);
    free(fdata);
}

static void test_parser_formats_timecode_utf8(void)
{
    // 1. Custom Format order, duplicate columns, changing Format twice (ABA check),
    //    timecode edge cases, parse_int_header hex/negative/overflow/leading-space,
    //    and style MRU with 'D'-prefixed names.
    const char *custom =
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
        "LayoutResX: 0x10\n"
        "[V4+ Styles]\n"
        "Format: Fontsize, Name, Fontname, PrimaryColour, Alignment\n"
        "Style: 28,Dialog,Aileron,&H00112233,5\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, Alignment\n"
        "Style: Default,Aileron,24,&H00FFFFFF,2\n"
        "Style: Top,Aileron,20,&H0000FFFF,8\n"
        "Style: Sign1,Aileron,20,&H0000FF00,2\n"
        "Style: Sign2,Aileron,20,&H00FF0000,2\n"
        "[Events]\n"
        "Format: Effect, MarginV, MarginR, MarginL, Actor, Style, End, Start, Layer, Text\n"
        "Dialogue: fx1,&H10,0x10, 0x10,Alice,Dialog, 0:00:05.50, +0:00:01.25, -2,First line\n"
        "Dialogue: fx2,4294967297,2147483648,15,Bob,default,0:00:04.00,0:00:02.00,0,Second\n"
        "Dialogue: fx3,0,0,0,Car,Dialog,bad,0:00:00.00,1,BadEnd\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 3,0:00:10.00,0:00:12.00,Dialog,Dan,1,2,3,fx4,Standard after custom  \t \n";

    ASS_Track *t = ass_read_memory(library, (char *) custom, strlen(custom), "UTF-8");
    CHECK(t && t->n_events == 4, "custom format parse: n=%d", t ? t->n_events : -1);
    if (t && t->n_events == 4) {
        // LayoutResX: " 0x10" has leading space -> base 10 -> 0 (matches upstream parse_int_header)
        CHECK(t->LayoutResX == 0, "parse_int_header leading-space 0x10: %d", t->LayoutResX);
        CHECK(t->events[0].Layer == -2 && t->events[0].Start == 1250 &&
              t->events[0].Duration == 4250 && t->events[0].MarginV == 16 &&
              t->events[0].MarginR == 16 && t->events[0].MarginL == 16 &&
              !strcmp(t->events[0].Name, "Alice") && !strcmp(t->events[0].Effect, "fx1") &&
              !strcmp(t->styles[t->events[0].Style].Name, "Dialog"),
              "custom event 0 fields");
        CHECK(t->events[1].MarginV == 1 && t->events[1].MarginR == INT32_MIN &&
              !strcmp(t->styles[t->events[1].Style].Name, "Default"),
              "custom event 1 overflow & default case");
        CHECK(t->events[2].Start == 0 && t->events[2].Duration == 0,
              "custom event 2 bad timestamp");
        CHECK(t->events[3].Layer == 3 && t->events[3].Start == 10000 &&
              t->events[3].Duration == 2000 && t->events[3].MarginL == 1 &&
              t->events[3].MarginR == 2 && t->events[3].MarginV == 3 &&
              !strcmp(t->events[3].Text, "Standard after custom"),
              "event 3 after second Format:");
    }
    ass_free_track(t);

    // 2. Valid UTF-8 (2-, 3-, 4-byte) with codepage="UTF-8" matches codepage=NULL
    const char *u8 =
        "[Script Info]\nScriptType: v4.00+\n[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,Caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e \xf0\x9f\x98\x80\n";
    ASS_Track *tu1 = ass_read_memory(library, (char *) u8, strlen(u8), "UTF-8");
    ASS_Track *tu2 = ass_read_memory(library, (char *) u8, strlen(u8), NULL);
    CHECK(tu1 && tu2 && events_equal(tu1, tu2, "valid UTF-8 parity"), "valid UTF-8");
    ass_free_track(tu1);
    ass_free_track(tu2);

    // 3. Invalid UTF-8 sequences with codepage="UTF-8": when iconv is enabled,
    //    they must fail (matching iconv rejection); without iconv, codepage is ignored.
    const char *bad_u8[] = {
        "[Script Info]\nScriptType: v4.00+\n; \xff\n",
        "[Script Info]\nScriptType: v4.00+\n; \xc0\x80\n",
        "[Script Info]\nScriptType: v4.00+\n; \xed\xa0\x80\n",
        "[Script Info]\nScriptType: v4.00+\n; \xe2\x82\n",
        "[Script Info]\nScriptType: v4.00+\n; \x80\n",
    };
    for (size_t i = 0; i < sizeof(bad_u8) / sizeof(bad_u8[0]); i++) {
        ASS_Track *tb = ass_read_memory(library, (char *) bad_u8[i], strlen(bad_u8[i]), "UTF-8");
#ifdef CONFIG_ICONV
        CHECK(tb == NULL, "invalid UTF-8 case %zu unexpectedly succeeded", i);
#else
        CHECK(tb != NULL, "invalid UTF-8 case %zu unexpectedly failed without iconv", i);
#endif
        ass_free_track(tb);
    }

    // 4. Long line (> 1024 stack buffer) via ass_read_memory and ass_process_data
    size_t lcap = 4096;
    char *lbuf = xmalloc(lcap);
    int lp = snprintf(lbuf, lcap,
        "[Script Info]\nScriptType: v4.00+\n[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,");
    memset(lbuf + lp, 'Z', 2500);
    lbuf[lp + 2500] = '\n';
    lbuf[lp + 2501] = '\0';
    ASS_Track *tl = ass_read_memory(library, lbuf, (size_t) lp + 2501, NULL);
    CHECK(tl && tl->n_events == 1 && strlen(tl->events[0].Text) == 2500,
          "long line ass_read_memory");
    ass_free_track(tl);

    ASS_Track *td = ass_new_track(library);
    ass_process_data(td, lbuf, lp + 2501);
    CHECK(td->n_events == 1 && strlen(td->events[0].Text) == 2500,
          "long line ass_process_data");
    ass_free_track(td);
    free(lbuf);
}

static void test_composite_cache_grow_parity(void)
{
    // Build > 300 distinct long events (64+ glyphs each => BitmapRef array > 1500 bytes,
    // triggering bulk ass_hash_buf, bulk memcmp, and composite_cache grow_map past 256 buckets!)
    size_t cap = 1 << 17, pos = 0;
    char *buf = xmalloc(cap);
    pos += snprintf(buf + pos, cap - pos,
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Aileron,16,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,1,1,7,5,5,5,1\n[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
    for (int i = 0; i < 320; i++) {
        char ts[32], te[32];
        format_time(ts, sizeof(ts), i * 100LL);
        format_time(te, sizeof(te), i * 100LL + 90);
        pos += snprintf(buf + pos, cap - pos,
            "Dialogue: 0,%s,%s,Default,,0,0,0,,{\\an7\\pos(5,5)}"
            "CompositeCacheGrowTestLine_%03d_ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789\n",
            ts, te, i);
    }

    ASS_Track *ta = parse(buf, pos);
    ASS_Track *tb = parse(buf, pos);
    ASS_Renderer *ra = new_renderer(library);
    ASS_Renderer *rb = new_renderer(library);
    ass_set_cache_limits(ra, 1000, 64);
    ass_set_cache_limits(rb, 100, 1);

    // Pass 1: populate & trigger grow_map (> 256 buckets)
    for (int i = 0; i < 320; i++) {
        long long t = i * 100LL + 40;
        CHECK(render_hash(ra, ta, t) == render_hash(rb, tb, t),
              "composite cache grow pass 1 at %d", i);
    }
    // Pass 2: repeated lookups hitting stored-hash + bulk memcmp path
    for (int i = 0; i < 320; i += 5) {
        long long t = i * 100LL + 40;
        CHECK(render_hash(ra, ta, t) == render_hash(rb, tb, t),
              "composite cache hit pass 2 at %d", i);
    }

    ass_renderer_done(ra);
    ass_renderer_done(rb);
    ass_free_track(ta);
    ass_free_track(tb);
    free(buf);
}

static int verify_atlas_exact(const ASS_Atlas *atlas, const ASS_Image *images,
                              int max_size, int pad, const char *what)
{
    if (!atlas) {
        CHECK(0, "%s: atlas is NULL", what);
        return 0;
    }
    const int tile = max_size - 2 * pad;
    const size_t page_size = (size_t) atlas->width * atlas->height;
    int inst_idx = 0;

    for (const ASS_Image *img = images; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap || (img->color & 0xFF) == 0xFF)
            continue;
        for (int ty = 0; ty < img->h; ty += tile) {
            int th = img->h - ty < tile ? img->h - ty : tile;
            for (int tx = 0; tx < img->w; tx += tile) {
                int tw = img->w - tx < tile ? img->w - tx : tile;
                if (inst_idx >= atlas->n_instances) {
                    CHECK(0, "%s: missing instance %d", what, inst_idx);
                    return 0;
                }
                const ASS_AtlasInstance *inst = &atlas->instances[inst_idx++];
                if (inst->dst_x != img->dst_x + tx || inst->dst_y != img->dst_y + ty ||
                        inst->w != tw || inst->h != th || inst->color != img->color ||
                        inst->page < 0 || inst->page >= atlas->n_pages ||
                        inst->atlas_x < pad || inst->atlas_y < pad ||
                        inst->atlas_x + tw + pad > atlas->width ||
                        inst->atlas_y + th + pad > atlas->height) {
                    CHECK(0, "%s: bad instance %d rect/bounds", what, inst_idx - 1);
                    return 0;
                }
                const unsigned char *page = atlas->buffer + (size_t) inst->page * page_size;
                for (int r = 0; r < th; r++) {
                    const unsigned char *dst = page + (size_t) (inst->atlas_y + r) * atlas->width + inst->atlas_x;
                    const unsigned char *src = img->bitmap + (ptrdiff_t) (ty + r) * img->stride + tx;
                    if (memcmp(dst, src, (size_t) tw) != 0) {
                        CHECK(0, "%s: pixel mismatch at inst %d row %d", what, inst_idx - 1, r);
                        return 0;
                    }
                }
                // Verify padding border around each instance is zero.
                if (pad > 0) {
                    for (int r = -pad; r < th + pad; r++) {
                        const unsigned char *row = page + (size_t) (inst->atlas_y + r) * atlas->width;
                        if (r < 0 || r >= th) {
                            for (int c = -pad; c < tw + pad; c++) {
                                if (row[inst->atlas_x + c] != 0) {
                                    CHECK(0, "%s: non-zero vertical pad at inst %d", what, inst_idx - 1);
                                    return 0;
                                }
                            }
                        } else {
                            for (int c = -pad; c < 0; c++) {
                                if (row[inst->atlas_x + c] != 0) {
                                    CHECK(0, "%s: non-zero left pad at inst %d", what, inst_idx - 1);
                                    return 0;
                                }
                            }
                            for (int c = tw; c < tw + pad; c++) {
                                if (row[inst->atlas_x + c] != 0) {
                                    CHECK(0, "%s: non-zero right pad at inst %d", what, inst_idx - 1);
                                    return 0;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    CHECK(inst_idx == atlas->n_instances, "%s: instance count %d != %d",
          what, inst_idx, atlas->n_instances);
    return inst_idx == atlas->n_instances;
}

static void test_atlas_incremental_and_dedup(void)
{
    // 1. Incremental static + dynamic packing with GPU shadow texture synced ONLY via dirty_bands
    const char *script =
        "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: S,Noto Sans,28,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,1,7,10,10,10,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:10.00,S,,0,0,0,,{\\pos(10,10)}Static Banner Alpha 1\n"
        "Dialogue: 0,0:00:00.00,0:00:10.00,S,,0,0,0,,{\\pos(10,50)}Static Banner Beta 2\n"
        "Dialogue: 0,0:00:00.00,0:00:10.00,S,,0,0,0,,{\\pos(10,90)}Static Banner Gamma 3\n"
        "Dialogue: 0,0:00:00.00,0:00:10.00,S,,0,0,0,,{\\pos(10,130)}Static Banner Delta 4\n"
        "Dialogue: 0,0:00:00.00,0:00:10.00,S,,0,0,0,,{\\pos(10,170)}Static Banner Epsilon 5\n"
        "Dialogue: 0,0:00:00.00,0:00:10.00,S,,0,0,0,,{\\pos(10,210)}Static Banner Zeta 6\n"
        "Dialogue: 1,0:00:00.00,0:00:05.00,S,,0,0,0,,{\\pos(520,300)\\t(0,5000,\\fscx160\\fscy160)}X\n"
        "Dialogue: 1,0:00:02.00,0:00:03.00,S,,0,0,0,,{\\pos(400,300)\\t(0,1000,\\fscx140)}YY\n";

    ASS_Track *track = parse(script, strlen(script));
    const int pads[] = { 0, 1, 3 };
    const int max_sizes[] = { 1024, 256 };

    for (size_t ms = 0; ms < sizeof(max_sizes) / sizeof(max_sizes[0]); ms++) {
        for (size_t pi = 0; pi < sizeof(pads) / sizeof(pads[0]); pi++) {
            int max_size = max_sizes[ms];
            int pad = pads[pi];
            ASS_Renderer *r = new_renderer(library);
            unsigned char *shadow = NULL;
            int sh_w = 0, sh_h = 0, sh_pages = 0;

            const long long times[] = { 0, 500, 1000, 2200, 2500, 3500, 6000, 6500, 500 };
            int incremental_partial_dirty = 0;
            for (size_t ti = 0; ti < sizeof(times) / sizeof(times[0]); ti++) {
                ASS_Image *img = ass_render_frame(r, track, times[ti], NULL);
                const ASS_Atlas *a = ass_frame_pack_atlas(r, img, max_size, pad, 32);
                char label[128];
                snprintf(label, sizeof(label), "incr ms=%d pad=%d t=%lld", max_size, pad, times[ti]);
                verify_atlas_exact(a, img, max_size, pad, label);

                size_t page_sz = (size_t) a->width * a->height;
                size_t total_sz = page_sz * a->n_pages;
                int n_bands = ass_frame_atlas_dirty_bands(r, NULL, 0);
                ASS_AtlasDirtyBand bands[32];
                int got = ass_frame_atlas_dirty_bands(r, bands, 32);
                CHECK(got == n_bands && n_bands <= 32, "%s: dirty band count %d/%d", label, got, n_bands);

                if (!shadow || sh_w != a->width || sh_h != a->height) {
                    free(shadow);
                    shadow = xmalloc(total_sz ? total_sz : 1);
                    memcpy(shadow, a->buffer, total_sz);
                    sh_w = a->width;
                    sh_h = a->height;
                    sh_pages = a->n_pages;
                } else {
                    if (a->n_pages > sh_pages) {
                        shadow = xrealloc(shadow, total_sz);
                        memset(shadow + (size_t) sh_pages * page_sz, 0,
                               (size_t) (a->n_pages - sh_pages) * page_sz);
                    }
                    sh_pages = a->n_pages;
                    size_t dirty_bytes = 0;
                    for (int b = 0; b < n_bands; b++) {
                        CHECK(bands[b].page >= 0 && bands[b].page < a->n_pages &&
                              bands[b].y >= 0 && bands[b].height > 0 &&
                              bands[b].y + bands[b].height <= a->height,
                              "%s: invalid band %d", label, b);
                        size_t off = (size_t) bands[b].page * page_sz +
                                     (size_t) bands[b].y * a->width;
                        size_t len = (size_t) bands[b].height * a->width;
                        memcpy(shadow + off, a->buffer + off, len);
                        dirty_bytes += len;
                    }
                    if (a->pixels_changed && dirty_bytes < total_sz)
                        incremental_partial_dirty++;
                    CHECK(memcmp(shadow, a->buffer, total_sz) == 0,
                          "%s: shadow synced via dirty_bands != atlas buffer", label);
                }
            }
            CHECK(incremental_partial_dirty > 0,
                  "expected incremental partial dirty updates (ms=%d pad=%d)", max_size, pad);

            // Reset must clear state and force full repack on next call.
            ass_frame_atlas_reset(r);
            CHECK(ass_frame_atlas_dirty_bands(r, NULL, 0) == 0, "dirty bands after reset");
            ASS_Image *img_after = ass_render_frame(r, track, 500, NULL);
            const ASS_Atlas *a_after = ass_frame_pack_atlas(r, img_after, max_size, pad, 32);
            CHECK(a_after && a_after->pixels_changed == 1 && a_after->instances_changed == 1,
                  "full repack after reset");
            CHECK(ass_frame_atlas_dirty_bands(r, NULL, 0) == a_after->n_pages,
                  "all pages dirty after reset");
            verify_atlas_exact(a_after, img_after, max_size, pad, "after reset");

            free(shadow);
            ass_renderer_done(r);
        }
    }
    ass_free_track(track);

    // 2. Particle deduplication: 80 identical particle glyphs sharing cached bitmaps
    size_t cap = 32768, off = 0;
    char *pbuf = xmalloc(cap);
    off += (size_t) snprintf(pbuf + off, cap - off,
        "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: P,Noto Sans,24,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,"
        "0,0,0,0,100,100,0,0,1,2,0,7,10,10,10,1\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
    for (int i = 0; i < 80; i++) {
        off += (size_t) snprintf(pbuf + off, cap - off,
            "Dialogue: 0,0:00:00.00,0:00:05.00,P,,0,0,0,,{\\pos(%d,%d)\\c&H%06X&}*\n",
            10 + (i % 16) * 36, 10 + (i / 16) * 50, (unsigned) (i * 0x030507 & 0xFFFFFF));
    }
    ASS_Track *pt = parse(pbuf, off);
    free(pbuf);
    ASS_Renderer *pr = new_renderer(library);
    ASS_Image *pimg = ass_render_frame(pr, pt, 1000, NULL);
    const ASS_Atlas *pa = ass_frame_pack_atlas(pr, pimg, 1024, 1, 8);
    verify_atlas_exact(pa, pimg, 1024, 1, "particle dedup");
    CHECK(pa && pa->n_instances >= 80, "particle dedup instance count %d", pa ? pa->n_instances : -1);
    // All 80 particles share the same small glyph bitmaps, so total atlas area stays tiny!
    CHECK(pa && pa->n_pages == 1 && (size_t) pa->width * pa->height < 32768,
          "particle dedup did not compact atlas (%dx%d x %d)",
          pa ? pa->width : 0, pa ? pa->height : 0, pa ? pa->n_pages : 0);
    ass_renderer_done(pr);
    ass_free_track(pt);

    // 3. 100% unique images including wide full-width single-memcpy path (pad == 0)
    unsigned char raw_bmp[64 * 16];
    for (size_t i = 0; i < sizeof(raw_bmp); i++)
        raw_bmp[i] = (unsigned char) ((i * 37 + 13) & 0xFF);
    ASS_Image single = {
        .w = 64, .h = 16, .stride = 64, .bitmap = raw_bmp,
        .color = 0x11223300u, .dst_x = 5, .dst_y = 7, .next = NULL,
    };
    ASS_Renderer *ur = new_renderer(library);
    const ASS_Atlas *ua = ass_frame_pack_atlas(ur, &single, 256, 0, 4);
    verify_atlas_exact(ua, &single, 256, 0, "unique fast memcpy");
    ass_renderer_done(ur);
}

static void test_unsorted_and_watermark_event_blocks(void)
{
    const char *header =
        "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: S,Noto Sans,18,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,1,0,7,10,10,10,1\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";

    // Build 3 adversarial 1200-event tracks:
    //   mode 0: reversed Start order
    //   mode 1: interleaved forward + backward streams
    //   mode 2: sorted + scattered full-timeline watermarks + duplicate ReadOrder
    const int N = 1200;
    int *all_eids = xmalloc((size_t) N * sizeof(int));
    for (int i = 0; i < N; i++)
        all_eids[i] = i;

    for (int mode = 0; mode < 3; mode++) {
        ASS_Track *t = parse(header, strlen(header));
        for (int i = 0; i < N; i++) {
            int eid = ass_alloc_event(t);
            ASS_Event *ev = &t->events[eid];
            ev->Style = 1;
            ev->Layer = i % 3;
            // Mode 2 tests duplicate ReadOrder tie-breaking too!
            ev->ReadOrder = (mode == 2) ? (i / 4) : i;
            if (mode == 0) {
                ev->Start = (long long) (N - 1 - i) * 50;
                ev->Duration = 120;
            } else if (mode == 1) {
                ev->Start = (i & 1) ? (long long) (N - 1 - i) * 50 : (long long) i * 50;
                ev->Duration = 140;
            } else {
                if (i == 0 || i == 300 || i == 700 || i == 1100) {
                    ev->Start = 0;
                    ev->Duration = (long long) N * 60;
                } else {
                    ev->Start = (long long) i * 50;
                    ev->Duration = 120;
                }
            }
            char txt[96];
            snprintf(txt, sizeof(txt), "{\\pos(%d,%d)}E%d",
                     10 + (i % 10) * 55, 10 + ((i / 10) % 10) * 30, i);
            ev->Text = strdup(txt);
            ev->Name = strdup("");
            ev->Effect = strdup("");
        }

        ASS_Renderer *r_fast = new_renderer(library);
        ASS_Renderer *r_ref = new_renderer(library);
        const long long sample_times[] = { 0, 250, 15000, 29990, 30000, 45000, 59900, 65000 };
        for (size_t ti = 0; ti < sizeof(sample_times) / sizeof(sample_times[0]); ti++) {
            long long now = sample_times[ti];
            ASS_Image *ia = ass_render_frame(r_fast, t, now, NULL);
            ASS_Image *ib = ass_render_events(r_ref, t, all_eids, N, now, 0, NULL);
            CHECK(same_images(ia, ib),
                  "event_blocks mode %d mismatch at t=%lld", mode, now);
        }

        // Test streaming out-of-order append + ass_track_events_modified
        for (int extra = 0; extra < 16; extra++) {
            int eid = ass_alloc_event(t);
            ASS_Event *ev = &t->events[eid];
            ev->Style = 1;
            ev->Start = 14950 + extra * 10;
            ev->Duration = 200;
            ev->ReadOrder = eid;
            ev->Text = strdup("{\\pos(20,300)}Tail");
            ev->Name = strdup("");
            ev->Effect = strdup("");
        }
        int *all_plus = xmalloc((size_t) t->n_events * sizeof(int));
        for (int i = 0; i < t->n_events; i++)
            all_plus[i] = i;
        ASS_Image *ia2 = ass_render_frame(r_fast, t, 15000, NULL);
        ASS_Image *ib2 = ass_render_events(r_ref, t, all_plus, t->n_events, 15000, 0, NULL);
        CHECK(same_images(ia2, ib2), "event_blocks mode %d tail append mismatch", mode);
        free(all_plus);

        // Test prune_events on sorted/outlier track
        ass_configure_prune(t, 0);
        ass_render_frame(r_fast, t, 30000, NULL);
        ass_prune_events(t, 30000);
        int *after_eids = xmalloc((size_t) (t->n_events + 1) * sizeof(int));
        for (int i = 0; i < t->n_events; i++)
            after_eids[i] = i;
        ASS_Image *ia3 = ass_render_frame(r_fast, t, 45000, NULL);
        ASS_Image *ib3 = ass_render_events(r_ref, t, after_eids, t->n_events, 45000, 0, NULL);
        CHECK(same_images(ia3, ib3), "event_blocks mode %d post-prune mismatch", mode);
        free(after_eids);

        ass_renderer_done(r_fast);
        ass_renderer_done(r_ref);
        ass_free_track(t);
    }
    free(all_eids);
}

static void test_mt_evcache_and_parallel_raster_iclip(void)
{
    // 1. MT event_cache starvation regression: event 0 animates every frame while
    //    events 1..24 stay static. Also test >64 color runs (200 runs -> RUN_BATCH_CAPACITY=512),
    //    parallel bitmap rasterization, and parallel \iclip!
    size_t cap = 65536, off = 0;
    char *sbuf = xmalloc(cap);
    off += (size_t) snprintf(sbuf + off, cap - off,
        "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: S,Noto Sans,24,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,1,7,10,10,10,1\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:05.00,S,,0,0,0,,{\\pos(10,10)\\t(0,5000,\\fscx175\\fscy175)\\blur2}Anim0\n");

    for (int i = 1; i <= 24; i++) {
        off += (size_t) snprintf(sbuf + off, cap - off,
            "Dialogue: 0,0:00:00.00,0:00:05.00,S,,0,0,0,,{\\pos(%d,%d)\\blur1}StaticLine%02d\n",
            20 + (i % 4) * 140, 40 + (i / 4) * 35, i);
    }

    // Event with 140 color runs (>64 old RUN_BATCH_CAPACITY)
    off += (size_t) snprintf(sbuf + off, cap - off,
        "Dialogue: 1,0:00:00.00,0:00:05.00,S,,0,0,0,,{\\pos(10,270)}");
    for (int i = 0; i < 140; i++)
        off += (size_t) snprintf(sbuf + off, cap - off,
            "{\\c&H%02X%02X%02X&}%c", (i * 17) & 0xFF, (i * 31) & 0xFF, (i * 53) & 0xFF, 'A' + (i % 26));
    off += (size_t) snprintf(sbuf + off, cap - off, "\n");

    // Multiple \iclip events to exercise parallel imul_bitmaps
    for (int i = 0; i < 8; i++) {
        off += (size_t) snprintf(sbuf + off, cap - off,
            "Dialogue: 2,0:00:00.00,0:00:05.00,S,,0,0,0,,"
            "{\\pos(%d,%d)\\iclip(m 0 0 l 640 0 640 %d 0 %d)\\blur2}InverseClipped %d\n",
            30 + i * 20, 290 + (i % 3) * 20, 300 + i * 5, 310 + i * 5, i);
    }

    ASS_Track *ta = parse(sbuf, off);
    ASS_Track *tb = parse(sbuf, off);
    free(sbuf);

    ASS_Renderer *serial = new_renderer(library);
    ASS_Renderer *parallel = new_renderer(library);
    DispatchProbe probe = {0};
    ass_set_frame_dispatch(parallel, reverse_dispatch, &probe);

    const long long times[] = { 0, 200, 400, 600, 800, 1000 };
    unsigned first_frame_calls = 0;
    for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
        probe.calls = 0;
        int ca = 0, cb = 0;
        ASS_Image *ia = ass_render_frame(serial, ta, times[i], &ca);
        ASS_Image *ib = ass_render_frame(parallel, tb, times[i], &cb);
        CHECK(ca == cb && same_images(ia, ib),
              "mt evcache/raster/iclip parity at t=%lld", times[i]);
        if (i == 0)
            first_frame_calls = probe.calls;
    }
    CHECK(first_frame_calls > 0, "expected parallel dispatch calls on cold frame");
    // Also verify clean fallback when dispatcher fails mid-batch
    probe.fail = 1;
    for (size_t i = 0; i < 3; i++) {
        ASS_Image *ia = ass_render_frame(serial, ta, 1200 + (long long) i * 100, NULL);
        ASS_Image *ib = ass_render_frame(parallel, tb, 1200 + (long long) i * 100, NULL);
        CHECK(same_images(ia, ib), "mt raster/iclip fail fallback at %zu", i);
    }

    ass_renderer_done(parallel);
    ass_renderer_done(serial);
    ass_free_track(ta);
    ass_free_track(tb);
}


static size_t count_visible_pixels(const ASS_Image *img, int w, int h)
{
    size_t count = 0;
    for (; img; img = img->next) {
        if (!img->bitmap || img->w <= 0 || img->h <= 0 || (img->color & 0xFF) == 0xFF)
            continue;
        for (int y = 0; y < img->h; y++) {
            int dy = img->dst_y + y;
            if (dy < 0 || dy >= h)
                continue;
            const unsigned char *row = img->bitmap + (ptrdiff_t) y * img->stride;
            for (int x = 0; x < img->w; x++) {
                int dx = img->dst_x + x;
                if (dx >= 0 && dx < w && row[x] > 0)
                    count++;
            }
        }
    }
    return count;
}

static char *make_large_drawing(int n_curves, int x0, int y0, int span_x, int span_y)
{
    size_t cap = (size_t) n_curves * 48 + 256;
    char *buf = xmalloc(cap);
    size_t len = (size_t) snprintf(buf, cap, "m %d %d b", x0, y0);
    for (int i = 0; i < n_curves; i++) {
        int a = (i * 17) % span_x;
        int b = (i * 31) % span_y;
        int c = ((i + 1) * 19) % span_x;
        int d = ((i + 1) * 29) % span_y;
        int e = ((i + 2) * 23) % span_x;
        int f = ((i + 2) * 37) % span_y;
        len += (size_t) snprintf(buf + len, cap - len,
                                 " %d.%d %d.%d %d.%d %d.%d %d %d",
                                 x0 + a, i % 10, y0 + b, (i * 3) % 10,
                                 x0 + c, (i * 7) % 10, y0 + d, (i * 9) % 10,
                                 x0 + e, y0 + f);
    }
    return buf;
}

static void test_culling_drawing_and_tags_cache(void)
{
    const char *hdr =
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
        "ScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Noto Sans,40,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,0,7,0,0,0,1\n"
        "Style: Draw,Noto Sans,40,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,0,0,7,0,0,0,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";

    ASS_Renderer *ren = new_renderer(library);

    // 1. 3D perspective crossing near plane: \frx45\fry30\t(\frz360) must render
    //    all 30 frames with 0 OOM drops and visible pixels.
    {
        char *draw = make_large_drawing(400, 0, 0, 500, 300);
        size_t sz = strlen(hdr) + strlen(draw) + 512;
        char *sc = xmalloc(sz);
        snprintf(sc, sz,
                 "%sDialogue: 0,0:00:00.00,0:00:10.00,Draw,,0,0,0,,"
                 "{\\an5\\pos(320,180)\\frx45\\fry30\\t(0,2000,\\frz360)\\p1}%s\n",
                 hdr, draw);
        ASS_Track *tr = parse(sc, strlen(sc));
        int rendered_frames = 0;
        for (int f = 0; f < 30; f++) {
            ASS_Image *img = ass_render_frame(ren, tr, (long long) f * 66, NULL);
            if (count_visible_pixels(img, FRAME_W, FRAME_H) > 0)
                rendered_frames++;
        }
        CHECK(rendered_frames == 30,
              "3D perspective OOM regression: only %d/30 frames rendered", rendered_frames);
        ass_free_track(tr);
        free(sc);
        free(draw);
    }

    // 2. Off-screen culling + conservative padding for blur, shadow, \be, and
    //    rectangular \clip (including PlayRes != frame_size).
    {
        // Completely off-screen \p1 -> 0 visible pixels
        char sc[4096];
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,"
                 "{\\an7\\pos(-2000,-1500)\\p1}m 0 0 l 200 0 200 200 0 200\n",
                 hdr);
        ASS_Track *tr = parse(sc, strlen(sc));
        CHECK(count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H) == 0,
              "completely off-screen drawing must have 0 visible pixels");
        ass_free_track(tr);

        // Off-screen glyph whose Gaussian blur halo enters left screen edge
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,"
                 "{\\an7\\pos(-25,100)\\blur15\\p1}m 0 0 l 20 0 20 80 0 80\n",
                 hdr);
        tr = parse(sc, strlen(sc));
        CHECK(count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H) > 0,
              "off-screen blurred glyph halo entering screen must NOT be culled");
        ass_free_track(tr);

        // Off-screen glyph whose positive shadow enters left screen edge
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,"
                 "{\\an7\\pos(-25,100)\\xshad30\\yshad0\\p1}m 0 0 l 20 0 20 80 0 80\n",
                 hdr);
        tr = parse(sc, strlen(sc));
        CHECK(count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H) > 0,
              "off-screen shadowed glyph (+xshad) entering screen must NOT be culled");
        ass_free_track(tr);

        // Off-screen glyph whose negative shadow enters right screen edge
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,"
                 "{\\an7\\pos(645,100)\\xshad-30\\yshad0\\p1}m 0 0 l 20 0 20 80 0 80\n",
                 hdr);
        tr = parse(sc, strlen(sc));
        CHECK(count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H) > 0,
              "off-screen shadowed glyph (-xshad) entering screen must NOT be culled");
        ass_free_track(tr);

        // Off-screen glyph with \be5 halo barely entering top edge
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,"
                 "{\\an7\\pos(200,-22)\\be5\\p1}m 0 0 l 60 0 60 20 0 20\n",
                 hdr);
        tr = parse(sc, strlen(sc));
        CHECK(count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H) > 0,
              "off-screen \\be5 glyph halo entering screen must NOT be culled");
        ass_free_track(tr);

        // Rectangular \clip with PlayRes != frame_size (1920x1080 -> 640x360):
        // verifies clip rect is NOT double-scaled when culling.
        const char *sc_res =
            "[Script Info]\nScriptType: v4.00+\nPlayResX: 1920\nPlayResY: 1080\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: Draw,Noto Sans,40,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,0,0,7,0,0,0,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,"
            "{\\an7\\pos(1200,600)\\clip(1100,500,1600,900)\\p1}m 0 0 l 200 0 200 200 0 200\n";
        tr = parse(sc_res, strlen(sc_res));
        CHECK(count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H) > 0,
              "PlayRes != frame_size rect \\clip must NOT double-scale and cull visible glyph");
        ass_free_track(tr);
    }

    // 3. Zoomed \p1 (viewport-clipped rasterization):
    //    (a) Giant square strictly enclosing entire viewport -> every screen pixel filled
    //    (b) Separate contour strictly in top-left (x < 0, y <= 0 touching y = 0)
    //        next to an on-screen shape -> winding must NOT be corrupted!
    {
        char sc[4096];
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,"
                 "{\\an7\\pos(-500,-500)\\p1}m 0 0 l 2000 0 2000 2000 0 2000\n",
                 hdr);
        ASS_Track *tr = parse(sc, strlen(sc));
        size_t vis = count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H);
        CHECK(vis == (size_t) FRAME_W * FRAME_H,
              "giant enclosing polygon must fill all %d pixels, got %zu",
              FRAME_W * FRAME_H, vis);
        ass_free_track(tr);

        // Top-left triangle touching y == clip_y0 plus small on-screen square
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,"
                 "{\\an7\\pos(0,0)\\p1}"
                 "m -1200 -800 l -900 -800 -1050 -1000 "
                 "m -600 -64 l -200 -64 -400 -200 "
                 "m 200 100 l 300 100 300 200 200 200 "
                 "m 1500 1200 l 1600 1200 1600 1300 1500 1300\n",
                 hdr);
        tr = parse(sc, strlen(sc));
        vis = count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H);
        // Only the 100x100 square at (200,100)..(300,200) is on screen
        CHECK(vis >= 9800 && vis <= 10400,
              "clipped winding must not leak from off-screen contour (vis=%zu)", vis);
        ass_free_track(tr);
    }

    // 4. Rotoscoped \clip + disjoint \clip/\iclip + FrameBatch dispatch parity
    {
        char sc[4096];
        // Disjoint \clip -> 0 pixels
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
                 "{\\an7\\pos(300,200)\\clip(m 0 0 l 40 0 40 40 0 40)}Disjoint Clip\n",
                 hdr);
        ASS_Track *tr = parse(sc, strlen(sc));
        CHECK(count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H) == 0,
              "disjoint vector \\clip must produce 0 pixels");
        ass_free_track(tr);

        // Disjoint \iclip -> identical to unclipped
        snprintf(sc, sizeof(sc),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
                 "{\\an7\\pos(300,200)\\iclip(m 0 0 l 40 0 40 40 0 40)}Disjoint Iclip\n",
                 hdr);
        char sc_ref[4096];
        snprintf(sc_ref, sizeof(sc_ref),
                 "%sDialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
                 "{\\an7\\pos(300,200)}Disjoint Iclip\n",
                 hdr);
        ASS_Track *tr_ic = parse(sc, strlen(sc));
        ASS_Track *tr_ref = parse(sc_ref, strlen(sc_ref));
        ASS_Renderer *ren2 = new_renderer(library);
        CHECK(same_images(ass_render_frame(ren, tr_ic, 500, NULL),
                          ass_render_frame(ren2, tr_ref, 500, NULL)),
              "disjoint vector \\iclip must match unclipped subtitle bit-for-bit");
        ass_renderer_done(ren2);
        ass_free_track(tr_ic);
        ass_free_track(tr_ref);

        // Windowed large \clip under FrameBatch dispatch vs serial must be bit-identical
        char *clip = make_large_drawing(300, 0, 0, 620, 340);
        size_t sz = strlen(hdr) + strlen(clip) * 2 + 1024;
        char *sc_b = xmalloc(sz);
        snprintf(sc_b, sz,
                 "%s"
                 "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
                 "{\\an2\\pos(320,330)\\blur2\\shad3\\clip(%s)}Batched Clip 1\n"
                 "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
                 "{\\an2\\pos(320,260)\\blur2\\shad3\\iclip(%s)}Batched Iclip 2\n",
                 hdr, clip, clip);
        ASS_Track *ta = parse(sc_b, strlen(sc_b));
        ASS_Track *tb = parse(sc_b, strlen(sc_b));
        ASS_Renderer *ra = new_renderer(library);
        ASS_Renderer *rb = new_renderer(library);
        DispatchProbe probe = {0};
        ass_set_frame_dispatch(rb, reverse_dispatch, &probe);
        CHECK(same_images(ass_render_frame(ra, ta, 500, NULL),
                          ass_render_frame(rb, tb, 500, NULL)),
              "windowed vector \\clip/\\iclip under FrameBatch must match serial");
        ass_renderer_done(ra);
        ass_renderer_done(rb);
        ass_free_track(ta);
        ass_free_track(tb);
        free(sc_b);
        free(clip);
    }

    // 5. ass_drawing_parse command coverage & VSFilter edge cases
    {
        const struct {
            const char *name;
            const char *drawing;
            int expect_nonzero;
        } cases[] = {
            { "basic_m_l", "m 10 10 l 110 10 110 110 10 110", 1 },
            { "cubic_b_frac", "m 20.5 20.25 b 60.125 10.75 90.3333 40.6667 120.5 20.5 l 120 120 20 120", 1 },
            { "bspline_s_p_c", "m 40 40 s 120 20 180 80 140 160 p 80 180 20 120 c", 1 },
            { "move_nc_n_after_m", "m 10 10 n 50 50 l 150 50 150 150 50 150", 1 },
            { "n_before_m_rejected", "n 50 50 m 10 10 l 110 10 110 110 10 110", 0 },
            { "invalid_m_then_n_root", "m z n 50 50 l 150 50 150 150 50 150", 1 },
            { "sci_notation_neg_plus", "m +1e1 1.0E+1 l 1.1e2 10 110 1.1e2 10 110", 1 },
            { "partial_b_trailing_garbage", "m 10 10 l 90 10 90 90 10 90 b 1 2 3 4 ???", 1 },
            { "p_lt3_ignored_ge3_used", "p 10 10 m 20 20 l 100 20 100 100 p 20 100 10 60", 1 },
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char sc[2048];
            snprintf(sc, sizeof(sc),
                     "%sDialogue: 0,0:00:00.00,0:00:05.00,Draw,,0,0,0,,{\\an7\\pos(10,10)\\p1}%s\n",
                     hdr, cases[i].drawing);
            ASS_Track *tr = parse(sc, strlen(sc));
            size_t vis = count_visible_pixels(ass_render_frame(ren, tr, 500, NULL), FRAME_W, FRAME_H);
            if (cases[i].expect_nonzero)
                CHECK(vis > 0, "drawing case %s expected visible pixels, got 0", cases[i].name);
            else
                CHECK(vis == 0, "drawing case %s expected 0 pixels, got %zu", cases[i].name, vis);
            ass_free_track(tr);
        }
    }

    // 6. >74 KB shared \clip in tags_cache + cached clip_outline across resize
    //    (verifies 0 leaks/UAF under ASan when ass_reconfigure empties outline_cache).
    {
        char *big_clip = make_large_drawing(2600, 10, 10, 600, 320);
        CHECK(strlen(big_clip) > 74000, "expected >74 KB clip drawing, got %zu", strlen(big_clip));
        size_t one = strlen(big_clip) + 256;
        size_t sz = strlen(hdr) + one * 6;
        char *sc = xmalloc(sz);
        size_t off = (size_t) snprintf(sc, sz, "%s", hdr);
        for (int i = 0; i < 5; i++) {
            off += (size_t) snprintf(sc + off, sz - off,
                "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
                "{\\an7\\pos(%d,%d)\\t(0,2000,\\1c&H00FF00&)\\clip(%s)}Shared %d\n",
                20 + i * 90, 40 + i * 50, big_clip, i);
        }
        ASS_Track *tr = parse(sc, off);
        ASS_Renderer *rc = new_renderer(library);
        for (int f = 0; f < 5; f++) {
            ASS_Image *img = ass_render_frame(rc, tr, (long long) f * 200, NULL);
            CHECK(count_visible_pixels(img, FRAME_W, FRAME_H) > 0,
                  "74KB shared \\clip frame %d produced 0 pixels", f);
        }
        // Trigger ass_reconfigure() -> ass_cache_empty(outline_cache) while tags_cache holds refs
        ass_set_frame_size(rc, 320, 180);
        CHECK(count_visible_pixels(ass_render_frame(rc, tr, 600, NULL), 320, 180) > 0,
              "74KB shared \\clip after resize produced 0 pixels");
        ass_renderer_done(rc);
        ass_free_track(tr);
        free(sc);
        free(big_clip);
    }

    ass_renderer_done(ren);
}


static void check_pair_times(const char *label, const char *script,
                             const long long *times, size_t n_times)
{
    ASS_Track *ta = ass_read_memory(library, (char *) script, strlen(script), NULL);
    ASS_Track *tb = ass_read_memory(library, (char *) script, strlen(script), NULL);
    ASS_Renderer *ra = new_renderer(library);
    ASS_Renderer *rb = new_renderer(library);
    CHECK(ta && tb && ra && rb, "%s setup", label);
    // Disable event cache on rb (< 1 MiB composite cap) as uncached reference
    ass_set_cache_limits(rb, 100, 1);

    for (size_t i = 0; i < n_times; i++) {
        ASS_Image *ia = ass_render_frame(ra, ta, times[i], NULL);
        ASS_Image *ib = ass_render_frame(rb, tb, times[i], NULL);
        CHECK(same_images(ia, ib), "%s parity at step %zu (t=%lld)", label, i, times[i]);
    }

    ass_free_track(ta);
    ass_renderer_done(ra);
    ass_renderer_done(rb);
    ass_free_track(tb);
}

static void test_pr_l3_invariants(void)
{
    // 1. EVENT_CACHE_COLOR_T: \t color/alpha edge cases, boundary alpha 0/255,
    //    Outline=0 Shadow=2 alpha 0xFF->0x00, BorderStyle=3, per-syllable merge/split,
    //    static override after \t, reversed \t, \t+\fad, non-color downgrade
    {
        const char *script =
            "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Noto Sans,24,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n"
            "Style: NoBordShad,Noto Sans,24,&HFFFFFFFF,&H0000FFFF,&H00000000,&H40000000,"
            "0,0,0,0,100,100,0,0,1,0,3,2,10,10,10,1\n"
            "Style: BoxStyle,Noto Sans,24,&H00FFFFFF,&H0000FFFF,&H00222222,&H80000000,"
            "0,0,0,0,100,100,0,0,3,2,2,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\pos(320,40)\\t(500,2500,\\1c&H0044FF&\\3c&HFF2200&\\4c&H118822&)}Color transition\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\pos(320,80)\\1a&H00&\\t(500,2500,\\1a&HFF&\\3a&H80&\\4a&HC0&)}Alpha crosses 0 and 255\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,NoBordShad,,0,0,0,,{\\pos(320,120)\\t(500,2500,\\1a&H00&)}NoBordShad appears\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,BoxStyle,,0,0,0,,{\\pos(320,160)\\t(500,2500,\\1c&H00FF00&\\alpha&H80&)}Box border style 3\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\pos(320,200)\\1c&HFFFFFF&}Pre {\\t(800,1600,\\1c&H00AAFF&)}Mid {\\t(1600,2400,\\1c&HFF00AA&)}Post {\\1c&HFFFFFF&}StaticAfter\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\pos(320,240)\\t(1500,500,\\1c&H0000FF&)}Reversed t1>t2\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\pos(320,280)\\fad(600,600)\\t(400,2000,\\1c&H00FF88&)}ColorT plus Fade\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\pos(320,320)\\t(0,2000,\\1c&H00FF00&\\fscx120)}NonColor downgrade\n";

        const long long times[] = {
            0, 200, 500, 516, 800, 900, 1200, 1500, 1600, 1800, 2400, 2500, 3000, 4500,
            // seek backwards across merge/split and alpha boundaries
            1500, 800, 500, 0, 2500
        };
        check_pair_times("color_t", script, times, sizeof(times) / sizeof(times[0]));
    }

    // 2. EVENT_CACHE_KARAOKE: \k, \kf, \K, \ko, \kt, Arabic, CJK, rotated 90-270 RTL fill,
    //    \kf+\fad, and 30+ syllables
    {
        char kbuf[8192];
        size_t pos = (size_t) snprintf(kbuf, sizeof(kbuf),
            "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Noto Sans,22,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n"
            "Style: Arabic,Forktest Arabic,24,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n"
            "Style: CJK,Noto Sans CJK KR,22,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:06.00,Default,,0,0,0,,{\\pos(320,40)}{\\kf40}Ka{\\kf40}ra{\\kf40}o{\\kf40}ke {\\K40}Fill\n"
            "Dialogue: 0,0:00:00.00,0:00:06.00,Default,,0,0,0,,{\\pos(320,80)}{\\k30}Hard {\\ko40}Out{\\kt150}{\\k30}Jump\n"
            "Dialogue: 0,0:00:00.00,0:00:06.00,Default,,0,0,0,,{\\pos(320,130)\\frz180}{\\kf50}Rot{\\kf50}RTL{\\kf50}Fill\n"
            "Dialogue: 0,0:00:00.00,0:00:06.00,Default,,0,0,0,,{\\pos(320,180)\\fad(300,300)}{\\kf40}Fade{\\kf40}Plus{\\kf40}Kara\n"
            "Dialogue: 0,0:00:00.00,0:00:06.00,Arabic,,0,0,0,,{\\pos(320,230)}{\\kf40}\xd9\x85\xd8\xb1{\\kf40}\xd8\xad\xd8\xa8{\\kf40}\xd8\xa7\n"
            "Dialogue: 0,0:00:00.00,0:00:06.00,CJK,,0,0,0,,{\\pos(320,280)}{\\kf40}\xed\x95\x9c{\\kf40}\xea\xb8\x80{\\kf40}\xed\x85\x8c\n"
            "Dialogue: 0,0:00:00.00,0:00:06.00,Default,,0,0,0,,{\\pos(320,330)}");
        for (int s = 0; s < 32; s++) {
            pos += (size_t) snprintf(kbuf + pos, sizeof(kbuf) - pos, "{\\kf12}%c", 'A' + (s % 26));
        }
        pos += (size_t) snprintf(kbuf + pos, sizeof(kbuf) - pos, "\n");
        const long long times[] = {
            0, 100, 200, 350, 500, 700, 900, 1200, 1600, 2200, 3500, 5800,
            // seek backwards to test RTL unswap and earlier syllables
            700, 200, 0
        };
        check_pair_times("karaoke", kbuf, times, sizeof(times) / sizeof(times[0]));
    }

    // 3. EVENT_CACHE_TRANSLATE: integer & subpixel \move, diagonal \move, rotated \move,
    //    \move+\org+\frz exclusion, \move+\fad, \move+\clip, vector clip & BorderStyle=4 exclusions,
    //    Banner RL/LR, Scroll up/down
    {
        const char *script =
            "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Noto Sans,20,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n"
            "Style: BS4,Noto Sans,20,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,4,2,2,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\move(500,40,100,40,0,4000)}Smooth 1D horizontal move\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\move(100,60,500,300,0,4000)}Diagonal subpixel move\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\frz12\\move(520,100,120,100,0,4000)}Rotated move no org\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\org(320,180)\\frz25\\move(520,140,120,140,0,4000)}Rotated move with org\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\fad(400,400)\\clip(150,0,500,360)\\move(550,180,50,180,0,4000)}Move plus fade plus clip\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\\clip(m 150 150 l 450 150 450 250 150 250)\\move(550,220,50,220,0,4000)}Move vector clip\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,BS4,,0,0,0,,{\\move(550,260,50,260,0,4000)}Move border style 4\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,30,Banner;12;0;0,Banner scrolling right to left\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,70,Banner;12;1;0,Banner scrolling left to right\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,Scroll up;20;340;15,Scroll up credits line\n"
            "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,Scroll down;20;340;15,Scroll down credits line\n";

        // 24 frames (16ms steps) exercises > 8 subpixel phases + phase repeats!
        long long times[26];
        for (int i = 0; i < 24; i++)
            times[i] = 100 + i * 16;
        times[24] = 4500; // clamped end of \move
        times[25] = 100;  // seek back
        check_pair_times("translate", script, times, 26);
    }

    // 4. check_cache_limits past composite cache cap (stale-first prune + clear)
    {
        size_t cap = 65536;
        char *buf = xmalloc(cap);
        size_t pos = (size_t) snprintf(buf, cap,
            "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Noto Sans,36,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
        for (int i = 0; i < 120; i++) {
            int t0 = (i / 4) * 200;
            int t1 = t0 + 200;
            pos += (size_t) snprintf(buf + pos, cap - pos,
                "Dialogue: 0,0:00:%02d.%02d,0:00:%02d.%02d,Default,,0,0,0,,{\\pos(320,%d)}Cache pressure event line #%d filling composites\n",
                t0 / 1000, (t0 % 1000) / 10, t1 / 1000, (t1 % 1000) / 10,
                50 + (i % 4) * 80, i);
        }
        pos += (size_t) snprintf(buf + pos, cap - pos,
            "Dialogue: 0,0:00:00.00,0:00:10.00,Default,,0,0,0,,{\\pos(320,180)}Long lived static event\n"
            "Dialogue: 0,0:00:00.00,0:00:10.00,Default,,0,0,0,,{\\move(600,260,40,260,0,10000)}Long lived moving event\n");

        ASS_Track *ta = ass_read_memory(library, buf, pos, NULL);
        ASS_Track *tb = ass_read_memory(library, buf, pos, NULL);
        ASS_Renderer *ra = new_renderer(library);
        ASS_Renderer *rb = new_renderer(library);
        // ra: 4 MiB bitmap cap -> 2 MiB composite cap (triggers stale prune & clear!)
        ass_set_cache_limits(ra, 10000, 4);
        ass_set_cache_limits(rb, 100, 1);
        for (long long t = 50; t <= 7000; t += 200) {
            CHECK(same_images(ass_render_frame(ra, ta, t, NULL),
                              ass_render_frame(rb, tb, t, NULL)),
                  "cache limits prune parity at t=%lld", t);
        }
        ass_free_track(ta);
        ass_renderer_done(ra);
        ass_renderer_done(rb);
        ass_free_track(tb);
        free(buf);
    }

    // 5. 2,000 colliding events (steady + top/bottom + negative Y coordinates)
    {
        size_t cap = 200000;
        char *buf = xmalloc(cap);
        size_t pos = (size_t) snprintf(buf, cap,
            "[Script Info]\nPlayResX: 640\nPlayResY: 360\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Noto Sans,12,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,1,0,2,5,5,5,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
        for (int i = 0; i < 2000; i++) {
            int an = (i % 5 == 0) ? 8 : 2;
            pos += (size_t) snprintf(buf + pos, cap - pos,
                "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an%d}Line %d\n",
                an, i);
        }
        const long long times[] = { 100, 200, 300 };
        check_pair_times("collisions_2000", buf, times, 3);
        free(buf);
    }

    // 6. Mixed-script / multi-font uncached shaping + @font vertical + bidi
    {
        const char *script =
            "[Script Info]\nPlayResX: 640\nPlayResY: 360\n"
            "[V4+ Styles]\n"
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
            "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
            "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
            "MarginL, MarginR, MarginV, Encoding\n"
            "Style: Default,Noto Sans,22,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,1,1,2,10,10,10,1\n"
            "Style: Vert,@Noto Sans CJK KR,22,&H00FFFFFF,&H0000FFFF,&H00000000,&H80000000,"
            "0,0,0,0,100,100,0,0,1,1,1,2,10,10,10,1\n"
            "[Events]\n"
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
            "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\pos(320,60)\\t(0,2000,\\fscx108)}"
            "{\\fnNoto Sans}Abc (123) {\\fnNoto Sans CJK KR}\xed\x95\x9c\xea\xb8\x80 "
            "{\\fnForktest Arabic}\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7 456 "
            "{\\fnNoto Sans Devanagari}\xe0\xa4\xa8\xe0\xa4\xae\xe0\xa4\xb8\xe0\xa5\x8d\xe0\xa4\xa4\xe0\xa5\x87 "
            "{\\fnNoto Sans Thai}\xe0\xb8\xaa\xe0\xb8\xa7\xe0\xb8\xb1\xe0\xb8\xaa\xe0\xb8\x94\xe0\xb8\xb5\n"
            "Dialogue: 0,0:00:00.00,0:00:02.00,Vert,,0,0,0,,{\\pos(320,160)\\frz-90\\t(0,2000,\\fscx105)}"
            "A\xed\x95\x9c\xea\xb8\x80" "B\n"
            "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\pos(320,260)\\t(0,2000,\\fscx105)}"
            "12345 (678) [90] pure-LTR digits & punctuation\n";

        const long long times[] = { 100, 500, 1000, 1500 };
        check_pair_times("mixed_shaper", script, times, 4);
    }
}


static void composite_to_rgba(const ASS_Image *img, uint8_t *rgba, int w, int h)
{
    memset(rgba, 0, (size_t) w * h * 4);
    for (; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap)
            continue;
        unsigned r = (img->color >> 24) & 0xFF;
        unsigned g = (img->color >> 16) & 0xFF;
        unsigned b = (img->color >>  8) & 0xFF;
        unsigned a = 255 - (img->color & 0xFF);
        if (!a)
            continue;
        for (int y = 0; y < img->h; y++) {
            int dy = img->dst_y + y;
            if (dy < 0 || dy >= h)
                continue;
            const uint8_t *src = img->bitmap + (ptrdiff_t) y * img->stride;
            uint8_t *dst = rgba + ((size_t) dy * w + img->dst_x) * 4;
            for (int x = 0; x < img->w; x++) {
                int dx = img->dst_x + x;
                if (dx < 0 || dx >= w)
                    continue;
                unsigned k = (src[x] * a + 127) / 255;
                if (!k)
                    continue;
                uint8_t *p = dst + x * 4;
                unsigned inv = 255 - k;
                p[0] = (uint8_t) ((r * k + p[0] * inv + 127) / 255);
                p[1] = (uint8_t) ((g * k + p[1] * inv + 127) / 255);
                p[2] = (uint8_t) ((b * k + p[2] * inv + 127) / 255);
                p[3] = (uint8_t) (k + (p[3] * inv + 127) / 255);
            }
        }
    }
}

static void test_blur_clip_and_shadow_invariants(void)
{
    // 1. Static & \fad \clip / \iclip / BorderStyle=4: event_cache hits,
    //    detect_change == 0 on static frames, 0-diff parity vs uncached renderer.
    const char *clip_bs4_script =
        "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Noto Sans,28,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n"
        "Style: BS4,Noto Sans,28,&H00FFFFFF,&H000000FF,&H00000000,&H60000080,"
        "0,0,0,0,100,100,0,0,4,2,6,8,10,10,10,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
        "{\\an7\\pos(40,40)\\clip(m 30 30 l 220 35 210 90 35 85)}Static vclip\n"
        "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,"
        "{\\an7\\pos(40,120)\\iclip(m 80 110 l 140 110 140 170 80 170)}Static viclip\n"
        "Dialogue: 0,0:00:00.00,0:00:05.00,BS4,,0,0,0,,"
        "{\\an7\\pos(40,200)}Static BorderStyle4\n"
        "Dialogue: 0,0:00:06.00,0:00:10.00,Default,,0,0,0,,"
        "{\\an7\\pos(40,40)\\fad(1000,1000)\\clip(m 30 30 l 220 35 210 90 35 85)}Fade vclip\n"
        "Dialogue: 0,0:00:06.00,0:00:10.00,Default,,0,0,0,,"
        "{\\an7\\pos(40,120)\\fad(1000,1000)\\iclip(m 80 110 l 140 110 140 170 80 170)}Fade viclip\n"
        "Dialogue: 0,0:00:06.00,0:00:10.00,BS4,,0,0,0,,"
        "{\\an7\\pos(40,200)\\fad(1000,1000)}Fade BS4\n";

    ASS_Track *ta = parse(clip_bs4_script, strlen(clip_bs4_script));
    ASS_Track *tb = parse(clip_bs4_script, strlen(clip_bs4_script));
    ASS_Renderer *ra = new_renderer(library);
    ASS_Renderer *rb = new_renderer(library);
    ass_set_cache_limits(rb, 100, 1); // uncached ground truth

    int ca = -1, cb = -1;
    ASS_Image *ia = ass_render_frame(ra, ta, 1000, &ca);
    ASS_Image *ib = ass_render_frame(rb, tb, 1000, &cb);
    CHECK(ia != NULL && same_images(ia, ib), "static vclip/viclip/BS4 frame 1 parity");

    // Repeated static frames must report changed == 0 via SharedBitmapBuf event_cache!
    for (int f = 0; f < 5; f++) {
        ia = ass_render_frame(ra, ta, 1000 + f * 33, &ca);
        ib = ass_render_frame(rb, tb, 1000 + f * 33, &cb);
        CHECK(ca == 0, "static vclip/viclip/BS4 frame %d changed=%d (expected 0)", f, ca);
        CHECK(same_images(ia, ib), "static vclip/viclip/BS4 frame %d parity", f);
    }

    // \fad phase: crossing fade==0 and varying alpha
    const long long fad_times[] = { 6000, 6500, 7500, 8500, 9500, 7500 };
    for (size_t i = 0; i < sizeof(fad_times) / sizeof(fad_times[0]); i++) {
        ia = ass_render_frame(ra, ta, fad_times[i], &ca);
        ib = ass_render_frame(rb, tb, fad_times[i], &cb);
        CHECK(same_images(ia, ib), "fad vclip/viclip/BS4 parity at %lld", fad_times[i]);
    }
    ass_renderer_done(ra);
    ass_renderer_done(rb);
    ass_free_track(ta);
    ass_free_track(tb);

    // 2. Giant vector \clip / \iclip (partial, solid, empty, partial-solid) in ST & MT
    const char *giant_clip_script =
        "[Script Info]\nPlayResX: 1920\nPlayResY: 1080\nScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Noto Sans,42,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,2,2,10,10,10,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        // Giant partial diagonal clip cutting across small text (RAST_WINDOW_BITMAP)
        "Dialogue: 0,0:00:00.00,0:00:03.00,Default,,0,0,0,,"
        "{\\an7\\pos(100,100)\\move(100,100,180,100)\\clip(m 0 0 l 1920 0 1920 1080 0 1080 160 120)}Partial giant\n"
        // Giant solid clip fully enclosing text (RAST_WINDOW_SOLID -> clip_mask_state == 2)
        "Dialogue: 0,0:00:00.00,0:00:03.00,Default,,0,0,0,,"
        "{\\an7\\pos(200,200)\\clip(m 0 0 l 1920 0 1920 1080 0 1080)}Solid giant clip\n"
        // Giant solid iclip fully enclosing text (RAST_WINDOW_SOLID -> cleared!)
        "Dialogue: 0,0:00:00.00,0:00:03.00,Default,,0,0,0,,"
        "{\\an7\\pos(200,300)\\iclip(m 0 0 l 1920 0 1920 1080 0 1080)}Solid giant iclip\n"
        // Giant empty clip completely missing text (RAST_WINDOW_EMPTY / disjoint)
        "Dialogue: 0,0:00:00.00,0:00:03.00,Default,,0,0,0,,"
        "{\\an7\\pos(100,400)\\clip(m 1000 0 l 1920 0 1920 1080 1000 1080)}Empty giant clip\n"
        // Giant partial-solid clip covering half of text bbox solidly
        "Dialogue: 0,0:00:00.00,0:00:03.00,Default,,0,0,0,,"
        "{\\an7\\pos(100,500)\\move(100,500,150,500)\\clip(m 180 0 l 1920 0 1920 1080 180 1080)}Half solid clip\n"
        // Giant iclip partially overlapping text
        "Dialogue: 0,0:00:00.00,0:00:03.00,Default,,0,0,0,,"
        "{\\an7\\pos(100,600)\\move(100,600,140,600)\\iclip(m 160 0 l 1920 0 1920 1080 160 1080)}Half solid iclip\n";

    ASS_Track *t_st = parse(giant_clip_script, strlen(giant_clip_script));
    ASS_Track *t_mt = parse(giant_clip_script, strlen(giant_clip_script));
    ASS_Renderer *r_st = new_renderer(library);
    ASS_Renderer *r_mt = new_renderer(library);
    ass_set_frame_size(r_st, 640, 360);
    ass_set_storage_size(r_st, 640, 360);
    ass_set_frame_size(r_mt, 640, 360);
    ass_set_storage_size(r_mt, 640, 360);
    DispatchProbe dp = {0};
    ass_set_frame_dispatch(r_mt, reverse_dispatch, &dp);

    uint8_t *rgba_a = xmalloc(640 * 360 * 4);
    uint8_t *rgba_b = xmalloc(640 * 360 * 4);
    const long long gt[] = { 100, 100, 100, 500, 1200, 2500 };
    for (size_t i = 0; i < sizeof(gt) / sizeof(gt[0]); i++) {
        int cst = -1, cmt = -1;
        ASS_Image *ist = ass_render_frame(r_st, t_st, gt[i], &cst);
        ASS_Image *imt = ass_render_frame(r_mt, t_mt, gt[i], &cmt);
        composite_to_rgba(ist, rgba_a, 640, 360);
        composite_to_rgba(imt, rgba_b, 640, 360);
        CHECK(memcmp(rgba_a, rgba_b, 640 * 360 * 4) == 0,
              "giant clip ST vs MT canvas parity at %lld", gt[i]);
        // Frame 0 in MT defers composites to batch, so event_cache warms on frame 1;
        // by frame 2 (second repeat at t=100) MT must match ST detect_change == 0.
        if (i != 1) {
            CHECK(cst == cmt, "giant clip ST vs MT detect_change (%d vs %d) at %lld",
                  cst, cmt, gt[i]);
        }
    }
    ass_renderer_done(r_st);
    ass_renderer_done(r_mt);
    ass_free_track(t_st);
    ass_free_track(t_mt);

    // 3. BorderStyle=3 rect blur, \p1 solid rect & notched rect blur, tiny \blur0.5,
    //    large \blur30 & \blur80, unshifted & fractional shadows, and \be127 early exit.
    const char *blur_shadow_script =
        "[Script Info]\nPlayResX: 640\nPlayResY: 360\nScaledBorderAndShadow: yes\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
        "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
        "MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Noto Sans,28,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,"
        "0,0,0,0,100,100,0,0,1,2,4,2,10,10,10,1\n"
        "Style: Box3,Noto Sans,28,&H00FFFFFF,&H000000FF,&H40000000,&H80000000,"
        "0,0,0,0,100,100,0,0,3,8,0,2,10,10,10,1\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        // BorderStyle=3 blurred box (rank-1 solid rect path)
        "Dialogue: 0,0:00:00.00,0:00:02.00,Box3,,0,0,0,,{\\an7\\pos(20.5,20.5)\\blur10}Blurred Box3 Plate\n"
        // \p1 solid rect & notched rect (notched MUST reject rank-1!)
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,"
        "{\\an7\\pos(300,20)\\bord0\\shad0\\blur12\\p1}m 0 0 l 120 0 120 80 0 80{\\p0}\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,"
        "{\\an7\\pos(460,20)\\bord0\\shad0\\blur8\\p1}m 0 0 l 100 0 100 60 60 60 60 90 0 90{\\p0}\n"
        // Tiny \blur0.5 on both normal text and 1px-wide glyph
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(20,120)\\blur0.5}Tiny blur i . |\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(220,120)\\bord0\\shad0\\blur0.5\\p1}m 0 0 l 1 0 1 10 0 10{\\p0}\n"
        // Large \blur30 and \blur80
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(20,180)\\blur30}Large blur 30\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(260,180)\\blur80}Huge blur 80\n"
        // Unshifted integer shadow (zero-copy bm_s alias), fractional shadow, transparent fill-in-border/shadow
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(20,250)\\bord2\\xshad4\\yshad4\\blur3}Int shadow\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(180,250)\\bord2\\xshad3.5\\yshad-1.75\\blur3}Frac shadow\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(340,250)\\bord0\\xshad4\\yshad4}NoBord IntShad\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(490,250)\\1a&H80&\\3a&H80&\\4a&H00&\\bord2\\shad4}Alpha fix\n"
        // \be127 early all-zero exit (small dot decays to 0) + large solid rect stays non-zero
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(20,310)\\bord0\\shad0\\be127}. .\n"
        "Dialogue: 0,0:00:00.00,0:00:02.00,Default,,0,0,0,,{\\an7\\pos(120,300)\\bord0\\shad0\\be127\\p1}m 0 0 l 80 0 80 40 0 40{\\p0}\n";

    ASS_Track *t1 = parse(blur_shadow_script, strlen(blur_shadow_script));
    ASS_Track *t2 = parse(blur_shadow_script, strlen(blur_shadow_script));
    ASS_Renderer *r1 = new_renderer(library);
    ASS_Renderer *r2 = new_renderer(library);
    ass_set_cache_limits(r2, 100, 1);
    DispatchProbe dp2 = {0};
    ass_set_frame_dispatch(r2, reverse_dispatch, &dp2);

    ASS_Image *i1 = ass_render_frame(r1, t1, 500, NULL);
    ASS_Image *i2 = ass_render_frame(r2, t2, 500, NULL);
    CHECK(i1 != NULL && i2 != NULL, "blur/shadow/be127 produced images");
    composite_to_rgba(i1, rgba_a, 640, 360);
    composite_to_rgba(i2, rgba_b, 640, 360);
    CHECK(memcmp(rgba_a, rgba_b, 640 * 360 * 4) == 0,
          "blur/shadow/be127 ST cached vs MT uncached parity");

    // Second render + forced cache cut/teardown to exercise shared_flags destruction under ASan!
    int c1 = -1;
    i1 = ass_render_frame(r1, t1, 600, &c1);
    CHECK(c1 == 0, "blur/shadow/be127 static frame changed=%d (expected 0)", c1);
    ass_set_cache_limits(r1, 1, 1);
    ass_render_frame(r1, t1, 700, NULL);

    free(rgba_a);
    free(rgba_b);
    ass_renderer_done(r1);
    ass_renderer_done(r2);
    ass_free_track(t1);
    ass_free_track(t2);
}

int main(int argc, char *argv[])
{
    if (argc > 1)
        srcdir = argv[1];
    else if (getenv("srcdir"))
        srcdir = getenv("srcdir");

    library = ass_library_init();
    if (!library) {
        fprintf(stderr, "ass_library_init failed\n");
        return 1;
    }
    ass_set_message_cb(library, msg_callback, NULL);
    if (!load_fonts(library)) {
        fprintf(stderr, "fixtures not found under %s, skipping\n", srcdir);
        ass_library_done(library);
        return 77;
    }
    renderer = new_renderer(library);

    test_splice();
    test_set_style();
    test_render_events();
    test_frame_dispatch();
    test_frame_threads();
#ifdef _WIN32
    test_system_fonts_on_threads();
#endif
    test_add_font_ref();
    test_core_perf_invariants();
    test_fontselect_and_faces();
    test_readorder_hybrid_set();
    test_prune_events_prefix_and_holes();
    test_embedded_fonts_uu_decode();
    test_parser_formats_timecode_utf8();
    test_composite_cache_grow_parity();
    test_atlas_incremental_and_dedup();
    test_unsorted_and_watermark_event_blocks();
    test_mt_evcache_and_parallel_raster_iclip();
    test_culling_drawing_and_tags_cache();
    test_pr_l3_invariants();
    test_blur_clip_and_shadow_invariants();

    

    ass_renderer_done(renderer);
    ass_library_done(library);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("fork_api: all checks passed (%d of %d edit frames compared had images)\n",
           frames_with_images, frames_compared);
    return 0;
}
