// The deck's hardware, one of two boards, picked by the chip the firmware is built for:
// - ESP32-S3: Waveshare ESP32-S3-Touch-LCD-7 (board.cpp): 800x480 RGB panel, GT911 touch,
//   CH422G expander. Pins and timings from Espressif's ESP32_Display_Panel board file.
// - ESP32-P4: Elecrow CrowPanel Advanced 7" ESP32-P4 (board_p4.cpp; the 9" and 10.1" are
//   the same board): 1024x600 MIPI-DSI panel (EK79007), GT911 touch. Pins and timings
//   from Elecrow's V2.0 examples.
#pragma once

#include <stdint.h>
#include "esp_lcd_types.h"
#include "sdkconfig.h"

namespace board {

// The UI's size: LVGL draws at 800x480 on both boards.
constexpr int kWidth = 800;
constexpr int kHeight = 480;

#if CONFIG_IDF_TARGET_ESP32P4
// The panel's size. Each frame is scaled x1.25 onto it by the P4's pixel accelerator, to
// 1000x600 in the middle, with 12 px of black either side (display.cpp); touches are
// mapped back the same way (readTouch()).
constexpr int kPanelWidth = 1024;
constexpr int kPanelHeight = 600;
constexpr int kScaledWidth = kWidth * 5 / 4;   // 1000
constexpr int kScaledHeight = kHeight * 5 / 4;  // 600
constexpr int kScaledX = (kPanelWidth - kScaledWidth) / 2;  // 12
#endif

// Brings up I2C, the expander (S3), the panel (two frame buffers in PSRAM) and touch.
// Leaves the backlight off and the panel not yet sending frames: see startPanel().
bool begin();

// Starts sending the frame buffers to the panel. Until then the panel takes no memory
// bandwidth: on the S3, feeding it copies ~30 MB/s out of PSRAM in an interrupt on the
// loop's core, and building the UI took ~6 s with it running. Call once the UI is built,
// then draw the first frame and turn the backlight on.
bool startPanel();

esp_lcd_panel_handle_t panel();
// Deletes the panel and creates it again, with new (black) frame buffers: the RGB driver's
// state from scratch. See display::resyncSoon() for why. False if it couldn't. The P4's
// DSI panel has no bounce buffers to fall out of step: there it does nothing.
bool recreatePanel();
void backlight(bool on);
bool backlightOn();

// Starts the touch task: it polls the GT911 every 8 ms on core 0, so touch keeps being read
// while the loop draws. Call once after begin(). False if there's no GT911 or it couldn't
// start (readTouch() then polls the controller itself, as before).
bool startTouch();

// The touch task's latest: true while a finger is down; x/y keep the last position so a
// release still reports where it happened, in the UI's coordinates (kWidth x kHeight).
// A press that began and ended since the last call reads as down once, where it began,
// so quick taps during a long redraw aren't lost.
bool readTouch(int16_t &x, int16_t &y);

// The GT911's power and scan settings, read once at begin().
struct TouchInfo {
  bool ok = false;
  uint8_t config_version = 0;  // 0x8047
  uint8_t low_power = 0;       // 0x8055: idle seconds before it slows its scanning
  uint8_t refresh = 0;         // 0x8056: report interval is 5 + this, in ms
  uint16_t x_max = 0, y_max = 0;  // 0x8048-0x804B: the coordinates it reports go up to these
};
TouchInfo touchInfo();

// Keeps the running firmware if it came as an update and is still on trial (see main.cpp):
// the chip's bootloader stops going back to the previous one. True if it was on trial.
bool keepFirmware();

}  // namespace board
