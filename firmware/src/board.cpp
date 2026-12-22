// The Waveshare ESP32-S3-Touch-LCD-7. The CrowPanel ESP32-P4 is in board_p4.cpp; the
// firmware-update check at the bottom is shared.
#include "board.h"

#include <Arduino.h>
#include <Wire.h>

#include "esp_ota_ops.h"
#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S3

#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "touch_gt911.h"

namespace board {
namespace {

constexpr int kSda = 8;
constexpr int kScl = 9;
constexpr int kTouchInt = 4;

// The CH422G has no registers: each function is a one-byte write to its own I2C address.
constexpr uint8_t kExpSet = 0x24;  // bit 0 enables IO0-7 as outputs
constexpr uint8_t kExpIo = 0x38;   // IO0-7 output levels
constexpr uint8_t kExpOutputsOn = 0x01;

constexpr uint8_t kTouchReset = 1 << 1;
constexpr uint8_t kBacklight = 1 << 2;
constexpr uint8_t kLcdReset = 1 << 3;
constexpr uint8_t kSdCs = 1 << 4;
// IO5 (USB_SEL) high routes GPIO19/20 to the CAN transceiver and cuts the native USB
// port. The factory demo drives every output high, which is why its USB vanished.
// It stays low here.
constexpr uint8_t kUsbSel = 1 << 5;

uint8_t exp_out = kSdCs;  // SD card deselected, USB_SEL low, everything else held low
esp_lcd_panel_handle_t panel_handle = nullptr;

bool expWrite(uint8_t addr, uint8_t value) { return gt911::i2cWrite(addr, &value, 1); }

bool expSet(uint8_t mask, bool high) {
  exp_out = high ? (exp_out | mask) : (exp_out & ~mask);
  return expWrite(kExpIo, exp_out);
}

bool beginExpander() {
  exp_out &= ~kUsbSel;
  // Levels first, then enable the outputs, so USB_SEL never glitches high.
  return expWrite(kExpIo, exp_out) && expWrite(kExpSet, kExpOutputsOn) &&
         expWrite(kExpIo, exp_out);
}

// `start`: also start sending frames (begin() leaves that to startPanel()).
bool createPanel(bool start) {
  esp_lcd_rgb_panel_config_t cfg = {};
  cfg.clk_src = LCD_CLK_SRC_DEFAULT;
  cfg.timings.pclk_hz = 16 * 1000 * 1000;
  cfg.timings.h_res = kWidth;
  cfg.timings.v_res = kHeight;
  cfg.timings.hsync_pulse_width = 4;
  cfg.timings.hsync_back_porch = 8;
  cfg.timings.hsync_front_porch = 8;
  cfg.timings.vsync_pulse_width = 4;
  cfg.timings.vsync_back_porch = 8;
  cfg.timings.vsync_front_porch = 8;
  cfg.timings.flags.pclk_active_neg = 1;
  cfg.data_width = 16;
  cfg.bits_per_pixel = 16;
  cfg.num_fbs = 2;  // LVGL draws into one while the panel scans out the other
  // The CPU copies each frame from PSRAM into these internal-RAM lines, so PSRAM
  // traffic from Wi-Fi or drawing can't starve the panel and shift the picture.
  cfg.bounce_buffer_size_px = kWidth * 20;  // 2 x 32 KB: room for a late refill
  cfg.dma_burst_size = 64;
  cfg.hsync_gpio_num = 46;
  cfg.vsync_gpio_num = 3;
  cfg.de_gpio_num = 5;
  cfg.pclk_gpio_num = 7;
  cfg.disp_gpio_num = -1;
  // B3-B7, G2-G7, R3-R7
  const int data[16] = {14, 38, 18, 17, 10, 39, 0, 45, 48, 47, 21, 1, 2, 42, 41, 40};
  memcpy(cfg.data_gpio_nums, data, sizeof(data));
  cfg.flags.fb_in_psram = 1;

  // Created from setup(), so the panel's interrupt runs on core 1 with LVGL. On core 0
  // redraws were 25% faster, but its bounce-buffer refills then raced LVGL for PSRAM
  // and lost: the picture flickered. On the same core it interrupts LVGL and always wins.
  return esp_lcd_new_rgb_panel(&cfg, &panel_handle) == ESP_OK && esp_lcd_panel_reset(panel_handle) == ESP_OK &&
         (!start || esp_lcd_panel_init(panel_handle) == ESP_OK);
}

bool beginPanel() {
  expSet(kLcdReset, false);
  delay(10);
  expSet(kLcdReset, true);
  delay(100);
  return createPanel(false);
}

bool beginTouch() {
  // INT held low while reset releases selects the GT911's 0x5D address.
  pinMode(kTouchInt, OUTPUT);
  digitalWrite(kTouchInt, LOW);
  delay(10);
  expSet(kTouchReset, false);
  delay(100);
  expSet(kTouchReset, true);
  delay(200);
  pinMode(kTouchInt, INPUT);
  return gt911::begin();
}

}  // namespace

bool begin() {
  Wire.begin(kSda, kScl, 400000);
  if (!beginExpander()) {
    Serial.println("board: CH422G expander not responding");
    return false;
  }
  if (!beginPanel()) {
    Serial.println("board: RGB panel init failed");
    return false;
  }
  if (!beginTouch()) {
    Serial.println("board: GT911 touch not found");  // the display still works without it
  }
  return true;
}

esp_lcd_panel_handle_t panel() { return panel_handle; }

bool startPanel() { return panel_handle && esp_lcd_panel_init(panel_handle) == ESP_OK; }

bool recreatePanel() {
  if (panel_handle) esp_lcd_panel_del(panel_handle);
  panel_handle = nullptr;
  return createPanel(true);
}

void backlight(bool on) { expSet(kBacklight, on); }
bool backlightOn() { return exp_out & kBacklight; }

TouchInfo touchInfo() { return gt911::info(); }
bool startTouch() { return gt911::startTask(); }
bool readTouch(int16_t &x, int16_t &y) { return gt911::read(x, y); }

}  // namespace board

#endif  // CONFIG_IDF_TARGET_ESP32S3

namespace board {

bool keepFirmware() {
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (!running || esp_ota_get_state_partition(running, &state) != ESP_OK || state != ESP_OTA_IMG_PENDING_VERIFY) return false;
  return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
}

}  // namespace board
