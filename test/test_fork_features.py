#!/usr/bin/env python3
"""Guard test verifying fork-specific features survive upstream merges."""

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parent.parent


def assert_contains(rel_path: str, needles: list[str]) -> None:
    text = (ROOT / rel_path).read_text(encoding="utf-8")
    for needle in needles:
        if needle not in text:
            raise AssertionError(f"{rel_path} is missing required fork hook: {needle!r}")


def main() -> int:
    # 1. Non-flicker single-pass AA & PSRAM pre-rendered page cache isolation
    assert_contains(
        "src/activities/reader/ReaderPageCache.cpp",
        [
            "ReaderUtils::ReaderRefreshScope readerRefresh",
            "display.setOverlayFullTone(pageHasImages)",
            "HalMemory::allocatePsram",
            "GfxRenderer::GRAYSCALE_LSB",
            "GfxRenderer::GRAYSCALE_MSB",
        ],
    )
    assert_contains(
        "src/activities/reader/EpubReaderActivity.cpp",
        [
            "pageCache.find(",
            "pageCache.displayCached(",
            "pageCache.preRender(",
            "ReaderPageCache::predecodePageImages(",
        ],
    )
    assert_contains(
        "freeink-sdk/libs/display/FreeInkDisplay/src/driver/Ssd1677Driver.cpp",
        ["c.textAaLut = lut_picco_yrd_opm_text;"],
    )
    assert_contains(
        "freeink-sdk/libs/display/FreeInkDisplay/src/lut/Ssd2677Luts.h",
        ["0xEF, 0x5A, 0xAF,"],
    )
    assert_contains(
        "freeink-sdk/libs/display/FreeInkDisplay/src/lut/Ssd1677Luts.h",
        [
            "lut_picco_yrd_opm_text",
            "Row 1 (01) held white = 0x00",
            "Row 2 (10) gray  = 0xBC",
            "Row 2 (10) gray  = 0xB0",
        ],
    )

    # 2. Interactive Image Viewer
    assert_contains(
        "lib/Epub/Epub/blocks/ImageBlock.cpp",
        ["ImageBlock::renderZoomed(", "ImageBlock::predecodeCache("],
    )
    assert_contains(
        "src/activities/reader/EpubReaderActivity.cpp",
        ["openImageViewer(", "renderImageViewer("],
    )

    # 3. Timer App & Top Power Button Hook
    assert_contains(
        "src/activities/util/TimerActivity.cpp",
        ["TimerActivity::handlePowerSingleClick()", "display.setInverted(false)"],
    )
    assert_contains(
        "src/main.cpp",
        ["activityManager.handlePowerSingleClick()"],
    )
    assert_contains(
        "src/activities/home/HomeActivity.cpp",
        ["HomeMenuItem::TIMER", "onTimerOpen()"],
    )

    print("All fork feature guards passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
