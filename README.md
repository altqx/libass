libass [![Coverity scan build status](https://scan.coverity.com/projects/3531/badge.svg)](https://scan.coverity.com/projects/3531) [![Build status](https://github.com/libass/libass/actions/workflows/ghci.yml/badge.svg?branch=master&event=push)](https://github.com/libass/libass/actions/workflows/ghci.yml?query=branch%3Amaster+event%3Apush)
======
libass is a portable subtitle renderer for the ASS/SSA (Advanced Substation Alpha/Substation Alpha) subtitle format. It is mostly compatible with VSFilter.

About this fork
===============
This is [altqx/libass](https://github.com/altqx/libass), a fork of upstream libass that feeds native and WebAssembly consumers (e.g. [AkariSub](https://github.com/altqx/akarisub) and HikariSub). It tracks upstream `master` (currently merged through `92538c3`) and adds performance work and a few fork-only APIs. **The performance work preserves rendering output**: every change is checked frame by frame against the fork before it on x86-64, arm64 and wasm32 (0-diff bit-exact across all paths, with `<= 1/255` rounding tolerance only on the separable rank-1 solid-rectangle blur path).

An older fork change parses event text by grapheme cluster. It renders as upstream libass does: a cluster never takes in an override block (`{...}`) or an escape (`\N`, `\n`, `\h`, `\{`, `\}`), even right after a character with Grapheme_Cluster_Break=Prepend (U+0600-U+0605, U+06DD, U+070F, U+08E2, U+110BD). The cases (combining marks, Indic and Thai clusters, ZWJ sequences, regional indicator flags, conjoining Hangul jamo, clusters longer than 32 codepoints, and tags, escapes, tabs and drawings after combining marks and Prepend characters) are in `compare/fork-test`.

Performance against upstream `60679ac`. Times are the minimum render-loop thread CPU time over 9-56 interleaved runs, pinned to one core. Machine: x86-64, Ryzen 5 5600, gcc 16.2, `-O3`:

| Workload | upstream | fork | change |
|---|---:|---:|---:|
| Full anime episode, heavy typesetting, 34,692 frames at 1080p | 9.33 s | 4.50 s | 2.07x faster |
| Same episode, 3,000 sampled frames at 720p | 854 ms | 554 ms | 1.54x faster |
| Opening sequence, 192 frames | 39.1 ms | 22.5 ms | 1.74x faster |
| Synthetic stress script, 2,000 sampled frames | 4.66 s | 2.78 s | 1.68x faster |
| Synthetic stress script, 1,464 consecutive frames | 965 ms | 786 ms | 1.23x faster |
| libass `compare` tests | 52.2 / 2.31 ms | 51.9 / 2.30 ms | neutral |
| Bytes allocated while rendering the full episode | 7.54 GB | 3.38 GB | -55% |
| `ass_renderer_init` + `ass_renderer_done` | 1.17 ms | 8.3 µs | about 140x faster |
| `ass_set_frame_size` with empty caches | 666 µs | 0.03 µs | effectively free |

Re-checked after merging upstream `2e16911` (including HarfBuzz font/shape-plan reuse and packed scalar cache hashing) on the same machine (Ryzen 5 5600, gcc 16.2, `-O3`; identical frame hashes across upstream, fork serial, and 6-thread dispatch):

| Workload | upstream `2e16911` | fork (serial) | fork (6 threads) | change (6T vs upstream) |
|---|---:|---:|---:|---:|
| `ass_renderer_init` + `ass_renderer_done` | 1.51 ms | 6.03 µs | 5.74 µs | about 260x faster |
| `ass_set_frame_size` with empty caches | 133 µs | 0.012 µs | 0.012 µs | effectively free |
| 4,000-event track, 800 frames at 1080p | 241 ms | 237 ms | 199 ms | 1.21x faster |
| Heavy 48-event moving + blurred + vector-clipped, 400 frames at 1080p | 494 ms (p50 0.84 ms) | 489 ms (p50 0.83 ms) | 381 ms (p50 0.52 ms) | 1.30x total (1.63x p50) |
| Heavy 48-event, 720p storage to 1080p frame, 400 frames | 495 ms (p50 0.82 ms) | 489 ms (p50 0.80 ms) | 387 ms (p50 0.53 ms) | 1.28x total (1.56x p50) |
| Heavy 48-event, 1080p storage to 4K frame, 400 frames | 1.79 s (p50 3.07 ms) | 1.79 s (p50 3.06 ms) | 1.45 s (p50 2.29 ms) | 1.24x total (1.34x p50) |

After merging upstream `92538c3` and adding the next round of optimizations (per-event caching, incremental font/atlas updates, parser/prune/ReadOrder indexing, viewport/clip culling, and WASM SIMD128 blur/hashing), measured on Emscripten WASM SIMD128 (`-O3 -flto -msimd128 --enable-large-tiles`, median of 3 runs; baseline is the fork before each pass — `bc5e380` for core wins and `ebc9827` for subsequent stacked passes):

| Category & Workload | Before | After | Change | Parity |
|---|---:|---:|---:|:---:|
| **Per-event render cache:** 100 Arabic `\fad(5000,0)` (40f) | 116.0 ms | 0.7 ms | **155x faster** | 0 diff |
| **Per-event render cache:** 100 static Arabic / English + 1 moving dot | 117.0 / 131.8 ms | 0.9 / 1.4 ms | **134x / 93x faster** | 0 diff |
| **Per-event render cache:** 300 colliding `\an2 \fad` (30f) | 209.5 ms | 4.4 ms | **48x faster** | 0 diff |
| **Per-event render cache:** color/alpha `\t` (150 lines) | 3.70–3.82 ms/f | 0.046–0.051 ms/f | **75x–80x faster** | 0 diff |
| **Per-event render cache:** karaoke `\k`/`\kf`/`\ko` (Latin/CJK/Arabic) | 3.67–7.94 ms/f | 0.094–0.152 ms/f | **28x–84x faster** | 0 diff |
| **Per-event render cache:** subpixel-phase `\move` (int / subpx / Arabic) | 2.53–3.38 ms/f | 0.016–0.699 ms/f | **3.6x–205x faster** | 0 diff |
| **Per-event render cache:** static `\clip` / `\iclip`+\fad / `BorderStyle=4` | 0.021–0.045 ms/f | 0.001–0.003 ms/f | **13x–30x faster** | 0 diff |
| **Atlas packing:** 18 static 4K blurred banners + 1 moving dot (steady) | 2.18 ms/f · 26.3 MB/f | 0.0049 ms/f · 0.11 MB/f | **446x CPU · 249x less upload** | 0 diff |
| **Atlas packing:** 2,000 identical particles (bitmap dedup) | 2.17 ms/f · 25.2 MB | 0.088 ms/f · 0.071 MB | **25x CPU · 353x less VRAM** | 0 diff |
| **Atlas packing:** 3,000 unique images (`pad=1`, cell-by-cell emit) | 5.88 ms/f | 1.74 ms/f | **3.4x faster** | 0 diff |
| **Font selection:** 50–100 styles sharing WOFF2 / CJK TTC (`FT_Face` + `hb_font_t`) | 43.8–338.5 ms | 0.090–0.864 ms | **392x–487x faster** | 0 diff |
| **Font selection:** incremental `ass_set_fonts` (50 WOFF2 / 200 TTF, 1 by 1) | 3797 / 149.8 ms | 148.6 / 8.51 ms | **25.5x / 17.6x faster** | 0 diff |
| **Font selection:** incremental Fontconfig (`+1` at 100 fonts / 100 wave) | 29.6 / 497.1 ms | 0.518 / 61.3 ms | **57x / 8.1x faster** | 0 diff |
| **Font selection:** growable missing-glyph negative cache (500–1,000 cps) | 41.3–90.0 ms | 0.713–0.938 ms | **58x–96x faster** | 0 diff |
| **Font selection:** O(1) name hash + Fontconfig subst cache (500 fonts) | 6.79–16.2 ms | 0.582–0.897 ms | **11.7x–18.1x faster** | 0 diff |
| **Parser & streaming:** `ass_process_chunk` hybrid `ReadOrder` (neg / sparse / seq) | 40.2–246.3 ms | 0.20–30.2 ms | **2.3x–357x faster** | 0 diff |
| **Parser & streaming:** `ass_prune_events` O(1) prefix advance (100k–250k) | 629–738 ms | 3.50–14.4 ms | **51x–180x faster** | 0 diff |
| **Parser & streaming:** `ass_read_memory` 250k lines (30 MiB, UTF-8 / raw) | 401–403 ms | 67.0–69.8 ms | **5.8x–6.0x faster** | 0 diff |
| **Parser & streaming:** 20 MiB `[Fonts]` UU-decode (`extract=0` / `extract=1`) | 40.2 / 40.9 ms | 4.46 / 25.2 ms | **9.0x / 1.6x faster** | 0 diff |
| **Event selection:** 250k unsorted/interleaved events (`event_blocks` radix) | 1.053 ms/f | 0.0024 ms/f | **439x faster** | 0 diff |
| **Culling & clipping:** off-screen 3k-curve `\p1` / 3D perspective rotation | 69.2 / 1401 ms | 2.45 / 116.1 ms | **28x / 12.1x** (fixes OOM drops) | 0 diff |
| **Culling & clipping:** 4K giant partial diagonal `\clip` (tight window) | 0.779 ms/f · 135.7 MB | 0.036 ms/f · 130 KB | **21.5x · 1,044x less cache RAM** | 0 diff |
| **Drawing & tags:** 5k-curve `ass_drawing_parse` / 74 KB `\clip` `tags_cache` | 37.9 / 175.5 ms | 13.2 / 85.8 ms | **2.9x / 2.1x faster** | 0 diff |
| **Blur & shadow:** 4K solid-rect `\blur` 1→40 (rank-1) / 4K text `\blur30` (SIMD) | 8.79 / 0.701 ms/f | 1.08 / 0.463 ms/f | **8.1x / 1.5x** (`2.6x` micro) | `<=1/255` / 0 diff |
| **Collisions & shaping:** 2,000 colliding events / uncached multi-font text | 11.18 / 6.12 ms/f | 1.01 / 3.89 ms/f | **11.1x / 1.57x faster** | 0 diff |
| **4-thread WASM dispatch:** MT `event_cache` starvation / raster / `\iclip` / >64 runs | 0.153–11.03 ms/f | 0.061–6.73 ms/f | **1.6x–2.5x faster (4T)** | 0 diff |

The main changes are listed below; each commit message has its details and measurements:

- **Per-event render cache:** an 8192-slot 4-way set-associative cache on `ASS_Renderer` caches pre-collision bitmaps and metadata for `STATIC`, `\fad`/`\fade`, color/alpha-only `\t`, karaoke (`\k`/`\kf`/`\K`/`\ko`/`\kt`), subpixel-phase `\move`/`Banner`/`Scroll`, and ref-counted static `\clip`/`\iclip`/`BorderStyle=4` events, with stale-first eviction in `check_cache_limits` and content-addressed invalidation on event/style/track/font/renderer edits.
- **Event selection & collisions:** per-64-event block summaries (extended with prefix-max binary search, Start-sorted radix indexing for unsorted/interleaved tracks, and outlier partitioning for watermarks) skip inactive events regardless of track length, and `fix_collisions` uses 128 modular Y-strip buckets.
- **Font selection & shaping:** `FT_Face` and `hb_font_t` are shared across styles per font `uid`; `ass_set_fonts()` and the Fontconfig provider update incrementally when fonts are appended; an O(1) case-insensitive font-name hash map, Fontconfig substitution cache, growable missing-glyph negative cache, per-face `cmap`/symbol/`iconv_t`/Arabic-charset caches, HarfBuzz font/shape-plan caches, and pure-LTR FriBidi + ASCII/CJK/Arabic grapheme fast paths cut repeated font and shaping overhead.
- **Parsing, streaming & caches:** pre-compiled `Format:` column tables, WASM SIMD128 line scanning, zero-copy `process_text_const` + fast RFC 3629 UTF-8 validation, a hybrid bitmap + open-addressed hash set for `ReadOrder`, O(1) prefix-advance `ass_prune_events` with `event_block_min_end[]`, O(1) style-name hash + MRU cache, zero-copy in-place `[Fonts]` UU-decoding, stored `ass_cache` hashes with bulk `BitmapRef` hashing, and a 1 MiB `tags_cache` entry limit with cached `\clip` outlines.
- **Culling, clipping, drawings & blur:** conservative screen-space off-screen culling and tile-aligned viewport-clipped rasterization (fixing 3D perspective near-plane OOMs), tight event-union windowed `\clip`/`\iclip` rasterization with solid/empty short-circuits, single-pass zero-token-malloc `ass_drawing_parse` with fixed-point decimal fast path, rank-1 separable blur for solid axis-aligned rectangles, tiled WASM SIMD128 blur/pack/shrink kernels, zero-copy composite shadow aliasing, and `\be` early all-zero exit.
- **Incremental atlas & intra-frame parallelism:** `ass_frame_pack_atlas()` retains static pinned pages and repacks only a dynamic zone (reporting dirty row bands via `ass_frame_atlas_dirty_bands`), deduplicates identical bitmaps, and emits cells in a single pass; `ass_set_frame_dispatch` runs independent composite builds, glyph rasterization (`ass_bitmap_construct`), and both `\clip` and `\iclip` masks in parallel (with per-worker blur/rasterizer scratch and `RUN_BATCH_CAPACITY = 512`).
- **Allocations & bitmap kernels:** image nodes and composite bitmap runs are reused across frames, hash tables start small and grow on demand (~14 KiB vs 3 MiB), `fix_outline` and `shift_bitmap` have SSE2/AVX2/NEON/WASM SIMD kernels, and wasm32 calls kernels directly instead of through `call_indirect`.

Fork-only API (declared in `libass/ass.h`):

- `ass_track_events_modified(track, first_eid)`, macro `LIBASS_HAS_TRACK_EVENTS_MODIFIED`. Events changed through the libass API, or appended by hand, are tracked automatically. **If your application writes `Start`/`Duration` of existing events, or inserts or reorders events after rendering has started, call this before the next `ass_render_frame`, or the changed lines may not be shown.** A track must not be rendered by several threads at once until it has been rendered once after a change.
- `ass_frame_pack_atlas(renderer, images, max_size, padding, max_pages)` and `ass_frame_atlas_reset(renderer)`, macro `LIBASS_HAS_FRAME_ATLAS`, plus `ass_frame_atlas_dirty_bands(renderer, out, cap)`, macro `LIBASS_HAS_ATLAS_DIRTY_REGIONS`. They pack a frame's bitmaps into R8 texture pages plus a 32-byte instance per image, so a GPU renderer can draw a frame with one upload and one instanced draw. Unchanged pixels and instances are reported, static pages stay pinned across incremental updates, and `ass_frame_atlas_dirty_bands()` returns the modified horizontal row bands per page so uploaders can update only changed rows.
- `ass_set_font_diagnostics(library, callbacks, data)`, macro `LIBASS_HAS_FONT_DIAGNOSTICS`. Callbacks report which font files and faces the renderer selected (and at which fallback stage), the face index and variation coordinates FreeType opened, synthetic bold and italic, and characters no face covers, so an application can verify font identity instead of trusting a name lookup. Rendering is unchanged.
- `ass_track_splice_events(track, first_eid, n_remove, lines, len)` and `ass_track_reset_layout_state(track)`, macro `LIBASS_HAS_TRACK_SPLICE_EVENTS`. The splice replaces a range of events with events parsed from `Dialogue:` lines, exactly as `ass_read_memory` parses them, and resets collision placement, so an editor can apply a change to a parsed track in microseconds instead of re-parsing the whole script. The next frames are pixel-identical to a fresh parse of the edited script. Malformed lines are dropped as `ass_read_memory` drops them; compare the returned count with the number of lines you passed.
- `ass_track_set_style(track, sid, line, len)`, macro `LIBASS_HAS_TRACK_SET_STYLE`. It re-parses one `Style:` line into an existing style of the same name (as `ass_read_memory` would, including style overrides) and resets collision placement, so a style tweak no longer needs a full parse. Renames, additions and removals still need one.
- `ass_render_events(renderer, track, eids, n_eids, now, flags, detect_change)`, macro `LIBASS_HAS_RENDER_EVENTS`. It renders a frame from only the listed events, placing them as on a fresh track (or not at all with `ASS_RENDER_EVENTS_NO_COLLISIONS`) without touching the placement history `ass_render_frame` keeps. A font collector can render each event alone at its own time instead of whole frames.
- `ass_add_font_ref(library, name, data, size, release, opaque)`, macro `LIBASS_HAS_ADD_FONT_REF`. It registers a memory font without copying it; libass calls `release(opaque)` exactly once when `ass_clear_fonts` or `ass_library_done` drops the font. Applications that feed the same font set to several libraries no longer hold a copy per library.
- `ass_set_frame_dispatch(renderer, dispatch, opaque)`, macro `LIBASS_HAS_FRAME_DISPATCH`. An optional synchronous dispatcher runs independent bitmap composites and vector mask operations on the application's worker pool. Font callbacks, cache updates, collision placement and image ordering stay on the rendering thread.
- `ass_set_frame_threads(renderer, threads)`, macro `LIBASS_HAS_FRAME_THREADS`. With a dispatcher set, costly frames render whole events on up to 8 threads. Each thread uses a renderer of its own with its own caches, an event stays with the caches that hold it, and the limits of `ass_set_cache_limits` apply to all of them together. Frames that gain nothing from it stay on one thread. The output is the same for every number of threads. Fonts are only opened on the rendering thread. Needs C11 atomics, and is not available on Windows.
- `ass_set_glyph_run_callback` is now exported from shared builds.

`LIBASS_VERSION` is `0x01705050`. Upstream uses the same low-byte steps for its own API additions between releases, so detect fork features with the `LIBASS_HAS_*` macros, not with the version number.

Get it
======
See [GitHub releases](https://github.com/libass/libass/releases) for the latest release 0.17.5 (released 2026-06-24).
See the [changelog](https://github.com/libass/libass/blob/master/Changelog) for a detailed list of changes.

Source code is available from our [GitHub repository](https://github.com/libass/libass).

Contact
=======
Please use the [issue tracker](https://github.com/libass/libass/issues?state=open) to report bugs or feature requests.

We have an IRC channel, too. Talk to us on [irc.libera.chat/#libass](https://web.libera.chat/#libass). Note that we cannot be online all the time and we cannot answer IRC questions if you leave the channel. Even if you do not get an immediate response, keep your IRC client open, and we will eventually get back to you.

Building
========

libass offers two build systems to choose from: Autotools and Meson.

Autotools is preferred for development since it integrates with our testing
infrastructure and is feature-complete on all platforms supported by Autotools.  
If you are packaging libass for distribution, Autotools is recommended;
when packaging for Windows Meson should work equally well.

Meson lacks integration with testing infrastructure, but works otherwise well on
Windows. It is suited for static-only builds on any platform well supported by
Meson and as a Meson subproject.
Notably, Meson supports MSVC and generation of VS project files.

Macro defines
-------------

Unless developing libass there’s usually no need to manually define macros
and there are no stability guarantees for these manual defines.

- `DEBUG_LEVEL=0..3`
  - `0` use the default set of asserts; implied if macro is not defined at all
  - `1` enable additional asserts that may mildly impact performance
  - `2` enable additional asserts that may seriously impact performance
  - `3` additionally assert assumptions usually pledged to the compiler for optimization purposes

Information about the ASS format:
=================================
- [ASS format overview](https://github.com/libass/libass/wiki/ASS-File-Format-Guide)
- [ASS override tags (Aegisub manual)](http://docs.aegisub.org/latest/ASS_Tags/)
- [VSFilter source code (Guliverkli2)](http://sourceforge.net/p/guliverkli2/code/HEAD/tree/src/subtitles/)

Other ASS/SSA implementations:
==============================
- VSFilter:
  - [xy-VSFilter/XySubFilter](https://github.com/Cyberbeing/xy-VSFilter/)
    - [pfmod](https://github.com/pinterf/xy-VSFilter/)
  - VSFilter in [MPC-HC](https://github.com/clsid2/mpc-hc/tree/develop/src/filters/transform/VSFilter/)
  - [VSFilterMod](https://code.google.com/archive/p/vsfiltermod/) with custom format extensions (defunct, subsumed by forks)
    - [sorayuki fork](https://github.com/sorayuki/VSFilterMod/) with some bugfixes (defunct)
    - various forks focussing on internal use
  - [Threaded VSFilter](https://code.google.com/p/threaded-vsfilter/) (defunct)
  - VSFilter in [Guliverkli2](http://sourceforge.net/projects/guliverkli2/) (defunct, subsumed by all of the above)
  - VSFilter in [guliverkli](http://sourceforge.net/projects/guliverkli/) (defunct, forked as Guliverkli2)
- [ffdshow](http://ffdshow-tryout.sourceforge.net/) (defunct)
- [Perian](https://github.com/MaddTheSane/perian) (defunct)
- [asa](https://web.archive.org/web/20110906033709/http://asa.diac24.net/) (defunct)
- [libjass](https://github.com/Arnavion/libjass) (defunct)
- [ASS.js](https://github.com/weizhenye/ASS)

Packaging status
================

[![Packaging status](https://repology.org/badge/vertical-allrepos/libass.svg?columns=3&header=libass&exclude_unsupported=1)](https://repology.org/project/libass/versions)
