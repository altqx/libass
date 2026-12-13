libass [![Coverity scan build status](https://scan.coverity.com/projects/3531/badge.svg)](https://scan.coverity.com/projects/3531) [![Build status](https://github.com/libass/libass/actions/workflows/ghci.yml/badge.svg?branch=master&event=push)](https://github.com/libass/libass/actions/workflows/ghci.yml?query=branch%3Amaster+event%3Apush)
======
libass is a portable subtitle renderer for the ASS/SSA (Advanced Substation Alpha/Substation Alpha) subtitle format. It is mostly compatible with VSFilter.

About this fork
===============
This is [altqx/libass](https://github.com/altqx/libass), a fork of upstream libass that feeds native and WebAssembly consumers (e.g. [AkariSub](https://github.com/altqx/akarisub) and HikariSub). It tracks upstream `master` and adds performance work and a few fork-only APIs. **The performance work does not change rendering output**: every change is checked frame by frame against the fork before it on x86-64, arm64 and wasm32.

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

The main changes are listed below; each commit message has its details and measurements:

- **Event selection:** per-64-event block summaries let `ass_render_frame` skip events that cannot be active, so per-frame cost no longer grows with the length of the track.
- **Override tags:** compiled tags are cached by block content (a fixed 4 MiB cache), and tag names are matched only after their first character.
- **Allocations:** image nodes and composite bitmap runs are reused across frames, the blur scratch buffer is reused (capped at 4 MiB), blur parameter search is memoized, the FriBidi joining-type buffer is kept per shaper, and collision placement inserts into a sorted list instead of re-sorting it.
- **Caches:** hash tables start small and grow on demand (about 14 KiB of buckets instead of 3 MiB), and a use-after-free in `ass_cache_empty` is fixed.
- **Bitmap kernels:** `fix_outline` and `shift_bitmap` have SSE2/AVX2/NEON/WASM SIMD kernels.
- **Intra-frame parallelism:** an optional synchronous dispatcher (`ass_set_frame_dispatch`) runs independent composite blur/outline/shadow builds (with retained per-worker blur scratch) and vector clip masks on a caller-owned pool, while reusing unchanged clipped buffers across consecutive frames. Frame output stays bit-identical to serial rendering.
- **wasm32:** horizontal blur taps stay in registers, and kernels are called directly instead of through `call_indirect`.

Fork-only API (declared in `libass/ass.h`):

- `ass_track_events_modified(track, first_eid)`, macro `LIBASS_HAS_TRACK_EVENTS_MODIFIED`. Events changed through the libass API, or appended by hand, are tracked automatically. **If your application writes `Start`/`Duration` of existing events, or inserts or reorders events after rendering has started, call this before the next `ass_render_frame`, or the changed lines may not be shown.** A track must not be rendered by several threads at once until it has been rendered once after a change.
- `ass_frame_pack_atlas(renderer, images, max_size, padding, max_pages)` and `ass_frame_atlas_reset(renderer)`, macro `LIBASS_HAS_FRAME_ATLAS`. They pack a frame's bitmaps into R8 texture pages plus a 32-byte instance per image, so a GPU renderer can draw a frame with one upload and one instanced draw. Unchanged pixels and instances are reported, so they can be skipped.
- `ass_set_font_diagnostics(library, callbacks, data)`, macro `LIBASS_HAS_FONT_DIAGNOSTICS`. Callbacks report which font files and faces the renderer selected (and at which fallback stage), the face index and variation coordinates FreeType opened, synthetic bold and italic, and characters no face covers, so an application can verify font identity instead of trusting a name lookup. Rendering is unchanged.
- `ass_track_splice_events(track, first_eid, n_remove, lines, len)` and `ass_track_reset_layout_state(track)`, macro `LIBASS_HAS_TRACK_SPLICE_EVENTS`. The splice replaces a range of events with events parsed from `Dialogue:` lines, exactly as `ass_read_memory` parses them, and resets collision placement, so an editor can apply a change to a parsed track in microseconds instead of re-parsing the whole script. The next frames are pixel-identical to a fresh parse of the edited script. Malformed lines are dropped as `ass_read_memory` drops them; compare the returned count with the number of lines you passed.
- `ass_track_set_style(track, sid, line, len)`, macro `LIBASS_HAS_TRACK_SET_STYLE`. It re-parses one `Style:` line into an existing style of the same name (as `ass_read_memory` would, including style overrides) and resets collision placement, so a style tweak no longer needs a full parse. Renames, additions and removals still need one.
- `ass_render_events(renderer, track, eids, n_eids, now, flags, detect_change)`, macro `LIBASS_HAS_RENDER_EVENTS`. It renders a frame from only the listed events, placing them as on a fresh track (or not at all with `ASS_RENDER_EVENTS_NO_COLLISIONS`) without touching the placement history `ass_render_frame` keeps. A font collector can render each event alone at its own time instead of whole frames.
- `ass_add_font_ref(library, name, data, size, release, opaque)`, macro `LIBASS_HAS_ADD_FONT_REF`. It registers a memory font without copying it; libass calls `release(opaque)` exactly once when `ass_clear_fonts` or `ass_library_done` drops the font. Applications that feed the same font set to several libraries no longer hold a copy per library.
- `ass_set_frame_dispatch(renderer, dispatch, opaque)`, macro `LIBASS_HAS_FRAME_DISPATCH`. An optional synchronous dispatcher runs independent bitmap composites and vector mask operations on the application's worker pool. Font callbacks, cache updates, collision placement and image ordering stay on the rendering thread.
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
