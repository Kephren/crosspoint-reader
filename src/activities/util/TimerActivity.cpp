#include "TimerActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>

#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "components/HeaderBackTapTarget.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
// 7-segment bitmask: bit0=top(a), bit1=topRight(b), bit2=botRight(c),
// bit3=bot(d), bit4=botLeft(e), bit5=topLeft(f), bit6=mid(g).
constexpr uint8_t kDigitSegments[10] = {
    0x3F,  // 0
    0x06,  // 1
    0x5B,  // 2
    0x4F,  // 3
    0x66,  // 4
    0x6D,  // 5
    0x7D,  // 6
    0x07,  // 7
    0x7F,  // 8
    0x6F,  // 9
};

constexpr uint8_t kDigitMax[6] = {9, 9, 5, 9, 5, 9};
constexpr char kTimerPresetPath[] = "/.crosspoint/timer.bin";
constexpr uint8_t kTimerPresetVersion = 1;
}  // namespace

void TimerActivity::loadPreset() {
  presetSeconds = DEFAULT_PRESET_SECONDS;
  HalFile file;
  if (!Storage.openFileForRead("TMR", kTimerPresetPath, file)) {
    return;
  }
  uint8_t version = 0;
  uint32_t savedSeconds = 0;
  if (file.read(&version, sizeof(version)) == static_cast<int>(sizeof(version)) && version == kTimerPresetVersion &&
      file.read(&savedSeconds, sizeof(savedSeconds)) == static_cast<int>(sizeof(savedSeconds)) &&
      savedSeconds <= MAX_PRESET_SECONDS) {
    presetSeconds = savedSeconds;
  }
  file.close();
}

void TimerActivity::savePreset() {
  if (!presetDirty) return;
  Storage.mkdir("/.crosspoint");
  HalFile file;
  if (!Storage.openFileForWrite("TMR", kTimerPresetPath, file)) {
    LOG_ERR("TMR", "Failed to save timer preset");
    return;
  }
  file.write(&kTimerPresetVersion, sizeof(kTimerPresetVersion));
  file.write(&presetSeconds, sizeof(presetSeconds));
  file.close();
  presetDirty = false;
}

void TimerActivity::extractDigits(const uint32_t totalSeconds, uint8_t out[6]) const {
  const uint32_t clamped = std::min<uint32_t>(totalSeconds, 99u * 3600u + 59u * 60u + 59u);
  const uint32_t hours = clamped / 3600u;
  const uint32_t minutes = (clamped % 3600u) / 60u;
  const uint32_t seconds = clamped % 60u;
  out[0] = static_cast<uint8_t>(hours / 10u);
  out[1] = static_cast<uint8_t>(hours % 10u);
  out[2] = static_cast<uint8_t>(minutes / 10u);
  out[3] = static_cast<uint8_t>(minutes % 10u);
  out[4] = static_cast<uint8_t>(seconds / 10u);
  out[5] = static_cast<uint8_t>(seconds % 10u);
}

uint32_t TimerActivity::packDigits(const uint8_t digits[6]) const {
  const uint32_t hours = static_cast<uint32_t>(digits[0]) * 10u + digits[1];
  const uint32_t minutes = static_cast<uint32_t>(digits[2]) * 10u + digits[3];
  const uint32_t seconds = static_cast<uint32_t>(digits[4]) * 10u + digits[5];
  return hours * 3600u + minutes * 60u + seconds;
}

void TimerActivity::adjustSelectedDigit(const int delta) {
  uint8_t digits[6];
  extractDigits(remainingSeconds, digits);
  const int maxVal = kDigitMax[selectedDigit];
  int val = static_cast<int>(digits[selectedDigit]) + delta;
  if (val > maxVal) val = 0;
  if (val < 0) val = maxVal;
  digits[selectedDigit] = static_cast<uint8_t>(val);
  remainingSeconds = packDigits(digits);
  presetSeconds = remainingSeconds;
  presetDirty = true;
  requestUpdate();
}

void TimerActivity::toggleDigitSelection() {
  if (state == State::Alarm) {
    dismissAlarm();
    return;
  }
  if (state == State::Running) {
    state = State::Stopped;
    digitEditing = true;
  } else {
    digitEditing = !digitEditing;
    if (!digitEditing) {
      savePreset();
    }
  }
  requestUpdate();
}

bool TimerActivity::handlePowerSingleClick() {
  toggleDigitSelection();
  return true;
}

void TimerActivity::toggleStartStop() {
  if (state == State::Running) {
    state = State::Stopped;
    alarmInverted = false;
    requestUpdate();
    return;
  }
  if (remainingSeconds == 0) {
    remainingSeconds = presetSeconds;
  }
  if (remainingSeconds == 0) {
    return;
  }
  state = State::Running;
  digitEditing = false;
  savePreset();
  alarmInverted = false;
  lastTickMs = millis();
  requestUpdate();
}

void TimerActivity::resetToPreset() {
  state = State::Stopped;
  remainingSeconds = presetSeconds;
  digitEditing = false;
  alarmInverted = false;
  pendingSingleTap = false;
  cleanRefreshPending = true;
  requestUpdate();
}

void TimerActivity::dismissAlarm() {
  state = State::Stopped;
  remainingSeconds = presetSeconds;
  digitEditing = false;
  alarmInverted = false;
  pendingSingleTap = false;
  cleanRefreshPending = true;
  requestUpdate();
}

void TimerActivity::onEnter() {
  Activity::onEnter();
  loadPreset();
  remainingSeconds = presetSeconds;
  presetDirty = false;
  savedDisplayInverted = display.isInverted();
  // Keep timer non-inverted while stopped or counting down.
  display.setInverted(false);
  state = State::Stopped;
  alarmInverted = false;
  touchFlashActive = false;
  digitEditing = false;
  pendingSingleTap = false;
  cleanRefreshPending = true;
  requestUpdate();
}

void TimerActivity::onExit() {
  savePreset();
  HeaderBackTapTarget::clear();
  display.setInverted(savedDisplayInverted);
  Activity::onExit();
}

void TimerActivity::loop() {
  const unsigned long now = millis();

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    activityManager.goHome(HomeMenuItem::TIMER);
    return;
  }

  // End brief touch-feedback flash and restore crisp non-inverted display.
  if (touchFlashActive && (now - touchFlashStartMs) >= TOUCH_FLASH_MS) {
    touchFlashActive = false;
    requestUpdate();
  }

  // Handle screen tap (flash on every registered touch; single-tap starts/stops,
  // double-tap stops and resets back to preset).
  int touchX = 0;
  int touchY = 0;
  if (mappedInput.wasScreenTapped(touchX, touchY)) {
    if (!HeaderBackTapTarget::contains(touchX, touchY)) {
      haptic_feedback::touchAction();
      if (state == State::Alarm) {
        touchFlashActive = false;
        dismissAlarm();
        return;
      }
      touchFlashActive = true;
      touchFlashStartMs = now;
      if (pendingSingleTap && (now - lastTapMs) <= DOUBLE_TAP_MS) {
        resetToPreset();
        return;
      }
      pendingSingleTap = true;
      lastTapMs = now;
      requestUpdate();
      return;
    }
  }

  if (pendingSingleTap && (now - lastTapMs) > DOUBLE_TAP_MS) {
    pendingSingleTap = false;
    touchFlashActive = false;
    toggleStartStop();
    return;
  }

  // Main button selects/deselects the current digit location.
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    toggleDigitSelection();
    return;
  }

  const bool upPressed = mappedInput.wasPressed(MappedInputManager::Button::Up) ||
                         mappedInput.wasPressed(MappedInputManager::Button::Left);
  const bool downPressed = mappedInput.wasPressed(MappedInputManager::Button::Down) ||
                           mappedInput.wasPressed(MappedInputManager::Button::Right);

  if (upPressed || downPressed) {
    if (state == State::Alarm) {
      dismissAlarm();
      return;
    }
    if (state == State::Stopped) {
      if (digitEditing) {
        adjustSelectedDigit(upPressed ? +1 : -1);
      } else {
        selectedDigit = (selectedDigit + (upPressed ? 5 : 1)) % 6;
        requestUpdate();
      }
      return;
    }
  }

  if (state == State::Running) {
    if (now - lastTickMs >= 1000UL) {
      const uint32_t elapsedSec = static_cast<uint32_t>((now - lastTickMs) / 1000UL);
      lastTickMs += static_cast<unsigned long>(elapsedSec) * 1000UL;
      if (elapsedSec >= remainingSeconds) {
        remainingSeconds = 0;
        state = State::Alarm;
        alarmInverted = true;
        lastFlashMs = now;
        haptic_feedback::touchAction();
      } else {
        remainingSeconds -= elapsedSec;
      }
      requestUpdate();
    }
  } else if (state == State::Alarm) {
    if (now - lastFlashMs >= ALARM_FLASH_MS) {
      lastFlashMs = now;
      alarmInverted = !alarmInverted;
      requestUpdate();
    }
  }
}

void TimerActivity::drawBigDigit(const int x, const int y, const int w, const int h, const int thickness,
                                 const uint8_t digit, const bool ink) const {
  if (digit > 9) return;
  const uint8_t mask = kDigitSegments[digit];
  const int t = std::max(2, thickness);
  const int halfH = h / 2;
  const int gap = std::max(1, t / 4);

  // Top (a)
  if (mask & 0x01) renderer.fillRect(x + gap, y, w - 2 * gap, t, ink);
  // Top-right (b)
  if (mask & 0x02) renderer.fillRect(x + w - t, y + gap, t, halfH - gap, ink);
  // Bottom-right (c)
  if (mask & 0x04) renderer.fillRect(x + w - t, y + halfH, t, h - halfH - gap, ink);
  // Bottom (d)
  if (mask & 0x08) renderer.fillRect(x + gap, y + h - t, w - 2 * gap, t, ink);
  // Bottom-left (e)
  if (mask & 0x10) renderer.fillRect(x, y + halfH, t, h - halfH - gap, ink);
  // Top-left (f)
  if (mask & 0x20) renderer.fillRect(x, y + gap, t, halfH - gap, ink);
  // Middle (g)
  if (mask & 0x40) renderer.fillRect(x + gap, y + halfH - t / 2, w - 2 * gap, t, ink);
}

void TimerActivity::drawColon(const int x, const int y, const int h, const int dotSize, const bool ink) const {
  const int d = std::max(4, dotSize);
  renderer.fillRect(x, y + h / 3 - d / 2, d, d, ink);
  renderer.fillRect(x, y + (2 * h) / 3 - d / 2, d, d, ink);
}

void TimerActivity::render(RenderLock&&) {
  // Always keep hardware display non-inverted; alarm flashes via framebuffer inversion.
  if (display.isInverted()) {
    display.setInverted(false);
  }

  const bool invertedFrame = ((state == State::Alarm) && alarmInverted) || touchFlashActive;
  const bool ink = !invertedFrame;

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const Rect content = UITheme::getInstance().getContentArea(renderer);

  renderer.clearScreen(invertedFrame ? 0x00 : 0xFF);

  if (!invertedFrame) {
    GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, "Timer", nullptr, true);
  } else {
    HeaderBackTapTarget::clear();
  }

  uint8_t digits[6];
  extractDigits(remainingSeconds, digits);

  // Responsive 6-digit HH:MM:SS geometry inside the content area.
  const int availW = std::max(120, content.width - 2 * metrics.contentSidePadding);
  const int colonW = std::max(10, availW / 28);
  const int pairGap = std::max(6, availW / 44);
  const int colonGap = std::max(6, availW / 44);
  const int digitW = std::max(24, (availW - 3 * pairGap - 2 * colonW - 4 * colonGap) / 6);
  const int digitH = std::min(std::max(56, (digitW * 9) / 5), std::max(64, content.height / 3));
  const int thickness = std::max(4, digitW / 6);
  const int totalW = 6 * digitW + 3 * pairGap + 2 * colonW + 4 * colonGap;

  const int startX = content.x + (content.width - totalW) / 2;
  const int centerY = content.y + metrics.headerHeight + (content.height - metrics.headerHeight) / 2;
  const int digitY = centerY - digitH / 2 - 16;

  int digitX[6];
  int curX = startX;
  for (int i = 0; i < 6; ++i) {
    digitX[i] = curX;
    curX += digitW;
    if (i == 0 || i == 2 || i == 4) {
      curX += pairGap;
    } else if (i == 1 || i == 3) {
      curX += colonGap;
      drawColon(curX, digitY, digitH, thickness, ink);
      curX += colonW + colonGap;
    }
  }

  for (int i = 0; i < 6; ++i) {
    drawBigDigit(digitX[i], digitY, digitW, digitH, thickness, digits[i], ink);

    if (state == State::Stopped && i == selectedDigit) {
      const int pad = 5;
      if (digitEditing) {
        // Bold selection box around active digit + +/- chevrons.
        const int bx = digitX[i] - pad;
        const int by = digitY - pad;
        const int bw = digitW + 2 * pad;
        const int bh = digitH + 2 * pad;
        renderer.fillRect(bx, by, bw, 3, ink);
        renderer.fillRect(bx, by + bh - 3, bw, 3, ink);
        renderer.fillRect(bx, by, 3, bh, ink);
        renderer.fillRect(bx + bw - 3, by, 3, bh, ink);

        const int cx = digitX[i] + digitW / 2;
        const int triH = 8;
        for (int r = 0; r < triH; ++r) {
          renderer.fillRect(cx - r, by - 6 - (triH - 1 - r), 2 * r + 1, 1, ink);
          renderer.fillRect(cx - (triH - 1 - r), by + bh + 6 + r, 2 * (triH - 1 - r) + 1, 1, ink);
        }
      } else {
        // Thick underline bar showing focused digit position.
        renderer.fillRect(digitX[i], digitY + digitH + 10, digitW, 5, ink);
      }
    }
  }

  // Status & control instructions below digits.
  const char* statusText = state == State::Alarm     ? "TIME'S UP! Tap or press to stop"
                           : state == State::Running ? "Running — Tap center to pause"
                           : digitEditing            ? "Editing digit — Up/Down value, Main done"
                                                     : "Stopped — Up/Down digit, Main select";
  const int statusY = digitY + digitH + 34;
  const int statusW = renderer.getTextWidth(UI_12_FONT_ID, statusText);
  renderer.drawText(UI_12_FONT_ID, content.x + (content.width - statusW) / 2, statusY, statusText, ink);

  uint8_t presetDigits[6];
  extractDigits(presetSeconds, presetDigits);
  char presetBuf[48];
  snprintf(presetBuf, sizeof(presetBuf), "Preset %u%u:%u%u:%u%u  |  Double-tap to reset", presetDigits[0],
           presetDigits[1], presetDigits[2], presetDigits[3], presetDigits[4], presetDigits[5]);
  const int presetY = statusY + renderer.getLineHeight(UI_12_FONT_ID) + 12;
  const int presetW = renderer.getTextWidth(SMALL_FONT_ID, presetBuf);
  renderer.drawText(SMALL_FONT_ID, content.x + (content.width - presetW) / 2, presetY, presetBuf, ink);

  if (!invertedFrame) {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), digitEditing ? "Done" : "Edit", digitEditing ? "+" : "<",
                                              digitEditing ? "-" : ">");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }

  const auto refreshMode =
      (!touchFlashActive && cleanRefreshPending) ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
  if (!touchFlashActive) {
    cleanRefreshPending = false;
  }
  renderer.displayBuffer(refreshMode);
}
