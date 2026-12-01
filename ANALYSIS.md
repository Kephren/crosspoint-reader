# CrossPoint Reader — Project Architecture & Directory Breakdown

**CrossPoint Reader** is open-source C++/PlatformIO e-reader firmware for ESP32-based e-ink devices (Xteink X3/X4, Onyx Picco, Seeed Sticky, Metalio, Paper Mono, EEGO A4, etc.), built around the **FreeInk SDK** hardware/display abstraction layer. Its baseline target is a 380 KB usable-RAM ESP32-C3 with a single framebuffer, while optionally leveraging PSRAM (`BOARD_HAS_PSRAM`) on capable boards such as the ESP32-S3-based Onyx Picco.

---

## 1. Top-Level Directory Map

| Path | Purpose |
| --- | --- |
| `src/` | Application firmware: `main.cpp`, Activity UI stack, settings/stores, themes, network server, reader engines, and platform glue. |
| `lib/` | Modular C++ libraries compiled into the firmware (HAL wrappers, EPUB/TXT/XTC parsers, `GfxRenderer`, `EpdFont`, image decoders, compression, sync, i18n, BLE). |
| `freeink-sdk/` | Git submodule supplying board profiles (`BoardConfig`), e-ink controller drivers (`FreeInkDisplay`), hardware buses, input, touch, frontlight, and shared UI primitives. |
| `scripts/` | Build-time code generators (HTML/CSS/JS embedding, i18n strings, hyphenation tries, fonts, license/version metadata), library patchers (`SdFat`, `JPEGDEC`, `AnimatedGIF`, `wolfssl`), and test EPUB generators. |
| `test/` | Host-side C++ GoogleTest suites (CMake) and Python unit tests covering parsers, caching, fonts, clipping, i18n, and display/input logic. |
| `docs/` | Developer & user documentation (file formats, activity lifecycle, SD fonts, plugins, web endpoints, troubleshooting, i18n). |
| `platformio.ini` / `platformio.local.ini` | Build environments (`default`, `picco`, `sticky`, `x4pro`, `x4c`, `metalio_eink4`, `papermono`, `eego_a4`, and `*-gh_release` variants), partition tables (`partitions_*.csv`), and local overrides. |
| `bin/` | Developer tooling wrappers (`clang-format-fix`). |
| `USER_GUIDE.md`, `SCOPE.md`, `SUGGESTIONS.md` | End-user guide, firmware feature scope contract, and optimization notes. |

---

## 2. Firmware Entry Point & Application Core (`src/`)

### 2.1 Boot, Loop, State & Settings (`src/`)
- **`src/main.cpp`**: Hardware initialization, wake-reason handling (power button vs. timer vs. deep sleep), FreeRTOS task startup, main loop driving `ActivityManager`, power/sleep timers, and screenshot/serial handling.
- **`src/CrossPointSettings.h/.cpp` & `src/SettingsList.h/.cpp`**: Persistent reader/device preferences (font family/size/spacing/margins, orientation, text AA, image rendering mode, refresh frequency, sleep behavior, Wi-Fi/sync/OPDS/BLE settings).
- **`src/CrossPointState.h/.cpp`**: Ephemeral/resumable device state (last opened book, recent books, reading progress).
- **`src/MappedInputManager.h/.cpp`**: Maps raw physical buttons, touch gestures, home button, and BLE remote inputs into logical navigation actions (`NavPrevious`, `NavNext`, `Confirm`, `Back`, screen touch/tap/drag).
- **Persistent Stores (`src/`)**:
  - `RecentBooksStore.*`: Recently opened books list.
  - `BookmarkEntry.h` & `src/util/BookmarkFile.*`, `BookmarkUtil.*`: Per-book bookmarks.
  - `ClippingStore.*` & `src/clippings/`: Highlight/clipping storage, geometry, preview, export (`ClippingsManager`), and sync (`ClippingSync`).
  - `src/vocabulary/VocabularyStore.*`: Word lookup history.
  - `WifiCredentialStore.*`, `OpdsServerStore.*`, `OpdsTokenStore.*`, `LcpPassphraseStore.*`: Network credentials, OPDS catalogs, and Readium LCP passphrases.
  - `SdCardFontSystem.*`, `FontInstaller.*`, `ReaderFontSizes.*`, `fontIds.h`: Runtime font discovery, installation, and variant mapping.
  - `src/images/`: Embedded boot/sleep SVG/bitmap assets (`logo.svg`, `logoSvg.generated.h`, `Logo120.*`, `MoonIcon.h`).

### 2.2 Activity Navigation Architecture (`src/activities/`)
Screens are managed as a stack via `Activity`, `ActivityManager`, and `ActivityResult` (`src/activities/Activity.*`, `ActivityManager.*`, `ActivityResult.h`), with shared list/tab base classes (`UiListActivity.*`, `UiTabListActivity.*`) and `RenderLock.h` synchronizing the UI/input loop with background FreeRTOS rendering tasks.

| Directory | Activities & Responsibilities |
| --- | --- |
| `src/activities/boot_sleep/` | `BootActivity`, `SleepActivity` (custom/cover/logo sleep screens, alpha overlays, power-down). |
| `src/activities/home/` | `HomeActivity` (recent books / cover grid), `FileBrowserActivity` (SD card browser), `CrashActivity`. |
| `src/activities/library/` | `LibraryListActivity` (indexed book library browsing). |
| `src/activities/reader/` | Core reading experience: `ReaderActivity`, `EpubReaderActivity`, `XtcReaderActivity`, `ReaderSession`, `ReaderToolbarUi`, `ReaderUtils`, `ClipSelectionActivity`, `DictionaryWordSelectActivity`, `DictionaryDefinitionActivity`, `EpubReaderMenuActivity`, `EpubReaderChapterSelectionActivity`, `EpubReaderBookmarksActivity`, `EpubReaderClippingListActivity`, `EpubReaderFootnoteSelectActivity`, `EpubReaderPercentSelectionActivity`, `KOReaderSyncActivity`, `QrDisplayActivity`, `EndOfBookOptions`. |
| `src/activities/browser/` | `OpdsBookBrowserActivity` (OPDS catalog browsing and book downloads). |
| `src/activities/network/` | `NetworkModeSelectionActivity`, `WifiSelectionActivity`, `CrossPointWebServerActivity`, `CalibreConnectActivity`, `UsbDriveActivity`. |
| `src/activities/plugins/` | `PluginCatalogActivity`, `PluginCatalogPaging.h` (SD-hosted plugin hub/launcher). |
| `src/activities/settings/` | `SettingsActivity`, `SettingsListActivity`, `TextSettingsActivity`, `TextSettingsPreview`, `StatusBarSettingsActivity`, `ButtonRemapActivity`, `HomeButtonSettingsActivity`, `BleSettingsActivity`, `ClockSettingsActivity`, `ClockSyncActivity`, `TimezonePickerActivity`, `KeyboardLayoutsActivity`, `LanguageSelectActivity`, `FontDownloadActivity`, `OpdsSettingsActivity`, `OpdsServerListActivity`, `KOReaderSettingsActivity`, `KOReaderAuthActivity`, `PluginHubInstallActivity`, `OtaUpdateActivity`, `SdFirmwareUpdateActivity`, `ClearCacheActivity`, `AboutActivity`. |
| `src/activities/util/` | `BmpViewerActivity`, `ConfirmationActivity`, `DetailsActivity`, `FrontlightPanelActivity`, `FullScreenMessageActivity`, `IntervalSelectionActivity`, `KeyboardEntryActivity`, `KeyboardLayoutSet`. |

### 2.3 UI Components, Networking, Platform & Utilities (`src/`)
- **`src/components/`**: `UITheme.*`, `UIThemeTokens.h`, `UIScale.h`, `HomeCoverCache.*` (PSRAM cover cache), `CoverGridHomeUi.*`, `CatalogScreens.*`, `UiAppHost.*`, `OptionPopup.h`, `UiSliderDialog.h`, `themes/`, `icons/`.
- **`src/network/`**: `CrossPointWebServer.*` (built-in Wi-Fi file/book/settings web server), `WebDAVHandler.*`, `OpdsHttpTransport.*`, `HttpDownloader.*`, `OtaUpdater.*`, `OtaBootSwitch.*`, `FirmwareFlasher.*`, `FirmwareBoardTag.*`, `LcpDevice.*`, `ProtectedPaths.h`, `WifiPowerSaveGuard.h`, and `html/` (web UI source embedded via `scripts/build_html.py`).
- **`src/platform/`**: `UsbSerialJtagHandoff.*`, `skip_efuse_blk_check.c` (ESP32-S3/USB-JTAG bring-up helpers).
- **`src/util/`**: Dictionary lookup (`Dictionary.*`, `DictionaryRegistry.*`, `DictZip.*`, `DictHtmlPages.*`), book cache/progress (`BookCacheUtils.*`, `BookProgress.*`, `BookmarkFile.*`, `BookmarkUtil.*`), plugin HTTP/events/locations (`PluginHttp.*`, `PluginEvents.*`, `PluginLocations.*`), screenshots (`ScreenshotUtil.*`), QR generation (`QrUtils.*`), HTML-to-text, timezones, and input helpers.

---

## 3. Core Libraries (`lib/`)

### 3.1 Hardware Abstraction (`lib/hal/`)
Wraps `freeink-sdk` behind stable firmware interfaces:
- `HalDisplay.*`: Display lifecycle, refresh modes (`FULL_REFRESH`, `HALF_REFRESH`, `FAST_REFRESH`), grayscale capabilities (`Overlay`, `Absolute`, `Direct`), strip/plane uploads.
- `HalMemory.*`: PSRAM detection and `HalMemory::allocatePsram()` (`PsramBuffer`) + heap stats.
- `HalStorage.*`: Thread-safe/mutex-guarded `SdFat` SD card file & directory operations (`HalFile`).
- `HalGPIO.*`, `HalFrontlight.*`, `HalHaptics.h`, `HalClock.*`, `HalPowerManager.*`, `HalSystem.*`, `HalTiltSensor.*`.

### 3.2 Graphics & Fonts (`lib/GfxRenderer/`, `lib/EpdFont/`)
- **`lib/GfxRenderer/`**:
  - `GfxRenderer.*`: Framebuffer drawing (`BW`, `GRAYSCALE_LSB`, `GRAYSCALE_MSB`), orientation rotation (`Portrait`, `LandscapeClockwise`, `PortraitInverted`, `LandscapeCounterClockwise`), `storeBwBuffer()` / `restoreBwBuffer()` (PSRAM-backed when available, chunked internal RAM fallback), `preserveImagePolarity()`, strip rendering (`beginStripTarget` / `endStripTarget`).
  - `GlyphBitmap.h`: 1bpp/2bpp glyph bit-blitting directly into rotated framebuffer/strip targets.
  - `FontCacheManager.*`: Two-pass `PrewarmScope` scanning so all glyphs on a page are batch-loaded from SD/compressed fonts before rendering.
  - `Bitmap.*`, `BitmapHelpers.*`: BMP parsing and 1bpp/2bpp bitmap drawing.
- **`lib/EpdFont/`**:
  - `EpdFont.*`, `EpdFontFamily.*`, `EpdFontData.h`: Built-in compressed/uncompressed bitmap fonts (`builtinFonts/`).
  - `FontDecompressor.*`: Group-based decompression of built-in fonts.
  - `SdCardFont.*`, `SdCardFontManager.*`, `SdCardFontRegistry.*`: `.cpfont` SD-card bitmap font loading, glyph/kern/ligature arenas, and prewarm retention.
  - `TtfEpdFont.*`, `VectorFontSupport.h`: Vector TTF rendering support on PSRAM-equipped boards.

### 3.3 E-Book Engines & Image Pipeline (`lib/Epub/`, `lib/Txt/`, `lib/Xtc/`)
- **`lib/Epub/Epub/`**:
  - **Container & Metadata**: `BookMetadataCache.*`, `Section.*` (incremental background chapter layout & binary `.bin` page cache), `Page.*`, `WordStore.*`, `PageLink.h`, `FootnoteEntry.h`, `ReaderRenderSpec.h`.
  - **HTML/CSS/Layout**: `parsers/` (`ChapterHtmlSlimParser.*` using `expat` XML streaming), `css/` (`CssParser.*`), `ParsedText.*`, `hyphenation/` (trie-based hyphenation), `CjkBreaks.*`, `MiniBidi` (RTL/Arabic support), `blocks/` (`TextBlock`, `ImageBlock.*`).
  - **Image Decoding & Caching (`lib/Epub/Epub/converters/`)**:
    - `ImageDecoderFactory`, `ImageToFramebufferDecoder.h`, `ImageDimsProbe`.
    - `JpegToFramebufferConverter.*` (`JPEGDEC`), `PngToFramebufferConverter.*`, `GifToFramebufferConverter.*` (`GifSupport`), `BmpToBmpConverter`, `DitherUtils`, `DirectPixelWriter`.
    - `PixelCache.h`: Streams decoded 2bpp pixels in a DMA-safe internal-RAM band buffer to `.pxc` (page-sized) or `.zpxc` (high-res zoom) SD caches.
    - `ImageBlock.*`: Page rendering (`render()`, `predecodeCache()`), interactive zoom/pan rendering (`renderZoomed()`), and `pxcSlot` RAM/PSRAM caching.
- **`lib/Txt/`**: Plain-text / TXT-to-HTML reader pipeline.
- **`lib/Xtc/`**: XTC / XTCH binary comic/manga reader format support.

### 3.4 Supporting Libraries (`lib/`)
- **Compression & Archives**: `ZipFile`, `miniz`, `InflateReader`, `uzlib`.
- **Parsing & Serialization**: `expat`, `JsonParser`, `XmlParserUtils`, `Serialization`, `FsHelpers`, `HttpHeader`, `Utf8`, `AsciiText`.
- **Sync, Security & Peripherals**: `KOReaderSync`, `BlePageTurner` (Bluetooth page-turner support), `DeviceSecret`, `TrustedTime`, `LibraryIndex`, `I18n` (multi-language translations), `Logging`, `Memory`.

---

## 4. FreeInk SDK Submodule (`freeink-sdk/`)

Pinned hardware/display SDK under `freeink-sdk/libs/`:
- **`freeink-sdk/libs/display/FreeInkDisplay/`**: `FreeInkDisplay` facade and per-controller `PanelDriver` implementations (`Ssd2677Driver` for Picco/Sticky, `Ssd1677Driver` for X4/Pro/Silkscreen, `Uc8279*`, `Uc8253*`, `Uc8179*`, `It8951*`, `PaperMonoDriver`, `LgfxEpdDriver`), LUT tables (`src/lut/`), and host driver tests (`test/host/`).
- **`freeink-sdk/libs/hardware/`**: `BoardConfig` profiles, SPI/I2C EPD buses, GPIO, touch, frontlight, battery/power, and RTC drivers.
- **`freeink-sdk/libs/font/`, `ui/`, `book/`, `network/`, `assets/`**: Shared SDK components.

---

## 5. End-to-End EPUB Page & Image Data Flow

1. **Book Open**: `EpubReaderActivity` loads `Epub` metadata (`BookMetadataCache`) and opens/creates a `Section` for `currentSpineIndex`.
2. **Incremental Layout**: If no valid cached section `.bin` matches `ReaderRenderSpec`, `Section::startBuild()` runs `ChapterHtmlSlimParser` incrementally on a background render task, writing serialized `Page` records to SD while probing image dimensions (`ImageDimsProbe`).
3. **Page Turn & Caching**:
   - **PSRAM Pre-Rendered Cache Hit (`PreRenderedPage`)**: `EpubReaderActivity::renderBook()` finds `currentPage` in `preRenderedPages[4]` and calls `renderFromPreRenderedPage()`, `memcpy`-ing the pre-rendered BW (and optional AA/grayscale) planes straight to `GfxRenderer` without re-parsing, font-prewarming, or re-rasterizing.
   - **Cache Miss**: `Section::loadPage()` deserializes the `Page`, `FontCacheManager::PrewarmScope` prewarms required glyphs, `ImageBlock::render()` lazy-extracts and decodes any uncached image to `.pxc` via `PixelCache`, and `renderContents()` drives `displayPageBase()` + grayscale/AA passes (using single-mask MSB optimization on `Combined` non-tiled overlay drivers like Picco `Ssd2677Driver`).
4. **Idle Prewarm**: After `400 ms` of idle time, `EpubReaderActivity::loop()` prewarms fonts and pre-decodes images (`predecodeCache`) on `currentPage + 1` (all boards), and on PSRAM boards pre-renders `currentPage + 1`, `currentPage - 1`, and `currentPage + 2` into `preRenderedPages`.
5. **Interactive Image Viewer**: Double-tapping an image opens the viewer overlay (`openImageViewer()`), where `ImageBlock::renderZoomed()` probes native dimensions, decodes a high-res `.zpxc` once at `min(nativeDims, 1600)` (cached in PSRAM via `pxcPsramSlot`), and supports `1x`–`5x` zoom and touch-drag panning with `HALF_REFRESH`.

