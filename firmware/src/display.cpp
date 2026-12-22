#include "display.h"

#include <Arduino.h>
#include <lvgl.h>

#include "board.h"
#include "esp_lcd_panel_ops.h"
#include "freertos/semphr.h"
#include "load.h"
#include "lv_mem_psram.h"
#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32P4
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#else
#include "esp_lcd_panel_rgb.h"
#endif

// Drawing, by board:
// - ESP32-S3 (RGB panel, 800x480): LVGL draws straight into the panel's two frame buffers.
// - ESP32-P4 (MIPI-DSI panel, 1024x600): LVGL draws 800x480 frames into two buffers of its
//   own, and each finished frame is scaled x1.25 by the P4's pixel accelerator (PPA) into
//   whichever of the panel's two frame buffers it isn't showing, which then takes over.
//   The UI keeps one layout for both boards; screenshots stay 800x480.

// LVGL's one draw thread runs on core 0; the loop, LVGL's object walk and the panel's refills
// stay on core 1 (0.27.1). Its PSRAM traffic slows the refills (a refill-sized read took
// about twice as long), which flickered with 0.26.0's memory settings; with 0.27.0's caches
// and code in PSRAM it doesn't show, and draw time is 12-17% less. Two draw threads, one on
// each core, were ~15% slower: most of a redraw is the loop walking the objects, which can't
// be split. Touch has its own task on core 0 too (board::startTouch()).

// LVGL starts its draw thread ("swdraw", lv_draw_sw.c) with plain xTaskCreate, on no core in
// particular, and ESP-IDF pins an unpinned task to the core it's on the first time it uses
// the FPU. The linker routes every xTaskCreatePinnedToCore here (platformio.ini: --wrap): the
// draw thread goes to core 0, so it draws while the loop on core 1 walks the screen's objects
// and queues the next draw tasks. Every other task is created exactly as asked.
extern "C" BaseType_t __real_xTaskCreatePinnedToCore(TaskFunction_t code, const char *const name, const uint32_t stack,
                                                     void *const arg, UBaseType_t priority, TaskHandle_t *const created,
                                                     const BaseType_t core);

extern "C" BaseType_t __wrap_xTaskCreatePinnedToCore(TaskFunction_t code, const char *const name, const uint32_t stack,
                                                     void *const arg, UBaseType_t priority, TaskHandle_t *const created,
                                                     const BaseType_t core) {
  BaseType_t pin = core;
  if (core == tskNO_AFFINITY && name && strcmp(name, "swdraw") == 0) pin = 0;
  return __real_xTaskCreatePinnedToCore(code, name, stack, arg, priority, created, pin);
}

namespace display {
namespace {

SemaphoreHandle_t vsync;
lv_display_t *disp = nullptr;
const void *front = nullptr;
uint32_t vsync_wait_us = 0;  // total spent waiting for vsync, for the benchmark
volatile bool resync_wanted = false;
volatile uint32_t vsyncs = 0;
volatile uint32_t frames_refilled = 0;

#if CONFIG_IDF_TARGET_ESP32P4

ppa_client_handle_t ppa = nullptr;
void *panel_fbs[2] = {nullptr, nullptr};
int shown_fb = 0;  // the DPI panel starts on its first frame buffer

// The end of each frame the panel was sent. The driver moves to the frame buffer it was
// last handed right here, so from this point the one it was showing before is free.
bool IRAM_ATTR onFrameDone(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t *, void *) {
  vsyncs = vsyncs + 1;
  frames_refilled = frames_refilled + 1;  // no bounce buffers to fall behind: every frame is whole
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(vsync, &woken);
  return woken == pdTRUE;
}

// The UI's finished frame (800x480), scaled into the frame buffer the panel isn't showing
// at (12, 0), 1000x600; the 12 px either side stay black. Then the panel takes it over at
// the end of the frame it's sending, and this waits for that, so the next frame isn't
// scaled into the buffer still on screen.
void showFrame(const uint8_t *px) {
  void *target = panel_fbs[1 - shown_fb];
  ppa_srm_oper_config_t op = {};
  op.in.buffer = px;
  op.in.pic_w = board::kWidth;
  op.in.pic_h = board::kHeight;
  op.in.block_w = board::kWidth;
  op.in.block_h = board::kHeight;
  op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.out.buffer = target;
  op.out.buffer_size = size_t(board::kPanelWidth) * board::kPanelHeight * 2;
  op.out.pic_w = board::kPanelWidth;
  op.out.pic_h = board::kPanelHeight;
  op.out.block_offset_x = board::kScaledX;
  op.out.block_offset_y = 0;
  op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
  op.scale_x = float(board::kScaledWidth) / board::kWidth;  // 1.25: a whole number of 16ths
  op.scale_y = float(board::kScaledHeight) / board::kHeight;
  op.mode = PPA_TRANS_MODE_BLOCKING;
  if (!ppa || ppa_do_scale_rotate_mirror(ppa, &op) != ESP_OK) return;
  xSemaphoreTake(vsync, 0);  // drop a stale frame end from before the swap
  esp_lcd_panel_draw_bitmap(board::panel(), 0, 0, board::kPanelWidth, board::kPanelHeight, target);
  shown_fb = 1 - shown_fb;
  const uint32_t t0 = micros();
  xSemaphoreTake(vsync, pdMS_TO_TICKS(50));
  vsync_wait_us += micros() - t0;
}

#else

bool IRAM_ATTR onFrameRefilled(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *) {
  frames_refilled = frames_refilled + 1;
  return false;
}

bool IRAM_ATTR onVsync(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *) {
  vsyncs = vsyncs + 1;
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(vsync, &woken);
  return woken == pdTRUE;
}

#endif

// Direct mode: LVGL renders into whichever frame buffer the panel isn't showing. After
// the last area of a frame, hand that buffer to the panel and wait for the vsync where
// it takes over, so LVGL never draws into the buffer being scanned out.
//
// (Rendering 32-line strips in internal RAM and copying them over was tried: slower,
// 125-240 ms a full redraw against 64-177 ms, because both buffers then have to be
// brought up to date by copying, and PSRAM bandwidth is what runs out.)
void flush(lv_display_t *disp, const lv_area_t *, uint8_t *px) {
  if (lv_display_flush_is_last(disp)) {
#if CONFIG_IDF_TARGET_ESP32P4
    showFrame(px);
    front = px;
#else
    xSemaphoreTake(vsync, 0);  // drop a stale vsync from before the swap
    esp_lcd_panel_draw_bitmap(board::panel(), 0, 0, board::kWidth, board::kHeight, px);
    front = px;
    const uint32_t t0 = micros();
    xSemaphoreTake(vsync, pdMS_TO_TICKS(50));
    vsync_wait_us += micros() - t0;
#endif
  }
  lv_display_flush_ready(disp);
}

uint32_t last_touch_ms = 0;

void readTouch(lv_indev_t *, lv_indev_data_t *data) {
  int16_t x, y;
  const uint32_t t0 = micros();
  const bool down = board::readTouch(x, y);
  load::touch(micros() - t0);
  if (down) last_touch_ms = millis();
  data->point.x = x;
  data->point.y = y;
  data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

uint32_t tick() { return millis(); }

void onRefresh(lv_event_t *e) { lv_heap_set_rendering(lv_event_get_code(e) == LV_EVENT_REFR_START); }

#if CONFIG_IDF_TARGET_ESP32P4
// The panel's frame-end callback and frame buffers, the pixel accelerator, and LVGL's two
// draw buffers in PSRAM (aligned to the cache's 128-byte lines, for the accelerator's DMA).
void attachPanel() {
  esp_lcd_dpi_panel_event_callbacks_t cbs = {};
  cbs.on_frame_buf_complete = onFrameDone;
  esp_lcd_dpi_panel_register_event_callbacks(board::panel(), &cbs, nullptr);
  esp_lcd_dpi_panel_get_frame_buffer(board::panel(), 2, &panel_fbs[0], &panel_fbs[1]);
  shown_fb = 0;
  if (!ppa) {
    ppa_client_config_t cfg = {};
    cfg.oper_type = PPA_OPERATION_SRM;
    cfg.max_pending_trans_num = 1;
    if (ppa_register_client(&cfg, &ppa) != ESP_OK) ppa = nullptr;
  }
  constexpr size_t kSize = size_t(board::kWidth) * board::kHeight * 2;
  static void *buf0 = nullptr, *buf1 = nullptr;
  if (!buf0) buf0 = heap_caps_aligned_calloc(128, 1, kSize, MALLOC_CAP_SPIRAM);
  if (!buf1) buf1 = heap_caps_aligned_calloc(128, 1, kSize, MALLOC_CAP_SPIRAM);
  lv_display_set_buffers(disp, buf0, buf1, kSize, LV_DISPLAY_RENDER_MODE_DIRECT);
  front = nullptr;
}
#else
// The panel's vsync callback and its two frame buffers, as LVGL's draw buffers.
void attachPanel() {
  esp_lcd_rgb_panel_event_callbacks_t cbs = {};
  cbs.on_vsync = onVsync;
  cbs.on_frame_buf_complete = onFrameRefilled;
  esp_lcd_rgb_panel_register_event_callbacks(board::panel(), &cbs, nullptr);
  void *fb0 = nullptr;
  void *fb1 = nullptr;
  esp_lcd_rgb_panel_get_frame_buffer(board::panel(), 2, &fb0, &fb1);
  lv_display_set_buffers(disp, fb0, fb1, board::kWidth * board::kHeight * 2, LV_DISPLAY_RENDER_MODE_DIRECT);
  front = nullptr;
}
#endif

}  // namespace

void resyncSoon() { resync_wanted = true; }

void resyncIfNeeded() {
  if (!resync_wanted || !disp) return;
  resync_wanted = false;
#if !CONFIG_IDF_TARGET_ESP32P4  // the DSI panel reads its frame buffers by DMA: nothing to slip
  const bool lit = board::backlightOn();
  if (lit) board::backlight(false);  // the new frame buffers start black
  if (!board::recreatePanel()) return;  // nothing to show on: as after a failed start
  attachPanel();
  lv_obj_invalidate(lv_display_get_screen_active(disp));  // with the layers over it
  lv_refr_now(disp);
  if (lit) board::backlight(true);
#endif
}

uint32_t vsyncWaitUs() { return vsync_wait_us; }
void panelCounts(uint32_t &v, uint32_t &f) {
  v = vsyncs;
  f = frames_refilled;
}
uint32_t lastTouchMs() { return last_touch_ms; }
const void *frontBuffer() { return front; }

void begin() {
  lv_init();
  lv_tick_set_cb(tick);

  vsync = xSemaphoreCreateBinary();
  disp = lv_display_create(board::kWidth, board::kHeight);
  lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
  attachPanel();
  lv_display_set_flush_cb(disp, flush);
  lv_display_add_event_cb(disp, onRefresh, LV_EVENT_REFR_START, nullptr);
  lv_display_add_event_cb(disp, onRefresh, LV_EVENT_REFR_READY, nullptr);

  lv_indev_t *touch = lv_indev_create();
  lv_indev_set_type(touch, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(touch, readTouch);
}

}  // namespace display
