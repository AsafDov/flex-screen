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
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#else
#include "esp_lcd_panel_rgb.h"
#endif

// Drawing, by board:
// - ESP32-S3 (RGB panel, 800x480): LVGL draws straight into the panel's two frame buffers.
// - ESP32-P4 (MIPI-DSI panel, 1024x600): LVGL draws 800x480 frames into one buffer of its
//   own. After each frame the P4's pixel accelerator (PPA) scales what changed, x1.25, into
//   whichever of the panel's two frame buffers it isn't showing, which then takes over at
//   the end of the panel's frame while LVGL already draws the next one. The UI keeps one
//   layout for both boards; screenshots stay 800x480.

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
int shown_fb = 0;  // the frame buffer the panel shows, or takes over at the end of this frame
bool swap_pending = false;  // the panel was handed shown_fb and may still be on the other one
uint32_t swap_vsyncs = 0;  // vsyncs when it was handed over
uint32_t scale_us = 0;  // total spent scaling, for the benchmark

// Scaling x1.25 maps every 4 UI pixels onto exactly 5 panel pixels, so a piece of the
// picture that starts and ends on a multiple of 4 lands on whole panel pixels, the same
// ones the whole picture would. The accelerator blends each panel pixel from the UI pixels
// around it, though, and a piece scaled alone has nothing past its edges to blend with:
// its outermost panel pixels came out a shade off (scaleArea() takes care of that).
constexpr int kStep = 4;
static_assert(board::kWidth % kStep == 0 && board::kHeight % kStep == 0, "the UI is whole steps");
static_assert(board::kScaledWidth * kStep % board::kWidth == 0 && board::kScaledHeight * kStep % board::kHeight == 0,
              "a step scales to whole panel pixels");

// What a panel frame buffer is behind the UI's own buffer by: the areas (UI pixels, on
// whole steps) LVGL redrew since it was last brought up to date. Each of the two misses
// the areas of the frame it last took and the frame now, and only those get scaled.
constexpr int kMaxAreas = 48;
struct Stale {
  lv_area_t areas[kMaxAreas];
  int n = 0;
  bool all = true;  // the whole picture: at the start, or more areas than this keeps
};
Stale stale[2];

bool covers(const lv_area_t &outer, const lv_area_t &inner) {
  return outer.x1 <= inner.x1 && outer.y1 <= inner.y1 && outer.x2 >= inner.x2 && outer.y2 >= inner.y2;
}

void addStale(Stale &s, const lv_area_t &a) {
  if (s.all) return;
  for (int i = 0; i < s.n; i++)
    if (covers(s.areas[i], a)) return;  // an animation redraws the same area frame after frame
  int kept = 0;
  for (int i = 0; i < s.n; i++)
    if (!covers(a, s.areas[i])) s.areas[kept++] = s.areas[i];
  s.n = kept;
  if (s.n == kMaxAreas) {
    s.all = true;
    s.n = 0;
    return;
  }
  s.areas[s.n++] = a;
}

// The end of each frame the panel was sent. The driver moves to the frame buffer it was
// last handed right here, so from this point the one it was showing before is free.
bool IRAM_ATTR onFrameDone(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t *, void *) {
  vsyncs = vsyncs + 1;
  frames_refilled = frames_refilled + 1;  // no bounce buffers to fall behind: every frame is whole
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(vsync, &woken);
  return woken == pdTRUE;
}

// Until the panel has moved onto the frame buffer it was last handed, so the other one is
// free to scale into. LVGL draws the next frame into its own buffer in the meantime: this
// only waits if that was quicker than the panel's ~18 ms frame.
void waitForSwap() {
  if (!swap_pending) return;
  const uint32_t t0 = micros();
  while (vsyncs == swap_vsyncs)
    if (xSemaphoreTake(vsync, pdMS_TO_TICKS(50)) != pdTRUE) break;  // the panel stopped: don't hang
  swap_pending = false;
  vsync_wait_us += micros() - t0;
}

// A piece of the UI's buffer (UI pixels, on whole steps), scaled into a panel frame buffer
// at (12, 0) + x1.25. The 12 px either side of the 1000x600 picture stay black.
bool scale(const uint8_t *px, void *target, const lv_area_t &a) {
  const int w = lv_area_get_width(&a), h = lv_area_get_height(&a);
  ppa_srm_oper_config_t op = {};
  op.in.buffer = px;
  op.in.pic_w = board::kWidth;
  op.in.pic_h = board::kHeight;
  op.in.block_w = w;
  op.in.block_h = h;
  op.in.block_offset_x = a.x1;
  op.in.block_offset_y = a.y1;
  op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.out.buffer = target;
  op.out.buffer_size = size_t(board::kPanelWidth) * board::kPanelHeight * 2;
  op.out.pic_w = board::kPanelWidth;
  op.out.pic_h = board::kPanelHeight;
  op.out.block_offset_x = board::kScaledX + a.x1 * board::kScaledWidth / board::kWidth;
  op.out.block_offset_y = a.y1 * board::kScaledHeight / board::kHeight;
  op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
  op.scale_x = float(board::kScaledWidth) / board::kWidth;  // 1.25: a whole number of 16ths
  op.scale_y = float(board::kScaledHeight) / board::kHeight;
  op.mode = PPA_TRANS_MODE_BLOCKING;
  return ppa && ppa_do_scale_rotate_mirror(ppa, &op) == ESP_OK;
}

// A rectangle of panel pixels, copied from one panel-sized buffer to the same place in
// another by the accelerator (at x1 its blend takes each pixel whole).
bool copy(const void *from, void *to, int x, int y, int w, int h) {
  ppa_srm_oper_config_t op = {};
  op.in.buffer = from;
  op.in.pic_w = board::kPanelWidth;
  op.in.pic_h = board::kPanelHeight;
  op.in.block_w = w;
  op.in.block_h = h;
  op.in.block_offset_x = x;
  op.in.block_offset_y = y;
  op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.out.buffer = to;
  op.out.buffer_size = size_t(board::kPanelWidth) * board::kPanelHeight * 2;
  op.out.pic_w = board::kPanelWidth;
  op.out.pic_h = board::kPanelHeight;
  op.out.block_offset_x = x;
  op.out.block_offset_y = y;
  op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
  op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
  op.scale_x = 1;
  op.scale_y = 1;
  op.mode = PPA_TRANS_MODE_BLOCKING;
  return ppa && ppa_do_scale_rotate_mirror(ppa, &op) == ESP_OK;
}

void *scratch = nullptr;  // panel-sized: pieces of the picture scaled with a border

// A piece of the UI's buffer (on whole steps) scaled into a panel frame buffer, exactly
// as the whole picture would be there: it's scaled with a step more all round into the
// scratch buffer, and only the piece itself is copied over, without the border whose
// outermost pixels had nothing to blend with.
bool scaleArea(const uint8_t *px, void *target, const lv_area_t &a) {
  if (a.x1 == 0 && a.y1 == 0 && a.x2 == board::kWidth - 1 && a.y2 == board::kHeight - 1) return scale(px, target, a);
  const lv_area_t border = {LV_MAX(a.x1 - kStep, 0), LV_MAX(a.y1 - kStep, 0), LV_MIN(a.x2 + kStep, board::kWidth - 1),
                            LV_MIN(a.y2 + kStep, board::kHeight - 1)};
  if (!scratch || !scale(px, scratch, border)) return false;
  return copy(scratch, target, board::kScaledX + a.x1 * board::kScaledWidth / board::kWidth,
              a.y1 * board::kScaledHeight / board::kHeight, lv_area_get_width(&a) * board::kScaledWidth / board::kWidth,
              lv_area_get_height(&a) * board::kScaledHeight / board::kHeight);
}

// The UI's finished frame (800x480): what the frame buffer the panel isn't showing misses
// of it is scaled in, and the panel takes that buffer over at the end of the frame it's
// sending. This returns without waiting for that; the next frame does, if it has to.
void showFrame(const uint8_t *px) {
  waitForSwap();
  const int t = 1 - shown_fb;
  Stale &s = stale[t];
  const uint32_t t0 = micros();
  uint32_t area = 0;
  for (int i = 0; i < s.n; i++) area += lv_area_get_size(&s.areas[i]);
  bool ok = true;
  // A piece costs ~2.4x the whole picture's time per pixel (two passes, and its border):
  // past a third of the screen, one pass over all of it is quicker.
  if (s.all || area > uint32_t(board::kWidth) * board::kHeight / 3) {
    const lv_area_t whole = {0, 0, board::kWidth - 1, board::kHeight - 1};
    ok = scale(px, panel_fbs[t], whole);
  } else {
    for (int i = 0; i < s.n && ok; i++) ok = scaleArea(px, panel_fbs[t], s.areas[i]);
  }
  scale_us += micros() - t0;
  if (!ok) return;  // still stale: the next frame tries again
  s.n = 0;
  s.all = false;
  // The accelerator wrote the buffer, so the cache holds nothing of it to write back: the
  // one line handed over is only so the driver switches buffers.
  esp_lcd_panel_draw_bitmap(board::panel(), 0, 0, board::kPanelWidth, 1, panel_fbs[t]);
  swap_vsyncs = vsyncs;  // after the hand-over: a frame end before it doesn't count
  swap_pending = true;
  shown_fb = t;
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

// Direct mode, S3: LVGL renders into whichever frame buffer the panel isn't showing. After
// the last area of a frame, hand that buffer to the panel and wait for the vsync where
// it takes over, so LVGL never draws into the buffer being scanned out. (The CrowPanel:
// see showFrame().)
//
// (Rendering 32-line strips in internal RAM and copying them over was tried: slower,
// 125-240 ms a full redraw against 64-177 ms, because both buffers then have to be
// brought up to date by copying, and PSRAM bandwidth is what runs out.)
void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px) {
#if CONFIG_IDF_TARGET_ESP32P4
  // Every area LVGL redrew, out to whole steps, is stale in both panel frame buffers.
  lv_area_t a = *area;
  a.x1 = a.x1 / kStep * kStep;
  a.y1 = a.y1 / kStep * kStep;
  a.x2 = LV_MIN(a.x2 / kStep * kStep + kStep - 1, board::kWidth - 1);
  a.y2 = LV_MIN(a.y2 / kStep * kStep + kStep - 1, board::kHeight - 1);
  addStale(stale[0], a);
  addStale(stale[1], a);
#endif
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
// The panel's frame-end callback and frame buffers, the pixel accelerator, and LVGL's one
// draw buffer in PSRAM (aligned to the cache's 128-byte lines, for the accelerator's DMA).
// One is enough: the accelerator has read what it needs before flush() returns, and with
// one LVGL doesn't copy each frame's changes over into a second (0.27.0's "sync").
void attachPanel() {
  esp_lcd_dpi_panel_event_callbacks_t cbs = {};
  cbs.on_frame_buf_complete = onFrameDone;
  esp_lcd_dpi_panel_register_event_callbacks(board::panel(), &cbs, nullptr);
  esp_lcd_dpi_panel_get_frame_buffer(board::panel(), 2, &panel_fbs[0], &panel_fbs[1]);
  shown_fb = 0;
  swap_pending = false;
  stale[0] = Stale();  // both start black: the first frames scale the whole picture
  stale[1] = Stale();
  if (!ppa) {
    ppa_client_config_t cfg = {};
    cfg.oper_type = PPA_OPERATION_SRM;
    cfg.max_pending_trans_num = 1;
    if (ppa_register_client(&cfg, &ppa) != ESP_OK) ppa = nullptr;
  }
  constexpr size_t kSize = size_t(board::kWidth) * board::kHeight * 2;
  static void *buf = nullptr;
  if (!buf) buf = heap_caps_aligned_calloc(128, 1, kSize, MALLOC_CAP_SPIRAM);
  if (!scratch) scratch = heap_caps_aligned_calloc(128, 1, size_t(board::kPanelWidth) * board::kPanelHeight * 2, MALLOC_CAP_SPIRAM);
  lv_display_set_buffers(disp, buf, nullptr, kSize, LV_DISPLAY_RENDER_MODE_DIRECT);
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

#if CONFIG_IDF_TARGET_ESP32P4
uint32_t scaleUs() { return scale_us; }
#else
uint32_t scaleUs() { return 0; }
#endif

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
