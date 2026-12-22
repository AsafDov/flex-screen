// The Elecrow CrowPanel Advanced 7" ESP32-P4, hardware V2.0 (the 9" and 10.1" are the same
// board): a 1024x600 MIPI-DSI panel with an EK79007 controller, GT911 touch, the backlight
// on a GPIO. Pins, timings and the panel's start-up commands come from Elecrow's V2.0
// examples (board_config.h, and the EK79007 driver in their ESP32_Display_Panel copy).
// The Waveshare ESP32-S3 board is in board.cpp.
#include "board.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include <Arduino.h>
#include <Wire.h>

#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_ldo_regulator.h"
#include "touch_gt911.h"

namespace board {
namespace {

constexpr int kSda = 45;
constexpr int kScl = 46;
constexpr int kTouchReset = 40;
constexpr int kTouchInt = 42;
constexpr int kBacklight = 31;  // the backlight driver's enable, high = on
constexpr int kLcdReset = 41;   // low = reset

// The SoC's own LDOs: channel 3 powers the MIPI-DSI PHY at 2.5 V, channel 4 the panel's
// side at 3.3 V. Elecrow's examples turn both on before anything else.
constexpr int kLdoPhy = 3, kLdoPhyMv = 2500;
constexpr int kLdoPanel = 4, kLdoPanelMv = 3300;

// Two lanes, as wired. 1024x600 RGB565 at 51 MHz needs ~410 Mbps a lane; 1000 leaves room.
constexpr int kLanes = 2;
constexpr int kLaneMbps = 1000;
constexpr int kPixelClockMhz = 51;  // with these porches: 51 MHz / (1414 x 654) = 55 Hz

esp_ldo_channel_handle_t ldo_phy = nullptr;
esp_ldo_channel_handle_t ldo_panel = nullptr;
esp_lcd_dsi_bus_handle_t dsi_bus = nullptr;
esp_lcd_panel_io_handle_t dbi_io = nullptr;
esp_lcd_panel_handle_t panel_handle = nullptr;
bool panel_started = false;
bool lit = false;

// Sent over the DSI link's command channel before the picture starts.
struct PanelCommand {
  uint8_t cmd;
  uint8_t value;  // the one parameter byte, if len is 1
  uint8_t len;
  uint16_t delay_ms;
};
const PanelCommand kPanelStart[] = {
    {0xB2, 0x10, 1, 0},  // pad control: 2 data lanes
    // The vendor's settings, as Elecrow's EK79007 driver sends them.
    {0x80, 0x8B, 1, 0},
    {0x81, 0x78, 1, 0},
    {0x82, 0x84, 1, 0},
    {0x83, 0x88, 1, 0},
    {0x84, 0xA8, 1, 0},
    {0x85, 0xE3, 1, 0},
    {0x86, 0x88, 1, 0},
    {0x11, 0, 0, 120},  // sleep out
    {0x29, 0, 0, 20},   // display on
};

bool acquireLdo(int channel, int mv, esp_ldo_channel_handle_t &handle) {
  esp_ldo_channel_config_t cfg = {};
  cfg.chan_id = channel;
  cfg.voltage_mv = mv;
  return esp_ldo_acquire_channel(&cfg, &handle) == ESP_OK;
}

bool beginPanel() {
  if (!acquireLdo(kLdoPhy, kLdoPhyMv, ldo_phy)) return false;
  if (!acquireLdo(kLdoPanel, kLdoPanelMv, ldo_panel)) Serial.println("board: LDO 4 (panel 3.3 V) not available");

  pinMode(kLcdReset, OUTPUT);
  digitalWrite(kLcdReset, LOW);
  delay(10);
  digitalWrite(kLcdReset, HIGH);
  delay(20);

  esp_lcd_dsi_bus_config_t bus = {};
  bus.bus_id = 0;
  bus.num_data_lanes = kLanes;
  bus.phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT;
  bus.lane_bit_rate_mbps = kLaneMbps;
  if (esp_lcd_new_dsi_bus(&bus, &dsi_bus) != ESP_OK) return false;

  esp_lcd_dbi_io_config_t io = {};
  io.virtual_channel = 0;
  io.lcd_cmd_bits = 8;
  io.lcd_param_bits = 8;
  if (esp_lcd_new_panel_io_dbi(dsi_bus, &io, &dbi_io) != ESP_OK) return false;

  esp_lcd_dpi_panel_config_t dpi = {};
  dpi.virtual_channel = 0;
  dpi.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT;
  dpi.dpi_clock_freq_mhz = kPixelClockMhz;
  dpi.pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565;
  // Two frame buffers in PSRAM (black to begin with): the pixel accelerator scales the
  // UI's frame into one while the panel shows the other (display.cpp).
  dpi.num_fbs = 2;
  dpi.video_timing.h_size = kPanelWidth;
  dpi.video_timing.v_size = kPanelHeight;
  dpi.video_timing.hsync_pulse_width = 70;
  dpi.video_timing.hsync_back_porch = 160;
  dpi.video_timing.hsync_front_porch = 160;
  dpi.video_timing.vsync_pulse_width = 10;
  dpi.video_timing.vsync_back_porch = 23;
  dpi.video_timing.vsync_front_porch = 21;
  return esp_lcd_new_panel_dpi(dsi_bus, &dpi, &panel_handle) == ESP_OK;
}

bool beginTouch() {
  // INT held low while reset releases selects the GT911's 0x5D address.
  pinMode(kTouchInt, OUTPUT);
  digitalWrite(kTouchInt, LOW);
  pinMode(kTouchReset, OUTPUT);
  digitalWrite(kTouchReset, LOW);
  delay(100);
  digitalWrite(kTouchReset, HIGH);
  delay(200);
  pinMode(kTouchInt, INPUT);
  return gt911::begin();
}

}  // namespace

bool begin() {
  pinMode(kBacklight, OUTPUT);
  digitalWrite(kBacklight, LOW);
  Wire.begin(kSda, kScl, 400000);
  if (!beginPanel()) {
    Serial.println("board: MIPI-DSI panel init failed");
    return false;
  }
  if (!beginTouch()) {
    Serial.println("board: GT911 touch not found");  // the display still works without it
  }
  return true;
}

esp_lcd_panel_handle_t panel() { return panel_handle; }

bool startPanel() {
  if (!panel_handle) return false;
  if (panel_started) return true;
  for (const PanelCommand &c : kPanelStart) {
    if (esp_lcd_panel_io_tx_param(dbi_io, c.cmd, c.len ? &c.value : nullptr, c.len) != ESP_OK) return false;
    if (c.delay_ms) delay(c.delay_ms);
  }
  panel_started = esp_lcd_panel_init(panel_handle) == ESP_OK;
  return panel_started;
}

bool recreatePanel() { return panel_handle != nullptr; }

void backlight(bool on) {
  digitalWrite(kBacklight, on ? HIGH : LOW);
  lit = on;
}
bool backlightOn() { return lit; }

TouchInfo touchInfo() { return gt911::info(); }
bool startTouch() { return gt911::startTask(); }

bool readTouch(int16_t &x, int16_t &y) {
  int16_t tx, ty;
  const bool down = gt911::read(tx, ty);
  // The controller's coordinates, onto the panel (in case its config isn't 1024x600),
  // then from the scaled picture back to the UI's 800x480.
  const TouchInfo info = gt911::info();
  const int px = info.x_max ? int(tx) * kPanelWidth / info.x_max : tx;
  const int py = info.y_max ? int(ty) * kPanelHeight / info.y_max : ty;
  x = int16_t(constrain((px - kScaledX) * kWidth / kScaledWidth, 0, kWidth - 1));
  y = int16_t(constrain(py * kHeight / kScaledHeight, 0, kHeight - 1));
  return down;
}

}  // namespace board

#endif  // CONFIG_IDF_TARGET_ESP32P4
