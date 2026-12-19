#include "ReaderPageCache.h"

#include <BoardConfig.h>
#include <Epub/blocks/ImageBlock.h>
#include <FontCacheManager.h>
#include <Logging.h>

#include <cstring>
#include <utility>

#include "CrossPointSettings.h"
#include "ReaderUtils.h"

void ReaderPageCache::invalidate() {
  for (auto& slot : slots) {
    slot.clear();
  }
  idlePreRenderSpine = -1;
  idlePreRenderPage = -1;
}

const ReaderPageCache::PreRenderedPage* ReaderPageCache::find(const int spineIndex, const int pageNumber,
                                                              const uint16_t sectionPageCount, const bool isBuilding,
                                                              const bool bookmarked, const bool autoPageTurn) const {
  const bool wantInverted = SETTINGS.screenInverted != 0;
  const auto curLinkNote = bleturner::linkNote();
  for (const auto& slot : slots) {
    if (slot.valid && slot.spineIndex == spineIndex && slot.pageNumber == pageNumber &&
        slot.sectionPageCount == sectionPageCount && slot.wasBuilding == isBuilding && slot.bookmarked == bookmarked &&
        slot.screenInverted == wantInverted && slot.imageRendering == SETTINGS.imageRendering &&
        slot.textAntiAliasing == SETTINGS.textAntiAliasing && slot.orientation == SETTINGS.orientation &&
        slot.autoPageTurn == autoPageTurn && slot.linkNote == curLinkNote) {
      return &slot;
    }
  }
  return nullptr;
}

void ReaderPageCache::predecodePageImages(GfxRenderer& renderer, const Page& page, const int orientedMarginLeft,
                                          const int orientedMarginTop) {
  if (SETTINGS.imageRendering == CrossPointSettings::IMAGES_SUPPRESS || !page.hasImagesNeedingDecode()) {
    return;
  }
  for (const auto& element : page.elements) {
    if (element->getTag() != TAG_PageImage) continue;
    const auto& pageImg = static_cast<const PageImage&>(*element);
    pageImg.getImageBlock().predecodeCache(renderer, pageImg.xPos + orientedMarginLeft,
                                           pageImg.yPos + orientedMarginTop);
  }
}

void ReaderPageCache::displayPageBase(GfxRenderer& renderer, int& pagesUntilFullRefresh, const bool pageHasImages,
                                      const bool needsAnyGrayscale, const bool absoluteImageGrayscale,
                                      const bool combinedGrayscaleBase, const bool overlapRefresh,
                                      const bool cleanImageBasePending) {
  if (absoluteImageGrayscale) {
    const auto baseMode = cleanImageBasePending ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
    if (!renderer.displayGrayscaleBase(HalDisplay::GrayscaleMode::Absolute, baseMode)) {
      LOG_ERR("ERS", "Could not start absolute image page; displaying B/W");
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
      return;
    }
    LOG_DBG("ERS", "Image page: absolute grayscale waveform");
    pagesUntilFullRefresh = 1;
  } else if (pageHasImages && !combinedGrayscaleBase &&
             !(BoardConfig::isPicco() &&
               renderer.grayscaleCapabilities().base == HalDisplay::GrayscaleBase::Combined)) {
    renderer.displayBuffer(cleanImageBasePending ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
    pagesUntilFullRefresh = 1;
  } else if (combinedGrayscaleBase) {
    ReaderUtils::displayBaseWithRefreshCycle(renderer, pagesUntilFullRefresh);
  } else if (needsAnyGrayscale) {
    const bool combinedOverlay = (!pageHasImages || BoardConfig::isPicco()) &&
                                 renderer.grayscaleCapabilities().base == HalDisplay::GrayscaleBase::Combined;
    if (combinedOverlay) {
      const auto mode =
          (cleanImageBasePending || pagesUntilFullRefresh <= 1) ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
      renderer.displayGrayscaleBase(mode);
      if (cleanImageBasePending || pagesUntilFullRefresh <= 1) {
        pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
      } else {
        pagesUntilFullRefresh--;
      }
    } else if (cleanImageBasePending || pagesUntilFullRefresh <= 1) {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      renderer.preconditionGrayscale();
      pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
    } else if (overlapRefresh) {
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, /*async=*/true);
    } else {
      renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
      pagesUntilFullRefresh--;
    }
  } else {
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
  }
}

bool ReaderPageCache::preRender(GfxRenderer& renderer, HalGPIO& gpio, Section& section, const int spineIndex,
                                const int targetPage, const int orientedMarginTop, const int orientedMarginRight,
                                const int orientedMarginBottom, const int orientedMarginLeft, const bool autoPageTurn,
                                const Callbacks& cb) {
  (void)orientedMarginRight;
  (void)orientedMarginBottom;
  if (!renderer.hasFrameBuffer()) return false;
  const size_t fbSize = renderer.getBufferSize();
  uint8_t* fb = renderer.getFrameBuffer();
  if (!fb || fbSize == 0) return false;

  auto page = section.loadPage(targetPage);
  if (!page) return false;

  if (!savedFb || savedFbSize != fbSize) {
    savedFb = HalMemory::allocatePsram(fbSize);
    savedFbSize = savedFb ? fbSize : 0;
  }
  if (!savedFb) return false;
  std::memcpy(savedFb.get(), fb, fbSize);

  const int savedPage = section.currentPage;
  const bool savedBookmarked = cb.getBookmarked();
  const bool savedInverted = display.isInverted();
  const bool wantInverted = SETTINGS.screenInverted != 0;
  display.setInverted(wantInverted);

  struct StateGuard {
    Section* sec;
    int page;
    const Callbacks& cb;
    bool savedBookmarked;
    bool savedInverted;
    GfxRenderer& renderer;
    uint8_t* fb;
    const HalMemory::PsramBuffer& savedFb;
    size_t fbSize;
    ~StateGuard() {
      sec->currentPage = page;
      cb.setBookmarked(savedBookmarked);
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.setDitherImagesInBw(false);
      display.setInverted(savedInverted);
      std::memcpy(fb, savedFb.get(), fbSize);
      ImageBlock::releaseRenderCache();
    }
  } guard{&section, savedPage, cb, savedBookmarked, savedInverted, renderer, fb, savedFb, fbSize};

  section.currentPage = targetPage;
  cb.updateBookmarkFlag();

  PreRenderedPage& slot = slots[nextSlot];
  nextSlot = (nextSlot + 1) % SLOT_COUNT;
  slot.clear();

  if (!slot.bwBuffer) {
    slot.bwBuffer = HalMemory::allocatePsram(fbSize);
    if (!slot.bwBuffer) return false;
  }

  const bool imageGrayscale = SETTINGS.imageRendering != CrossPointSettings::IMAGES_DISPLAY_BW;
  const bool pageHasImages = imageGrayscale && page->hasImages();
  const bool needsTextGrayscale = SETTINGS.textAntiAliasing;
  const bool needsAnyGrayscale = needsTextGrayscale || pageHasImages;
  // Picco renders inline book graphics through its single-pass non-flicker
  // combined overlay (_textAa) so turning onto and off graphic pages never
  // triggers a full-screen GC flash. Tapping an image opens the dedicated
  // Image Viewer in full 4-level grayscale.
  const bool absoluteImageGrayscale = pageHasImages && !gpio.deviceIsX3() &&
                                      display.getController() == HalDisplay::Controller::UC8279 &&
                                      renderer.grayscaleCapabilities(HalDisplay::GrayscaleMode::Absolute).supported();

  if (needsAnyGrayscale) {
    if (!slot.lsbBuffer) slot.lsbBuffer = HalMemory::allocatePsram(fbSize);
    if (!slot.msbBuffer) slot.msbBuffer = HalMemory::allocatePsram(fbSize);
    if (!slot.lsbBuffer || !slot.msbBuffer) return false;
  }

  const int fontId = SETTINGS.getReaderFontId();
  ImageBlock::clearRenderFailures();

  if (auto* fcm = renderer.getFontCacheManager()) {
    auto scope = fcm->createPrewarmScope();
    page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop);
    cb.renderStatusBar();
    scope.endScanAndPrewarm();
  }

  predecodePageImages(renderer, *page, orientedMarginLeft, orientedMarginTop);

  renderer.setDitherImagesInBw(!imageGrayscale);
  renderer.setRenderMode(GfxRenderer::BW);
  renderer.clearScreen();
  cb.drawClippingHighlights(*page, fontId, orientedMarginTop, orientedMarginLeft);
  page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop);
  cb.renderStatusBar();
  std::memcpy(slot.bwBuffer.get(), fb, fbSize);

  if (needsAnyGrayscale) {
    auto renderGrayPlane = [&](const GfxRenderer::RenderMode mode, uint8_t* dst) {
      renderer.clearScreen(absoluteImageGrayscale ? 0xFF : 0x00);
      renderer.setRenderMode(mode);
      if (BoardConfig::isEegoA4()) cb.drawClippingHighlights(*page, fontId, orientedMarginTop, orientedMarginLeft);
      if (absoluteImageGrayscale || needsTextGrayscale) {
        page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop);
      } else {
        page->renderImages(renderer, fontId, orientedMarginLeft, orientedMarginTop);
      }
      if (absoluteImageGrayscale || BoardConfig::isEegoA4()) cb.renderStatusBar();
      std::memcpy(dst, fb, fbSize);
    };
    renderGrayPlane(GfxRenderer::GRAYSCALE_LSB, slot.lsbBuffer.get());
    renderGrayPlane(GfxRenderer::GRAYSCALE_MSB, slot.msbBuffer.get());
  }

  slot.visibleTextOffset = page->visibleTextOffset;
  slot.footnotes = std::move(page->footnotes);
  slot.links = std::move(page->links);
  if (SETTINGS.imageRendering != CrossPointSettings::IMAGES_SUPPRESS) {
    for (const auto& element : page->elements) {
      if (element->getTag() != TAG_PageImage) continue;
      const auto& pageImg = static_cast<const PageImage&>(*element);
      const auto& block = pageImg.getImageBlock();
      slot.images.push_back({static_cast<int16_t>(pageImg.xPos + orientedMarginLeft),
                             static_cast<int16_t>(pageImg.yPos + orientedMarginTop), block.getWidth(),
                             block.getHeight(), block.getImagePath(), block.getDisplayName()});
    }
  }

  slot.spineIndex = spineIndex;
  slot.pageNumber = targetPage;
  slot.sectionPageCount = section.pageCount;
  slot.wasBuilding = section.isBuilding();
  slot.bookmarked = cb.getBookmarked();
  slot.screenInverted = wantInverted;
  slot.imageRendering = SETTINGS.imageRendering;
  slot.textAntiAliasing = SETTINGS.textAntiAliasing;
  slot.orientation = SETTINGS.orientation;
  slot.autoPageTurn = autoPageTurn;
  slot.linkNote = bleturner::linkNote();
  slot.hasImages = pageHasImages;
  slot.hasGrayscale = needsAnyGrayscale;
  slot.absoluteGrayscale = absoluteImageGrayscale;
  slot.bufferSize = fbSize;
  slot.valid = true;

  LOG_DBG("ERS", "Pre-rendered page %d (spine %d) to PSRAM", targetPage, spineIndex);
  return true;
}

bool ReaderPageCache::displayCached(GfxRenderer& renderer, const PreRenderedPage& cached, int& pagesUntilFullRefresh,
                                    bool& forcedRefreshPending) {
  // Always hold ReaderRefreshScope so single-pass non-flicker AA (_textAa)
  // remains active on Picco (SSD1677 & SSD2677) and other reader waveforms.
  const ReaderUtils::ReaderRefreshScope readerRefresh;

  uint8_t* fb = renderer.getFrameBuffer();
  const size_t fbSize = renderer.getBufferSize();
  if (!fb || !cached.bwBuffer || cached.bufferSize != fbSize) return false;

  const bool manualRefreshPending = forcedRefreshPending;
  forcedRefreshPending = false;
  const bool cleanImageBasePending = manualRefreshPending || pagesUntilFullRefresh <= 1;

  const bool pageHasImages = cached.hasImages;
  struct FullToneScope {
    ~FullToneScope() { display.setOverlayFullTone(false); }
  } fullToneScope;
  display.setOverlayFullTone(pageHasImages);

  const bool needsAnyGrayscale = cached.hasGrayscale;
  const bool absoluteImageGrayscale = cached.absoluteGrayscale;
  const auto grayscale = renderer.grayscaleCapabilities(absoluteImageGrayscale ? HalDisplay::GrayscaleMode::Absolute
                                                                               : HalDisplay::GrayscaleMode::Overlay);
  const bool tiledGrayscale = needsAnyGrayscale && grayscale.stripUploads;
  const bool combinedGrayscaleBase = tiledGrayscale &&
                                     (!pageHasImages || BoardConfig::isEegoA4() || BoardConfig::isPicco()) &&
                                     grayscale.base == HalDisplay::GrayscaleBase::Combined;
  const bool overlapRefresh = tiledGrayscale && grayscale.asyncBase && !pageHasImages;

  if (needsAnyGrayscale && (!cached.lsbBuffer || !cached.msbBuffer)) return false;

  std::memcpy(fb, cached.bwBuffer.get(), fbSize);
  displayPageBase(renderer, pagesUntilFullRefresh, pageHasImages, needsAnyGrayscale, absoluteImageGrayscale,
                  combinedGrayscaleBase, overlapRefresh, cleanImageBasePending);

  if (absoluteImageGrayscale && !renderer.grayscaleCapabilities(HalDisplay::GrayscaleMode::Absolute).supported()) {
    return true;
  }

  if (!needsAnyGrayscale) return true;

  if (tiledGrayscale) {
    const int gh = renderer.getDisplayHeight();
    renderer.waitRefreshComplete();
    renderer.writeGrayscalePlaneStrip(true, cached.lsbBuffer.get(), 0, gh);
    renderer.writeGrayscalePlaneStrip(false, cached.msbBuffer.get(), 0, gh);
    renderer.setRenderMode(GfxRenderer::BW);
    renderer.displayGrayBuffer();
    renderer.cleanupGrayscaleWithFrameBuffer();
  } else {
    if (!renderer.storeBwBuffer()) {
      if (absoluteImageGrayscale) renderer.setRenderMode(GfxRenderer::BW);
      return true;
    }
    std::memcpy(fb, cached.lsbBuffer.get(), fbSize);
    renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
    renderer.copyGrayscaleLsbBuffers();

    std::memcpy(fb, cached.msbBuffer.get(), fbSize);
    renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
    renderer.copyGrayscaleMsbBuffers();

    renderer.displayGrayBuffer();
    renderer.setRenderMode(GfxRenderer::BW);
    renderer.restoreBwBuffer();
  }
  return true;
}
