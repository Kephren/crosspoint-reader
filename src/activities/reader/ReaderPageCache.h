#pragma once

#include <BlePageTurner.h>
#include <Epub/FootnoteEntry.h>
#include <Epub/Page.h>
#include <Epub/PageLink.h>
#include <Epub/Section.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalMemory.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct ReaderPageImageEntry {
  int16_t x;
  int16_t y;
  int16_t width;
  int16_t height;
  std::string imagePath;
  std::string title;
};

// Isolated PSRAM surrounding-page cache & non-flicker AA display helper.
// Kept in its own translation unit so upstream merges to EpubReaderActivity
// touch only minimal call-site hooks and cannot silently drop single-pass AA
// (ReaderRefreshScope) or pre-rendering behavior.
class ReaderPageCache {
 public:
  struct PreRenderedPage {
    bool valid = false;
    int spineIndex = -1;
    int pageNumber = -1;
    uint16_t sectionPageCount = 0;
    bool wasBuilding = false;
    bool bookmarked = false;
    bool screenInverted = false;
    uint8_t imageRendering = 0;
    bool textAntiAliasing = false;
    uint8_t orientation = 0;
    bool autoPageTurn = false;
    bleturner::LinkNote linkNote = bleturner::LinkNote::None;
    bool hasImages = false;
    bool hasGrayscale = false;
    bool absoluteGrayscale = false;
    size_t bufferSize = 0;
    uint32_t visibleTextOffset = 0;
    std::vector<FootnoteEntry> footnotes;
    std::vector<PageLink> links;
    std::vector<ReaderPageImageEntry> images;
    HalMemory::PsramBuffer bwBuffer;
    HalMemory::PsramBuffer lsbBuffer;
    HalMemory::PsramBuffer msbBuffer;

    void clear() {
      valid = false;
      spineIndex = -1;
      pageNumber = -1;
      footnotes.clear();
      links.clear();
      images.clear();
    }
  };

  struct Callbacks {
    std::function<void()> updateBookmarkFlag;
    std::function<bool()> getBookmarked;
    std::function<void(bool)> setBookmarked;
    std::function<void(const Page&, int, int, int)> drawClippingHighlights;
    std::function<void()> renderStatusBar;
  };

  static constexpr size_t SLOT_COUNT = 4;

  void invalidate();
  bool idleDoneFor(int spineIndex, int pageNumber) const {
    return idlePreRenderSpine == spineIndex && idlePreRenderPage == pageNumber;
  }
  void markIdleDone(int spineIndex, int pageNumber) {
    idlePreRenderSpine = spineIndex;
    idlePreRenderPage = pageNumber;
  }

  const PreRenderedPage* find(int spineIndex, int pageNumber, uint16_t sectionPageCount, bool isBuilding,
                              bool bookmarked, bool autoPageTurn) const;

  static void predecodePageImages(GfxRenderer& renderer, const Page& page, int orientedMarginLeft,
                                  int orientedMarginTop);

  static void displayPageBase(GfxRenderer& renderer, int& pagesUntilFullRefresh, bool pageHasImages,
                              bool needsAnyGrayscale, bool absoluteImageGrayscale, bool combinedGrayscaleBase,
                              bool overlapRefresh, bool cleanImageBasePending);

  bool preRender(GfxRenderer& renderer, HalGPIO& gpio, Section& section, int spineIndex, int targetPage,
                 int orientedMarginTop, int orientedMarginRight, int orientedMarginBottom, int orientedMarginLeft,
                 bool autoPageTurn, const Callbacks& cb);

  bool displayCached(GfxRenderer& renderer, const PreRenderedPage& cached, int& pagesUntilFullRefresh,
                     bool& forcedRefreshPending);

 private:
  PreRenderedPage slots[SLOT_COUNT];
  HalMemory::PsramBuffer savedFb;
  size_t savedFbSize = 0;
  size_t nextSlot = 0;
  int idlePreRenderSpine = -1;
  int idlePreRenderPage = -1;
};
