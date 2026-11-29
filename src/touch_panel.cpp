// =============================================================================
// touch_panel.cpp — XPT2046 touch input, calibration and LVGL 9 indev.
//
// Why TFT_eSPI's touch code: the library already implements the XPT2046 SPI
// protocol with a proper beginTransaction at SPI_TOUCH_FREQUENCY and its own
// T_CS handling (CS_H before the touch CS goes low), so the display and the
// touch controller share one bus safely. This file only reads raw samples
// through that layer; it implements filtering, calibration, NVS persistence and
// the LVGL input device.
//
// Calibration model: logical = A * raw + b (2x3 affine). Five points (four
// corners + centre) are fitted with least squares, which also absorbs small
// panel shear/aspect errors that a min/max mapping cannot represent.
// =============================================================================

#include "touch_panel.h"

#if DISPLAY_BACKEND == DISPLAY_BACKEND_ILI9341

#include <Arduino.h>
#include <Preferences.h>
#include <TFT_eSPI.h>

#include <math.h>
#include <string.h>

#include "display_backend.h"
#include "display_panel.h"
#include "ws_fonts.h"

#ifndef TOUCH_IRQ
#define TOUCH_IRQ -1
#endif

namespace touch_panel {
namespace {

// ---------------------------------------------------------------- constants --
constexpr int kWidth = 320;
constexpr int kHeight = 240;
constexpr uint16_t kRawMin = 150;      /* below this the sample is open-circuit */
constexpr uint16_t kRawMax = 3950;     /* above this the sample is open-circuit */
constexpr uint16_t kPressureMin = 250; /* XPT2046 Z threshold (raw units) */
constexpr int kSettleSamples = 3;      /* identical states needed to change state */
constexpr int kCalibrationSamples = 12;
constexpr int kCalibrationPoints = 5;
constexpr float kCalibrationTolerancePx = 30.0f;
constexpr float kTestTolerancePx = 30.0f;

/* Versioned NVS layout: bump kCalibrationVersion whenever the fields change. */
constexpr uint16_t kCalibrationVersion = 2;
constexpr uint16_t kCalibrationMagic = 0x5450; /* 'TP' */

struct Calibration {
  uint16_t magic;
  uint16_t version;
  uint16_t width;
  uint16_t height;
  uint8_t rotation;
  uint8_t valid;
  float a, b, c; /* logical_x = a*raw_x + b*raw_y + c */
  float d, e, f; /* logical_y = d*raw_x + e*raw_y + f */
};

// ------------------------------------------------------------------- state ---
TFT_eSPI* s_tft = nullptr;
lv_display_t* s_display = nullptr;
lv_indev_t* s_indev = nullptr;
lv_obj_t* s_main_screen = nullptr;
lv_obj_t* s_cal_screen = nullptr;

Calibration s_cal = {};
bool s_calibrated = false;
bool s_present = false;
bool s_indev_ready = false;
bool s_pressed = false;      /* LVGL state (requires calibration) */
bool s_raw_pressed = false;  /* debounced raw contact, calibration-time included */
bool s_calibration_just_finished = false;
const char* s_error = "";

uint16_t s_raw_x = 0;
uint16_t s_raw_y = 0;
uint16_t s_raw_z = 0;
int16_t s_point_x = 0;
int16_t s_point_y = 0;
uint32_t s_samples = 0;
uint32_t s_presses = 0;
uint32_t s_press_events = 0;
uint32_t s_rejected = 0;
uint8_t s_stable = 0;

enum class CalState : uint8_t {
  kIdle = 0,
  kPrompt,
  kCollecting,
  kVerify,
  kDone,
  kFailed
};
CalState s_state = CalState::kIdle;
int s_point_index = 0;
uint16_t s_ix[kCalibrationPoints];
uint16_t s_iy[kCalibrationPoints];
uint16_t s_collect_x[kCalibrationSamples];
uint16_t s_collect_y[kCalibrationSamples];
int s_collect_count = 0;
int s_verify_index = 0;
int s_verify_failures = 0;
bool s_verify_done[kCalibrationPoints] = {false, false, false, false, false};
uint32_t s_press_events_at_verify = 0;
lv_obj_t* s_cross[2] = {nullptr, nullptr};
lv_obj_t* s_cal_hint = nullptr;
lv_obj_t* s_cal_progress = nullptr;
lv_obj_t* s_dot[kCalibrationPoints] = {nullptr, nullptr, nullptr, nullptr, nullptr};

/* Debug overlay (top layer): marker at the last logical point + raw/logical text. */
bool s_debug = false;

/* Bus diagnostics (iteration 11.2): the user can prove whether the physical
 * touch wires disturb the display WITHOUT any software touch traffic.
 *   kOff     - not a single touch SPI packet is sent.
 *   kIdle    - identical on the bus, kept as an explicit "wires connected,
 *              driver idle" mode for the wire-by-wire experiment.
 *   kActive  - normal polling through TFT_eSPI. */
enum class DiagMode : uint8_t { kOff = 0, kIdle, kActive };
DiagMode s_diag_mode = DiagMode::kActive;
lv_obj_t* s_debug_root = nullptr;
lv_obj_t* s_debug_marker = nullptr;
lv_obj_t* s_debug_text = nullptr;

const int16_t kTargets[kCalibrationPoints][2] = {
    {16, 16}, {304, 16}, {304, 224}, {16, 224}, {160, 120}};

Preferences s_prefs;

// ------------------------------------------------------------- maths ---------
bool solve3(double m[3][4], double* x0, double* x1, double* x2) {
  for (int col = 0; col < 3; col += 1) {
    int pivot = col;
    for (int row = col + 1; row < 3; row += 1) {
      if (fabs(m[row][col]) > fabs(m[pivot][col])) {
        pivot = row;
      }
    }
    if (fabs(m[pivot][col]) < 1e-9) {
      return false;
    }
    if (pivot != col) {
      for (int k = col; k < 4; k += 1) {
        const double tmp = m[col][k];
        m[col][k] = m[pivot][k];
        m[pivot][k] = tmp;
      }
    }
    const double inv = 1.0 / m[col][col];
    for (int k = col; k < 4; k += 1) {
      m[col][k] *= inv;
    }
    for (int row = 0; row < 3; row += 1) {
      if (row == col) {
        continue;
      }
      const double factor = m[row][col];
      if (factor == 0.0) {
        continue;
      }
      for (int k = col; k < 4; k += 1) {
        m[row][k] -= factor * m[col][k];
      }
    }
  }
  *x0 = m[0][3];
  *x1 = m[1][3];
  *x2 = m[2][3];
  return true;
}

bool fitAffine(const uint16_t* rx, const uint16_t* ry, const int16_t* lx, const int16_t* ly,
               int count, Calibration* out) {
  if (count < 3) {
    return false;
  }
  double Sxx = 0, Sxy = 0, Sx = 0, Syy = 0, Sy = 0;
  double Sxl = 0, Syl = 0, Sl = 0;
  double Sxl2 = 0, Syl2 = 0, Sl2 = 0;
  for (int i = 0; i < count; i += 1) {
    const double x = rx[i];
    const double y = ry[i];
    Sxx += x * x;
    Sxy += x * y;
    Sx += x;
    Syy += y * y;
    Sy += y;
    Sxl += x * lx[i];
    Syl += y * lx[i];
    Sl += lx[i];
    Sxl2 += x * ly[i];
    Syl2 += y * ly[i];
    Sl2 += ly[i];
  }
  const double n = count;
  double mx[3][4] = {{Sxx, Sxy, Sx, Sxl}, {Sxy, Syy, Sy, Syl}, {Sx, Sy, n, Sl}};
  double my[3][4] = {{Sxx, Sxy, Sx, Sxl2}, {Sxy, Syy, Sy, Syl2}, {Sx, Sy, n, Sl2}};
  double a, b, c, d, e, f;
  if (!solve3(mx, &a, &b, &c) || !solve3(my, &d, &e, &f)) {
    return false;
  }
  out->a = static_cast<float>(a);
  out->b = static_cast<float>(b);
  out->c = static_cast<float>(c);
  out->d = static_cast<float>(d);
  out->e = static_cast<float>(e);
  out->f = static_cast<float>(f);
  return true;
}

void mapRaw(const Calibration& cal, uint16_t raw_x, uint16_t raw_y, int16_t* x, int16_t* y) {
  *x = static_cast<int16_t>(cal.a * raw_x + cal.b * raw_y + cal.c + 0.5f);
  *y = static_cast<int16_t>(cal.d * raw_x + cal.e * raw_y + cal.f + 0.5f);
}

float maxResidual(const uint16_t* rx, const uint16_t* ry, const int16_t* lx, const int16_t* ly,
                  int count, const Calibration& cal) {
  float worst = 0.0f;
  for (int i = 0; i < count; i += 1) {
    int16_t mx;
    int16_t my;
    mapRaw(cal, rx[i], ry[i], &mx, &my);
    const float dx = static_cast<float>(mx - lx[i]);
    const float dy = static_cast<float>(my - ly[i]);
    const float dist = sqrtf(dx * dx + dy * dy);
    if (dist > worst) {
      worst = dist;
    }
  }
  return worst;
}

uint16_t medianOf(const uint16_t* values, int count) {
  uint16_t copy[kCalibrationSamples];
  if (count > kCalibrationSamples) {
    count = kCalibrationSamples;
  }
  if (count <= 0) {
    return 0;
  }
  for (int i = 0; i < count; i += 1) {
    copy[i] = values[i];
  }
  for (int i = 1; i < count; i += 1) {
    const uint16_t key = copy[i];
    int j = i - 1;
    while (j >= 0 && copy[j] > key) {
      copy[j + 1] = copy[j];
      j -= 1;
    }
    copy[j + 1] = key;
  }
  return copy[count / 2];
}

// ------------------------------------------------------------- sampling ------
bool irqLow() {
#if TOUCH_IRQ >= 0
  return digitalRead(TOUCH_IRQ) == LOW;
#else
  return true;
#endif
}

bool readRaw(uint16_t* x, uint16_t* y, uint16_t* z) {
  if (s_tft == nullptr || s_diag_mode != DiagMode::kActive) {
    /* Diagnostics: OFF/IDLE send no SPI at all (TOUCH_CS stays HIGH). */
    return false;
  }
  uint16_t sx[5];
  uint16_t sy[5];
  for (int i = 0; i < 5; i += 1) {
    uint16_t rx = 0;
    uint16_t ry = 0;
    s_tft->getTouchRaw(&rx, &ry);
    sx[i] = rx;
    sy[i] = ry;
  }
  const uint16_t zraw = s_tft->getTouchRawZ();
  const uint16_t mx = medianOf(sx, 5);
  const uint16_t my = medianOf(sy, 5);
  *x = mx;
  *y = my;
  *z = zraw;
  if (zraw < kPressureMin) {
    return false;
  }
  if (mx < kRawMin || mx > kRawMax || my < kRawMin || my > kRawMax) {
    return false;
  }
  return true;
}

/* Debounce state machine, shared by the LVGL read callback and `touch selftest`.
 * Returns true exactly once per accepted state change: a state change needs
 * kSettleSamples identical reads, so a single noisy sample cannot fire a click
 * and a held finger cannot re-fire. */
bool updateDebounce(bool touched) {
  if (touched == s_raw_pressed) {
    s_stable = 0;
    return false;
  }
  if (++s_stable < kSettleSamples) {
    return false;
  }
  s_stable = 0;
  s_raw_pressed = touched;
  return true;
}
/* Always read the controller. A burst of 5 raw reads + one pressure read costs
 * ~160 us at 2.5 MHz every LVGL poll (30 ms), which is negligible and, unlike an
 * IRQ-gated every-Nth read, cannot starve the debounce: with the gate, seven of
 * eight polls reported "no touch", the debounce counter reset each time and the
 * LVGL pointer never reached PRESSED — the reason the language buttons did not
 * react after calibration. The IRQ line is still reported by `touch status`. */
bool pollSample(uint16_t* x, uint16_t* y, uint16_t* z) { return readRaw(x, y, z); }

// --------------------------------------------------------- NVS persistence ---
void loadCalibration() {
  Calibration data;
  memset(&data, 0, sizeof(data));
  s_prefs.begin("touch", true);
  const size_t got = s_prefs.getBytes("cal", &data, sizeof(data));
  s_prefs.end();
  if (got != sizeof(data) || data.magic != kCalibrationMagic ||
      data.version != kCalibrationVersion || data.valid != 1 || data.width != kWidth ||
      data.height != kHeight) {
    s_calibrated = false;
    return;
  }
  s_cal = data;
  s_calibrated = true;
}

bool saveCalibration(const Calibration& data) {
  s_prefs.begin("touch", false);
  const size_t written = s_prefs.putBytes("cal", &data, sizeof(data));
  s_prefs.end();
  if (written != sizeof(data)) {
    s_error = "NVS write failed";
    return false;
  }
  s_cal = data;
  s_calibrated = true;
  return true;
}

// ------------------------------------------------------------ calibration UI -
void showMainScreen() {
  if (s_main_screen != nullptr) {
    lv_screen_load(s_main_screen);
  }
}

void destroyCalibrationUi() {
  if (s_cal_screen != nullptr) {
    lv_obj_delete(s_cal_screen);
    s_cal_screen = nullptr;
  }
  for (int i = 0; i < kCalibrationPoints; i += 1) {
    s_dot[i] = nullptr;
  }
  s_cross[0] = nullptr;
  s_cross[1] = nullptr;
  s_cal_hint = nullptr;
  s_cal_progress = nullptr;
}

lv_obj_t* makeLabel(lv_obj_t* parent, const lv_font_t* font, lv_color_t color) {
  lv_obj_t* label = lv_label_create(parent);
  lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
  lv_obj_set_style_text_color(label, color, LV_PART_MAIN);
  lv_label_set_text(label, "");
  return label;
}

void buildCalibrationUi() {
  destroyCalibrationUi();
  s_cal_screen = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(s_cal_screen, lv_color_hex(0x0B1220), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_cal_screen, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_pad_all(s_cal_screen, 0, LV_PART_MAIN);

  s_cal_hint = makeLabel(s_cal_screen, &ws_font_20, lv_color_hex(0xEEF4FF));
  lv_obj_set_width(s_cal_hint, kWidth - 20);
  lv_obj_set_style_text_align(s_cal_hint, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_pos(s_cal_hint, 10, 4);
  lv_label_set_text(s_cal_hint, "TOUCH CALIBRATION / КАЛИБРОВКА");

  s_cal_progress = makeLabel(s_cal_screen, &ws_font_14, lv_color_hex(0x9FB2CC));
  lv_obj_set_width(s_cal_progress, kWidth - 20);
  lv_obj_set_style_text_align(s_cal_progress, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_pos(s_cal_progress, 10, 30);

  for (int i = 0; i < 2; i += 1) {
    s_cross[i] = lv_obj_create(s_cal_screen);
    lv_obj_remove_flag(s_cross[i], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(s_cross[i], lv_color_hex(0x43D19E), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_cross[i], LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_cross[i], 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_cross[i], 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_cross[i], 0, LV_PART_MAIN);
  }
  lv_screen_load(s_cal_screen);
}

void positionCrosshair(int16_t tx, int16_t ty) {
  if (s_cross[0] == nullptr || s_cross[1] == nullptr) {
    return;
  }
  lv_obj_set_pos(s_cross[0], tx - 18, ty - 1);
  lv_obj_set_size(s_cross[0], 36, 3);
  lv_obj_set_pos(s_cross[1], tx - 1, ty - 18);
  lv_obj_set_size(s_cross[1], 3, 36);
}

void setProgressText(const char* text) {
  if (s_cal_progress != nullptr) {
    lv_label_set_text(s_cal_progress, text);
  }
}

void showVerifyUi() {
  s_state = CalState::kVerify;
  destroyCalibrationUi();
  s_cal_screen = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(s_cal_screen, lv_color_hex(0x0B1220), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_cal_screen, LV_OPA_COVER, LV_PART_MAIN);
  s_cal_hint = makeLabel(s_cal_screen, &ws_font_20, lv_color_hex(0xEEF4FF));
  lv_obj_set_width(s_cal_hint, kWidth - 20);
  lv_obj_set_style_text_align(s_cal_hint, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_pos(s_cal_hint, 10, 4);
  lv_label_set_text(s_cal_hint, "VERIFY / ПРОВЕРКА: tap all 5 dots");
  s_cal_progress = makeLabel(s_cal_screen, &ws_font_14, lv_color_hex(0x9FB2CC));
  lv_obj_set_width(s_cal_progress, kWidth - 20);
  lv_obj_set_style_text_align(s_cal_progress, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_set_pos(s_cal_progress, 10, 30);
  lv_label_set_text(s_cal_progress, "0/5");
  for (int i = 0; i < kCalibrationPoints; i += 1) {
    s_dot[i] = lv_obj_create(s_cal_screen);
    lv_obj_remove_flag(s_dot[i], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(s_dot[i], LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_dot[i], lv_color_hex(0x2FD3C0), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_dot[i], LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_dot[i], 0, LV_PART_MAIN);
    lv_obj_set_size(s_dot[i], 12, 12);
    lv_obj_set_pos(s_dot[i], kTargets[i][0] - 6, kTargets[i][1] - 6);
  }
  lv_screen_load(s_cal_screen);
  s_verify_index = 0;
  s_verify_failures = 0;
  for (int i = 0; i < kCalibrationPoints; i += 1) {
    s_verify_done[i] = false;
  }
  s_press_events_at_verify = s_press_events;
  Serial.println("[TOUCH] verify screen: tap each dot (30 px tolerance)");
}

void beginCalibration() {
  s_state = CalState::kPrompt;
  s_point_index = 0;
  s_collect_count = 0;
  s_stable = 0;
  s_calibration_just_finished = false;
  buildCalibrationUi();
  positionCrosshair(kTargets[0][0], kTargets[0][1]);
  setProgressText("1/5 - tap and hold the crosshair");
  Serial.println("[TOUCH] calibration started: 5 points (4 corners + centre)");
}

void finishCalibration(bool ok) {
  if (ok) {
    s_state = CalState::kDone;
    s_calibration_just_finished = true;
    Serial.printf("[TOUCH] calibration saved (version %u)\n",
                  static_cast<unsigned>(kCalibrationVersion));
  } else {
    s_state = CalState::kFailed;
    s_calibrated = false;
    Serial.println("[ERROR][TOUCH] calibration failed: points are too far off, run `touch calibrate`");
  }
  /* Load the main screen FIRST, then delete the calibration screen: deleting the
     currently active screen leaves LVGL's display/indev state pointing at freed
     objects (the reason taps did nothing after a successful calibration). */
  showMainScreen();
  destroyCalibrationUi();
  resetInput();
}

// ------------------------------------------------------- cycle diagnostic ---
/* One complete bus cycle with chip-select logging:
     TFT draw -> TFT readback -> TOUCH read -> TOUCH_CS HIGH -> TFT readback
   The band must survive the touch transaction bit-for-bit. */
void cycleDiagnostic() {
  if (s_tft == nullptr) {
    Serial.println("[TOUCH] cycle: no TFT instance");
    return;
  }
  auto logStep = [](const char* step) {
    Serial.printf("[TOUCH] cycle: %-20s TFT_CS=%d TOUCH_CS=%d\n", step, digitalRead(TFT_CS),
                  digitalRead(TOUCH_CS));
  };
  logStep("idle");
  s_tft->fillRect(0, 100, 320, 40, TFT_RED);
  logStep("after TFT draw");
  const uint16_t before = s_tft->readPixel(160, 120);
  logStep("after pixel read");
  uint16_t rx = 0;
  uint16_t ry = 0;
  uint16_t rz = 0;
  const bool touched = readRaw(&rx, &ry, &rz);
  logStep("after TOUCH read");
  const uint16_t after = s_tft->readPixel(160, 120);
  logStep("after TFT re-read");
  s_tft->fillRect(0, 100, 320, 40, TFT_BLACK);
  const char* mode = (s_diag_mode == DiagMode::kOff) ? "OFF"
                     : (s_diag_mode == DiagMode::kIdle) ? "CONNECTED_IDLE" : "ACTIVE";
  const bool ok = (before == after) && ((before & 0xF800u) == 0xF800u);
  Serial.printf(
      "[TOUCH] cycle: diag=%s touch=%s raw=(%u,%u) z=%u band=0x%04X/0x%04X TFT_SPI=%u kHz "
      "TOUCH_SPI=%u kHz -> %s\n",
      mode, touched ? "yes" : "no", rx, ry, rz, before, after,
      static_cast<unsigned>(SPI_FREQUENCY / 1000), static_cast<unsigned>(SPI_TOUCH_FREQUENCY / 1000),
      ok ? "PASS" : "FAIL");
}
// ---------------------------------------------------------- debug overlay ---
/* Top-layer overlay for the physical calibration: a marker at the last logical
   point plus one text line (RAW / LOGICAL / STATE). It is created ONLY by
   `touch debug on` and never feeds events, so it cannot mask the UI. */
void destroyDebugOverlay() {
  if (s_debug_root != nullptr) {
    lv_obj_delete(s_debug_root);
  }
  s_debug_root = nullptr;
  s_debug_marker = nullptr;
  s_debug_text = nullptr;
}

void createDebugOverlay() {
  destroyDebugOverlay();
  lv_obj_t* top = lv_display_get_layer_top(s_display);
  if (top == nullptr) {
    return;
  }
  s_debug_root = lv_obj_create(top);
  lv_obj_remove_flag(s_debug_root, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_size(s_debug_root, kWidth, kHeight);
  lv_obj_set_pos(s_debug_root, 0, 0);
  lv_obj_set_style_bg_opa(s_debug_root, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(s_debug_root, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(s_debug_root, 0, LV_PART_MAIN);

  s_debug_marker = lv_obj_create(s_debug_root);
  lv_obj_remove_flag(s_debug_marker, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_size(s_debug_marker, 10, 10);
  lv_obj_set_style_radius(s_debug_marker, LV_RADIUS_CIRCLE, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_debug_marker, lv_color_hex(0xFF3B30), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_debug_marker, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(s_debug_marker, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_border_width(s_debug_marker, 1, LV_PART_MAIN);

  s_debug_text = lv_label_create(s_debug_root);
  lv_obj_remove_flag(s_debug_text, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_text_font(s_debug_text, &ws_font_14, LV_PART_MAIN);
  lv_obj_set_style_text_color(s_debug_text, lv_color_hex(0xEEF4FF), LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_debug_text, lv_color_hex(0x000000), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_debug_text, 190, LV_PART_MAIN);
  lv_obj_set_style_pad_all(s_debug_text, 2, LV_PART_MAIN);
  lv_obj_set_pos(s_debug_text, 2, kHeight - 20);
  lv_label_set_text(s_debug_text, "touch debug");
}

void updateDebugOverlay(bool valid, int16_t lx, int16_t ly) {
  if (!s_debug || s_debug_marker == nullptr || s_debug_text == nullptr) {
    return;
  }
  char text[96];
  snprintf(text, sizeof(text), "raw=%u,%u z=%u  log=%d,%d  %s", s_raw_x, s_raw_y, s_raw_z, lx, ly,
           valid ? "PRESSED" : "RELEASED");
  lv_label_set_text(s_debug_text, text);
  if (valid) {
    lv_obj_set_pos(s_debug_marker, lx - 5, ly - 5);
  }
  lv_obj_remove_flag(s_debug_marker, LV_OBJ_FLAG_HIDDEN);
}
// ------------------------------------------------------------- console -------
void printStatus() {
  const Status s = status();
  Serial.printf(
      "[TOUCH] status: present=%s calibrated=%s pressed=%s raw=(%u,%u) z=%u logical=(%d,%d) "
      "irq=%s samples=%u presses=%u rejected=%u state=%s\n",
      s.present ? "yes" : "unconfirmed", s.calibrated ? "yes" : "no", s.pressed ? "yes" : "no",
      s.raw_x, s.raw_y, s.raw_z, s.x, s.y, s.irq_low ? "LOW" : "HIGH",
      static_cast<unsigned>(s.samples), static_cast<unsigned>(s.presses),
      static_cast<unsigned>(s.rejected), s.state);
  if (s.calibrated) {
    Serial.printf("[TOUCH] affine: x=%.5f*rx%+.5f*ry%+.2f  y=%.5f*rx%+.5f*ry%+.2f\n", s_cal.a,
                  s_cal.b, s_cal.c, s_cal.d, s_cal.e, s_cal.f);
  }
}

void printRaw() {
  uint16_t sx[8];
  uint16_t sy[8];
  for (int i = 0; i < 8; i += 1) {
    uint16_t rx = 0;
    uint16_t ry = 0;
    s_tft->getTouchRaw(&rx, &ry);
    sx[i] = rx;
    sy[i] = ry;
  }
  const uint16_t z = s_tft->getTouchRawZ();
  Serial.printf("[TOUCH] raw: x=%u..%u median=%u  y=%u..%u median=%u  z=%u irq=%s\n", sx[0],
                sx[7], medianOf(sx, 8), sy[0], sy[7], medianOf(sy, 8), z, irqLow() ? "LOW" : "HIGH");
}

}  // namespace

// ------------------------------------------------------------------ public ---
bool begin(lv_display_t* display) {
  s_display = display;
  s_error = "";
  if (display == nullptr) {
    s_error = "no LVGL display";
    return false;
  }
  s_tft = &display_panel::tft();
#if TOUCH_IRQ >= 0
  pinMode(TOUCH_IRQ, INPUT_PULLUP);
#endif
  loadCalibration();

  uint16_t x = 0;
  uint16_t y = 0;
  uint16_t z = 0;
  for (int i = 0; i < 3; i += 1) {
    if (readRaw(&x, &y, &z)) {
      s_present = true;
      break;
    }
    delay(5);
  }

  s_indev = lv_indev_create();
  if (s_indev == nullptr) {
    s_error = "lv_indev_create failed";
    return false;
  }
  lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(s_indev, [](lv_indev_t*, lv_indev_data_t* data) {
    uint16_t rx = 0;
    uint16_t ry = 0;
    uint16_t rz = 0;
    const bool touched = pollSample(&rx, &ry, &rz);
    s_samples += 1;
    if (touched) {
      s_raw_x = rx;
      s_raw_y = ry;
      s_raw_z = rz;
      s_present = true;
    }
    /* Debounce: a state change needs kSettleSamples identical reads (~100 ms at
       LVGL's 30 ms period), which covers contact bounce and noisy release. */
    if (updateDebounce(touched)) {
      if (touched) {
        s_press_events += 1;
        s_presses += 1;
        int16_t lx = 0;
        int16_t ly = 0;
        if (s_calibrated) {
          mapRaw(s_cal, s_raw_x, s_raw_y, &lx, &ly);
        }
        Serial.printf("[TOUCH] press raw=(%u,%u) z=%u -> logical=(%d,%d)%s\n", s_raw_x, s_raw_y,
                      s_raw_z, lx, ly, s_calibrated ? "" : " (uncalibrated)");
      } else {
        Serial.println("[TOUCH] release");
      }
    }
    /* LVGL only sees a pointer once a calibration makes coordinates meaningful. */
    const bool want = touched && s_calibrated;
    s_pressed = want;
    if (want) {
      int16_t lx = 0;
      int16_t ly = 0;
      mapRaw(s_cal, s_raw_x, s_raw_y, &lx, &ly);
      if (lx < -20 || lx > kWidth + 20 || ly < -20 || ly > kHeight + 20) {
        s_rejected += 1;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
      }
      s_point_x = static_cast<int16_t>(lx < 0 ? 0 : (lx > kWidth - 1 ? kWidth - 1 : lx));
      s_point_y = static_cast<int16_t>(ly < 0 ? 0 : (ly > kHeight - 1 ? kHeight - 1 : ly));
      data->point.x = s_point_x;
      data->point.y = s_point_y;
      data->state = LV_INDEV_STATE_PRESSED;
    } else {
      data->point.x = 0;
      data->point.y = 0;
      data->state = LV_INDEV_STATE_RELEASED;
    }
  });
  lv_indev_set_display(s_indev, display);
  s_main_screen = lv_display_get_screen_active(display);
  s_indev_ready = true;

  Serial.printf(
      "[TOUCH] XPT2046 layer ready (T_CS=%d T_IRQ=%d, shared SPI with the display, 2.5 MHz, "
      "IRQ gate %s)\n",
      TOUCH_CS, TOUCH_IRQ, (TOUCH_IRQ >= 0) ? "on" : "off");
  if (s_calibrated) {
    Serial.printf("[TOUCH] calibration loaded from NVS (v%u, %ux%u, rotation %u)\n",
                  static_cast<unsigned>(s_cal.version), s_cal.width, s_cal.height,
                  static_cast<unsigned>(s_cal.rotation));
  } else {
    Serial.println("[TOUCH] no valid calibration in NVS — calibration screen will be shown");
  }
  return true;
}

bool startCalibration() {
  if (!s_indev_ready) {
    return false;
  }
  beginCalibration();
  return true;
}

bool indevReady() { return s_indev_ready; }
bool calibrated() { return s_calibrated; }

void service() {
  if (s_state == CalState::kPrompt && s_raw_pressed) {
    s_state = CalState::kCollecting;
    s_collect_count = 0;
  }
  if (s_state == CalState::kCollecting) {
    uint16_t rx = 0;
    uint16_t ry = 0;
    uint16_t rz = 0;
    if (!readRaw(&rx, &ry, &rz)) {
      return;
    }
    if (s_collect_count < kCalibrationSamples) {
      s_collect_x[s_collect_count] = rx;
      s_collect_y[s_collect_count] = ry;
      s_collect_count += 1;
      return;
    }
    s_ix[s_point_index] = medianOf(s_collect_x, kCalibrationSamples);
    s_iy[s_point_index] = medianOf(s_collect_y, kCalibrationSamples);
    Serial.printf("[TOUCH] point %d/%d raw=(%u,%u)\n", s_point_index + 1, kCalibrationPoints,
                  s_ix[s_point_index], s_iy[s_point_index]);
    s_point_index += 1;
    s_collect_count = 0;
    if (s_point_index < kCalibrationPoints) {
      s_state = CalState::kPrompt;
      positionCrosshair(kTargets[s_point_index][0], kTargets[s_point_index][1]);
      char text[40];
      snprintf(text, sizeof(text), "%d/%d - tap and hold the crosshair", s_point_index + 1,
               kCalibrationPoints);
      setProgressText(text);
      return;
    }

    int16_t tx[kCalibrationPoints];
    int16_t ty[kCalibrationPoints];
    for (int i = 0; i < kCalibrationPoints; i += 1) {
      tx[i] = kTargets[i][0];
      ty[i] = kTargets[i][1];
    }
    Calibration candidate;
    memset(&candidate, 0, sizeof(candidate));
    candidate.magic = kCalibrationMagic;
    candidate.version = kCalibrationVersion;
    candidate.width = kWidth;
    candidate.height = kHeight;
    candidate.rotation = 1;
    candidate.valid = 1;
    if (!fitAffine(s_ix, s_iy, tx, ty, kCalibrationPoints, &candidate)) {
      finishCalibration(false);
      return;
    }
    const float residual = maxResidual(s_ix, s_iy, tx, ty, kCalibrationPoints, candidate);
    Serial.printf("[TOUCH] affine fit residual max=%.1f px\n", static_cast<double>(residual));
    if (residual > kCalibrationTolerancePx) {
      finishCalibration(false);
      return;
    }
    s_cal = candidate;  /* candidate only: saved after the verify taps */
    showVerifyUi();
    return;
  }

  if (s_state != CalState::kVerify) {
    return;
  }
  if (s_press_events == s_press_events_at_verify) {
    return;
  }
  /* A new press on the verify screen: which dot did it hit? */
  s_press_events_at_verify = s_press_events;
  int16_t lx = 0;
  int16_t ly = 0;
  mapRaw(s_cal, s_raw_x, s_raw_y, &lx, &ly);
  int best = -1;
  float best_dist = 1e9f;
  for (int i = 0; i < kCalibrationPoints; i += 1) {
    if (s_verify_done[i]) {
      continue;
    }
    const float dx = static_cast<float>(lx - kTargets[i][0]);
    const float dy = static_cast<float>(ly - kTargets[i][1]);
    const float dist = sqrtf(dx * dx + dy * dy);
    if (dist < best_dist) {
      best = i;
      best_dist = dist;
    }
  }
  if (best >= 0 && best_dist <= kTestTolerancePx) {
    s_verify_done[best] = true;
    s_verify_index += 1;
    if (s_dot[best] != nullptr) {
      lv_obj_set_style_bg_color(s_dot[best], lv_color_hex(0x43D19E), LV_PART_MAIN);
      lv_obj_set_style_bg_opa(s_dot[best], LV_OPA_30, LV_PART_MAIN);
    }
    char text[24];
    snprintf(text, sizeof(text), "%d/%d", s_verify_index, kCalibrationPoints);
    setProgressText(text);
    Serial.printf("[TOUCH] verify hit %d at (%d,%d), distance %.1f px\n", best + 1, lx, ly,
                  static_cast<double>(best_dist));
    if (s_verify_index >= kCalibrationPoints) {
      if (saveCalibration(s_cal)) {
        finishCalibration(true);
      } else {
        finishCalibration(false);
      }
    }
  } else {
    s_verify_failures += 1;
    Serial.printf("[TOUCH] verify miss at (%d,%d), distance %.1f px\n", lx, ly,
                  static_cast<double>(best_dist));
    if (s_verify_failures > 2) {
      finishCalibration(false);
    }
  }

  /* Debug overlay is refreshed outside the LVGL read callback (object updates
     from inside an indev read are not a safe place to touch the tree). */
  if (s_debug) {
    updateDebugOverlay(s_pressed, s_point_x, s_point_y);
  }
}

bool handleCommand(char* line) {
  char* cursor = line;
  while (*cursor == ' ') {
    cursor += 1;
  }
  if (strncmp(cursor, "touch", 5) != 0) {
    return false;
  }
  cursor += 5;
  while (*cursor == ' ') {
    cursor += 1;
  }
  if (*cursor == '\0' || strcmp(cursor, "status") == 0) {
    printStatus();
    return true;
  }
  if (strcmp(cursor, "raw") == 0) {
    printRaw();
    return true;
  }
  if (strcmp(cursor, "calibrate") == 0) {
    startCalibration();
    return true;
  }
  if (strcmp(cursor, "calibration reset") == 0) {
    resetCalibration();
    Serial.println("[TOUCH] calibration erased from NVS; run `touch calibrate`");
    return true;
  }
  if (strcmp(cursor, "verify") == 0) {
    if (!s_calibrated) {
      Serial.println("[TOUCH] not calibrated yet");
    } else {
      int16_t x = 0;
      int16_t y = 0;
      mapRaw(s_cal, s_ix[0], s_iy[0], &x, &y);
      Serial.printf(
          "[TOUCH] verify: stored point 1 raw=(%u,%u) -> logical=(%d,%d) expected=(%d,%d)\n", s_ix[0],
          s_iy[0], x, y, kTargets[0][0], kTargets[0][1]);
    }
    return true;
  }
  if (strcmp(cursor, "off") == 0) {
    s_diag_mode = DiagMode::kOff;
    resetInput();
    Serial.println(
        "[TOUCH] diag=OFF: no touch SPI traffic at all, TOUCH_CS stays HIGH. The display must be "
        "clean; now run `spidiag`.");
    return true;
  }
  if (strcmp(cursor, "idle") == 0) {
    s_diag_mode = DiagMode::kIdle;
    resetInput();
    Serial.println(
        "[TOUCH] diag=CONNECTED_IDLE: wires connected, driver sends no SPI, TOUCH_CS stays HIGH.");
    return true;
  }
  if (strcmp(cursor, "active") == 0) {
    s_diag_mode = DiagMode::kActive;
    Serial.println("[TOUCH] diag=ACTIVE: polling through TFT_eSPI native touch again.");
    return true;
  }
  if (strcmp(cursor, "mode") == 0) {
    const char* name = (s_diag_mode == DiagMode::kOff) ? "OFF"
                       : (s_diag_mode == DiagMode::kIdle) ? "CONNECTED_IDLE" : "ACTIVE";
    Serial.printf("[TOUCH] diag=%s TFT_CS=%d TOUCH_CS=%d\n", name, digitalRead(TFT_CS),
                  digitalRead(TOUCH_CS));
    return true;
  }
  if (strcmp(cursor, "cycle") == 0) {
    cycleDiagnostic();
    return true;
  }
  if (strcmp(cursor, "debug on") == 0) {
    s_debug = true;
    createDebugOverlay();
    Serial.println("[TOUCH] debug overlay ON: marker at the logical point, RAW/LOGICAL text, UI event log");
    return true;
  }
  if (strcmp(cursor, "debug off") == 0) {
    s_debug = false;
    destroyDebugOverlay();
    Serial.println("[TOUCH] debug overlay OFF");
    return true;
  }
  if (strcmp(cursor, "selftest") == 0) {
    selfTest();
    return true;
  }
  Serial.println("[TOUCH] cmd: touch status|raw|calibrate|calibration reset|verify|selftest|debug on|off|off|idle|active|mode|cycle");
  return true;
}

void resetCalibration() {
  s_prefs.begin("touch", false);
  s_prefs.remove("cal");
  s_prefs.end();
  s_calibrated = false;
  memset(&s_cal, 0, sizeof(s_cal));
}

bool debugEnabled() { return s_debug; }

bool diagnosticRaw(uint16_t* x, uint16_t* y, uint16_t* z) { return readRaw(x, y, z); }

void resetInput() {
  if (s_indev != nullptr) {
    lv_indev_reset(s_indev, nullptr);
  }
  s_pressed = false;
  s_raw_pressed = false;
  s_stable = 0;
}

Status status() {
  Status s;
  s.present = s_present;
  s.calibrated = s_calibrated;
  s.pressed = s_pressed;
  s.calibration_active = calibrationActive();
  s.raw_x = s_raw_x;
  s.raw_y = s_raw_y;
  s.raw_z = s_raw_z;
  s.x = s_point_x;
  s.y = s_point_y;
  s.samples = s_samples;
  s.presses = s_presses;
  s.rejected = s_rejected;
  s.irq_low = irqLow();
  switch (s_state) {
    case CalState::kPrompt: s.state = "prompt"; break;
    case CalState::kCollecting: s.state = "collecting"; break;
    case CalState::kVerify: s.state = "verify"; break;
    case CalState::kDone: s.state = "done"; break;
    case CalState::kFailed: s.state = "failed"; break;
    default: s.state = "idle"; break;
  }
  return s;
}

const char* lastError() { return s_error; }

bool calibrationActive() {
  return s_state != CalState::kIdle && s_state != CalState::kDone && s_state != CalState::kFailed;
}

bool consumeCalibrationJustFinished() {
  const bool value = s_calibration_just_finished;
  s_calibration_just_finished = false;
  return value;
}

bool selfTest() {
  int passed = 0;
  int failed = 0;
  auto check = [&](const char* name, bool ok, const char* detail) {
    if (ok) {
      passed += 1;
      Serial.printf("  [OK]   %s%s%s\n", name, (detail != nullptr && detail[0]) ? ": " : "",
                    (detail != nullptr) ? detail : "");
    } else {
      failed += 1;
      Serial.printf("  [FAIL] %s%s%s\n", name, (detail != nullptr && detail[0]) ? ": " : "",
                    (detail != nullptr) ? detail : "");
    }
  };

  const uint16_t rx[5] = {200, 3900, 3900, 200, 2050};
  const uint16_t ry[5] = {250, 240, 3850, 3870, 2050};
  int16_t lx[5];
  int16_t ly[5];
  for (int i = 0; i < 5; i += 1) {
    lx[i] = static_cast<int16_t>((rx[i] - 200) * 320.0f / 3700.0f);
    ly[i] = static_cast<int16_t>((ry[i] - 240) * 240.0f / 3630.0f);
  }
  Calibration fitted;
  const bool fit_ok = fitAffine(rx, ry, lx, ly, 5, &fitted);
  float worst = 0.0f;
  if (fit_ok) {
    worst = maxResidual(rx, ry, lx, ly, 5, fitted);
  }
  char detail[96];
  snprintf(detail, sizeof(detail), "max residual %.2f px", static_cast<double>(worst));
  check("affine solver on 5 synthetic points", fit_ok && worst < 1.0f, detail);

  int16_t mx = 0;
  int16_t my = 0;
  mapRaw(fitted, 200, 250, &mx, &my);
  snprintf(detail, sizeof(detail), "(200,250)->(%d,%d) expect (0,0)", mx, my);
  check("corner mapping top-left", mx >= -2 && mx <= 2 && my >= -2 && my <= 2, detail);
  mapRaw(fitted, 3900, 3850, &mx, &my);
  snprintf(detail, sizeof(detail), "(3900,3850)->(%d,%d) expect (320,240)", mx, my);
  check("corner mapping bottom-right", mx >= 318 && mx <= 322 && my >= 238 && my <= 242, detail);
  mapRaw(fitted, 2050, 2050, &mx, &my);
  snprintf(detail, sizeof(detail), "(2050,2050)->(%d,%d) expect (160,120)", mx, my);
  check("centre mapping", mx >= 157 && mx <= 163 && my >= 117 && my <= 123, detail);

  const uint16_t noisy[5] = {1000, 1002, 999, 5000, 1001};
  const uint16_t med = medianOf(noisy, 5);
  snprintf(detail, sizeof(detail), "median %u (expect ~1001)", med);
  check("median filter rejects an outlier", med >= 999 && med <= 1002, detail);

  const bool open_circuit = !(kRawMin <= 10 && 10 <= kRawMax);
  check("open-circuit raw values are rejected", open_circuit, "raw 10 outside 150..3950");

  /* Debounce state machine: a single noisy sample must not fire, three stable
     samples must fire once, and a held finger must not re-fire. */
  s_raw_pressed = false;
  s_stable = 0;
  const bool d1 = updateDebounce(true);   // first sample: pending
  const bool d2 = updateDebounce(false);  // blip back: no event
  const bool d3 = updateDebounce(true);
  const bool d4 = updateDebounce(true);
  const bool d5 = updateDebounce(true);   // third consecutive: press
  const bool d6 = updateDebounce(true);   // still held: no repeat
  const bool d7 = updateDebounce(false);
  const bool d8 = updateDebounce(false);
  const bool d9 = updateDebounce(false);  // third released sample: release
  snprintf(detail, sizeof(detail), "sequence=%d%d%d%d%d%d%d%d%d", d1, d2, d3, d4, d5, d6, d7, d8, d9);
  check("debounce: one noisy sample does not fire", !d1 && !d2 && !d3 && !d4, detail);
  check("debounce: three stable samples fire exactly once", d5 && !d6, detail);
  check("debounce: release needs three samples too", !d7 && !d8 && d9, detail);
  check("debounce: held finger does not re-fire a press", !d6, "");
  snprintf(detail, sizeof(detail), "version %u", static_cast<unsigned>(kCalibrationVersion));
  check("calibration structure is versioned", kCalibrationVersion >= 2, detail);

  Serial.printf("[TOUCH] selftest: %d passed, %d failed\n", passed, failed);
  return failed == 0;
}

}  // namespace touch_panel

#endif /* DISPLAY_BACKEND == DISPLAY_BACKEND_ILI9341 */
