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

#include <inttypes.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SYNTHESIS_H
#include FT_GLYPH_H
#include FT_TRUETYPE_TABLES_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_IDS_H
#include FT_MULTIPLE_MASTERS_H
#include FT_TYPE1_TABLES_H
#include <limits.h>

#include "ass.h"
#include "ass_library.h"
#include "ass_font.h"
#include "ass_fontselect.h"
#include "ass_utils.h"
#include "ass_shaper.h"

#if FREETYPE_MAJOR == 2 && FREETYPE_MINOR < 6
// The lowercase name is still included (as a macro) but deprecated as of 2.6, so avoid using it if we can
#define FT_SFNT_OS2 ft_sfnt_os2
#endif

/**
 *  Get the mbcs codepoint from the output bytes of iconv/WideCharToMultiByte,
 *  by treating the bytes as a prefix-zero-byte-omitted big-endian integer.
 */
static inline uint32_t pack_mbcs_bytes(const char *bytes, size_t length)
{
    uint32_t ret = 0;
    for (size_t i = 0; i < length; ++i) {
        ret <<= 8;
        ret |= (uint8_t) bytes[i];
    }
    return ret;
}

/**
 * Convert a UCS-4 code unit to a packed uint32_t in given multibyte encoding.
 *
 * We don't exclude Cygwin for Windows since we use WideCharToMultiByte only,
 * this shall not violate any Cygwin restrictions on Windows APIs.
 */
#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static uint32_t convert_unicode_to_mb(FT_Encoding encoding, uint32_t codepoint)
{
    // map freetype encoding to windows codepage
    UINT codepage;
    switch (encoding) {
    case FT_ENCODING_MS_SJIS:
        codepage = 932;
        break;
    case FT_ENCODING_MS_GB2312:
        codepage = 936;
        break;
    case FT_ENCODING_MS_BIG5:
        codepage = 950;
        break;
    case FT_ENCODING_MS_WANSUNG:
        codepage = 949;
        break;
    case FT_ENCODING_MS_JOHAB:
        codepage = 1361;
        break;
    default:
        return 0;
    }

    WCHAR input_buffer[2];
    size_t inbuf_size;

    // encode surrogate pair, assuming codepoint > 0 && codepoint <= 10FFFF
    if (codepoint >= 0x10000) {
        // surrogate pair required
        inbuf_size = 2;
        input_buffer[0] = 0xD7C0 + (codepoint >> 10);
        input_buffer[1] = 0xDC00 + (codepoint & 0x3FF);
    } else {
        inbuf_size = 1;
        input_buffer[0] = codepoint;
    }

    // do convert
    char output_buffer[2];
    BOOL conversion_fail;
    int output_length = WideCharToMultiByte(codepage, WC_NO_BEST_FIT_CHARS, input_buffer, inbuf_size,
                                          output_buffer, sizeof(output_buffer), NULL, &conversion_fail);
    if (output_length == 0 || conversion_fail)
        return 0;

    return pack_mbcs_bytes(output_buffer, output_length);
}

static uint32_t convert_unicode_to_mb_cached(ASS_Font *font, FT_Encoding encoding,
                                             uint32_t codepoint)
{
    (void) font;
    return convert_unicode_to_mb(encoding, codepoint);
}

static void ass_font_iconv_free(ASS_Font *font)
{
    (void) font;
}
#elif defined(CONFIG_ICONV)

#include <iconv.h>

struct ass_iconv_cache {
    iconv_t cd;
    FT_Encoding encoding;
};

static iconv_t open_mb_iconv(FT_Encoding encoding)
{
    typedef struct { const char *names[5]; } EncodingList;

    EncodingList encoding_list;

    // map freetype encoding to iconv encoding
    switch (encoding) {
    case FT_ENCODING_MS_SJIS:
        encoding_list = (EncodingList) {{"CP932", "SHIFT_JIS", NULL}};
        break;
    case FT_ENCODING_MS_GB2312:
        encoding_list = (EncodingList) {{"CP936", "GBK", "GB18030", "GB2312", NULL}};
        break;
    case FT_ENCODING_MS_BIG5:
        encoding_list = (EncodingList) {{"CP950", "BIG5", NULL}};
        break;
    case FT_ENCODING_MS_WANSUNG:
        encoding_list = (EncodingList) {{"CP949", "EUC-KR", NULL}};
        break;
    case FT_ENCODING_MS_JOHAB:
        encoding_list = (EncodingList) {{"CP1361", "JOHAB", NULL}};
        break;
    default:
        return (iconv_t) -1;
    }

    const char **encoding_str = encoding_list.names;
    iconv_t cd = (iconv_t) -1;
    while (*encoding_str) {
        cd = iconv_open(*encoding_str, "UTF-32LE");
        if (cd != (iconv_t) -1)
            break;
        ++encoding_str;
    }
    return cd;
}

static uint32_t convert_unicode_with_iconv(iconv_t cd, uint32_t codepoint,
                                           bool reset_on_error)
{
    char input_buffer[4];
    char output_buffer[2]; // MS-flavour encodings only need 2 bytes
    uint32_t result = codepoint;

    // convert input codepoint to little endian uint32_t bytearray,
    // result becomes 0 after the loop finishes
    for (int i = 0; i < 4; ++i) {
        input_buffer[i] = result & 0xFF;
        result >>= 8;
    }

    // do actual convert, only reversible converts are valid, since we are converting unicode to something else
    size_t inbuf_size = sizeof(input_buffer);
    size_t outbuf_size = sizeof(output_buffer);
    char *inbuf = input_buffer;
    char *outbuf = output_buffer;
    if (iconv(cd, &inbuf, &inbuf_size, &outbuf, &outbuf_size)) {
        if (reset_on_error)
            iconv(cd, NULL, NULL, NULL, NULL);
        return 0;
    }

    // now we have multibyte string in output_buffer
    // assemble those bytes into uint32_t
    size_t output_length = sizeof(output_buffer) - outbuf_size;
    return pack_mbcs_bytes(output_buffer, output_length);
}

static uint32_t convert_unicode_to_mb(FT_Encoding encoding, uint32_t codepoint)
{
    iconv_t cd = open_mb_iconv(encoding);
    if (cd == (iconv_t) -1)
        return 0;

    uint32_t result = convert_unicode_with_iconv(cd, codepoint, false);
    iconv_close(cd);
    return result;
}

static uint32_t convert_unicode_to_mb_cached(ASS_Font *font, FT_Encoding encoding,
                                             uint32_t codepoint)
{
    if (!font)
        return convert_unicode_to_mb(encoding, codepoint);

    struct ass_iconv_cache *ic = font->mb_iconv;
    if (!ic) {
        ic = malloc(sizeof(*ic));
        if (!ic)
            return convert_unicode_to_mb(encoding, codepoint);
        ic->cd = (iconv_t) -1;
        ic->encoding = FT_ENCODING_NONE;
        font->mb_iconv = ic;
    }

    if (ic->encoding != encoding) {
        if (ic->cd != (iconv_t) -1)
            iconv_close(ic->cd);
        ic->cd = open_mb_iconv(encoding);
        ic->encoding = encoding;
    }

    if (ic->cd == (iconv_t) -1)
        return 0;

    return convert_unicode_with_iconv(ic->cd, codepoint, true);
}

static void ass_font_iconv_free(ASS_Font *font)
{
    if (font->mb_iconv) {
        if (font->mb_iconv->cd != (iconv_t) -1)
            iconv_close(font->mb_iconv->cd);
        free(font->mb_iconv);
        font->mb_iconv = NULL;
    }
}
#else
static uint32_t convert_unicode_to_mb(FT_Encoding encoding, uint32_t codepoint) {
    // just a stub
    // we can't handle this cmap, fallback
    return 0;
}

static uint32_t convert_unicode_to_mb_cached(ASS_Font *font, FT_Encoding encoding,
                                             uint32_t codepoint)
{
    (void) font;
    return convert_unicode_to_mb(encoding, codepoint);
}

static void ass_font_iconv_free(ASS_Font *font)
{
    (void) font;
}
#endif

/**
 * Select a good charmap, prefer Microsoft Unicode charmaps.
 * Otherwise, let FreeType decide.
 */
void ass_charmap_magic(ASS_Library *library, FT_Face face)
{
    int i;
    int ms_cmap = -1, ms_unicode_cmap = -1;

    // Search for a Microsoft Unicode cmap
    for (i = 0; i < face->num_charmaps; ++i) {
        FT_CharMap cmap = face->charmaps[i];
        unsigned pid = cmap->platform_id;
        unsigned eid = cmap->encoding_id;
        if (pid == TT_PLATFORM_MICROSOFT) {
            switch (eid) {
            case TT_MS_ID_UCS_4:
                // Full Unicode cmap: select this immediately
                FT_Set_Charmap(face, cmap);
                return;
            case TT_MS_ID_UNICODE_CS:
                // BMP-only Unicode cmap: select this
                // if no fuller Unicode cmap exists
                if (ms_unicode_cmap < 0)
                    ms_unicode_cmap = ms_cmap = i;
                break;
            default:
                // Non-Unicode cmap: select this if no Unicode cmap exists
                if (ms_cmap < 0)
                    ms_cmap = i;
            }
        }
    }

    // Try the first Microsoft BMP cmap if no MS cmap had full Unicode,
    // or the first MS cmap of any kind if none of them had Unicode at all
    if (ms_cmap >= 0) {
        FT_CharMap cmap = face->charmaps[ms_cmap];
        FT_Set_Charmap(face, cmap);
        return;
    }

    if (!face->charmap) {
        if (face->num_charmaps == 0) {
            ass_msg(library, MSGL_WARN, "Font face with no charmaps");
            return;
        }
        ass_msg(library, MSGL_WARN,
                "No charmap autodetected, trying the first one");
        FT_Set_Charmap(face, face->charmaps[0]);
        return;
    }
}

static uint8_t detect_arabic_charset(FT_Face face)
{
    TT_OS2 *os2 = FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    if (os2) {
        // See: https://learn.microsoft.com/en-us/typography/legacy/legacy_arabic_fonts
        uint8_t charset = (os2->fsSelection >> 8) & 0xFF;
        if (charset == 178) // ARABIC_CHARSET_SIMPLIFIED
            return 1;
        if (charset == 179) // ARABIC_CHARSET_TRADITIONAL
            return 2;
    }
    return 0;
}

static bool convert_unicode_to_legacy_symbol(FT_Face face, uint32_t symbol, uint32_t *legacy_symbol)
{
    uint8_t arabic = detect_arabic_charset(face);
    if (arabic == 1) {
        *legacy_symbol = ass_font_charmap_arabic_simplified(symbol);
        return true;
    }
    if (arabic == 2) {
        *legacy_symbol = ass_font_charmap_arabic_traditional(symbol);
        return true;
    }
    return false;
}

static void init_symbol_cache(FT_Face face, ASS_FontSymbolCache *sc)
{
    sc->cmap = face->charmap;
    sc->symbol_offset = 0;
    sc->is_symbol_glyph_set = 0;
    sc->valid = 0;

    if (!face->charmap ||
        face->charmap->platform_id != TT_PLATFORM_MICROSOFT ||
        face->charmap->encoding_id != TT_MS_ID_SYMBOL_CS)
        return;

    // GDI only supports cmap format 4 for symbol fonts
    // GDI reads the cmap's first segment startCount and
    // uses it to know what is the first character.
    // FT_Get_First_Char() is NOT exactly equivalent,
    // but for well-formatted cmap, it is.
    FT_UInt gindex;
    FT_ULong first_char = FT_Get_First_Char(face, &gindex);

    uint32_t offset;
    switch (first_char & 0xFF00) {
        case 0xF000:
            offset = 0xF000;
            break;

        case 0xE000: // EUDC fonts
        case 0x0000:
            offset = 0;
            break;

        default:
            offset = (uint32_t) first_char - 0x20;
            break;
    }

    TT_OS2 *os2 = FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    bool is_symbol_glyph_set = (offset) || (os2 &&
                    os2->panose[0] == 5 && /* PAN_FAMILY_PICTORIAL */
                    (os2->fsSelection & 0xFF) == 0 /* ANSI_CHARSET */);

    sc->symbol_offset = offset;
    sc->is_symbol_glyph_set = is_symbol_glyph_set ? 1 : 0;
    sc->valid = 1;
}

static uint32_t convert_unicode_to_ms_symbol_cached(FT_Face face,
                                                    uint8_t arabic_charset,
                                                    ASS_FontSymbolCache *sc,
                                                    uint32_t symbol)
{
    if (arabic_charset == 1)
        return ass_font_charmap_arabic_simplified(symbol);
    if (arabic_charset == 2)
        return ass_font_charmap_arabic_traditional(symbol);

    if (!sc->valid || sc->cmap != face->charmap)
        init_symbol_cache(face, sc);

    if (!sc->is_symbol_glyph_set)
        return symbol;

    if (symbol <= 0xFF)
        return sc->symbol_offset + symbol;
    else if (symbol >= 0xF020 && symbol <= 0xF0FF)
        return sc->symbol_offset + (symbol & 0xFF);

    return 0;
}

static uint32_t convert_unicode_to_ms_symbol(FT_Face face, uint32_t symbol)
{
    ASS_FontSymbolCache sc = {0};
    return convert_unicode_to_ms_symbol_cached(face, detect_arabic_charset(face),
                                               &sc, symbol);
}

/**
 * Adjust char index if the charmap is weird
 * (currently all non-Unicode Microsoft cmap)
 */

uint32_t ass_font_index_magic_cached(ASS_Font *font, int face_index,
                                     uint32_t symbol)
{
    FT_Face face = font->faces[face_index];
    if (!face->charmap)
        return symbol;

    if (face->charmap->platform_id == TT_PLATFORM_MICROSOFT) {
        switch (face->charmap->encoding_id) {
        case TT_MS_ID_UNICODE_CS: {
            uint8_t arabic_charset = font->faces_arabic_charset[face_index];
            if (arabic_charset == 0)
                return symbol;
            if (arabic_charset == 1)
                return ass_font_charmap_arabic_simplified(symbol);
            return ass_font_charmap_arabic_traditional(symbol);
        }
        case TT_MS_ID_SYMBOL_CS:
            return convert_unicode_to_ms_symbol_cached(
                face, font->faces_arabic_charset[face_index],
                &font->faces_symbol_cache[face_index], symbol);
        case TT_MS_ID_SJIS:
        case TT_MS_ID_GB2312:
        case TT_MS_ID_BIG_5:
        case TT_MS_ID_WANSUNG:
        case TT_MS_ID_JOHAB:
            return convert_unicode_to_mb_cached(font, face->charmap->encoding, symbol);
        default:
            return symbol;
        }
    }

    return symbol;
}

uint32_t ass_font_index_magic(FT_Face face, uint32_t symbol)
{
    if (!face->charmap)
        return symbol;

    if (face->charmap->platform_id == TT_PLATFORM_MICROSOFT) {
        switch (face->charmap->encoding_id) {
        case TT_MS_ID_SYMBOL_CS:
            return convert_unicode_to_ms_symbol(face, symbol);
        case TT_MS_ID_UNICODE_CS: {
            uint32_t legacy_symbol;
            if (convert_unicode_to_legacy_symbol(face, symbol, &legacy_symbol))
                return legacy_symbol;
            return symbol;
        }
        case TT_MS_ID_SJIS:
        case TT_MS_ID_GB2312:
        case TT_MS_ID_BIG_5:
        case TT_MS_ID_WANSUNG:
        case TT_MS_ID_JOHAB:
            return convert_unicode_to_mb(face->charmap->encoding, symbol);
        default:
            return symbol;
        }
    }

    return symbol;
}

static void set_font_metrics(FT_Face face)
{
    // Mimicking GDI's behavior for asc/desc/height.
    // These fields are (apparently) sometimes used for signed values,
    // despite being unsigned in the spec.
    TT_OS2 *os2 = FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    if (os2 && ((short)os2->usWinAscent + (short)os2->usWinDescent != 0)) {
        face->ascender  =  (short)os2->usWinAscent;
        face->descender = -(short)os2->usWinDescent;
        face->height    = face->ascender - face->descender;
    }

    // If we didn't have usable Win values in the OS/2 table,
    // then the values from FreeType will still be in these fields.
    // It'll use either the OS/2 typo metrics or the hhea ones.
    // If the font has typo metrics but FreeType didn't use them
    // (either old FT or USE_TYPO_METRICS not set), we'll try those.
    // In the case of a very broken font that has none of those options,
    // we fall back on using face.bbox.
    // Anything without valid OS/2 Win values isn't supported by VSFilter,
    // so at this point compatibility's out the window and we're just
    // trying to render _something_ readable.
    if (face->ascender - face->descender == 0 || face->height == 0) {
        if (os2 && (os2->sTypoAscender - os2->sTypoDescender) != 0) {
            face->ascender = os2->sTypoAscender;
            face->descender = os2->sTypoDescender;
            face->height = face->ascender - face->descender;
        } else {
            face->ascender = face->bbox.yMax;
            face->descender = face->bbox.yMin;
            face->height = face->ascender - face->descender;
        }
    }
}

FT_Face ass_face_open(ASS_Library *lib, FT_Library ftlib, const char *path,
                      const char *postscript_name, int index)
{
    FT_Face face;
    int error = FT_New_Face(ftlib, path, index, &face);
    if (error) {
        ass_msg(lib, MSGL_WARN, "Error opening font: '%s', %d", path, index);
        return NULL;
    }

    if (index >= 0) {
        return face;
    } else {
        // The font provider gave us a postscript name and is not sure
        // about the face index.. so use the postscript name to find the
        // correct face_index in the collection!
        for (int i = 0; i < face->num_faces; i++) {
            FT_Done_Face(face);
            error = FT_New_Face(ftlib, path, i, &face);
            if (error) {
                ass_msg(lib, MSGL_WARN, "Error opening font: '%s', %d", path, i);
                return NULL;
            }

            // If there is only one face, don't bother checking the name.
            // The font might not even *have* a valid PostScript name.
            if (!i && face->num_faces == 1)
                return face;

            // Otherwise, we really need a name to search for.
            if (!postscript_name) {
                FT_Done_Face(face);
                return NULL;
            }

            const char *face_psname = FT_Get_Postscript_Name(face);
            if (face_psname != NULL &&
                strcmp(face_psname, postscript_name) == 0)
                return face;
        }

        FT_Done_Face(face);
        ass_msg(lib, MSGL_WARN, "Failed to find font '%s' in file: '%s'",
                postscript_name, path);
        return NULL;
    }
}

static unsigned long
read_stream_font(FT_Stream stream, unsigned long offset, unsigned char *buffer,
                 unsigned long count)
{
    ASS_FontStream *font = (ASS_FontStream *)stream->descriptor.pointer;

    // FreeType passes count == 0 to seek; zero signals success there
    if (!count)
        return 0;
    return font->func(font->priv, buffer, offset, count);
}

static void
close_stream_font(FT_Stream stream)
{
    free(stream->descriptor.pointer);
    free(stream);
}

FT_Face ass_face_stream(ASS_Library *lib, FT_Library ftlib, const char *name,
                        const ASS_FontStream *stream, int index)
{
    ASS_FontStream *fs = calloc(1, sizeof(ASS_FontStream));
    if (!fs)
        return NULL;
    *fs = *stream;

    FT_Stream ftstream = calloc(1, sizeof(FT_StreamRec));
    if (!ftstream) {
        free(fs);
        return NULL;
    }
    ftstream->size  = stream->func(stream->priv, NULL, 0, 0);
    ftstream->read  = read_stream_font;
    ftstream->close = close_stream_font;
    ftstream->descriptor.pointer = (void *)fs;

    FT_Open_Args args = {
        .flags  = FT_OPEN_STREAM,
        .stream = ftstream,
    };

    FT_Face face;
    int error = FT_Open_Face(ftlib, &args, index, &face);
    if (error) {
        if (name) {
            ass_msg(lib, MSGL_WARN,
                    "Error opening memory font: '%s'", name);
        } else {
            ass_msg(lib, MSGL_WARN,
                    "Error opening memory font");
        }
        return NULL;
    }

    return face;
}

static void report_face_opened(ASS_Font *font, int uid, FT_Face face)
{
    if (!font->library->font_diagnostics.face_opened)
        return;

    double coords[16];
    int n_coords = 0;
#if FREETYPE_MAJOR > 2 || (FREETYPE_MAJOR == 2 && FREETYPE_MINOR >= 9)
    // FT_Get_Var_Design_Coordinates needs 2.7.1, FT_Done_MM_Var 2.9
    FT_MM_Var *mm = NULL;
    if (FT_HAS_MULTIPLE_MASTERS(face) && !FT_Get_MM_Var(face, &mm)) {
        FT_Fixed fixed[16];
        n_coords = FFMIN((int) mm->num_axis, 16);
        if (FT_Get_Var_Design_Coordinates(face, n_coords, fixed))
            n_coords = 0;
        for (int c = 0; c < n_coords; c++)
            coords[c] = fixed[c] / 65536.0;
        FT_Done_MM_Var(font->ftlibrary, mm);
    }
#endif
    font->library->font_diagnostics.face_opened(
        font->library->font_diagnostics_data, uid, face->face_index,
        face->num_faces, FT_Get_Postscript_Name(face), n_coords, coords);
}

typedef struct font_file {
    struct font_file *next;
    char *path;
    void *stream_priv;  // of the font provider, if it was read from a stream
    unsigned char *data;
    size_t size;
} FontFile;

// Where a face was opened from, for the copies of event shards
typedef struct face_source {
    char *path, *postscript_name;
    int index;
    ASS_FontStream stream;
    FontFile *file;
    int charmap;
} ASS_FaceSource;

static void font_files_free(ASS_Renderer *priv)
{
    FontFile *file = priv->font_files;
    priv->font_files = NULL;
    while (file) {
        FontFile *next = file->next;
        free(file->path);
        free(file->data);
        free(file);
        file = next;
    }
}

static bool read_font_file(FontFile *file, const char *path)
{
    FILE *fp = ass_open_file(path, FN_EXTERNAL);
    if (!fp)
        return false;
    long size = fseek(fp, 0, SEEK_END) ? -1 : ftell(fp);
    bool ok = size > 0 && !fseek(fp, 0, SEEK_SET) &&
        (file->data = malloc(size)) &&
        fread(file->data, 1, size, fp) == (size_t) size;
    fclose(fp);
    file->size = size;
    return ok;
}

static bool read_font_stream(FontFile *file, const ASS_FontStream *stream)
{
    file->size = stream->func(stream->priv, NULL, 0, 0);
    return file->size && (file->data = malloc(file->size)) &&
        stream->func(stream->priv, file->data, 0, file->size) == file->size;
}

/**
 * \brief Read a font into memory once
 * \param stream read from this if it has a function, and from path otherwise
 */
static FontFile *load_font_file(ASS_Renderer *priv, const char *path,
                                const ASS_FontStream *stream)
{
    void *stream_priv = stream->func ? stream->priv : NULL;
    for (FontFile *file = priv->font_files; file; file = file->next)
        if (file->stream_priv == stream_priv && (stream_priv || !strcmp(file->path, path)))
            return file;

    FontFile *file = calloc(1, sizeof(*file));
    if (!file)
        return NULL;
    file->stream_priv = stream_priv;
    if (!(stream->func ? read_font_stream(file, stream) : read_font_file(file, path)) ||
            !(file->path = strdup(path))) {
        free(file->data);
        free(file);
        return NULL;
    }
    file->next = priv->font_files;
    priv->font_files = file;
    return file;
}

/**
 * \brief Let event shards copy the faces opened so far
 * Called on the thread of the main renderer while no shard renders. Reads the
 * files here, so that the other threads do no file access, which Emscripten
 * would proxy to the thread waiting for them, and do not call font providers.
 */
void ass_fonts_share(ASS_Renderer *priv)
{
    for (ASS_Font *font = priv->fonts; font; font = font->next) {
        if (!font->sources)
            continue;
        for (int i = font->n_shared; i < font->n_faces; i++) {
            ASS_FaceSource *source = &font->sources[i];
            if (source->path && !ass_font_stream_is_memory(&source->stream))
                source->file = load_font_file(priv, source->path, &source->stream);
        }
        font->n_shared = font->n_faces;
        for (int i = 0; i < font->n_faces; i++) {
            FT_CharMap charmap = font->faces[i]->charmap;
            font->sources[i].charmap = charmap ? FT_Get_Charmap_Index(charmap) : -1;
        }
    }
}

/**
 * \brief Forget the fonts of the current font selector
 * The fonts of all shards must be gone.
 */
void ass_fonts_unshare(ASS_Renderer *priv)
{
    priv->fonts = NULL;
    font_files_free(priv);
}

static FT_Face open_shared_face(ASS_Font *font, const ASS_FaceSource *source)
{
    if (ass_font_stream_is_memory(&source->stream)) {
        ASS_FontStream stream = source->stream;
        return ass_face_stream(font->library, font->ftlibrary, source->path,
                               &stream, source->index);
    }

    FontFile *file = source->file;
    FT_Face face;
    if (!file || FT_New_Memory_Face(font->ftlibrary, file->data, file->size,
                                    FFMAX(source->index, 0), &face))
        return NULL;
    if (source->index >= 0 || face->num_faces == 1)
        return face;

    // See ass_face_open()
    int n_faces = face->num_faces;
    for (int i = 0;;) {
        const char *name = FT_Get_Postscript_Name(face);
        if (name && source->postscript_name && !strcmp(name, source->postscript_name))
            return face;
        FT_Done_Face(face);
        if (++i >= n_faces || FT_New_Memory_Face(font->ftlibrary, file->data,
                                                 file->size, i, &face))
            return NULL;
    }
}

static bool set_face(ASS_Font *font, int uid, FT_Face face)
{
    int i = font->n_faces;
    font->faces[i] = face;
    font->faces_uid[i] = uid;
    font->faces_arabic_charset[i] = detect_arabic_charset(face);
    init_symbol_cache(face, &font->faces_symbol_cache[i]);
    if (!ass_create_hb_font(font, i)) {
        FT_Done_Face(face);
        font->faces[i] = NULL;
        return false;
    }
    font->faces_cmap_cache[i] = calloc(ASS_FONT_CMAP_CACHE_SIZE, sizeof(AssCmapEntry));
    return true;
}

/**
 * \brief Open the faces that the font of the main renderer has
 * FT_Face is not thread-safe, so an event shard opens its own. They have the same
 * order, as the first face with a glyph is used.
 * \return false if the event has to be rendered by the main renderer
 */
static bool copy_faces(ASS_Font *font)
{
    const ASS_Font *main = font->main;
    if (!main->sources)
        return false;
    while (font->n_faces < main->n_shared) {
        int i = font->n_faces;
        FT_Face face = open_shared_face(font, &main->sources[i]);
        if (!face)
            return false;
        ass_charmap_magic(font->library, face);
        set_font_metrics(face);
        if (!set_face(font, main->faces_uid[i], face))
            return false;
        font->n_faces++;
    }

    for (int i = 0; i < font->n_faces; i++) {
        FT_Face face = font->faces[i];
        int charmap = main->sources[i].charmap;
        if (charmap < 0 || charmap >= face->num_charmaps ||
                face->charmap == face->charmaps[charmap])
            continue;
        FT_Set_Charmap(face, face->charmaps[charmap]);
        if (font->faces_cmap_cache[i])
            memset(font->faces_cmap_cache[i], 0,
                   ASS_FONT_CMAP_CACHE_SIZE * sizeof(AssCmapEntry));
    }
    return true;
}

static void set_source(ASS_Font *font, const char *path, const char *postscript_name,
                       int index, const ASS_FontStream *stream)
{
    if (!font->sources)
        return;
    font->sources[font->n_faces] = (ASS_FaceSource) {
        .path = strdup(path),
        .postscript_name = postscript_name ? strdup(postscript_name) : NULL,
        .index = index,
        .stream = *stream,
    };
}

/**
 * \brief Select a face with the given charcode and add it to ASS_Font
 * \return index of the new face in font->faces, -1 if failed
 */
static int add_face(ASS_FontSelector *fontsel, ASS_Font *font, uint32_t ch)
{
    char *path;
    char *postscript_name = NULL;
    int i, index, uid = 0;
    ASS_FontStream stream = { NULL, NULL };
    FT_Face face = NULL;
    struct hb_font_t *hb_font = NULL;
    uint8_t arabic_charset = 0;
    bool metrics_set = false;
    int ret = -1;

    if (font->n_faces == ASS_FONT_MAX_FACES)
        return -1;

    path = ass_font_select(fontsel, font, &index,
            &postscript_name, &uid, &stream, ch);

    if (!path)
        return -1;

    for (i = 0; i < font->n_faces; i++) {
        if (font->faces_uid[i] == uid) {
            ass_msg(font->library, MSGL_INFO,
                    "Got a font face that already is available! Skipping.");
            return i;
        }
    }

    if (ass_fontselect_get_shared_face(fontsel, uid, &face, &hb_font,
                                   &arabic_charset, &metrics_set)) {
        if (!metrics_set) {
            set_font_metrics(face);
            arabic_charset = detect_arabic_charset(face);
        }
        font->faces[font->n_faces] = face;
        font->faces_uid[font->n_faces] = uid;
        font->faces_arabic_charset[font->n_faces] = arabic_charset;
        init_symbol_cache(face, &font->faces_symbol_cache[font->n_faces]);
        if (hb_font) {
            font->hb_fonts[font->n_faces] = hb_font;
            if (!metrics_set)
                ass_fontselect_set_shared_face(fontsel, uid, face, hb_font,
                                               arabic_charset);
        } else {
            if (!ass_create_hb_font(font, font->n_faces)) {
                FT_Done_Face(face);
                goto fail;
            }
            ass_fontselect_set_shared_face(fontsel, uid, face,
                                           font->hb_fonts[font->n_faces],
                                           arabic_charset);
        }
        font->faces_cmap_cache[font->n_faces] =
            calloc(ASS_FONT_CMAP_CACHE_SIZE, sizeof(AssCmapEntry));
        report_face_opened(font, uid, face);
        set_source(font, path, postscript_name, index, &stream);
        return font->n_faces++;
    }

    if (stream.func) {
        face = ass_face_stream(font->library, font->ftlibrary, path,
                               &stream, index);
    } else {
        face = ass_face_open(font->library, font->ftlibrary, path,
                             postscript_name, index);
    }

    if (!face)
        return -1;

    report_face_opened(font, uid, face);

    ass_charmap_magic(font->library, face);
    set_font_metrics(face);

    if (!set_face(font, uid, face))
        return -1;
    ass_fontselect_set_shared_face(fontsel, uid, face,
                                   font->hb_fonts[font->n_faces],
                                   font->faces_arabic_charset[font->n_faces]);
    set_source(font, path, postscript_name, index, &stream);

    ret = font->n_faces++;

fail:
    return ret;
}

static ASS_Font *find_main_font(ASS_Renderer *shard, const ASS_FontDesc *desc)
{
    for (ASS_Font *font = shard->shard_parent->fonts; font; font = font->next)
        if (ass_string_equal(font->desc.family, desc->family) &&
                font->desc.bold == desc->bold && font->desc.italic == desc->italic &&
                font->desc.vertical == desc->vertical)
            return font;
    return NULL;
}

/**
 * \brief Create a new ASS_Font according to "desc" argument
 */
ASS_Font *ass_font_new(ASS_Renderer *render_priv, ASS_FontDesc *desc)
{
    Cache *cache = render_priv->cache.font_cache;
    if (render_priv->defer_fonts && !ass_cache_peek(cache, desc) &&
            (!render_priv->shard_parent || !find_main_font(render_priv, desc))) {
        render_priv->fonts_deferred = true;
        return NULL;
    }
    ASS_Font *font = ass_cache_get(cache, desc, render_priv);
    if (!font)
        return NULL;
    if (font->library)
        return font;
    return NULL;
}

size_t ass_font_construct(void *key, void *value, void *priv)
{
    ASS_Renderer *render_priv = priv;
    ASS_FontDesc *desc = key;
    ASS_Font *font = value;

    font->renderer = render_priv;
    font->library = render_priv->library;
    font->ftlibrary = render_priv->ftlibrary;
    font->n_faces = 0;
    memset(font->faces_cmap_cache, 0, sizeof(font->faces_cmap_cache));
    memset(font->faces_symbol_cache, 0, sizeof(font->faces_symbol_cache));
    font->mb_iconv = NULL;
    font->missing_cache_epoch = ass_fontselect_epoch(render_priv->fontselect);
    font->missing_cache = NULL;
    font->missing_cache_cap = 0;
    font->missing_cache_count = 0;
    font->desc.family = desc->family;
    font->desc.bold = desc->bold;
    font->desc.italic = desc->italic;
    font->desc.vertical = desc->vertical;

    font->main = font->next = NULL;
    font->n_shared = 0;
    font->sources = NULL;

    if (render_priv->shard_parent) {
        font->main = find_main_font(render_priv, desc);
        if (!font->main)
            font->library = NULL;
        return 1;
    }

    font->sources = calloc(ASS_FONT_MAX_FACES, sizeof(*font->sources));
    int error = add_face(render_priv->fontselect, font, 0);
    if (error == -1) {
        font->library = NULL;
        return 1;
    }
    font->next = render_priv->fonts;
    render_priv->fonts = font;
    return 1;
}

void ass_face_set_size(FT_Face face, double size)
{
    FT_Size_RequestRec rq;
    memset(&rq, 0, sizeof(rq));
    rq.type = FT_SIZE_REQUEST_TYPE_REAL_DIM;
    rq.width = 0;
    rq.height = double_to_d6(size);
    rq.horiResolution = rq.vertResolution = 0;
    FT_Request_Size(face, &rq);
}

bool ass_face_is_postscript(FT_Face face)
{
    PS_FontInfoRec postscript_info;
    return !FT_Get_PS_Font_Info(face, &postscript_info);
}

/**
 * \brief Get face weight
 **/
int ass_face_get_weight(FT_Face face)
{
    TT_OS2 *os2 = FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    FT_UShort os2Weight = os2 ? os2->usWeightClass : 0;
    switch (os2Weight) {
    case 0:
        return 300 * !!(face->style_flags & FT_STYLE_FLAG_BOLD) + 400;
    case 1:
        return 100;
    case 2:
        return 200;
    case 3:
        return 300;
    case 4:
        return 350;
    case 5:
        return 400;
    case 6:
        return 600;
    case 7:
        return 700;
    case 8:
        return 800;
    case 9:
        return 900;
    default:
        return os2Weight;
    }
}

static FT_Long fsSelection_to_style_flags(uint16_t fsSelection)
{
    FT_Long ret = 0;

    if (fsSelection & 1)
        ret |= FT_STYLE_FLAG_ITALIC;
    if (fsSelection & (1 << 5))
        ret |= FT_STYLE_FLAG_BOLD;

    return ret;
}

FT_Long ass_face_get_style_flags(FT_Face face)
{
    // If we have an OS/2 table, compute this ourselves, since FreeType
    // will mix in some flags that GDI ignores.
    TT_OS2 *os2 = FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    if (os2)
        return fsSelection_to_style_flags(os2->fsSelection);

    return face->style_flags;
}

/**
 * \brief Get maximal font ascender and descender.
 **/
void ass_font_get_asc_desc(ASS_Font *font, int face_index,
                           int *asc, int *desc)
{
    FT_Face face = font->faces[face_index];
    int y_scale = face->size->metrics.y_scale;
    *asc  = FT_MulFix(face->ascender, y_scale);
    *desc = FT_MulFix(-face->descender, y_scale);
}

/**
 * Slightly embold a glyph without touching its metrics
 */
static void ass_glyph_embolden(FT_GlyphSlot slot)
{
    int str;

    if (slot->format != FT_GLYPH_FORMAT_OUTLINE)
        return;

    str = FT_MulFix(slot->face->units_per_EM,
                    slot->face->size->metrics.y_scale) / 64;

    FT_Outline_Embolden(&slot->outline, str);
}

/**
 * Slightly italicize a glyph
 */
static void ass_glyph_italicize(FT_Face face)
{
    FT_Matrix xfrm = {
        .xx = 0x10000L,
        .yx = 0x00000L,
        .xy = ass_face_is_postscript(face)
            ? 0x02d24L /* tan(10 deg) */
            : 0x05700L /* matches GDI; effectively tan(18.77 deg) */,
        .yy = 0x10000L,
    };

    FT_Outline_Transform(&face->glyph->outline, &xfrm);
}

static inline uint32_t missing_hash(uint32_t symbol)
{
    uint32_t h = symbol * 0x9E3779B1u;
    return h ^ (h >> 16);
}

#define MISSING_CACHE_INIT_CAP 64u
#define MISSING_CACHE_MAX_CAP  16384u

/**
 * \brief Check if no font has the symbol, as far as it is known already
 */
static bool is_missing(const ASS_Font *font, uint32_t symbol, uint32_t epoch)
{
    if (font->missing_cache_epoch != epoch || !font->missing_cache_cap)
        return false;
    uint32_t mask = font->missing_cache_cap - 1;
    for (uint32_t pos = missing_hash(symbol) & mask; font->missing_cache[pos];
            pos = (pos + 1) & mask)
        if (font->missing_cache[pos] == symbol)
            return true;
    return false;
}

/**
 * \brief Get glyph and face index
 * Finds a face that has the requested codepoint and returns both face
 * and glyph index.
 */
uint32_t ass_font_get_face_gid(ASS_Font *font, int face_index, uint32_t symbol)
{
    AssCmapEntry *cache = font->faces_cmap_cache[face_index];
    unsigned slot = (symbol * 2654435761u) >> 24;
    if (cache && symbol != 0 && cache[slot].sym == symbol)
        return cache[slot].gid;

    FT_Face face = font->faces[face_index];
    uint32_t mapped = ass_font_index_magic_cached(font, face_index, symbol);
    uint32_t gid = mapped ? FT_Get_Char_Index(face, mapped) : 0;
    if (cache && symbol != 0) {
        cache[slot].sym = symbol;
        cache[slot].gid = gid;
    }
    return gid;
}

int ass_font_get_index(ASS_FontSelector *fontsel, ASS_Font *font,
                       uint32_t symbol, int *face_index, int *glyph_index)
{
    int index = 0;
    int i;
    FT_Face face = 0;

    *glyph_index = 0;

    if (symbol < 0x20) {
        *face_index = 0;
        return 0;
    }
    if (font->main && !copy_faces(font)) {
        font->renderer->fonts_deferred = true;
        *face_index = 0;
        return 0;
    }
    if (font->n_faces == 0) {
        *face_index = 0;
        return 0;
    }

    for (i = 0; i < font->n_faces && index == 0; ++i) {
        index = ass_font_get_face_gid(font, i, symbol);
        if (index)
            *face_index = i;
    }

    if (index == 0 && font->renderer->defer_fonts) {
        if (!is_missing(font->main ? font->main : font, symbol,
                        ass_fontselect_epoch(fontsel)))
            font->renderer->fonts_deferred = true;
        *face_index = 0;
        return 0;
    }

    if (index == 0) {
        uint32_t epoch = ass_fontselect_epoch(fontsel);
        if (font->missing_cache_epoch != epoch) {
            if (font->missing_cache)
                memset(font->missing_cache, 0,
                       font->missing_cache_cap * sizeof(uint32_t));
            font->missing_cache_count = 0;
            font->missing_cache_epoch = epoch;
        }
        if (font->missing_cache_cap > 0) {
            uint32_t mask = font->missing_cache_cap - 1;
            uint32_t pos = missing_hash(symbol) & mask;
            while (font->missing_cache[pos] != 0) {
                if (font->missing_cache[pos] == symbol) {
                    if (font->library->font_diagnostics.glyph_missing)
                        font->library->font_diagnostics.glyph_missing(
                            font->library->font_diagnostics_data, symbol,
                            font->desc.family.str, font->desc.bold,
                            font->desc.italic);
                    *face_index = 0;
                    *glyph_index = 0;
                    return 0;
                }
                pos = (pos + 1) & mask;
            }
        }

        int face_idx;
        ass_msg(font->library, MSGL_INFO,
                "Glyph 0x%X not found, selecting one more "
                "font for (%.*s, %d, %d)", symbol, (int) font->desc.family.len, font->desc.family.str,
                font->desc.bold, font->desc.italic);
        face_idx = *face_index = add_face(fontsel, font, symbol);
        if (face_idx >= 0) {
            face = font->faces[face_idx];
            index = ass_font_index_magic_cached(font, face_idx, symbol);
            if (index)
                index = FT_Get_Char_Index(face, index);
            if (index == 0 && face->num_charmaps > 0) {
                int i;
                FT_CharMap saved_cmap = face->charmap;
                ass_msg(font->library, MSGL_WARN,
                    "Glyph 0x%X not found, broken font? Trying all charmaps", symbol);
                if (font->faces_cmap_cache[face_idx])
                    memset(font->faces_cmap_cache[face_idx], 0,
                           ASS_FONT_CMAP_CACHE_SIZE * sizeof(AssCmapEntry));
                for (i = 0; i < face->num_charmaps; i++) {
                    FT_Set_Charmap(face, face->charmaps[i]);
                    index = ass_font_index_magic_cached(font, face_idx, symbol);
                    if (index)
                        index = FT_Get_Char_Index(face, index);
                    if (index) break;
                }
                if (index == 0 && saved_cmap)
                    FT_Set_Charmap(face, saved_cmap);
            }
            if (index == 0) {
                ass_msg(font->library, MSGL_ERR,
                        "Glyph 0x%X not found in font for (%.*s, %d, %d)",
                        symbol, (int) font->desc.family.len, font->desc.family.str, font->desc.bold,
                        font->desc.italic);
            }
        }
        // No face has it: insert into lazily allocated, growable open-addressed hash set.
        if (index == 0) {
            if (font->missing_cache_cap == 0 ||
                (font->missing_cache_count + 1) * 10 >= font->missing_cache_cap * 7) {
                uint32_t new_cap = font->missing_cache_cap
                    ? font->missing_cache_cap * 2 : MISSING_CACHE_INIT_CAP;
                if (new_cap <= MISSING_CACHE_MAX_CAP) {
                    uint32_t *new_tbl = calloc(new_cap, sizeof(uint32_t));
                    if (new_tbl) {
                        uint32_t nmask = new_cap - 1;
                        for (uint32_t k = 0; k < font->missing_cache_cap; k++) {
                            uint32_t v = font->missing_cache[k];
                            if (v) {
                                uint32_t p = missing_hash(v) & nmask;
                                while (new_tbl[p])
                                    p = (p + 1) & nmask;
                                new_tbl[p] = v;
                            }
                        }
                        free(font->missing_cache);
                        font->missing_cache = new_tbl;
                        font->missing_cache_cap = new_cap;
                    }
                }
            }
            if (font->missing_cache &&
                font->missing_cache_count * 10 < font->missing_cache_cap * 8) {
                uint32_t mask = font->missing_cache_cap - 1;
                uint32_t pos = missing_hash(symbol) & mask;
                while (font->missing_cache[pos] != 0 &&
                       font->missing_cache[pos] != symbol)
                    pos = (pos + 1) & mask;
                if (font->missing_cache[pos] == 0) {
                    font->missing_cache[pos] = symbol;
                    font->missing_cache_count++;
                }
            }
            if (font->library->font_diagnostics.glyph_missing)
                font->library->font_diagnostics.glyph_missing(
                    font->library->font_diagnostics_data, symbol,
                    font->desc.family.str, font->desc.bold, font->desc.italic);
        }
    }

    // FIXME: make sure we have a valid face_index. this is a HACK.
    *face_index  = FFMAX(*face_index, 0);
    *glyph_index = index;

    return 1;
}

/**
 * \brief Get a glyph
 * \param ch character code
 **/
bool ass_font_get_glyph(ASS_Font *font, int face_index, int index,
                        ASS_Hinting hinting)
{
    FT_Int32 flags = FT_LOAD_NO_BITMAP | FT_LOAD_IGNORE_GLOBAL_ADVANCE_WIDTH
            | FT_LOAD_IGNORE_TRANSFORM;
    switch (hinting) {
    case ASS_HINTING_NONE:
        flags |= FT_LOAD_NO_HINTING;
        break;
    case ASS_HINTING_LIGHT:
        flags |= FT_LOAD_FORCE_AUTOHINT | FT_LOAD_TARGET_LIGHT;
        break;
    case ASS_HINTING_NORMAL:
        flags |= FT_LOAD_FORCE_AUTOHINT;
        break;
    case ASS_HINTING_NATIVE:
        break;
    }

    FT_Face face = font->faces[face_index];
    FT_Error error = FT_Load_Glyph(face, index, flags);
    if (error) {
        ass_msg(font->library, MSGL_WARN, "Error loading glyph, index %d",
                index);
        return false;
    }

    FT_Long style_flags = ass_face_get_style_flags(face);
    int italicize = !(style_flags & FT_STYLE_FLAG_ITALIC) && (font->desc.italic > 55);
    int embolden = !(style_flags & FT_STYLE_FLAG_BOLD) &&
        font->desc.bold > ass_face_get_weight(face) + 150;
    if (italicize)
        ass_glyph_italicize(face);
    if (embolden)
        ass_glyph_embolden(face->glyph);
    if ((italicize || embolden) && font->library->font_diagnostics.glyph_simulated)
        font->library->font_diagnostics.glyph_simulated(
            font->library->font_diagnostics_data, font->faces_uid[face_index],
            index, embolden, italicize);
    return true;
}

/**
 * \brief Deallocate ASS_Font internals
 **/
void ass_font_clear(ASS_Font *font)
{
    int i;
    for (i = 0; i < font->n_faces; ++i) {
        if (font->hb_fonts[i])
            hb_font_destroy(font->hb_fonts[i]);
        free(font->faces_cmap_cache[i]);
        font->faces_cmap_cache[i] = NULL;
        if (font->faces[i])
            FT_Done_Face(font->faces[i]);
        if (font->sources) {
            free(font->sources[i].path);
            free(font->sources[i].postscript_name);
        }
    }
    free(font->sources);
    if (!font->main && font->library)
        for (ASS_Font **p = &font->renderer->fonts; *p; p = &(*p)->next)
            if (*p == font) {
                *p = font->next;
                break;
            }
    ass_font_iconv_free(font);
    free(font->missing_cache);
    font->missing_cache = NULL;
    font->missing_cache_cap = 0;
    font->missing_cache_count = 0;
    free((char *) font->desc.family.str);
}

/**
 * \brief Convert glyph into ASS_Outline according to decoration flags
 **/
bool ass_get_glyph_outline(ASS_Outline *outline, int32_t *advance,
                           FT_Face face, FT_Face primary_face, unsigned flags)
{
    int32_t y_scale = primary_face->size->metrics.y_scale;
    int32_t adv = face->glyph->advance.x;
    if (flags & DECO_ROTATE)
        adv = d16_to_d6(face->glyph->linearVertAdvance);
    *advance = adv;

    int n_lines = 0;
    int32_t line_y[2][2];
    if (adv > 0 && (flags & DECO_UNDERLINE)) {
        TT_Postscript *ps = FT_Get_Sfnt_Table(primary_face, ft_sfnt_post);
        if (ps && ps->underlinePosition <= 0 && ps->underlineThickness > 0) {
            int64_t pos  = ((int64_t) ps->underlinePosition  * y_scale + 0x8000) >> 16;
            int64_t size = ((int64_t) ps->underlineThickness * y_scale + 0x8000) >> 16;
            pos = -pos - (size >> 1);
            if (pos >= -OUTLINE_MAX && pos + size <= OUTLINE_MAX) {
                line_y[n_lines][0] = pos;
                line_y[n_lines][1] = pos + size;
                n_lines++;
            }
        }
    }
    if (adv > 0 && (flags & DECO_STRIKETHROUGH)) {
        TT_OS2 *os2 = FT_Get_Sfnt_Table(primary_face, FT_SFNT_OS2);
        if (os2 && os2->yStrikeoutPosition >= 0 && os2->yStrikeoutSize > 0) {
            int64_t pos  = ((int64_t) os2->yStrikeoutPosition * y_scale + 0x8000) >> 16;
            int64_t size = ((int64_t) os2->yStrikeoutSize     * y_scale + 0x8000) >> 16;
            pos = -pos - (size >> 1);
            if (pos >= -OUTLINE_MAX && pos + size <= OUTLINE_MAX) {
                line_y[n_lines][0] = pos;
                line_y[n_lines][1] = pos + size;
                n_lines++;
            }
        }
    }

    assert(face->glyph->format == FT_GLYPH_FORMAT_OUTLINE);
    FT_Outline *source = &face->glyph->outline;
    if (!source->n_points && !n_lines) {
        ass_outline_clear(outline);
        return true;
    }

    size_t max_points = 2 * source->n_points + 4 * n_lines;
    size_t max_segments = source->n_points + 4 * n_lines;
    if (!ass_outline_alloc(outline, max_points, max_segments))
        return false;

    if (!ass_outline_convert(outline, source))
        goto fail;

    if (flags & DECO_ROTATE) {
        TT_OS2 *os2 = FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
        int64_t desc = 0;
        if (os2) {
            desc = ((int64_t) os2->sTypoDescender * face->size->metrics.y_scale + 0x8000) >> 16;
            if (llabs(desc) > 2 * OUTLINE_MAX)
                goto fail;
        }
        int64_t dv = face->glyph->metrics.vertAdvance + desc;
        if (llabs(dv) > 2 * OUTLINE_MAX)
            goto fail;
        ASS_Vector offs = { dv, -desc };
        if (!ass_outline_rotate_90(outline, offs))
            goto fail;
    }

    if (!n_lines)
        return true;
    FT_Orientation dir = FT_Outline_Get_Orientation(source);
    int iy = (dir == FT_ORIENTATION_TRUETYPE ? 0 : 1);
    for (int i = 0; i < n_lines; i++)
        ass_outline_add_rect(outline, 0, line_y[i][iy], adv, line_y[i][iy ^ 1]);
    return true;

fail:
    ass_outline_free(outline);
    return false;
}
