#include "ImageBlock.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <ImageOpsConfig.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>

#include "Epub/converters/DirectPixelWriter.h"
#include "Epub/converters/ImageDecoderFactory.h"

#if CROSSPOINT_ACCELERATED_IMAGES
#include <ImagePackedBand.h>

#include "Epub/converters/PortraitImageWriter.h"
#endif

// Cache file format:
// - uint16_t width
// - uint16_t height
// - uint8_t pixels[...] - 2 bits per pixel, packed (4 pixels per byte), row-major order

ImageBlock::ImageBlock(const std::string& imagePath, const std::string& srcPath, int16_t width, int16_t height,
                       std::string altText)
    : imagePath(imagePath), srcPath(srcPath), altText(std::move(altText)), width(width), height(height) {}

std::string ImageBlock::getDisplayName() const {
  if (!altText.empty()) return altText;
  const std::string& source = !srcPath.empty() ? srcPath : imagePath;
  const size_t slashPos = source.find_last_of('/');
  return (slashPos != std::string::npos) ? source.substr(slashPos + 1) : source;
}

void* ImageBlock::extractCtx = nullptr;
ImageBlock::ExtractFn ImageBlock::extractFn = nullptr;

void ImageBlock::setExtractor(void* ctx, ExtractFn fn) {
  extractCtx = ctx;
  extractFn = fn;
}

namespace {

std::string getCachePath(const std::string& imagePath) {
  // Replace extension with .pxc (pixel cache)
  size_t dotPos = imagePath.rfind('.');
  if (dotPos != std::string::npos) {
    return imagePath.substr(0, dotPos) + ".pxc";
  }
  return imagePath + ".pxc";
}

std::string getZoomCachePath(const std::string& imagePath) {
  size_t dotPos = imagePath.rfind('.');
  if (dotPos != std::string::npos) {
    return imagePath.substr(0, dotPos) + ".zpxc";
  }
  return imagePath + ".zpxc";
}

bool readValidCacheHeader(HalFile& cacheFile, const int expectedWidth, const int expectedHeight, uint16_t& cachedWidth,
                          uint16_t& cachedHeight) {
  if (cacheFile.read(&cachedWidth, 2) != 2 || cacheFile.read(&cachedHeight, 2) != 2) {
    return false;
  }

  const int widthDiff = abs(cachedWidth - expectedWidth);
  const int heightDiff = abs(cachedHeight - expectedHeight);
  if (widthDiff > 1 || heightDiff > 1) {
    return false;
  }

  const size_t bytesPerRow = (cachedWidth + 3) / 4;
  const size_t expectedSize = 4 + bytesPerRow * cachedHeight;
  return cacheFile.size() >= expectedSize;
}

// Suppress repeated failures across the BW/grayscale passes of one page render.
// Clear before the next page render so transient memory/storage failures retry.
constexpr size_t MAX_RENDER_IMAGE_FAILURES = 16;
uint64_t failedImageHashes[MAX_RENDER_IMAGE_FAILURES];
size_t failedImageCount = 0;

uint64_t imagePathHash(const std::string& path) {
  uint64_t hash = 14695981039346656037ull;
  for (const char c : path) {
    hash ^= static_cast<uint8_t>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

bool imageFailedThisRender(const std::string& path) {
  const uint64_t hash = imagePathHash(path);
  for (size_t i = 0; i < failedImageCount; i++) {
    if (failedImageHashes[i] == hash) return true;
  }
  return false;
}

void rememberImageFailure(const std::string& path) {
  if (failedImageCount == MAX_RENDER_IMAGE_FAILURES || imageFailedThisRender(path)) return;
  failedImageHashes[failedImageCount++] = imagePathHash(path);
}

// --- Per-page-render RAM slot for the pixel cache ----------------------------
// The tiled grayscale flow re-renders an image page once for the BW
// double-refresh and again for every band of both gray planes, and each pass
// re-read the whole .pxc off SD (~100 ms for a full-page image, ~13 passes).
// Column clipping cannot reduce the SD traffic: the row stride (~100 B) is
// smaller than an SD sector, so every sector is touched regardless of the band
// window. Instead the first pass loads the payload into RAM and later passes
// render from it. Chunked allocation because a single full-image block (up to
// 96 KB) rarely fits the fragmented mid-render heap; each chunk is heap-gated
// and any failure falls back to the streaming path unchanged. The reader
// releases the slot when the page render completes, so nothing stays resident
// across page turns.
constexpr size_t PXC_CHUNK_SHIFT = 14;  // 16 KB chunks
constexpr size_t PXC_CHUNK_SIZE = 1u << PXC_CHUNK_SHIFT;
constexpr size_t PXC_MAX_CHUNKS = 6;  // 96 KB: a full-screen 2bpp image
constexpr size_t PXC_HEAP_RESERVE = 24 * 1024;
constexpr size_t PXC_MAX_ALLOC_RESERVE = 8 * 1024;
// Rows can straddle a chunk boundary; they are reassembled into a stack
// buffer. (maxWidth + 3) / 4 caps at 400 B for a 1600px zoom cache.
constexpr int PXC_MAX_BYTES_PER_ROW = 408;
constexpr int MAX_ZOOM_CACHE_DIM = 1600;

std::unique_ptr<uint8_t[]> pxcChunks[PXC_MAX_CHUNKS];
HalMemory::PsramBuffer pxcPsramSlot;
uint64_t pxcSlotHash = 0;
uint16_t pxcSlotWidth = 0;
uint16_t pxcSlotHeight = 0;

std::string activeZoomCachePath;
uint64_t activeZoomImageHash = 0;
ImageDimensions activeZoomNativeDims{0, 0};
bool activeZoomNativeProbed = false;
uint16_t activeZoomCacheW = 0;
uint16_t activeZoomCacheH = 0;

void releasePxcSlot() {
  for (auto& chunk : pxcChunks) chunk.reset();
  pxcPsramSlot.reset();
  pxcSlotHash = 0;
  pxcSlotWidth = 0;
  pxcSlotHeight = 0;
}

void releaseZoomCache() {
  if (!activeZoomCachePath.empty()) {
    Storage.remove(activeZoomCachePath.c_str());
    activeZoomCachePath.clear();
  }
  activeZoomImageHash = 0;
  activeZoomNativeDims = {0, 0};
  activeZoomNativeProbed = false;
  activeZoomCacheW = 0;
  activeZoomCacheH = 0;
}

const uint8_t* pxcRowPtr(size_t rowStart, int bytesPerRow, uint8_t* tempRow) {
  if (pxcPsramSlot) {
    return pxcPsramSlot.get() + rowStart;
  }
  const size_t chunk = rowStart >> PXC_CHUNK_SHIFT;
  const size_t offset = rowStart & (PXC_CHUNK_SIZE - 1);
  if (offset + bytesPerRow <= PXC_CHUNK_SIZE) {
    return pxcChunks[chunk].get() + offset;
  }
  const size_t firstPart = PXC_CHUNK_SIZE - offset;
  memcpy(tempRow, pxcChunks[chunk].get() + offset, firstPart);
  memcpy(tempRow + firstPart, pxcChunks[chunk + 1].get(), bytesPerRow - firstPart);
  return tempRow;
}

#if CROSSPOINT_ACCELERATED_IMAGES
bool canReplayPackedRows(const GfxRenderer& renderer, const DirectPixelWriter& pixels, int x, int y, int width,
                         int height) {
  // Cached dimensions may differ by one pixel from the validated layout size.
  return !pixels.ditherBw && pixels.phyXStepX == 0 && (pixels.phyYStepX == 1 || pixels.phyYStepX == -1) &&
         (pixels.phyXStepY == 1 || pixels.phyXStepY == -1) && x >= 0 && y >= 0 && width > 0 && height > 0 &&
         x + width <= renderer.getScreenWidth() && y + height <= renderer.getScreenHeight();
}

// The caller supplies stable rows in physical bit-lane order.
void replayPackedRows(DirectPixelWriter& pixels, const imagePacked::BandRows& rows, int width, int x, int y) {
  pixels.beginRow(y);
  int start, end;
  pixels.bandColRange(x, width, start, end);
  if (start >= end) return;
  const int byte = pixels.rowPhyXBase / 8;
  const int localY = pixels.phyYBase + (x + start) * pixels.phyYStepX - pixels.originY;
  imagePacked::drawBand(
      rows, {width, start, end},
      {pixels.fb + localY * pixels.displayWidthBytes + byte, pixels.displayWidthBytes * pixels.phyYStepX,
       portraitImage::planeFor(pixels.mode), pixels.absolute},
      imagePacked::WhitePixels::Draw);
}

int replayLane(const DirectPixelWriter& pixels, int y) { return (pixels.phyXBase + y * pixels.phyXStepY) & 7; }

int replayStablePxcRows(DirectPixelWriter& pixels, int row, int bytesPerRow, int x, int y) {
  int count = portraitImage::batchRows(pixels, y + row, pxcSlotHeight - row);
  imagePacked::BandRows rows{};
  if (pxcPsramSlot) {
    for (int r = 0; r < count; ++r) {
      const size_t start = static_cast<size_t>(row + r) * bytesPerRow;
      rows[replayLane(pixels, y + row + r)] = pxcPsramSlot.get() + start;
    }
  } else {
    for (int r = 0; r < count; ++r) {
      const size_t start = static_cast<size_t>(row + r) * bytesPerRow;
      const size_t offset = start & (PXC_CHUNK_SIZE - 1);
      // Split rows need the legacy scratch; do not retain pointers to that scratch.
      if (offset + bytesPerRow > PXC_CHUNK_SIZE) {
        count = r;
        break;
      }
      rows[replayLane(pixels, y + row + r)] = pxcChunks[start >> PXC_CHUNK_SHIFT].get() + offset;
    }
  }
  if (count != 0) replayPackedRows(pixels, rows, pxcSlotWidth, x, y + row);
  return count;
}

void replayStreamedRows(DirectPixelWriter& pixels, const uint8_t* input, int bytesPerRow, int count, int width, int x,
                        int y) {
  imagePacked::BandRows rows{};
  for (int r = 0; r < count; ++r) rows[replayLane(pixels, y + r)] = input + static_cast<size_t>(r) * bytesPerRow;
  replayPackedRows(pixels, rows, width, x, y);
}
#endif

// cacheFile is positioned just past the header. True when the slot holds the
// full pixel payload for this cache path afterward.
bool loadPxcSlot(uint64_t cacheHash, HalFile& cacheFile, uint16_t cachedWidth, uint16_t cachedHeight, int bytesPerRow) {
  releasePxcSlot();
  if (bytesPerRow > PXC_MAX_BYTES_PER_ROW) {
    return false;
  }
  size_t remaining = (size_t)bytesPerRow * cachedHeight;
  if (remaining > 0 && remaining <= 1024 * 1024 && HalMemory::getPsramHeap().freeBytes >= remaining + 64 * 1024) {
    pxcPsramSlot = HalMemory::allocatePsram(remaining);
    if (pxcPsramSlot) {
      uint8_t stageBuf[4096];
      size_t offset = 0;
      bool readOk = true;
      while (offset < remaining) {
        const size_t chunk = std::min(sizeof(stageBuf), remaining - offset);
        if (cacheFile.read(stageBuf, chunk) != static_cast<int>(chunk)) {
          readOk = false;
          break;
        }
        memcpy(pxcPsramSlot.get() + offset, stageBuf, chunk);
        offset += chunk;
      }
      if (readOk) {
        pxcSlotHash = cacheHash;
        pxcSlotWidth = cachedWidth;
        pxcSlotHeight = cachedHeight;
        return true;
      }
      pxcPsramSlot.reset();
      return false;
    }
  }
  const size_t chunkCount = (remaining + PXC_CHUNK_SIZE - 1) >> PXC_CHUNK_SHIFT;
  if (chunkCount == 0 || chunkCount > PXC_MAX_CHUNKS) {
    return false;
  }
  for (size_t i = 0; i < chunkCount; i++) {
    const size_t want = remaining < PXC_CHUNK_SIZE ? remaining : PXC_CHUNK_SIZE;
    if (ESP.getFreeHeap() < remaining + PXC_HEAP_RESERVE || ESP.getMaxAllocHeap() < want + PXC_MAX_ALLOC_RESERVE) {
      releasePxcSlot();
      return false;
    }
    pxcChunks[i] = makeUniqueNoThrow<uint8_t[]>(want);
    if (!pxcChunks[i] || cacheFile.read(pxcChunks[i].get(), want) != static_cast<int>(want)) {
      releasePxcSlot();
      return false;
    }
    remaining -= want;
  }
  pxcSlotHash = cacheHash;
  pxcSlotWidth = cachedWidth;
  pxcSlotHeight = cachedHeight;
  return true;
}

void renderRowsFromPxcSlot(GfxRenderer& renderer, int x, int y) {
  const int bytesPerRow = (pxcSlotWidth + 3) / 4;
  uint8_t tempRow[PXC_MAX_BYTES_PER_ROW];

  DirectPixelWriter pw;
  pw.init(renderer);

#if CROSSPOINT_ACCELERATED_IMAGES
  const bool packed = canReplayPackedRows(renderer, pw, x, y, pxcSlotWidth, pxcSlotHeight);
#endif
  for (int row = 0; row < pxcSlotHeight; row++) {
#if CROSSPOINT_ACCELERATED_IMAGES
    if (packed) {
      const int count = replayStablePxcRows(pw, row, bytesPerRow, x, y);
      if (count != 0) {
        row += count - 1;
        continue;
      }
    }
#endif
    const uint8_t* rowBuffer = pxcRowPtr((size_t)row * bytesPerRow, bytesPerRow, tempRow);
    pw.beginRow(y + row);
    int colStart, colEnd;
    pw.bandColRange(x, pxcSlotWidth, colStart, colEnd);
    for (int col = colStart; col < colEnd; col++) {
      const int byteIdx = col >> 2;            // col / 4
      const int bitShift = 6 - (col & 3) * 2;  // MSB first within byte
      const uint8_t pixelValue = (rowBuffer[byteIdx] >> bitShift) & 0x03;
      pw.writePixel(x + col, pixelValue);
    }
  }
}

bool renderFromCache(GfxRenderer& renderer, const std::string& cachePath, int x, int y, int expectedWidth,
                     int expectedHeight) {
  // A later pass of the same page render: the payload is already in RAM, skip
  // the file entirely.
  const uint64_t cacheHash = imagePathHash(cachePath);
  if (pxcSlotHash == cacheHash && pxcSlotWidth != 0) {
    renderRowsFromPxcSlot(renderer, x, y);
    return true;
  }

  HalFile cacheFile;
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth, cachedHeight;
  if (!readValidCacheHeader(cacheFile, expectedWidth, expectedHeight, cachedWidth, cachedHeight)) {
    LOG_ERR("IMG", "Invalid image cache: %s", cachePath.c_str());
    return false;
  }

  LOG_DBG("IMG", "Loading from cache: %s (%dx%d)", cachePath.c_str(), cachedWidth, cachedHeight);

  const int bytesPerRow = (cachedWidth + 3) / 4;  // 2 bits per pixel, 4 pixels per byte

  // First pass of a page render: try to pull the payload into the RAM slot so
  // the remaining ~12 passes skip SD entirely. Only an EMPTY slot is claimed:
  // the slot lives until the page render completes, so a populated slot with a
  // different hash means another image on this same page owns it. Evicting it
  // here would make 2+ image pages reload each other from SD on every pass
  // (all the SD traffic of streaming plus the slot alloc churn); instead later
  // images take the streaming path below, unchanged from pre-cache behavior.
  if (pxcSlotHash == 0 && loadPxcSlot(cacheHash, cacheFile, cachedWidth, cachedHeight, bytesPerRow)) {
    renderRowsFromPxcSlot(renderer, x, y);
    LOG_DBG("IMG", "Cache render complete (payload now in RAM)");
    return true;
  }

  // Streaming fallback (slot didn't fit). A failed slot load may have consumed
  // part of the payload; rewind to just past the header.
  cacheFile.seek(4);

  // Read several rows per SD access. A one-row-per-read loop here means
  // cachedHeight (~728) tiny reads through the storage mutex + SdFat; batching
  // rows into a ~4KB buffer cuts that to ~20 reads per pass without holding the
  // whole image.
  int rowsPerRead = 4096 / bytesPerRow;
  if (rowsPerRead < 1) rowsPerRead = 1;
  if (rowsPerRead > cachedHeight) rowsPerRead = cachedHeight;
  uint8_t* readBuffer = (uint8_t*)malloc((size_t)rowsPerRead * bytesPerRow);
  if (!readBuffer) {
    // Fall back to a single-row buffer under memory pressure.
    rowsPerRead = 1;
    readBuffer = (uint8_t*)malloc(bytesPerRow);
  }
  if (!readBuffer) {
    LOG_ERR("IMG", "Failed to allocate row buffer");
    return false;
  }

  DirectPixelWriter pw;
  pw.init(renderer);

#if CROSSPOINT_ACCELERATED_IMAGES
  const bool packed = canReplayPackedRows(renderer, pw, x, y, cachedWidth, cachedHeight);
#endif
  int rowsInBuffer = 0;
  int bufferRow = 0;
  for (int row = 0; row < cachedHeight; row++) {
    if (bufferRow >= rowsInBuffer) {
      int toRead = (cachedHeight - row < rowsPerRead) ? (cachedHeight - row) : rowsPerRead;
#if CROSSPOINT_ACCELERATED_IMAGES
      if (packed && toRead >= 8 && toRead < cachedHeight - row) {
        // End refills on a physical byte boundary to avoid transposing it twice.
        const int first = portraitImage::batchRows(pw, y + row, 8);
        toRead = first + ((toRead - first) & ~7);
      }
#endif
      const size_t bytes = (size_t)toRead * bytesPerRow;
      if (cacheFile.read(readBuffer, bytes) != static_cast<int>(bytes)) {
        LOG_ERR("IMG", "Cache read error at row %d", row);
        free(readBuffer);
        return false;
      }
      rowsInBuffer = toRead;
      bufferRow = 0;
    }

#if CROSSPOINT_ACCELERATED_IMAGES
    if (packed) {
      // Consume only currently buffered rows; no borrowed pointer survives a refill.
      const int count = portraitImage::batchRows(pw, y + row, rowsInBuffer - bufferRow);
      replayStreamedRows(pw, readBuffer + static_cast<size_t>(bufferRow) * bytesPerRow, bytesPerRow, count, cachedWidth,
                         x, y + row);
      bufferRow += count;
      row += count - 1;
      continue;
    }
#endif
    const uint8_t* rowBuffer = readBuffer + (size_t)bufferRow * bytesPerRow;
    bufferRow++;

    const int destY = y + row;
    pw.beginRow(destY);
    // On a grayscale strip pass only a narrow column window of the image is in
    // the active band; skip the rest instead of unpacking+clipping every pixel.
    int colStart, colEnd;
    pw.bandColRange(x, cachedWidth, colStart, colEnd);
    for (int col = colStart; col < colEnd; col++) {
      const int byteIdx = col >> 2;            // col / 4
      const int bitShift = 6 - (col & 3) * 2;  // MSB first within byte
      uint8_t pixelValue = (rowBuffer[byteIdx] >> bitShift) & 0x03;

      pw.writePixel(x + col, pixelValue);
    }
  }

  free(readBuffer);
  LOG_DBG("IMG", "Cache render complete");
  return true;
}

}  // namespace

bool ImageBlock::hasValidCache() const {
  const auto cachePath = getCachePath(imagePath);
  HalFile cacheFile;
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth, cachedHeight;
  return readValidCacheHeader(cacheFile, width, height, cachedWidth, cachedHeight);
}

bool ImageBlock::needsDecode() const { return !imageFailedThisRender(imagePath) && !hasValidCache(); }

bool ImageBlock::predecodeCache(GfxRenderer& renderer, const int x, const int y) const {
  if (hasValidCache()) return true;
  if (imageFailedThisRender(imagePath)) return false;

  if (!srcPath.empty() && extractFn && !Storage.exists(imagePath.c_str())) {
    LOG_DBG("IMG", "Pre-extracting %s -> %s", srcPath.c_str(), imagePath.c_str());
    if (!extractFn(extractCtx, srcPath.c_str(), imagePath.c_str())) {
      LOG_ERR("IMG", "Pre-extraction failed: %s", srcPath.c_str());
    }
  }

  HalFile file;
  if (!Storage.openFileForRead("IMG", imagePath, file)) {
    rememberImageFailure(imagePath);
    return false;
  }
  const size_t fileSize = file.size();
  file.close();
  if (fileSize == 0) {
    rememberImageFailure(imagePath);
    return false;
  }

  ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(imagePath);
  if (!decoder) {
    rememberImageFailure(imagePath);
    return false;
  }

  RenderConfig config;
  config.x = x;
  config.y = y;
  config.maxWidth = width;
  config.maxHeight = height;
  config.useGrayscale = true;
  config.useDithering = true;
  config.performanceMode = false;
  config.useExactDimensions = true;
  config.cacheOnly = true;
  config.cachePath = getCachePath(imagePath);

  if (!decoder->decodeToFramebuffer(imagePath, renderer, config)) {
    rememberImageFailure(imagePath);
    return false;
  }
  return true;
}

void ImageBlock::clearRenderFailures() { failedImageCount = 0; }

void ImageBlock::releaseRenderCache() {
  releasePxcSlot();
  releaseZoomCache();
}

void ImageBlock::renderPlaceholder(GfxRenderer& renderer, const int x, const int y) const {
  renderer.fillRect(x, y, width, height, true);
  if (width > 2 && height > 2) {
    renderer.fillRect(x + 1, y + 1, width - 2, height - 2, false);
  }
}

void ImageBlock::render(GfxRenderer& renderer, const int x, const int y) {
  // The font-prewarm scan pass only accumulates glyphs; an image contributes
  // none, and its DirectPixelWriter output bypasses the renderer's scan-mode
  // suppression, so it would otherwise do a full (discarded) cache render every
  // page view. Skip it here. The image still draws in the real BW/grayscale
  // passes; on first view this just moves the one-time decode to the BW pass.
  FontCacheManager* fcm = renderer.getFontCacheManager();
  if (fcm && fcm->isScanning()) return;

  LOG_DBG("IMG", "Rendering image at %d,%d: %s (%dx%d)", x, y, imagePath.c_str(), width, height);

  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();

  // Bounds check render position using logical screen dimensions
  if (x < 0 || y < 0 || x + width > screenWidth || y + height > screenHeight) {
    LOG_ERR("IMG", "Invalid render position: (%d,%d) size (%dx%d) screen (%dx%d)", x, y, width, height, screenWidth,
            screenHeight);
    return;
  }

  // Tiled grayscale (#2190): skip the whole image when it doesn't touch the
  // active band. The per-pixel writer already clips off-band pixels, but without
  // this each of the ~7 bands per plane re-ran the full cache load / pixel walk
  // and discarded the result — the dominant cost of AA on image pages. The check
  // is orientation-aware and returns true when no strip is active, so the BW
  // pass and non-tiled controllers render the image exactly as before.
  if (!renderer.glyphIntersectsStrip(x, y, x + width - 1, y + height - 1)) {
    return;
  }

  if (imageFailedThisRender(imagePath)) {
    renderPlaceholder(renderer, x, y);
    return;
  }

  // Try to render from cache first
  std::string cachePath = getCachePath(imagePath);
  if (renderFromCache(renderer, cachePath, x, y, width, height)) {
    renderer.preserveImagePolarity(x, y, width, height);
    return;  // Successfully rendered from cache
  }

  // The build only header-probed the image for dimensions; pull the actual
  // file out of the book now, on first visit to the page.
  if (!srcPath.empty() && extractFn && !Storage.exists(imagePath.c_str())) {
    LOG_DBG("IMG", "Lazy-extracting %s -> %s", srcPath.c_str(), imagePath.c_str());
    if (!extractFn(extractCtx, srcPath.c_str(), imagePath.c_str())) {
      LOG_ERR("IMG", "Lazy extraction failed: %s", srcPath.c_str());
    }
  }

  // No cache - need to decode the image
  // Check if image file exists
  HalFile file;
  if (!Storage.openFileForRead("IMG", imagePath, file)) {
    LOG_ERR("IMG", "Image file not found: %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return;
  }
  size_t fileSize = file.size();
  file.close();

  if (fileSize == 0) {
    LOG_ERR("IMG", "Image file is empty: %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return;
  }

  LOG_DBG("IMG", "Decoding and caching: %s", imagePath.c_str());

  RenderConfig config;
  config.x = x;
  config.y = y;
  config.maxWidth = width;
  config.maxHeight = height;
  config.useGrayscale = true;
  config.useDithering = true;
  config.performanceMode = false;
  config.useExactDimensions = true;  // Use pre-calculated dimensions to avoid rounding mismatches
  config.cachePath = cachePath;      // Enable caching during decode

  ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(imagePath);
  if (!decoder) {
    LOG_ERR("IMG", "No decoder found for image: %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return;
  }

  LOG_DBG("IMG", "Using %s decoder", decoder->getFormatName());

  bool success = decoder->decodeToFramebuffer(imagePath, renderer, config);
  if (!success) {
    LOG_ERR("IMG", "Failed to decode image: %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return;
  }

  renderer.preserveImagePolarity(x, y, width, height);
  LOG_DBG("IMG", "Decode successful");
}

bool ImageBlock::renderZoomed(GfxRenderer& renderer, const std::string& imagePath, const int expectedWidth,
                              const int expectedHeight, const int viewX, const int viewY, const int viewWidth,
                              const int viewHeight, const int zoomPermille, int& panX, int& panY) {
  FontCacheManager* fcm = renderer.getFontCacheManager();
  if (fcm && fcm->isScanning()) return true;
  if (viewWidth <= 0 || viewHeight <= 0 || zoomPermille <= 0) return false;

  const uint64_t imgHash = imagePathHash(imagePath);
  if (activeZoomImageHash != imgHash) {
    releaseZoomCache();
    activeZoomImageHash = imgHash;
  }
  if (!activeZoomNativeProbed) {
    activeZoomNativeProbed = true;
    if (Storage.exists(imagePath.c_str())) {
      if (ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(imagePath)) {
        if (!decoder->getDimensions(imagePath, activeZoomNativeDims)) {
          activeZoomNativeDims = {0, 0};
        }
      }
    }
  }

  const int aspectW = (activeZoomNativeDims.width > 0) ? activeZoomNativeDims.width : std::max(1, expectedWidth);
  const int aspectH = (activeZoomNativeDims.height > 0) ? activeZoomNativeDims.height : std::max(1, expectedHeight);

  int fitW = viewWidth;
  int fitH = static_cast<int>((static_cast<int64_t>(aspectH) * viewWidth + aspectW / 2) / aspectW);
  if (fitH > viewHeight) {
    fitH = viewHeight;
    fitW = static_cast<int>((static_cast<int64_t>(aspectW) * viewHeight + aspectH / 2) / aspectH);
  }
  fitW = std::max(1, fitW);
  fitH = std::max(1, fitH);

  const int scaledW = std::max(1, static_cast<int>((static_cast<int64_t>(fitW) * zoomPermille + 500) / 1000));
  const int scaledH = std::max(1, static_cast<int>((static_cast<int64_t>(fitH) * zoomPermille + 500) / 1000));

  if ((activeZoomNativeDims.width > expectedWidth || activeZoomNativeDims.height > expectedHeight) &&
      (scaledW > expectedWidth || scaledH > expectedHeight)) {
    // Decode .zpxc once at min(nativeDims, MAX_ZOOM_CACHE_DIM) so stepping across
    // 2x/3x/4x/5x zoom levels reuses the same high-res cache without re-decoding.
    int wantW = activeZoomNativeDims.width;
    int wantH = activeZoomNativeDims.height;
    if (wantW > MAX_ZOOM_CACHE_DIM || wantH > MAX_ZOOM_CACHE_DIM) {
      if (wantW >= wantH) {
        wantH = std::max(1, static_cast<int>((static_cast<int64_t>(wantH) * MAX_ZOOM_CACHE_DIM + wantW / 2) / wantW));
        wantW = MAX_ZOOM_CACHE_DIM;
      } else {
        wantW = std::max(1, static_cast<int>((static_cast<int64_t>(wantW) * MAX_ZOOM_CACHE_DIM + wantH / 2) / wantH));
        wantH = MAX_ZOOM_CACHE_DIM;
      }
    }

    if (activeZoomCacheW != wantW || activeZoomCacheH != wantH) {
      releasePxcSlot();
      const std::string zoomCachePath = getZoomCachePath(imagePath);
      RenderConfig config;
      config.x = 0;
      config.y = 0;
      config.maxWidth = wantW;
      config.maxHeight = wantH;
      config.useGrayscale = true;
      config.useDithering = true;
      config.performanceMode = false;
      config.useExactDimensions = true;
      config.cacheOnly = true;
      config.cachePath = zoomCachePath;

      ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(imagePath);
      if (decoder && decoder->decodeToFramebuffer(imagePath, renderer, config)) {
        activeZoomCachePath = zoomCachePath;
        activeZoomCacheW = static_cast<uint16_t>(wantW);
        activeZoomCacheH = static_cast<uint16_t>(wantH);
      } else {
        activeZoomNativeDims = {0, 0};
      }
    }
  }

  const bool useZoomCache = !activeZoomCachePath.empty() && activeZoomCacheW > 0 && activeZoomCacheH > 0 &&
                            (scaledW > expectedWidth || scaledH > expectedHeight);
  const std::string cachePath = useZoomCache ? activeZoomCachePath : getCachePath(imagePath);
  const int cacheExpectedW = useZoomCache ? activeZoomCacheW : expectedWidth;
  const int cacheExpectedH = useZoomCache ? activeZoomCacheH : expectedHeight;
  const uint64_t cacheHash = imagePathHash(cachePath);

  HalFile cacheFile;
  uint16_t srcW = 0;
  uint16_t srcH = 0;
  bool inRamSlot = (pxcSlotHash == cacheHash && pxcSlotWidth != 0 && pxcSlotHeight != 0);
  if (inRamSlot) {
    srcW = pxcSlotWidth;
    srcH = pxcSlotHeight;
  } else {
    if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
      if (!useZoomCache) return false;
      // Fallback to the page .pxc cache if the zoom cache could not be opened.
      const std::string fallbackPath = getCachePath(imagePath);
      if (!Storage.openFileForRead("IMG", fallbackPath, cacheFile) ||
          !readValidCacheHeader(cacheFile, expectedWidth, expectedHeight, srcW, srcH) || srcW == 0 || srcH == 0) {
        return false;
      }
    } else if (!readValidCacheHeader(cacheFile, cacheExpectedW, cacheExpectedH, srcW, srcH) || srcW == 0 || srcH == 0) {
      return false;
    }
    const int bytesPerRow = (srcW + 3) / 4;
    if (loadPxcSlot(cacheHash, cacheFile, srcW, srcH, bytesPerRow)) {
      inRamSlot = true;
      cacheFile.close();
    } else {
      cacheFile.seek(4);
    }
  }

  const int maxPanX = std::max(0, (scaledW - viewWidth) / 2);
  const int maxPanY = std::max(0, (scaledH - viewHeight) / 2);
  panX = std::clamp(panX, -maxPanX, maxPanX);
  panY = std::clamp(panY, -maxPanY, maxPanY);

  const int imgLeft = viewX + (viewWidth - scaledW) / 2 - panX;
  const int imgTop = viewY + (viewHeight - scaledH) / 2 - panY;
  const int dstX0 = std::max(viewX, imgLeft);
  const int dstX1 = std::min(viewX + viewWidth, imgLeft + scaledW);
  const int dstY0 = std::max(viewY, imgTop);
  const int dstY1 = std::min(viewY + viewHeight, imgTop + scaledH);
  if (dstX0 >= dstX1 || dstY0 >= dstY1) return true;
  if (!renderer.glyphIntersectsStrip(dstX0, dstY0, dstX1 - 1, dstY1 - 1)) return true;

  const int bytesPerRow = (srcW + 3) / 4;
  if (bytesPerRow > PXC_MAX_BYTES_PER_ROW) return false;
  uint8_t tempRow[PXC_MAX_BYTES_PER_ROW];
  std::unique_ptr<uint8_t[]> streamBuf;
  int rowsPerRead = 1;
  int bufStartRow = -1;
  int bufRowCount = 0;
  if (!inRamSlot) {
    rowsPerRead = std::clamp(4096 / bytesPerRow, 1, static_cast<int>(srcH));
    streamBuf = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(rowsPerRead) * bytesPerRow);
    if (!streamBuf) {
      rowsPerRead = 1;
    }
  }

  const int32_t stepXFP = static_cast<int32_t>((static_cast<int64_t>(srcW) << 16) / scaledW);
  const int32_t stepYFP = static_cast<int32_t>((static_cast<int64_t>(srcH) << 16) / scaledH);

  DirectPixelWriter pw;
  pw.init(renderer);

  for (int dstY = dstY0; dstY < dstY1; ++dstY) {
    int srcRow = static_cast<int>((static_cast<int64_t>(dstY - imgTop) * stepYFP) >> 16);
    srcRow = std::clamp(srcRow, 0, static_cast<int>(srcH) - 1);

    const uint8_t* rowBuffer = nullptr;
    if (inRamSlot) {
      rowBuffer = pxcRowPtr(static_cast<size_t>(srcRow) * bytesPerRow, bytesPerRow, tempRow);
    } else if (streamBuf) {
      if (srcRow < bufStartRow || srcRow >= bufStartRow + bufRowCount) {
        const int toRead = std::min(rowsPerRead, static_cast<int>(srcH) - srcRow);
        const size_t readBytes = static_cast<size_t>(toRead) * bytesPerRow;
        if (!cacheFile.seek(4 + static_cast<size_t>(srcRow) * bytesPerRow) ||
            cacheFile.read(streamBuf.get(), readBytes) != static_cast<int>(readBytes)) {
          return false;
        }
        bufStartRow = srcRow;
        bufRowCount = toRead;
      }
      rowBuffer = streamBuf.get() + static_cast<size_t>(srcRow - bufStartRow) * bytesPerRow;
    } else {
      if (srcRow != bufStartRow) {
        if (!cacheFile.seek(4 + static_cast<size_t>(srcRow) * bytesPerRow) ||
            cacheFile.read(tempRow, bytesPerRow) != bytesPerRow) {
          return false;
        }
        bufStartRow = srcRow;
      }
      rowBuffer = tempRow;
    }

    pw.beginRow(dstY);
    int colStart = 0;
    int colEnd = 0;
    pw.bandColRange(dstX0, dstX1 - dstX0, colStart, colEnd);
    int32_t curXFP = static_cast<int32_t>(static_cast<int64_t>(dstX0 + colStart - imgLeft) * stepXFP);
    for (int col = colStart; col < colEnd; ++col) {
      int srcCol = static_cast<int>(curXFP >> 16);
      if (srcCol >= srcW) srcCol = srcW - 1;
      curXFP += stepXFP;
      const uint8_t pixelValue = (rowBuffer[srcCol >> 2] >> (6 - (srcCol & 3) * 2)) & 0x03;
      pw.writePixel(dstX0 + col, pixelValue);
    }
  }

  renderer.preserveImagePolarity(dstX0, dstY0, dstX1 - dstX0, dstY1 - dstY0);
  return true;
}

bool ImageBlock::serialize(HalFile& file) {
  serialization::writeString(file, imagePath);
  serialization::writeString(file, srcPath);
  serialization::writeString(file, altText);
  serialization::writePod(file, width);
  serialization::writePod(file, height);
  return true;
}

std::unique_ptr<ImageBlock> ImageBlock::deserialize(HalFile& file) {
  std::string path;
  std::string src;
  std::string alt;
  serialization::readString(file, path);
  serialization::readString(file, src);
  serialization::readString(file, alt);
  int16_t w, h;
  serialization::readPod(file, w);
  serialization::readPod(file, h);
  return std::unique_ptr<ImageBlock>(new (std::nothrow) ImageBlock(path, src, w, h, std::move(alt)));
}
