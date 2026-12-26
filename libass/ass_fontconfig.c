/*
 * Copyright (C) 2011 Grigori Goronzy <greg@chown.ath.cx>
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
#include <sys/types.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <dirent.h>
#endif

#include <fontconfig/fontconfig.h>
#include <fontconfig/fcfreetype.h>

#include "ass_fontconfig.h"
#include "ass_fontselect.h"
#include "ass_utils.h"

#define MAX_NAME 100
#define SUBST_CACHE_SIZE 256
#define MAX_SCAN_DEPTH 16

typedef struct {
    char *key;
    char **fullnames;
    int n_fullname;
} SubstCacheEntry;

#ifndef _WIN32
typedef struct {
    char *path;
    uint32_t hash;
    time_t mtime_sec;
    long mtime_nsec;
    off_t size;
    uint32_t seen_gen;
    bool is_dir;
} TrackedFile;

typedef struct {
    char *path;
    time_t mtime_sec;
    long mtime_nsec;
    off_t size;
} TrackedConfigFile;
#endif

typedef struct fc_private {
    FcConfig *config;
    FcFontSet *fallbacks;
    FcCharSet *fallback_chars;

#ifndef _WIN32
    TrackedConfigFile *config_files;
    uint32_t n_config_files;

    // Incremental file & directory tracking hash table
    TrackedFile *files;
    uint32_t files_cap;
    uint32_t files_count;
    uint32_t scan_gen;
    bool tracking_valid;
#endif

    // Substitution cache (direct-mapped 256 slots)
    SubstCacheEntry subst_cache[SUBST_CACHE_SIZE];
} ProviderPrivate;

static uint32_t fnv1a_str(const char *s)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *) s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

#ifndef _WIN32
static inline long stat_mtime_nsec(const struct stat *st)
{
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)
    return (long) st->st_mtimespec.tv_nsec;
#elif (defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200809L) || defined(__linux__) || defined(__EMSCRIPTEN__)
    return (long) st->st_mtim.tv_nsec;
#else
    (void) st;
    return 0;
#endif
}

static bool normalize_dir_path(const char *dir, char *out, size_t out_size)
{
    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/')
        len--;
    if (len >= out_size)
        return false;
    memcpy(out, dir, len);
    out[len] = '\0';
    return true;
}

static bool join_path(const char *dir, const char *name, char *out, size_t out_size)
{
    int n;
    if (dir[0] == '/' && dir[1] == '\0')
        n = snprintf(out, out_size, "/%s", name);
    else
        n = snprintf(out, out_size, "%s/%s", dir, name);
    return n > 0 && (size_t) n < out_size;
}

static bool tracked_files_grow(ProviderPrivate *fc, uint32_t new_cap)
{
    TrackedFile *tbl = calloc(new_cap, sizeof(TrackedFile));
    if (!tbl)
        return false;
    uint32_t mask = new_cap - 1;
    for (uint32_t i = 0; i < fc->files_cap; i++) {
        if (!fc->files[i].path)
            continue;
        uint32_t pos = fc->files[i].hash & mask;
        while (tbl[pos].path)
            pos = (pos + 1) & mask;
        tbl[pos] = fc->files[i];
    }
    free(fc->files);
    fc->files = tbl;
    fc->files_cap = new_cap;
    return true;
}

static TrackedFile *tracked_files_find(ProviderPrivate *fc, const char *path, uint32_t h)
{
    if (!fc->files_cap)
        return NULL;
    uint32_t mask = fc->files_cap - 1;
    uint32_t pos = h & mask;
    while (fc->files[pos].path) {
        if (fc->files[pos].hash == h && strcmp(fc->files[pos].path, path) == 0)
            return &fc->files[pos];
        pos = (pos + 1) & mask;
    }
    return NULL;
}

static bool tracked_files_insert(ProviderPrivate *fc, const char *path,
                                 const struct stat *st, bool is_dir, uint32_t gen)
{
    if (fc->files_cap == 0 || (fc->files_count + 1) * 10 >= fc->files_cap * 7) {
        uint32_t next_cap = fc->files_cap ? fc->files_cap * 2 : 128;
        if (!tracked_files_grow(fc, next_cap))
            return false;
    }
    uint32_t h = fnv1a_str(path);
    uint32_t mask = fc->files_cap - 1;
    uint32_t pos = h & mask;
    while (fc->files[pos].path) {
        if (fc->files[pos].hash == h && strcmp(fc->files[pos].path, path) == 0) {
            fc->files[pos].seen_gen = gen;
            return true;
        }
        pos = (pos + 1) & mask;
    }
    fc->files[pos].path = strdup(path);
    if (!fc->files[pos].path)
        return false;
    fc->files[pos].hash = h;
    fc->files[pos].mtime_sec = st->st_mtime;
    fc->files[pos].mtime_nsec = stat_mtime_nsec(st);
    fc->files[pos].size = st->st_size;
    fc->files[pos].seen_gen = gen;
    fc->files[pos].is_dir = is_dir;
    fc->files_count++;
    return true;
}

static bool record_config_file(ProviderPrivate *fc, const char *path)
{
    if (!path || !*path)
        return true;
    for (uint32_t i = 0; i < fc->n_config_files; i++) {
        if (strcmp(fc->config_files[i].path, path) == 0)
            return true;
    }
    struct stat st;
    if (stat(path, &st) != 0)
        return false;
    TrackedConfigFile *arr = realloc(fc->config_files,
                                     (size_t) (fc->n_config_files + 1) * sizeof(*arr));
    if (!arr)
        return false;
    fc->config_files = arr;
    char *dup = strdup(path);
    if (!dup)
        return false;
    TrackedConfigFile *cf = &fc->config_files[fc->n_config_files++];
    cf->path = dup;
    cf->mtime_sec = st.st_mtime;
    cf->mtime_nsec = stat_mtime_nsec(&st);
    cf->size = st.st_size;
    return true;
}

static bool scan_dir_initial(ProviderPrivate *fc, const char *dir, int depth)
{
    if (depth > MAX_SCAN_DEPTH)
        return false;

    struct stat dst;
    if (stat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode))
        return true;

    uint32_t dh = fnv1a_str(dir);
    TrackedFile *existing = tracked_files_find(fc, dir, dh);
    if (existing && existing->seen_gen == fc->scan_gen)
        return true;

    if (!tracked_files_insert(fc, dir, &dst, true, fc->scan_gen))
        return false;

    DIR *d = opendir(dir);
    if (!d)
        return false;

    struct dirent *e;
    char full[1024];
    bool ok = true;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (!join_path(dir, e->d_name, full, sizeof(full))) {
            ok = false;
            break;
        }
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (!scan_dir_initial(fc, full, depth + 1)) {
                ok = false;
                break;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (!tracked_files_insert(fc, full, &st, false, fc->scan_gen)) {
                ok = false;
                break;
            }
        }
    }
    closedir(d);
    return ok;
}

static void record_initial_state(ProviderPrivate *fc, const char *explicit_config)
{
    fc->scan_gen = 1;
    fc->tracking_valid = false;

    if (explicit_config && !record_config_file(fc, explicit_config))
        return;

    FcStrList *cfg_files = FcConfigGetConfigFiles(fc->config);
    if (cfg_files) {
        FcChar8 *cfg;
        while ((cfg = FcStrListNext(cfg_files)) != NULL) {
            if (!record_config_file(fc, (const char *) cfg)) {
                FcStrListDone(cfg_files);
                return;
            }
        }
        FcStrListDone(cfg_files);
    }

    FcStrList *dirs = FcConfigGetFontDirs(fc->config);
    if (!dirs)
        return;

    bool ok = true;
    FcChar8 *dir;
    char norm[1024];
    while (ok && (dir = FcStrListNext(dirs)) != NULL) {
        if (!normalize_dir_path((const char *) dir, norm, sizeof(norm))) {
            ok = false;
            break;
        }
        if (!scan_dir_initial(fc, norm, 0))
            ok = false;
    }
    FcStrListDone(dirs);
    fc->tracking_valid = ok;
}
#endif

static bool check_postscript(void *priv)
{
    FcPattern *pat = (FcPattern *)priv;
    char *format;

    FcResult result =
        FcPatternGetString(pat, FC_FONTFORMAT, 0, (FcChar8 **)&format);
    if (result != FcResultMatch)
        return false;

    return !strcmp(format, "Type 1") || !strcmp(format, "Type 42") ||
           !strcmp(format, "CID Type 1") || !strcmp(format, "CFF");
}

static bool check_glyph(void *priv, uint32_t code)
{
    FcPattern *pat = (FcPattern *)priv;
    FcCharSet *charset;

    if (!pat)
        return true;

    if (code == 0)
        return true;

    FcResult result = FcPatternGetCharSet(pat, FC_CHARSET, 0, &charset);
    if (result != FcResultMatch)
        return false;
    if (FcCharSetHasChar(charset, code) == FcTrue)
        return true;
    return false;
}

static void destroy_font(void *priv)
{
    FcPatternDestroy((FcPattern *) priv);
}

static void subst_cache_clear(ProviderPrivate *fc)
{
    for (int i = 0; i < SUBST_CACHE_SIZE; i++) {
        free(fc->subst_cache[i].key);
        if (fc->subst_cache[i].fullnames) {
            for (int j = 0; j < fc->subst_cache[i].n_fullname; j++)
                free(fc->subst_cache[i].fullnames[j]);
            free(fc->subst_cache[i].fullnames);
        }
        fc->subst_cache[i].key = NULL;
        fc->subst_cache[i].fullnames = NULL;
        fc->subst_cache[i].n_fullname = 0;
    }
}

static void destroy(void *priv)
{
    ProviderPrivate *fc = (ProviderPrivate *)priv;

    subst_cache_clear(fc);
#ifndef _WIN32
    for (uint32_t i = 0; i < fc->n_config_files; i++)
        free(fc->config_files[i].path);
    free(fc->config_files);
    for (uint32_t i = 0; i < fc->files_cap; i++)
        free(fc->files[i].path);
    free(fc->files);
#endif
    if (fc->fallback_chars)
        FcCharSetDestroy(fc->fallback_chars);
    if (fc->fallbacks)
        FcFontSetDestroy(fc->fallbacks);
    FcConfigDestroy(fc->config);
    free(fc);
}

static void add_fc_pattern(ASS_FontProvider *provider, FcPattern *pat)
{
    ASS_FontProviderMetaData meta = {0};
    FcBool outline;
    int index;
    double weight;
    int slant;
    char *path;
    char *fullnames[MAX_NAME];
    char *families[MAX_NAME];

    // skip non-outline fonts
    FcResult result = FcPatternGetBool(pat, FC_OUTLINE, 0, &outline);
    if (result != FcResultMatch || outline != FcTrue)
        return;

    // simple types
    result  = FcPatternGetInteger(pat, FC_SLANT, 0, &slant);
    result |= FcPatternGetDouble(pat, FC_WEIGHT, 0, &weight);
    result |= FcPatternGetInteger(pat, FC_INDEX, 0, &index);
    if (result != FcResultMatch)
        return;

    // fontconfig uses its own weight scale, apparently derived
    // from typographical weight. we're using truetype weights, so
    // convert appropriately.
#if FC_VERSION >= 21292
    meta.weight = FcWeightToOpenTypeDouble(weight) + 0.5;
#elif FC_VERSION >= 21191
    // Versions prior to 2.12.92 only had integer precision.
    meta.weight = FcWeightToOpenType(weight + 0.5) + 0.5;
#else
    // On older fontconfig, FcWeightToOpenType is unavailable, and its inverse was
    // implemented more simply, using an if/else ladder instead of linear interpolation.
    // We implement an inverse of that ladder here.
    // We don't expect actual FC caches from these versions to have intermediate
    // values, so the average checks are only for completeness.
#define AVG(x, y) (((double)x + y) / 2)
#ifndef FC_WEIGHT_SEMILIGHT
#define FC_WEIGHT_SEMILIGHT 55
#endif
    if (weight < AVG(FC_WEIGHT_THIN, FC_WEIGHT_EXTRALIGHT))
        meta.weight = 100;
    else if (weight < AVG(FC_WEIGHT_EXTRALIGHT, FC_WEIGHT_LIGHT))
        meta.weight = 200;
    else if (weight < AVG(FC_WEIGHT_LIGHT, FC_WEIGHT_SEMILIGHT))
        meta.weight = 300;
    else if (weight < AVG(FC_WEIGHT_SEMILIGHT, FC_WEIGHT_BOOK))
        meta.weight = 350;
    else if (weight < AVG(FC_WEIGHT_BOOK, FC_WEIGHT_REGULAR))
        meta.weight = 380;
    else if (weight < AVG(FC_WEIGHT_REGULAR, FC_WEIGHT_MEDIUM))
        meta.weight = 400;
    else if (weight < AVG(FC_WEIGHT_MEDIUM, FC_WEIGHT_SEMIBOLD))
        meta.weight = 500;
    else if (weight < AVG(FC_WEIGHT_SEMIBOLD, FC_WEIGHT_BOLD))
        meta.weight = 600;
    else if (weight < AVG(FC_WEIGHT_BOLD, FC_WEIGHT_EXTRABOLD))
        meta.weight = 700;
    else if (weight < AVG(FC_WEIGHT_EXTRABOLD, FC_WEIGHT_BLACK))
        meta.weight = 800;
    else if (weight < AVG(FC_WEIGHT_BLACK, FC_WEIGHT_EXTRABLACK))
        meta.weight = 900;
    else
        meta.weight = 1000;
#endif

    // Take a guess at the italic flag
    meta.style_flags = (slant >= FC_SLANT_ITALIC) ? FT_STYLE_FLAG_ITALIC : 0;

    // path
    result = FcPatternGetString(pat, FC_FILE, 0, (FcChar8 **)&path);
    if (result != FcResultMatch)
        return;

    // read family names
    meta.n_family = 0;
    while (meta.n_family < MAX_NAME &&
            FcPatternGetString(pat, FC_FAMILY, meta.n_family,
                (FcChar8 **)&families[meta.n_family]) == FcResultMatch)
        meta.n_family++;
    meta.families = families;

    // read fullnames
    meta.n_fullname = 0;
    while (meta.n_fullname < MAX_NAME &&
            FcPatternGetString(pat, FC_FULLNAME, meta.n_fullname,
                (FcChar8 **)&fullnames[meta.n_fullname]) == FcResultMatch)
        meta.n_fullname++;
    meta.fullnames = fullnames;

    // read PostScript name
    result = FcPatternGetString(pat, FC_POSTSCRIPT_NAME, 0,
            (FcChar8 **)&meta.postscript_name);
    if (result != FcResultMatch)
        meta.postscript_name = NULL;

    FcPatternReference(pat);
    ass_font_provider_add_font(provider, &meta, path, index, (void *)pat);
}

static bool scan_fonts(FcConfig *config, ASS_FontProvider *provider)
{
    int i;
    FcFontSet *fonts;

    // get list of fonts;
    // sorting by default pattern prefers regular variants
    FcPattern *pat = FcPatternCreate();
    if (!pat)
        return false;

#if FC_VERSION >= 21700
    FcConfigSetDefaultSubstitute(config, pat);
#else
    FcDefaultSubstitute(pat);
#endif
    FcResult res;
    // trim=FcFalse returns all system fonts
    fonts = FcFontSort(config, pat, FcFalse, NULL, &res);
    FcPatternDestroy(pat);
    if (res != FcResultMatch) {
        if (fonts)
            FcFontSetDestroy(fonts);
        return false;
    }

    // fill font_info list
    for (i = 0; i < fonts->nfont; i++)
        add_fc_pattern(provider, fonts->fonts[i]);

    FcFontSetDestroy(fonts);
    return true;
}

#ifndef _WIN32
typedef struct {
    char **paths;
    struct stat *stats;
    uint32_t count;
    uint32_t cap;
} NewFileList;

static bool new_file_list_push(NewFileList *list, const char *path,
                               const struct stat *st)
{
    if (list->count >= list->cap) {
        uint32_t nc = list->cap ? list->cap * 2 : 16;
        char **np = realloc(list->paths, (size_t) nc * sizeof(char *));
        if (!np)
            return false;
        list->paths = np;
        struct stat *ns = realloc(list->stats, (size_t) nc * sizeof(struct stat));
        if (!ns)
            return false;
        list->stats = ns;
        list->cap = nc;
    }
    char *dup = strdup(path);
    if (!dup)
        return false;
    list->paths[list->count] = dup;
    list->stats[list->count] = *st;
    list->count++;
    return true;
}

static void scan_dir_update(ProviderPrivate *fc, const char *dir, int depth,
                            uint32_t next_gen, uint32_t *seen_existing,
                            NewFileList *new_files, bool *need_full_rebuild)
{
    if (*need_full_rebuild)
        return;
    if (depth > MAX_SCAN_DEPTH) {
        *need_full_rebuild = true;
        return;
    }

    uint32_t dh = fnv1a_str(dir);
    TrackedFile *dtf = tracked_files_find(fc, dir, dh);
    if (!dtf || !dtf->is_dir) {
        *need_full_rebuild = true;
        return;
    }
    if (dtf->seen_gen == next_gen)
        return;
    dtf->seen_gen = next_gen;
    (*seen_existing)++;

    DIR *d = opendir(dir);
    if (!d) {
        *need_full_rebuild = true;
        return;
    }

    struct dirent *e;
    char full[1024];
    while (!*need_full_rebuild && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (!join_path(dir, e->d_name, full, sizeof(full))) {
            *need_full_rebuild = true;
            break;
        }
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            scan_dir_update(fc, full, depth + 1, next_gen, seen_existing,
                            new_files, need_full_rebuild);
        } else if (S_ISREG(st.st_mode)) {
            uint32_t h = fnv1a_str(full);
            TrackedFile *tf = tracked_files_find(fc, full, h);
            long nsec = stat_mtime_nsec(&st);
            if (tf) {
                if (tf->is_dir || tf->mtime_sec != st.st_mtime ||
                    tf->mtime_nsec != nsec || tf->size != st.st_size) {
                    *need_full_rebuild = true;
                    break;
                }
                if (tf->seen_gen != next_gen) {
                    tf->seen_gen = next_gen;
                    (*seen_existing)++;
                }
            } else {
                if (!new_file_list_push(new_files, full, &st)) {
                    *need_full_rebuild = true;
                    break;
                }
            }
        }
    }
    closedir(d);
}
#endif

bool ass_fontconfig_update_provider(ASS_FontProvider *provider)
{
#ifdef _WIN32
    (void) provider;
    return false;
#else
    ProviderPrivate *fc = (ProviderPrivate *) ass_font_provider_get_priv(provider);
    if (!fc || !fc->config || !fc->tracking_valid)
        return false;

    // Verify all loaded fontconfig config files are unchanged
    for (uint32_t i = 0; i < fc->n_config_files; i++) {
        struct stat st;
        if (stat(fc->config_files[i].path, &st) != 0)
            return false;
        if (st.st_mtime != fc->config_files[i].mtime_sec ||
            stat_mtime_nsec(&st) != fc->config_files[i].mtime_nsec ||
            st.st_size != fc->config_files[i].size)
            return false;
    }

    uint32_t next_gen = fc->scan_gen + 1;
    if (next_gen == 0)
        return false;
    uint32_t seen_existing = 0;
    NewFileList new_files = {0};
    bool need_full_rebuild = false;

    FcStrList *dirs = FcConfigGetFontDirs(fc->config);
    if (!dirs)
        return false;

    FcChar8 *dir;
    char norm[1024];
    while (!need_full_rebuild && (dir = FcStrListNext(dirs)) != NULL) {
        if (!normalize_dir_path((const char *) dir, norm, sizeof(norm))) {
            need_full_rebuild = true;
            break;
        }
        struct stat st;
        if (stat(norm, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        scan_dir_update(fc, norm, 0, next_gen, &seen_existing,
                        &new_files, &need_full_rebuild);
    }
    FcStrListDone(dirs);

    // If any tracked file/subdir was modified or deleted, or a new subdir appeared -> full rebuild
    if (need_full_rebuild || seen_existing != fc->files_count) {
        for (uint32_t i = 0; i < new_files.count; i++)
            free(new_files.paths[i]);
        free(new_files.paths);
        free(new_files.stats);
        return false;
    }

    fc->scan_gen = next_gen;

    // Incrementally add ONLY newly appeared font files to FcConfig + provider
    if (new_files.count > 0) {
        for (uint32_t i = 0; i < new_files.count; i++) {
            FcFontSet *app_before = FcConfigGetFonts(fc->config, FcSetApplication);
            int n_before = app_before ? app_before->nfont : 0;
            if (FcConfigAppFontAddFile(fc->config, (const FcChar8 *) new_files.paths[i])) {
                FcFontSet *app_after = FcConfigGetFonts(fc->config, FcSetApplication);
                if (app_after) {
                    for (int k = n_before; k < app_after->nfont; k++)
                        add_fc_pattern(provider, app_after->fonts[k]);
                }
            }
            if (!tracked_files_insert(fc, new_files.paths[i], &new_files.stats[i],
                                      false, next_gen))
                fc->tracking_valid = false;
            free(new_files.paths[i]);
        }
        if (fc->fallback_chars) {
            FcCharSetDestroy(fc->fallback_chars);
            fc->fallback_chars = NULL;
        }
        if (fc->fallbacks) {
            FcFontSetDestroy(fc->fallbacks);
            fc->fallbacks = NULL;
        }
        subst_cache_clear(fc);
    }

    free(new_files.paths);
    free(new_files.stats);
    return true;
#endif
}

static void cache_fallbacks(ProviderPrivate *fc)
{
    FcResult result;

    if (fc->fallbacks)
        return;

    // Create a suitable pattern
    FcPattern *pat = FcPatternCreate();
    if (!pat)
        return;
    FcPatternAddString(pat, FC_FAMILY, (FcChar8 *)"sans-serif");
    FcPatternAddBool(pat, FC_OUTLINE, FcTrue);
    FcConfigSubstitute(fc->config, pat, FcMatchPattern);
#if FC_VERSION >= 21700
    FcConfigSetDefaultSubstitute(fc->config, pat);
#else
    FcDefaultSubstitute(pat);
#endif

    // FC_LANG is automatically set according to locale, but this results
    // in strange sorting sometimes, so remove the attribute completely.
    FcPatternDel(pat, FC_LANG);

    // Sort installed fonts and eliminate duplicates; this can be very
    // expensive.
    fc->fallbacks = FcFontSort(fc->config, pat, FcTrue, &fc->fallback_chars,
            &result);

    // If this fails, just add an empty set
    // (if it fails, cache_fallbacks will just be reattempted later)
    if (result != FcResultMatch) {
        if (fc->fallbacks)
            FcFontSetDestroy(fc->fallbacks);
        fc->fallbacks = FcFontSetCreate();
    }

    FcPatternDestroy(pat);
}

static char *get_fallback(void *priv, ASS_Library *lib,
                          const char *family, uint32_t codepoint)
{
    ProviderPrivate *fc = (ProviderPrivate *)priv;
    FcResult result;

    cache_fallbacks(fc);

    if (!fc->fallbacks || fc->fallbacks->nfont == 0)
        return NULL;

    if (codepoint == 0) {
        char *family = NULL;
        result = FcPatternGetString(fc->fallbacks->fonts[0], FC_FAMILY, 0,
                (FcChar8 **)&family);
        if (result == FcResultMatch) {
            return strdup(family);
        } else {
            return NULL;
        }
    }

    // fallback_chars is the union of all available charsets, so
    // if we can't find the glyph in there, the system does not
    // have any font to render this glyph.
    if (FcCharSetHasChar(fc->fallback_chars, codepoint) == FcFalse)
        return NULL;

    for (int j = 0; j < fc->fallbacks->nfont; j++) {
        FcPattern *pattern = fc->fallbacks->fonts[j];

        FcCharSet *charset;
        result = FcPatternGetCharSet(pattern, FC_CHARSET, 0, &charset);

        if (result == FcResultMatch && FcCharSetHasChar(charset,
                    codepoint)) {
            char *family = NULL;
            result = FcPatternGetString(pattern, FC_FAMILY, 0,
                    (FcChar8 **)&family);
            if (result == FcResultMatch) {
                return strdup(family);
            } else {
                return NULL;
            }
        }
    }

    // we shouldn't get here
    return NULL;
}

static void get_substitutions(void *priv, const char *name,
                              ASS_FontProviderMetaData *meta)
{
    ProviderPrivate *fc = (ProviderPrivate *)priv;
    uint32_t slot = fnv1a_str(name) & (SUBST_CACHE_SIZE - 1);
    SubstCacheEntry *ce = &fc->subst_cache[slot];

    if (ce->key && strcmp(ce->key, name) == 0) {
        if (ce->n_fullname > 0) {
            meta->fullnames = calloc(ce->n_fullname, sizeof(char *));
            if (!meta->fullnames)
                return;
            for (int i = 0; i < ce->n_fullname; i++) {
                meta->fullnames[i] = strdup(ce->fullnames[i]);
                if (!meta->fullnames[i]) {
                    meta->n_fullname = i;
                    return;
                }
            }
            meta->n_fullname = ce->n_fullname;
        }
        return;
    }

    FcPattern *pat = FcPatternCreate();
    if (!pat)
        return;

    FcPatternAddString(pat, FC_FAMILY, (FcChar8 *)name);
    FcPatternAddString(pat, FC_FAMILY, (FcChar8 *)"__libass_delimiter");
    FcPatternAddBool(pat, FC_OUTLINE, FcTrue);
    if (!FcConfigSubstitute(fc->config, pat, FcMatchPattern))
        goto cleanup;

    // read and strdup fullnames
    meta->n_fullname = 0;
    meta->fullnames = calloc(MAX_NAME, sizeof(char *));
    if (!meta->fullnames)
        goto cleanup;

    char *alias = NULL;
    while (FcPatternGetString(pat, FC_FAMILY, meta->n_fullname,
                (FcChar8 **)&alias) == FcResultMatch
                && meta->n_fullname < MAX_NAME
                && strcmp(alias, "__libass_delimiter") != 0) {
        alias = strdup(alias);
        if (!alias)
            goto cleanup;
        meta->fullnames[meta->n_fullname] = alias;
        meta->n_fullname++;
    }

    // Populate cache slot (invalidate entry cleanly on OOM)
    free(ce->key);
    if (ce->fullnames) {
        for (int i = 0; i < ce->n_fullname; i++)
            free(ce->fullnames[i]);
        free(ce->fullnames);
    }
    ce->key = strdup(name);
    ce->n_fullname = 0;
    ce->fullnames = NULL;
    if (ce->key && meta->n_fullname > 0) {
        ce->fullnames = calloc(meta->n_fullname, sizeof(char *));
        if (ce->fullnames) {
            for (int i = 0; i < meta->n_fullname; i++) {
                ce->fullnames[i] = strdup(meta->fullnames[i]);
                if (!ce->fullnames[i]) {
                    for (int j = 0; j < i; j++)
                        free(ce->fullnames[j]);
                    free(ce->fullnames);
                    ce->fullnames = NULL;
                    ce->n_fullname = 0;
                    free(ce->key);
                    ce->key = NULL;
                    break;
                }
                ce->n_fullname++;
            }
        } else {
            free(ce->key);
            ce->key = NULL;
        }
    }

cleanup:
    FcPatternDestroy(pat);
}

static ASS_FontProviderFuncs fontconfig_callbacks = {
    .check_postscript   = check_postscript,
    .check_glyph        = check_glyph,
    .destroy_font       = destroy_font,
    .destroy_provider   = destroy,
    .get_substitutions  = get_substitutions,
    .get_fallback       = get_fallback,
};

ASS_FontProvider *
ass_fontconfig_add_provider(ASS_Library *lib, ASS_FontSelector *selector,
                            const char *config, FT_Library ftlib)
{
    int rc = FcResultNoMatch;
    ProviderPrivate *fc = NULL;
    ASS_FontProvider *provider = NULL;

    fc = calloc(1, sizeof(ProviderPrivate));
    if (fc == NULL)
        return NULL;

    // build and load fontconfig configuration
    fc->config = FcConfigCreate();

    bool used_explicit_config = false;
    if (fc->config) {
        rc = FcConfigParseAndLoad(fc->config, (unsigned char *) config, FcTrue);
        if (rc && config)
            used_explicit_config = true;
    }
    if (!rc) {
        ass_msg(lib, MSGL_WARN, "No usable fontconfig configuration "
                "file found, using fallback.");
        FcConfigDestroy(fc->config);
        fc->config = FcInitLoadConfig();
    }

    if (fc->config)
        rc = FcConfigBuildFonts(fc->config);

    if (!rc || !fc->config) {
        ass_msg(lib, MSGL_ERR,
                "No valid fontconfig configuration found!");
        FcConfigDestroy(fc->config);
        free(fc);
        return NULL;
    }

#ifndef _WIN32
    record_initial_state(fc, used_explicit_config ? config : NULL);
#else
    (void) used_explicit_config;
#endif

    // create font provider
    provider = ass_font_provider_new(selector, &fontconfig_callbacks, fc);
    if (!provider) {
        destroy(fc);
        return NULL;
    }

    // build database from system fonts
    if (!scan_fonts(fc->config, provider))
        ass_msg(lib, MSGL_ERR, "Failed to load fontconfig fonts!");

    return provider;
}
