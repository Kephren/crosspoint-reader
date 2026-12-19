#pragma once

#include <cstdint>

#include "activities/Activity.h"

class TimerActivity final : public Activity {
  enum class State : uint8_t { Stopped, Running, Alarm };

  static constexpr uint32_t DEFAULT_PRESET_SECONDS = 5 * 60;  // 00:05:00
  static constexpr uint32_t MAX_PRESET_SECONDS = 99u * 3600u + 59u * 60u + 59u;
  static constexpr unsigned long DOUBLE_TAP_MS = 550;
  static constexpr unsigned long TOUCH_FLASH_MS = 120;
  static constexpr unsigned long ALARM_FLASH_MS = 750;

  State state = State::Stopped;
  uint32_t presetSeconds = DEFAULT_PRESET_SECONDS;
  uint32_t remainingSeconds = DEFAULT_PRESET_SECONDS;
  bool presetDirty = false;
  int selectedDigit = 3;  // Defaults to minutes ones digit (00:0[5]:00)
  bool digitEditing = false;

  bool savedDisplayInverted = false;
  bool alarmInverted = false;
  bool touchFlashActive = false;
  bool cleanRefreshPending = true;

  unsigned long lastTickMs = 0;
  unsigned long lastFlashMs = 0;
  unsigned long touchFlashStartMs = 0;
  bool pendingSingleTap = false;
  unsigned long lastTapMs = 0;

  void loadPreset();
  void savePreset();
  void extractDigits(uint32_t totalSeconds, uint8_t out[6]) const;
  uint32_t packDigits(const uint8_t digits[6]) const;
  void adjustSelectedDigit(int delta);
  void toggleDigitSelection();
  void toggleStartStop();
  void resetToPreset();
  void dismissAlarm();

  void drawBigDigit(int x, int y, int w, int h, int thickness, uint8_t digit, bool ink) const;
  void drawColon(int x, int y, int h, int dotSize, bool ink) const;

 public:
  explicit TimerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("Timer", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool handlePowerSingleClick() override;
  bool handleForcedRefresh() override { return true; }
  bool preventAutoSleep() override { return state == State::Running || state == State::Alarm; }
};
