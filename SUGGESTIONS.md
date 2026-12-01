# CrossPoint Reader Optimization Suggestions

This document outlines concrete performance, memory, and responsiveness optimizations identified from inspecting the current codebase—with particular focus on the **non-flicker anti-aliasing (AA)** pipeline, the **interactive image viewer**, **surrounding-page buffering**, and **image/font caching**—without reducing visual or reading quality.

---

## 1. Non-Flicker Anti-Aliasing & Grayscale Pipeline

### 1.1 Eliminate Redundant Dual-Plane (LSB + MSB) Rendering on Combined Single-Mask Drivers
- **Where**:
  - `freeink-sdk/libs/display/FreeInkDisplay/src/driver/Ssd2677Driver.cpp` (`beginGrayscale`, `copyGrayscaleLsb`, `copyGrayscaleMsb`, lines 263–333)
  - `src/activities/reader/EpubReaderActivity.cpp` (`renderContents`, lines 2746–2777; `renderFromPreRenderedPage`, lines 2538–2555; `renderImageViewer`, lines 4195–4212)
- **Observation**:
  On Picco's `Ssd2677Driver` in non-flicker `Overlay` + `Combined` mode (`_basePending = true`), `copyGrayscaleLsb()` ORs `lsb[i]` into `_lsb[i]`, and `copyGrayscaleMsb()` ORs `msb[i]` into the same `_lsb[i]` buffer. The driver does not distinguish the LSB and MSB planes for combined overlay text AA—it only uses `LSB | MSB` as a single 1-bit AA mask against `_pendingBw`.
  Despite this, `EpubReaderActivity::renderContents()`, `renderFromPreRenderedPage()`, and `preRenderPageToSlot()` still execute **both** `GRAYSCALE_LSB` and `GRAYSCALE_MSB` full-page render passes and store two separate plane buffers (`lsbBuffer` and `msbBuffer`) in PSRAM.
- **Optimization**:
  Expose a capability flag (e.g. `singleMaskOverlay` or similar in `GrayscaleCapabilities`) when `Overlay` + `Combined` folds LSB and MSB into one mask. On those panels:
  - Run a **single** AA mask render pass instead of separate LSB + MSB passes (~33–50% less CPU time on text AA pages and pre-renders).
  - Allocate and store only **one** AA mask plane in `PreRenderedPage` instead of both `lsbBuffer` and `msbBuffer` (cutting PSRAM usage per cached AA page by ~33%).

### 1.2 Avoid Per-Page Internal Heap Churn in `storeBwBuffer()` / `restoreBwBuffer()`
- **Where**:
  - `src/activities/reader/EpubReaderActivity.cpp` (`renderContents`, line 2747; `renderFromPreRenderedPage`, line 2539; `renderImageViewer`, line 4195)
  - `freeink-sdk/libs/display/FreeInkDisplay/src/driver/Ssd2677Driver.cpp` (`beginGrayscale`, lines 285–293)
- **Observation**:
  On non-tiled boards, every AA/grayscale page render calls `renderer.storeBwBuffer()`, which allocates a full framebuffer copy on the internal heap, copies `fb`, reuses `fb` for LSB and MSB, then restores `fb` and frees the backup. On Picco (`_basePending = true`), `Ssd2677Driver::beginGrayscale()` *already* copies `fb` into `_pendingBw` before the LSB/MSB passes begin.
- **Optimization**:
  Keep a persistent backup buffer (in PSRAM when available) or avoid allocating a duplicate backup when the driver has already stashed `_pendingBw`. This eliminates repeated 30–48 KB `malloc`/`free` cycles and internal heap fragmentation on every page turn.

---

## 2. Interactive Image Viewer (`renderImageViewer` & `ImageBlock::renderZoomed`)

### 2.1 Use `FAST_REFRESH` for Panning (and Optional Incremental Zoom)
- **Where**: `src/activities/reader/EpubReaderActivity.cpp` (`renderImageViewer`, lines 4144–4151)
- **Observation**:
  Every pan or zoom action triggers `renderer.displayBuffer(HalDisplay::HALF_REFRESH)` (or `displayGrayscaleBase(..., HalDisplay::HALF_REFRESH)`), causing a slower, higher-flicker half refresh on every drag gesture.
- **Optimization**:
  Use `HalDisplay::FAST_REFRESH` when panning at the current zoom level (and optionally on zoom steps after initial open), reserving `HALF_REFRESH` for initial viewer open or explicit full-clean transitions. Quality of the rendered image stays identical while panning becomes noticeably more responsive.

### 2.2 Cache `.zpxc` in PSRAM Instead of Streaming from SD on Every Pass
- **Where**: `lib/Epub/Epub/blocks/ImageBlock.cpp` (`loadPxcSlot`, lines 118–199; `renderZoomed`, lines 599–622)
- **Observation**:
  `PXC_MAX_CHUNKS` is capped at 6 × 16 KB = `96 KB` for internal-RAM safety on ESP32-C3. High-res zoomed `.zpxc` caches (up to `MAX_ZOOM_CACHE_DIM = 1600`, ~640 KB at 2bpp) exceed 96 KB, so `loadPxcSlot()` rejects them. As a result, `renderZoomed()` streams `.zpxc` from SD in 4 KB chunks (`streamBuf`) on **every** render pass (3 passes on Picco, 12+ passes on tiled-strip panels) and on **every** pan.
- **Optimization**:
  When `HalMemory::getPsramHeap().freeBytes` permits, allow `loadPxcSlot()` to allocate a PSRAM buffer (`HalMemory::allocatePsram`) for `.zpxc` payloads. Once loaded on initial zoom, all 3/tiled grayscale passes and subsequent pan operations read from PSRAM at memory speed with zero SD card I/O.

### 2.3 Avoid Re-Decoding the Source Image at Every Zoom Step (`2x`, `3x`, `4x`, `5x`)
- **Where**: `lib/Epub/Epub/blocks/ImageBlock.cpp` (`renderZoomed`, lines 545–587)
- **Observation**:
  `renderZoomed()` checks `if (activeZoomCacheW != wantW || activeZoomCacheH != wantH)` and re-runs the full JPEG/PNG/GIF decoder from scratch whenever `wantW`/`wantH` changes—meaning stepping `1x -> 2x -> 3x -> 4x -> 5x` can re-decode the same source image multiple times until it hits `min(nativeDims, MAX_ZOOM_CACHE_DIM)`.
- **Optimization**:
  Decode `.zpxc` **once** directly at `min(nativeDims, MAX_ZOOM_CACHE_DIM)` (or only re-decode if `activeZoomCacheW < wantW` and not yet at the native/cap limit). `renderZoomed()` already scales any `srcW × srcH` `.zpxc` to `scaledW × scaledH`, so decoding once at the high-res cap eliminates redundant multi-second decodes across `2x`/`3x`/`4x`/`5x` zoom steps.

### 2.4 Skip `forcedRefreshPending` When Returning to a Pre-Rendered Page
- **Where**: `src/activities/reader/EpubReaderActivity.cpp` (`closeImageViewer`, line 3982)
- **Observation**:
  Closing the image viewer unconditionally sets `forcedRefreshPending = true`, forcing a half/full clean refresh on return to the page even if the page is straightforwardly restored. Keeping `HALF_REFRESH` on close is good for clearing image ghosting, so if preserved, consider letting `renderFromPreRenderedPage()` still serve the page geometry/buffers immediately instead of re-parsing/re-rendering from SD.

---

## 3. Page Buffering, Pre-Rendering & Idle Prewarm

### 3.1 Expand PSRAM Pre-Rendered Slots & Add Chapter-Boundary Lookahead
- **Where**:
  - `src/activities/reader/EpubReaderActivity.h` (`PRE_RENDERED_PAGE_SLOTS = 2`, line 270)
  - `src/activities/reader/EpubReaderActivity.cpp` (`loop`, lines 759–793)
- **Observation**:
  Each `PreRenderedPage` on Picco uses ~90 KB of PSRAM (`3 × 30 KB`), and PSRAM boards typically have 2–8 MB free. Currently only 2 slots (`currentPage + 1` and `currentPage - 1`) are cached, and pre-rendering stops at chapter boundaries (`nextPage < totalPages`).
- **Optimization**:
  - Increase `PRE_RENDERED_PAGE_SLOTS` to 3 or 4 on PSRAM boards (e.g., `N+1`, `N-1`, `N+2`) to absorb rapid consecutive page turns without cache misses.
  - When `currentPage == totalPages - 1`, pre-decode images / pre-render page `0` of `currentSpineIndex + 1` (if its section cache already exists) so chapter transitions are as fast as intra-chapter turns.

### 3.2 Reuse a Single PSRAM `savedFb` Scratch Buffer During Background Pre-Rendering
- **Where**: `src/activities/reader/EpubReaderActivity.cpp` (`preRenderPageToSlot`, lines 2361–2390)
- **Observation**:
  `preRenderPageToSlot()` allocates and frees `savedFb` in PSRAM (`HalMemory::allocatePsram(fbSize)`) and `memcpy`s the full framebuffer out and back on every pre-render call.
- **Optimization**:
  Keep a single reusable `savedFb` buffer (allocated lazily once per reader session) or support temporarily swapping `GfxRenderer`'s target buffer pointer during off-screen pre-rendering so background pre-renders avoid extra allocations and one of the two full-framebuffer `memcpy`s.

### 3.3 Direct PSRAM Handoff for `PixelCache` During Image Decode
- **Where**: `lib/Epub/Epub/converters/PixelCache.h` (`MAX_BAND_BYTES = 24 * 1024`, line 59) & `lib/Epub/Epub/blocks/ImageBlock.cpp`
- **Observation**:
  During initial image decode, `PixelCache` streams 24 KB bands to `.pxc` on SD, then `ImageBlock::render()` immediately re-opens `.pxc` from SD to read it back into `pxcSlot`.
- **Optimization**:
  On PSRAM boards, when `cacheOnly` is false (live decode), `PixelCache` can populate a PSRAM `pxcSlot` directly in parallel with writing `.pxc` to SD, avoiding an immediate SD read-back after decode.

---

## 4. Font & Text Rendering Pipeline

### 4.1 Reduce Repeated Page Traversals on Cache-Miss Turns
- **Where**: `src/activities/reader/EpubReaderActivity.cpp` (`renderContents`, lines 2570–2770)
- **Observation**:
  On a cache-miss AA page turn, `page->render()` traverses every block, line, and word up to **4 times**:
  1. `PrewarmScope` scan pass (`renderContents`, line 2571)
  2. `BW` pass (line 2627)
  3. `GRAYSCALE_LSB` pass (line 2650 / 2756)
  4. `GRAYSCALE_MSB` pass (line 2650 / 2762)
  Each traversal re-runs UTF-8 decoding, glyph lookup, kerning/ligature resolution, and word coordinate calculation.
- **Optimization**:
  Combined with Suggestion 1.1 (dropping the redundant MSB pass on single-mask combined AA drivers), pre-resolving or caching the `PreRenderedPage` in PSRAM already eliminates passes 1–4 on normal turns. For cache-miss turns (e.g., chapter jumps), skipping the `PrewarmScope` dry-run when `SdCardFont` already confirms a subset hit (or merging `PrewarmScope` tracking with a lightweight word-codepoint hash) can cut the remaining traversal overhead.

### 4.2 `.zpxc` SD Cache Eviction / Size Bound
- **Where**: `lib/Epub/Epub/blocks/ImageBlock.cpp` (`getZoomCachePath`, lines 54–59)
- **Observation**:
  `.zpxc` files (up to ~640 KB each at `1600×1600`) accumulate in the book's image cache directory on SD across viewed images with no size cap or eviction.
- **Optimization**:
  Keep a single rolling `.zpxc` temp cache file (or cap `.zpxc` files to the most recent 2–3 viewed images) so SD card space doesn't grow unboundedly when inspecting many illustrations.

