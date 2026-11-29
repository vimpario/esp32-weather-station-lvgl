// =============================================================================
// display_panel.cpp — physical ILI9341 backend (DISPLAY_BACKEND=1).
//
// Hardware fixed by iteration 10 (module "2.4 TFT SPI 240x320 v1.3"):
//   SCK=GPIO18 MOSI=GPIO23 MISO=GPIO19 CS=GPIO27 DC=GPIO26 RST=GPIO25, LED=3.3V.
//   The pins are configured through TFT_eSPI build flags in platformio.ini
//   (USER_SETUP_LOADED), so no library file is patched.
//
// Pipeline: TFT_eSPI (SPI master) <- LVGL flush callback <- shared UI
// (include/lvgl_ui.h) <- PresentationModel <- main.cpp. Nothing in this file
// reads a sensor or knows about Wi-Fi/HTTP.
//
// Buffer strategy: one partial draw buffer of 320x40 RGB565 pixels (25 600 B),
// measured rather than guessed — a full 320x240 frame would cost 150 KiB and
// cannot coexist with the Wi-Fi/WebServer heap on this board. With a 40-line
// buffer the maximum flush is ~19 KiB (~5 ms at 40 MHz SPI).
// =============================================================================

#include "display_panel.h"

#if DISPLAY_BACKEND == DISPLAY_BACKEND_ILI9341

#include <Arduino.h>
#include <TFT_eSPI.h>

#include <string.h>

#include "display_backend.h"
#include "i18n.h"
#include "lvgl_ui.h"
#include "touch_panel.h"
#include "weather_core.h"

#ifndef UI_DEFAULT_LOCALE
#define UI_DEFAULT_LOCALE 1  /* 1 = RU, 0 = EN */
#endif

namespace display_panel {
namespace {

// ---------------------------------------------------------------- constants --
constexpr int kWidth = 320;          /* logical landscape size (= UI geometry) */
constexpr int kHeight = 240;
constexpr int kBufferLines = 40;     /* 320x40x2 = 25 600 B draw buffer */
constexpr uint32_t kLanguageScreenDwellMs = 3000;  /* selector visible, then UI */
constexpr uint32_t kHistoryIntervalMs = 2000;
constexpr int kHistoryMax = 192;
constexpr uint32_t kStatsWindowMs = 5000;
constexpr uint8_t kRotation = 1;     /* 1 = landscape 320x240 (rotation 3 = 180 deg flip) */

constexpr Locale kDefaultLocale = (UI_DEFAULT_LOCALE != 0) ? Locale::kRu : Locale::kEn;

// ---------------------------------------------------------------- hardware ---
TFT_eSPI s_tft;

alignas(4) lv_color_t s_draw_buf[kWidth * kBufferLines];
lv_display_t* s_display = nullptr;

bool s_attached = false;   /* LVGL display exists, frames are pushed over SPI */
bool s_touch_ready = false; /* LVGL pointer indev registered */
lv_obj_t* s_main_screen = nullptr; /* the UI screen (not the calibration screen) */
uint32_t s_last_data_diag_ms = 0; /* [WEATHER]/[PRESENTATION]/[LVGL] throttle */
bool s_confirmed = false;  /* the SPI read path proved a controller is there */
const char* s_error = "";
uint16_t s_panel_id = 0;

// ------------------------------------------------------------------- state ---
ws_ui::Ui s_ui;
Locale s_locale = kDefaultLocale;
DisplayMode s_mode = DisplayMode::kNumeric;
bool s_mode_applied = false;
bool s_dashboard = false;
uint32_t s_language_screen_ms = 0;
uint32_t s_last_tick_ms = 0;

// history ring fed from PresentationModel::fraction (no re-computation here)
float s_history[3][kHistoryMax];
int s_history_count = 0;
uint32_t s_history_last_ms = 0;
char s_history_label[16] = "";

/* Last frame the station handed us: the serial diagnostics (`verify`) redraw
   modes without waiting for the next 1 Hz update. */
PresentationModel s_last_model;
ws_ui::StatusView s_last_status;

// statistics
struct Counters {
  uint32_t frames = 0;
  uint32_t flushes = 0;
  uint32_t pixels = 0;
  uint32_t panel_reads = 0;
  uint32_t heap_free = 0;
  uint32_t window_frames = 0;
  uint32_t window_start_ms = 0;
  uint16_t fps_x10 = 0;
};
Counters s_counters;

// serial console line buffer
char s_line[48];
size_t s_line_len = 0;

// ------------------------------------------------------------- LVGL glue -----
void flush_cb(lv_display_t* display, const lv_area_t* area, uint8_t* px_map) {
  const int32_t w = area->x2 - area->x1 + 1;
  const int32_t h = area->y2 - area->y1 + 1;
  if (w > 0 && h > 0 && s_attached) {
    /* TFT_eSPI expects big-endian RGB565 on the wire, LVGL produces native
       little-endian, so swap = true. */
    s_tft.startWrite();
    s_tft.setAddrWindow(area->x1, area->y1, w, h);
    s_tft.pushColors(reinterpret_cast<uint16_t*>(px_map), static_cast<uint32_t>(w * h), true);
    s_tft.endWrite();
    s_counters.flushes += 1;
    s_counters.pixels += static_cast<uint32_t>(w * h);
  }
  lv_display_flush_ready(display);
}

uint16_t readPanelIdBytes() {
  /* RDID4 (0x04) returns 3 bytes: 0x00 0x93 0x41. The exact dummy count differs
     between controllers, so four bytes are read and the signature is searched. */
  uint8_t bytes[4] = {0, 0, 0, 0};
  for (uint8_t i = 0; i < 4; i += 1) {
    bytes[i] = s_tft.readcommand8(0x04, i);
  }
  for (int i = 0; i + 1 < 4; i += 1) {
    if (bytes[i] == 0x93 && bytes[i + 1] == 0x41) {
      return 0x9341;
    }
  }
  return 0;
}

uint16_t readPixelSafe(int32_t x, int32_t y) {
  const uint16_t value = s_tft.readPixel(x, y);
  s_counters.panel_reads += 1;
  return value;
}

bool plausibleColor(uint16_t a, uint16_t b) {
  /* The panel stores the exact RGB565 word we wrote; allow a tiny tolerance for
     modules that return a shifted sample. */
  const int dr = abs(((a >> 11) & 0x1F) - ((b >> 11) & 0x1F));
  const int dg = abs(((a >> 5) & 0x3F) - ((b >> 5) & 0x3F));
  const int db = abs((a & 0x1F) - (b & 0x1F));
  return dr <= 2 && dg <= 3 && db <= 2;
}

// -------------------------------------------------------------- history ------
void sampleHistory(const PresentationModel& model) {
  const uint32_t now = millis();
  if (s_history_count > 0 && now - s_history_last_ms < kHistoryIntervalMs) {
    return;
  }
  s_history_last_ms = now;
  if (s_history_count == kHistoryMax) {
    for (int m = 0; m < 3; m += 1) {
      memmove(&s_history[m][0], &s_history[m][1], sizeof(float) * (kHistoryMax - 1));
    }
    s_history_count -= 1;
  }
  /* fraction is already the normalised position inside the metric's range. */
  s_history[0][s_history_count] = model.temperature.fraction;
  s_history[1][s_history_count] = model.humidity.fraction;
  s_history[2][s_history_count] = model.pressure.fraction;
  s_history_count += 1;
}

ws_ui::HistoryView historyView() {
  ws_ui::HistoryView view;
  view.available = s_history_count >= 2;
  view.count = s_history_count;
  /* Localized window label, recomputed so a `lang` switch also updates the
     chart axis of an already-collected buffer. */
  formatRetention(static_cast<uint32_t>(kHistoryMax * kHistoryIntervalMs / 1000), s_locale,
                  s_history_label, sizeof(s_history_label));
  view.window_label = s_history_label;
  for (int m = 0; m < 3; m += 1) {
    view.series[m] = s_history[m];
    view.series_count[m] = s_history_count;
  }
  return view;
}

// ------------------------------------------------------------ paint probe ----
/* Isolates the layer that misbehaves: direct TFT_eSPI fill, the exact
   pushColors call the flush uses, and a full-screen LVGL object. Each step reads
   the pixels back from the panel's GRAM. */
void paintDiagnostic() {
  if (!s_attached) {
    Serial.println("[PANEL] paint: panel not attached");
    return;
  }
  s_tft.fillScreen(TFT_BLACK);
  s_tft.fillRect(0, 0, 107, 240, TFT_RED);
  s_tft.fillRect(107, 0, 107, 240, TFT_GREEN);
  s_tft.fillRect(214, 0, 106, 240, TFT_BLUE);
  Serial.printf("[PANEL] paint[1] direct fillRect bands: red=0x%04X green=0x%04X blue=0x%04X\n",
                readPixelSafe(50, 120), readPixelSafe(160, 120), readPixelSafe(270, 120));

  uint16_t block[64];
  for (int i = 0; i < 64; i += 1) {
    block[i] = 0xF800;
  }
  s_tft.startWrite();
  s_tft.setAddrWindow(20, 20, 8, 8);
  s_tft.pushColors(block, 64, true);
  s_tft.endWrite();
  Serial.printf("[PANEL] paint[2] direct pushColors red: read=0x%04X expect=0xF800\n",
                readPixelSafe(22, 22));

  lv_obj_t* screen = lv_display_get_screen_active(s_display);
  lv_obj_t* fill = lv_obj_create(screen);
  lv_obj_set_size(fill, 320, 240);
  lv_obj_set_pos(fill, 0, 0);
  lv_obj_set_style_radius(fill, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(fill, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(fill, 0, LV_PART_MAIN);
  lv_obj_set_style_bg_color(fill, lv_color_hex(0xFF0000), LV_PART_MAIN); /* #FF0000 = red */
  lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_invalidate(screen);
  lv_refr_now(s_display);
  Serial.printf("[PANEL] paint[3] LVGL full red: 0x%04X 0x%04X 0x%04X (expect 0xF800)\n",
                readPixelSafe(10, 10), readPixelSafe(160, 120), readPixelSafe(300, 220));
  lv_obj_delete(fill);
  lv_obj_invalidate(screen);
  lv_refr_now(s_display);
}

/* FNV-1a over a 16x12 grid of the glass: a cheap, deterministic fingerprint of
   what the panel really holds. Used by `verify` to prove that modes/locales/
   screens produce different pictures on the glass. */
uint32_t sampleHash() {
  uint32_t hash = 2166136261u;
  for (int y = 10; y < 240; y += 20) {
    for (int x = 10; x < 320; x += 20) {
      const uint16_t pixel = readPixelSafe(x, y);
      hash = (hash ^ pixel) * 16777619u;
    }
  }
  return hash;
}

/** Counts pixels clearly brighter than the glass card background in a
 *  rectangle. The value text is drawn in the semantic colour (e.g. #43D19E for
 *  a comfort temperature), which is well above 0x3000 in RGB565, while the card
 *  background sits around 0x1100. */
int countBrightPixels(int x0, int y0, int x1, int y1) {
  int bright = 0;
  for (int y = y0; y < y1; y += 2) {
    for (int x = x0; x < x1; x += 2) {
      const uint16_t p = readPixelSafe(x, y);
      if (p > 0x3000u) {
        bright += 1;
      }
    }
  }
  return bright;
}

/* End-to-end proof on the glass: every mode must produce a different picture,
   RU and EN must differ, and the language screen must differ from the dashboard.
   A visible numeric dashboard must contain bright text pixels in the value area. */
bool verifyAll() {
  if (!s_attached) {
    Serial.println("[PANEL] verify: panel not attached");
    return false;
  }
  if (s_counters.frames == 0) {
    Serial.println(
        "[PANEL] verify: no dashboard frame yet (calibrate the touch panel and choose a language "
        "first)");
    return false;
  }
  /* Verify operates on the UI screen, not on the calibration overlay. */
  if (s_main_screen != nullptr) {
    lv_screen_load(s_main_screen);
  }
  const bool saved_animations = s_ui.animations;
  s_ui.animations = false;  /* deterministic pictures, no mid-animation samples */
  s_dashboard = true;
  s_mode_applied = false;
  setLocale(Locale::kRu);
  delay(200);
  lv_refr_now(s_display);

  DisplayMode modes[kDisplayModeCount] = {DisplayMode::kNumeric, DisplayMode::kHorizontal,
                                          DisplayMode::kBars, DisplayMode::kGauges,
                                          DisplayMode::kHistory};
  uint32_t hashes[kDisplayModeCount] = {0};
  for (uint8_t i = 0; i < kDisplayModeCount; i += 1) {
    s_mode = modes[i];
    s_mode_applied = false;
    ws_ui::ui_set_mode(s_ui, s_mode);
    s_mode_applied = true;
    ws_ui::ui_update(s_ui, s_last_model, nullptr);
    ws_ui::ui_update_status(s_ui, s_last_status);
    if (s_mode == DisplayMode::kHistory) {
      ws_ui::ui_update_history(s_ui, s_last_model, historyView());
    }
    delay(250);
    lv_refr_now(s_display);
    hashes[i] = sampleHash();
    Serial.printf("[PANEL] verify: mode=%-10s hash=0x%08X\n", displayModeId(modes[i]),
                  static_cast<unsigned>(hashes[i]));
  }
  int unique = 0;
  for (uint8_t i = 0; i < kDisplayModeCount; i += 1) {
    bool duplicate = false;
    for (uint8_t j = 0; j < i; j += 1) {
      if (hashes[i] == hashes[j]) {
        duplicate = true;
      }
    }
    if (!duplicate) {
      unique += 1;
    }
  }

  /* numeric dashboard: the value area must contain bright text pixels */
  s_mode = DisplayMode::kNumeric;
  s_mode_applied = false;
  ws_ui::ui_set_mode(s_ui, s_mode);
  s_mode_applied = true;
  ws_ui::ui_update(s_ui, s_last_model, nullptr);
  delay(250);
  lv_refr_now(s_display);
  const DisplayLayout layout = computeLayout(s_mode, s_last_model, s_ui.geometry);
  const int bright = countBrightPixels(layout.metrics[0].value.x, layout.metrics[0].value.y,
                                       layout.metrics[0].value.x + layout.metrics[0].value.w,
                                       layout.metrics[0].value.y + layout.metrics[0].value.h);
  const uint32_t hash_ru = sampleHash();

  setLocale(Locale::kEn);
  delay(400);
  lv_refr_now(s_display);
  const uint32_t hash_en = sampleHash();

  const uint32_t hash_dashboard = hash_en;
  ws_ui::ui_apply_text_locale(s_ui, Locale::kEn);
  ws_ui::ui_set_screen(s_ui, AppScreen::kLanguageSelection);
  delay(400);
  lv_refr_now(s_display);
  const uint32_t hash_language = sampleHash();
  s_dashboard = true;
  setLocale(Locale::kEn);
  delay(300);
  lv_refr_now(s_display);

  const bool modes_differ = (unique == kDisplayModeCount);
  const bool locales_differ = (hash_ru != hash_en);
  const bool screen_differs = (hash_language != hash_dashboard);
  const bool text_visible = bright >= 12;
  Serial.printf(
      "[PANEL] verify: unique modes=%d/%d locale_ru=0x%08X locale_en=0x%08X "
      "language_screen=0x%08X bright_value_pixels=%d\n",
      unique, static_cast<int>(kDisplayModeCount), static_cast<unsigned>(hash_ru),
      static_cast<unsigned>(hash_en), static_cast<unsigned>(hash_language), bright);
  const bool ok = modes_differ && locales_differ && screen_differs && text_visible;
  Serial.printf("[PANEL] verify %s: modes %s, locales %s, language screen %s, text %s\n",
                ok ? "PASS" : "FAIL", modes_differ ? "ok" : "SAME",
                locales_differ ? "ok" : "SAME", screen_differs ? "ok" : "SAME",
                text_visible ? "ok" : "NOT FOUND");
  s_ui.animations = saved_animations;
  return ok;
}

// ------------------------------------------------------- touch hit testing ----
/* Proves that the touch coordinates will land on the right widget: walks LVGL's
 * own hit-test (the exact function the pointer indev uses) at the centre of every
 * mode button and the language toggle, and reports which object is found. This is
 * hardware-independent verification of the input wiring; the finger itself is the
 * only remaining manual step. */
bool navHitTest() {
  if (!s_attached) {
    Serial.println("[PANEL] navtest: panel not attached");
    return false;
  }
  /* Hit testing needs the UI screen on the display (not the calibration overlay). */
  if (s_main_screen != nullptr) {
    lv_screen_load(s_main_screen);
  }
  s_dashboard = true;
  s_mode_applied = false;
  ws_ui::ui_apply_locale(s_ui, s_locale);
  lv_refr_now(s_display);
  lv_obj_update_layout(s_ui.root);

  int passed = 0;
  int failed = 0;
  auto probe = [&](const char* name, lv_obj_t* expected) {
    if (expected == nullptr) {
      failed += 1;
      Serial.printf("  [FAIL] %s: object missing\n", name);
      return;
    }
    lv_area_t area;
    lv_obj_get_coords(expected, &area);
    lv_point_t point;
    point.x = (area.x1 + area.x2) / 2;
    point.y = (area.y1 + area.y2) / 2;
    lv_obj_t* hit = lv_indev_search_obj(lv_screen_active(), &point);
    /* A hit on a child of the button (its label) still routes the click to the
       button via event bubbling; accept the button or any of its descendants. */
    bool ok = (hit == expected);
    for (lv_obj_t* p = hit; p != nullptr && !ok; p = lv_obj_get_parent(p)) {
      ok = (p == expected);
    }
    if (ok) {
      passed += 1;
    } else {
      failed += 1;
    }
    Serial.printf("  [%s] %-22s centre=(%d,%d) rect=%dx%d hit=%s\n", ok ? "OK" : "FAIL", name,
                  static_cast<int>(point.x), static_cast<int>(point.y),
                  static_cast<int>(area.x2 - area.x1 + 1),
                  static_cast<int>(area.y2 - area.y1 + 1), ok ? "expected" : "OTHER");
  };

  for (uint8_t i = 0; i < kDisplayModeCount; i += 1) {
    char label[32];
    snprintf(label, sizeof(label), "mode %s", displayModeId(displayModeAt(i)));
    probe(label, s_ui.nav_button[i]);
  }
  probe("language toggle", s_ui.nav_lang);
  Serial.printf("[PANEL] navtest: %d passed, %d failed\n", passed, failed);
  /* A pending calibration overlay was temporarily replaced: bring it back so the
     physical user is not left on a dashboard they cannot yet control. */
  if (s_touch_ready && touch_panel::calibrationActive()) {
    touch_panel::startCalibration();
  }
  return failed == 0;
}

// ------------------------------------------------- SPI bus ownership --------
/* The display and the XPT2046 share SCK/MOSI/MISO and each has its own CS.
 *
 * BEFORE any of this runs, both CS pins are high-Z inputs (ESP32 reset state):
 * GPIO33 (TOUCH_CS) floats for the whole sensor-init window before TFT_eSPI's
 * init() sets it HIGH. A floating touch CS can select the XPT2046 while the
 * display bus is being brought up, which is exactly the kind of boot-time
 * contention that shows up as a garbled/colour-noise ILI9341 init. Claiming the
 * bus explicitly, as the first thing after reset, removes that window.
 *
 * TFT_eSPI then owns the bus: it drives TFT_CS in every transaction and
 * TOUCH_CS in its touch transactions (CS_H before T_CS_L, T_CS_H at the end),
 * so the two chip selects can never be low at the same time. */
/* The shared UI changes screens/locales/modes itself (language buttons, header
 * toggle, nav buttons). These hooks keep the panel's own state in sync so the
 * data path is never gated on a stale flag. */
void onUiLocale(void*, Locale locale) {
  if (locale != Locale::kNone) {
    s_locale = locale;
    s_dashboard = true;
  }
}

void onUiMode(void*, DisplayMode mode) {
  s_mode = mode;
  s_mode_applied = true;
}
void claimBus() {
  /* ONLY the two chip selects: they are plain GPIOs. Re-configuring
     SCK/MOSI/MISO with pinMode() detaches them from the SPI peripheral's IO mux
     and breaks the bus (TFT_eSPI owns those pins in init()), so this function
     must never touch them. */
  pinMode(TFT_CS, OUTPUT);
  digitalWrite(TFT_CS, HIGH);
  pinMode(TOUCH_CS, OUTPUT);
  digitalWrite(TOUCH_CS, HIGH);
}

/* Reports the live levels of both chip selects (diagnostics only). */
bool busIdleCheck() {
  return digitalRead(TFT_CS) == HIGH && digitalRead(TOUCH_CS) == HIGH;
}

// ------------------------------------------------------- SPI bus diagnostic --
/* Verifies that the panel's GRAM accepts what we write. Used right after init:
   a failed ILI9341 init leaves the GRAM undefined, which is what the random
   colour noise looks like. One bounded retry of the documented init sequence is
   justified; a boot loop or arbitrary delays would not be. */
bool verifyPanelGram() {
  s_tft.fillScreen(TFT_BLUE);
  const uint16_t a = readPixelSafe(12, 12);
  const uint16_t b = readPixelSafe(308, 228);
  s_tft.fillScreen(TFT_BLACK);
  return plausibleColor(a, TFT_BLUE) && plausibleColor(b, TFT_BLUE);
}

/* Stages from the iteration: colours, checkerboard, pixel grid and alternating
   display/touch traffic. Every stage is read back from the glass. */
bool spiDiagnostic() {
  if (!s_attached) {
    Serial.println("[SPIDIAG] panel not initialised");
    return false;
  }
  int pass = 0;
  int fail = 0;
  auto check = [&](const char* name, bool ok, const char* detail) {
    if (ok) {
      pass += 1;
    } else {
      fail += 1;
    }
    Serial.printf("  [%s] %-22s %s\n", ok ? "OK" : "FAIL", name, detail);
  };

  char detail[160];
  Serial.printf("[SPIDIAG] CS before: TFT_CS=%d TOUCH_CS=%d\n", digitalRead(TFT_CS),
                digitalRead(TOUCH_CS));

  struct ColorStep {
    const char* name;
    uint16_t color;
  };
  const ColorStep colors[] = {{"black", TFT_BLACK},   {"white", TFT_WHITE},
                              {"red", TFT_RED},       {"green", TFT_GREEN},
                              {"blue", TFT_BLUE},     {"magenta", TFT_MAGENTA}};
  for (uint8_t i = 0; i < sizeof(colors) / sizeof(colors[0]); i += 1) {
    s_tft.fillScreen(colors[i].color);
    const uint16_t tl = readPixelSafe(8, 8);
    const uint16_t tr = readPixelSafe(311, 8);
    const uint16_t bl = readPixelSafe(8, 231);
    const uint16_t br = readPixelSafe(311, 231);
    snprintf(detail, sizeof(detail), "corners 0x%04X 0x%04X 0x%04X 0x%04X expect 0x%04X",
             tl, tr, bl, br, colors[i].color);
    check(colors[i].name,
          plausibleColor(tl, colors[i].color) && plausibleColor(tr, colors[i].color) &&
              plausibleColor(bl, colors[i].color) && plausibleColor(br, colors[i].color),
          detail);
  }

  /* Checkerboard 8x8 blocks: adjacent blocks must differ, so a row/column/
     address-window failure becomes visible. */
  for (int y = 0; y < 240; y += 8) {
    for (int x = 0; x < 320; x += 8) {
      const bool white = (((x / 8) + (y / 8)) & 1) == 0;
      s_tft.fillRect(x, y, 8, 8, white ? TFT_WHITE : TFT_BLACK);
    }
  }
  const bool cb_a = plausibleColor(readPixelSafe(4, 4), TFT_WHITE);
  const bool cb_b = plausibleColor(readPixelSafe(12, 4), TFT_BLACK);
  const bool cb_c = plausibleColor(readPixelSafe(4, 12), TFT_BLACK);
  const bool cb_d = plausibleColor(readPixelSafe(12, 12), TFT_WHITE);
  snprintf(detail, sizeof(detail), "blocks (4,4)=%d (12,4)=%d (4,12)=%d (12,12)=%d", cb_a, cb_b,
           cb_c, cb_d);
  check("checkerboard", cb_a && cb_b && cb_c && cb_d, detail);

  /* 1-pixel grid every 16 px plus the gaps between lines. */
  s_tft.fillScreen(TFT_BLACK);
  for (int x = 0; x < 320; x += 16) {
    s_tft.fillRect(x, 0, 1, 240, TFT_WHITE);
  }
  for (int y = 0; y < 240; y += 16) {
    s_tft.fillRect(0, y, 320, 1, TFT_WHITE);
  }
  const bool grid_line = plausibleColor(readPixelSafe(0, 0), TFT_WHITE) &&
                         plausibleColor(readPixelSafe(160, 96), TFT_WHITE);
  const bool grid_gap = plausibleColor(readPixelSafe(8, 8), TFT_BLACK);
  snprintf(detail, sizeof(detail), "line=%d gap=%d", grid_line, grid_gap);
  check("pixel grid", grid_line && grid_gap, detail);

  /* Alternating traffic: draw a band, read it, do a touch read, read it again.
     If the touch transaction were to disturb the bus/CS state, the band would
     change or the readback would fail. */
  s_tft.fillScreen(TFT_BLACK);
  int alternation_ok = 0;
  for (int round = 0; round < 10; round += 1) {
    s_tft.fillRect(0, 100, 320, 40, TFT_RED);
    const uint16_t before = readPixelSafe(160, 120);
    uint16_t rx = 0;
    uint16_t ry = 0;
    uint16_t rz = 0;
    if (s_touch_ready) {
      touch_panel::diagnosticRaw(&rx, &ry, &rz);
    }
    const uint16_t after = readPixelSafe(160, 120);
    if (plausibleColor(before, TFT_RED) && plausibleColor(after, TFT_RED)) {
      alternation_ok += 1;
    }
    s_tft.fillRect(0, 100, 320, 40, TFT_BLACK);
  }
  snprintf(detail, sizeof(detail), "%d/10 bands intact around a touch read", alternation_ok);
  check("tft <-> touch alternation", alternation_ok == 10, detail);

  Serial.printf("[SPIDIAG] CS after: TFT_CS=%d TOUCH_CS=%d\n", digitalRead(TFT_CS),
                digitalRead(TOUCH_CS));
  Serial.printf("[SPIDIAG] %d passed, %d failed\n", pass, fail);

  /* Restore the UI (the pattern test painted over the whole glass). */
  s_tft.fillScreen(TFT_BLACK);
  if (s_touch_ready && touch_panel::calibrationActive()) {
    touch_panel::startCalibration();
  } else if (s_main_screen != nullptr) {
    lv_screen_load(s_main_screen);
    lv_obj_invalidate(s_main_screen);
    lv_refr_now(s_display);
  }
  return fail == 0;
}

// ------------------------------------------------------------- console -------
void printHelp() {
  Serial.println("[PANEL] cmd: mode <numeric|horizontal|bars|gauges|history> | lang <ru|en> | "
                 "screen <lang|dashboard> | hist clear | probe | paint | orient | dump | verify | navtest | "
                 "stats | spidiag | touch <status|raw|calibrate|calibration reset|verify|selftest|debug on|off> | help");
}

void printStats() {
  const Stats s = stats();
  Serial.printf(
      "[PANEL] stats: locale=%s mode=%s frames=%u flushes=%u pixels=%u fps=%u.%u heap=%u "
      "history=%d/%d panel_id=0x%04X\n",
      localeId(s_locale), displayModeId(s_mode), static_cast<unsigned>(s.frames),
      static_cast<unsigned>(s.flushes), static_cast<unsigned>(s.pixels),
      static_cast<unsigned>(s.fps_x10 / 10), static_cast<unsigned>(s.fps_x10 % 10),
      static_cast<unsigned>(s.heap_free), s_history_count, kHistoryMax,
      static_cast<unsigned>(s_panel_id));
}

void handleCommand(char* line) {
  char* cursor = line;
  while (*cursor == ' ') { cursor += 1; }
  /* Touch diagnostics/calibration commands live in the touch module. */
  if (s_touch_ready && touch_panel::handleCommand(cursor)) {
    /* `touch debug on|off` also enables the shared UI event log, so every
       press/click on the nav and language buttons is printed. */
    s_ui.debug_events = touch_panel::debugEnabled();
    return;
  }
  if (strcmp(cursor, "help") == 0) {
    printHelp();
  } else if (strncmp(cursor, "mode ", 5) == 0) {
    const char* id = cursor + 5;
    for (uint8_t i = 0; i < kDisplayModeCount; i += 1) {
      if (strcmp(id, displayModeId(displayModeAt(i))) == 0) {
        setMode(displayModeAt(i));
        Serial.printf("[PANEL] mode=%s\n", displayModeId(s_mode));
        return;
      }
    }
    Serial.printf("[PANEL] unknown mode: %s\n", id);
  } else if (strncmp(cursor, "lang ", 5) == 0) {
    const Locale locale = localeFromId(cursor + 5);
    if (locale == Locale::kNone) {
      Serial.println("[PANEL] usage: lang ru|en");
    } else {
      setLocale(locale);
      Serial.printf("[PANEL] locale=%s\n", localeId(s_locale));
    }
  } else if (strncmp(cursor, "screen ", 7) == 0) {
    if (strcmp(cursor + 7, "lang") == 0) {
      s_dashboard = false;
      s_language_screen_ms = millis();
      ws_ui::ui_apply_text_locale(s_ui, s_locale);
      ws_ui::ui_set_screen(s_ui, AppScreen::kLanguageSelection);
      lv_obj_invalidate(lv_display_get_screen_active(s_display));
      Serial.println("[PANEL] screen=language-selection");
    } else if (strcmp(cursor + 7, "dashboard") == 0) {
      s_dashboard = true;
      s_mode_applied = false;
      ws_ui::ui_apply_locale(s_ui, s_locale);
      Serial.println("[PANEL] screen=dashboard");
    } else {
      Serial.println("[PANEL] usage: screen lang|dashboard");
    }
  } else if (strcmp(cursor, "hist clear") == 0) {
    s_history_count = 0;
    s_history_last_ms = 0;
    Serial.println("[PANEL] history cleared");
  } else if (strcmp(cursor, "probe") == 0) {
    char report[200];
    if (pixelProbe(report, sizeof(report))) {
      Serial.printf("[PANEL] probe PASS: %s\n", report);
    } else {
      Serial.printf("[PANEL] probe FAIL: %s\n", report);
    }
  } else if (strcmp(cursor, "orient") == 0) {
    char report[200];
    const bool ok = orientationSelfTest(report, sizeof(report));
    Serial.printf("[PANEL] orientation %s: %s\n", ok ? "PASS" : "FAIL", report);
  } else if (strcmp(cursor, "dump") == 0) {
    char report[320];
    dumpPixels(report, sizeof(report));
    Serial.printf("[PANEL] dump: %s\n", report);
  } else if (strcmp(cursor, "paint") == 0) {
    paintDiagnostic();
  } else if (strcmp(cursor, "verify") == 0) {
    verifyAll();
  } else if (strcmp(cursor, "navtest") == 0) {
    navHitTest();
  } else if (strcmp(cursor, "spidiag") == 0) {
    spiDiagnostic();
  } else if (strcmp(cursor, "stats") == 0) {
    printStats();
  } else if (cursor[0] != '\0') {
    Serial.printf("[PANEL] unknown command: %s (try help)\n", cursor);
  }
}

}  // namespace

// ------------------------------------------------------------------ public ---
bool begin() {
  s_error = "";
  s_panel_id = 0;
  s_confirmed = false;

  /* Claim both chip selects before the first SPI clock edge (see prepareBus). */
  prepareBus();
  s_tft.init();
  /* Landscape FIRST: verifyPanelGram() samples 320x240 coordinates, which do not
     exist in the ILI9341's default portrait rotation (width 240). */
  s_tft.setRotation(kRotation);
  prepareBus();  /* chip selects idle again after init */

  /* A failed/partial ILI9341 init leaves undefined GRAM, which is exactly what
     the random colour noise looks like. Verify once; if the glass does not hold
     what we wrote, repeat the documented init sequence exactly once (bounded, no
     loop, no arbitrary delays). */
  bool display_ok = verifyPanelGram();
  if (!display_ok) {
    Serial.println(
        "[ERROR][DISPLAY] GRAM readback after init failed; repeating the documented init "
        "sequence once");
    s_tft.init();
    s_tft.setRotation(kRotation);
    prepareBus();
    display_ok = verifyPanelGram();
  }
  Serial.printf("[DISPLAY] init + GRAM verification: %s\n", display_ok ? "PASS" : "FAIL");

  s_tft.fillScreen(TFT_BLACK);

  /* Two independent software proofs of a real controller:
     1. RDID4 (0x04) -> 0x93 0x41. Standard ILI9341 identification.
     2. write a pattern and read it back. This also catches modules whose ID
        command is silent but whose GRAM read works, and it proves the byte order
        on the wire (a wrong swap returns 0x00F8 instead of 0xF800). */
  s_panel_id = readPanelIdBytes();
  if (s_panel_id == 0x9341) {
    s_confirmed = true;
  } else {
    s_tft.fillScreen(TFT_BLACK);
    s_tft.fillRect(40, 40, 60, 60, TFT_MAGENTA);
    const uint16_t probe = readPixelSafe(70, 70);
    s_tft.fillScreen(TFT_BLACK);
    if (plausibleColor(probe, TFT_MAGENTA)) {
      s_confirmed = true;
      s_error = "RDID4 silent but GRAM readback works (write-only ID)";
    }
  }
  if (!s_confirmed) {
    s_error =
        "no SPI answer: neither RDID4 nor GRAM readback returned data — check MISO/CS/DC/RST and "
        "the 3.3 V rail (if the module's SDO is not connected the UI is still pushed, but "
        "software cannot confirm the panel)";
  }

  lv_init();
  s_display = lv_display_create(kWidth, kHeight);
  if (s_display == nullptr) {
    s_error = "lv_display_create failed (out of memory)";
    s_attached = false;
    return false;
  }
  lv_display_set_flush_cb(s_display, flush_cb);
  lv_display_set_buffers(s_display, s_draw_buf, nullptr, sizeof(s_draw_buf),
                         LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_set_default(s_display);
  /* The UI lives on this screen; the calibration screen is loaded on top of it
     while no valid calibration exists, so diagnostics must load it explicitly. */
  s_main_screen = lv_display_get_screen_active(s_display);

  /* Touch input on the same display: XPT2046 through TFT_eSPI's bus-safe layer,
     an LVGL pointer indev and affine calibration from NVS. */
  s_touch_ready = touch_panel::begin(s_display);

  ws_ui::ui_build(s_ui, lv_display_get_screen_active(s_display), kGeometry320x240);
  /* Keep the panel state in sync when the shared UI changes locale or mode from a
     touch (or from the host): the data path must never be gated on stale flags. */
  s_ui.on_locale_change = onUiLocale;
  s_ui.on_locale_change_user = nullptr;
  s_ui.on_mode_change = onUiMode;
  s_ui.on_mode_change_user = nullptr;
  ws_ui::ui_apply_text_locale(s_ui, s_locale);
  ws_ui::ui_set_screen(s_ui, AppScreen::kLanguageSelection);

  s_last_tick_ms = millis();
  s_language_screen_ms = s_last_tick_ms;
  s_counters.window_start_ms = s_last_tick_ms;
  s_counters.heap_free = ESP.getFreeHeap();
  s_attached = true;
  lv_obj_invalidate(lv_display_get_screen_active(s_display));
  lv_refr_now(s_display);

  /* First run with a touch panel: the calibration UI takes over the glass. The
     shared UI is already built underneath, so returning from calibration is just
     a screen load. */
  if (s_touch_ready && !touch_panel::calibrated()) {
    if (touch_panel::startCalibration()) {
      Serial.println("[DISPLAY] touch calibration required: follow the crosshairs");
    }
  }
  return true;
}

bool attached() { return s_attached; }
bool confirmed() { return s_confirmed; }
TFT_eSPI& tft() { return s_tft; }

void prepareBus() {
  claimBus();
  Serial.printf("[DISPLAY] SPI bus claimed: TFT_CS=%d TOUCH_CS=%d (both must read HIGH)\n",
                digitalRead(TFT_CS), digitalRead(TOUCH_CS));
}
uint16_t panelId() { return s_panel_id; }
void setMode(DisplayMode mode) {
  if (mode == s_mode) {
    return;
  }
  s_mode = mode;
  s_mode_applied = false;
  if (s_dashboard && s_attached) {
    ws_ui::ui_set_mode(s_ui, s_mode);
    s_mode_applied = true;
    lv_obj_invalidate(lv_display_get_screen_active(s_display));
  }
}
DisplayMode mode() { return s_mode; }
void setLocale(Locale locale) {
  if (locale == Locale::kNone) {
    return;
  }
  s_locale = locale;
  if (!s_attached) {
    return;
  }
  if (s_dashboard) {
    /* Serial-driven locale changes must also bring the UI screen forward if the
       calibration overlay is not the current one. */
    if (s_main_screen != nullptr && (s_touch_ready ? !touch_panel::calibrationActive() : true)) {
      lv_screen_load(s_main_screen);
    }
    ws_ui::ui_apply_locale(s_ui, s_locale);
    lv_obj_invalidate(lv_display_get_screen_active(s_display));
  } else {
    ws_ui::ui_apply_text_locale(s_ui, s_locale);
    ws_ui::ui_set_screen(s_ui, AppScreen::kLanguageSelection);
    lv_obj_invalidate(lv_display_get_screen_active(s_display));
  }
}
Locale locale() { return s_locale; }
const char* lastError() { return s_error; }

void service() {
  if (!s_attached) {
    return;
  }
  const uint32_t now = millis();
  const uint32_t delta = now - s_last_tick_ms;
  s_last_tick_ms = now;
  if (delta > 0) {
    lv_tick_inc(delta);
  }
  lv_timer_handler();

  /* Touch: calibration state machine + return to the selector after it. */
  if (s_touch_ready) {
    touch_panel::service();
    if (touch_panel::consumeCalibrationJustFinished()) {
      s_dashboard = false;
      s_mode_applied = false;
      s_language_screen_ms = millis();
      ws_ui::ui_apply_text_locale(s_ui, s_locale);
      ws_ui::ui_set_screen(s_ui, AppScreen::kLanguageSelection);
      lv_obj_invalidate(lv_display_get_screen_active(s_display));
      Serial.println("[PANEL] calibrated -> language selector (tap RU or EN)");
    }
  }

  if (!s_dashboard && !s_touch_ready && now - s_language_screen_ms >= kLanguageScreenDwellMs) {
    /* Fallback ONLY when no touch input exists: without a finger there is no way
       to choose a language, so the panel continues with UI_DEFAULT_LOCALE. With a
       working touch panel the selector stays until the user taps RU or EN. */
    s_dashboard = true;
    s_mode_applied = false;
    ws_ui::ui_apply_locale(s_ui, s_locale);
    lv_obj_invalidate(lv_display_get_screen_active(s_display));
    Serial.printf("[PANEL] no touch input: language selector auto-continues, locale=%s\n",
                  localeId(s_locale));
  }

  if (s_counters.window_start_ms == 0) {
    s_counters.window_start_ms = now;
    s_counters.window_frames = 0;
  }
  if (now - s_counters.window_start_ms >= kStatsWindowMs) {
    const uint32_t elapsed = now - s_counters.window_start_ms;
    s_counters.fps_x10 =
        static_cast<uint16_t>((s_counters.window_frames * 10000UL) / (elapsed == 0 ? 1 : elapsed));
    s_counters.window_frames = 0;
    s_counters.window_start_ms = now;
  }
}

void renderFrame(const PresentationModel& model, DisplayMode mode,
                 const ws_ui::StatusView& status) {
  if (!s_attached) {
    return;
  }
  sampleHistory(model);
  s_last_model = model;
  s_last_status = status;

  /* The shared UI is the SOURCE OF TRUTH for the screen state. The language
     buttons, the header toggle and the serial `screen`/`lang` commands all change
     ui.screen / ui.locale directly. Deriving the panel state from it is what makes
     a touch-driven language choice start the data flow — with a stale local flag,
     renderFrame returned before ever updating the value labels, which is exactly
     why the panel showed icons and empty value areas after calibration. */
  const bool ui_dashboard =
      (s_ui.screen == AppScreen::kDashboard && s_ui.locale != Locale::kNone);
  if (ui_dashboard != s_dashboard) {
    s_dashboard = ui_dashboard;
    s_mode_applied = false; /* re-place the content on the next frame */
    Serial.printf("[PANEL] screen=%s (locale=%s)\n",
                  s_dashboard ? "dashboard" : "language-selection", localeId(s_locale));
  }
  if (!s_dashboard) {
    return; /* the locale selector is a static screen */
  }

  /* A mode picked with a finger must win over the host's stored mode (the nav
     buttons already applied it through ui_set_mode + the on_mode_change hook). */
  (void)mode;
  const DisplayMode effective = s_ui.mode;
  if (!s_mode_applied || effective != s_mode) {
    s_mode = effective;
    ws_ui::ui_set_mode(s_ui, s_mode);
    s_mode_applied = true;
  }
  ws_ui::ui_update(s_ui, model, nullptr);
  ws_ui::ui_update_status(s_ui, status);
  if (s_mode == DisplayMode::kHistory) {
    ws_ui::ui_update_history(s_ui, model, historyView());
  }
  s_counters.frames += 1;
  s_counters.window_frames += 1;
  s_counters.heap_free = ESP.getFreeHeap();
}

void dataDiagnostics(const WeatherModel& weather, const PresentationModel& model) {
  if (!s_ui.debug_events) {
    return; /* opt-in via `touch debug on`, never a permanent log stream */
  }
  const uint32_t now = millis();
  if (now - s_last_data_diag_ms < 5000) {
    return; /* at most one block per 5 s */
  }
  s_last_data_diag_ms = now;
  Serial.printf(
      "[WEATHER] model: temp=%.2f(%s,valid=%d,age=%u) hum=%.1f(%s,valid=%d,age=%u) "
      "press=%.2f(%s,valid=%d,age=%u)\n",
      static_cast<double>(weather.temperature_c.value), weather.temperature_c.source,
      weather.temperature_c.valid, static_cast<unsigned>(weather.temperature_c.age_ms),
      static_cast<double>(weather.humidity_pct.value), weather.humidity_pct.source,
      weather.humidity_pct.valid, static_cast<unsigned>(weather.humidity_pct.age_ms),
      static_cast<double>(weather.pressure_hpa.value), weather.pressure_hpa.source,
      weather.pressure_hpa.valid, static_cast<unsigned>(weather.pressure_hpa.age_ms));
  Serial.printf(
      "[PRESENTATION] temp=%.2f role=%s state=%d has_value=%d | hum=%.2f role=%s state=%d | "
      "press=%.2f role=%s state=%d\n",
      static_cast<double>(model.temperature.value),
      model.temperature.role != nullptr ? model.temperature.role : "-",
      static_cast<int>(model.temperature.state), static_cast<int>(model.temperature.has_value),
      static_cast<double>(model.humidity.value),
      model.humidity.role != nullptr ? model.humidity.role : "-",
      static_cast<int>(model.humidity.state), static_cast<double>(model.pressure.value),
      model.pressure.role != nullptr ? model.pressure.role : "-",
      static_cast<int>(model.pressure.state));
  Serial.printf("[LVGL] labels updated: temp=\"%s %s\" hum=\"%s %s\" press=\"%s %s\"\n",
                lv_label_get_text(s_ui.metrics[0].value), lv_label_get_text(s_ui.metrics[0].unit),
                lv_label_get_text(s_ui.metrics[1].value), lv_label_get_text(s_ui.metrics[1].unit),
                lv_label_get_text(s_ui.metrics[2].value), lv_label_get_text(s_ui.metrics[2].unit));
}

void pollSerial() {
  while (Serial.available() > 0) {
    const int value = Serial.read();
    if (value < 0) {
      break;
    }
    const char c = static_cast<char>(value);
    if (c == '\r') {
      continue;
    }
    if (c == '\n') {
      s_line[s_line_len] = '\0';
      if (s_line_len > 0) {
        handleCommand(s_line);
      }
      s_line_len = 0;
      continue;
    }
    if (s_line_len + 1 < sizeof(s_line)) {
      s_line[s_line_len] = c;
      s_line_len += 1;
    }
  }
}

Stats stats() {
  Stats s;
  s.frames = s_counters.frames;
  s.flushes = s_counters.flushes;
  s.pixels = s_counters.pixels;
  s.panel_reads = s_counters.panel_reads;
  s.heap_free = s_counters.heap_free;
  s.fps_x10 = s_counters.fps_x10;
  return s;
}

bool orientationSelfTest(char* report, size_t report_size) {
  if (report != nullptr && report_size > 0) {
    report[0] = '\0';
  }
  if (!s_attached) {
    if (report != nullptr) {
      snprintf(report, report_size, "panel not attached");
    }
    return false;
  }
  /* Asymmetric pattern: four quadrants plus a magenta marker in the top-left
     corner. The readback below proves the write path AND the wire byte order
     (a wrong swap would return 0x00F8 instead of 0xF800). Rotation itself can
     only be confirmed visually — this test reports what the glass holds. */
  s_tft.fillScreen(TFT_BLACK);
  s_tft.fillRect(0, 0, 160, 120, TFT_RED);
  s_tft.fillRect(160, 0, 160, 120, TFT_GREEN);
  s_tft.fillRect(0, 120, 160, 120, TFT_BLUE);
  s_tft.fillRect(160, 120, 160, 120, TFT_WHITE);
  s_tft.fillRect(0, 0, 12, 12, TFT_MAGENTA);

  const uint16_t tl = readPixelSafe(6, 6);
  const uint16_t tr = readPixelSafe(315, 6);
  const uint16_t bl = readPixelSafe(6, 234);
  const uint16_t br = readPixelSafe(315, 234);
  const bool ok = plausibleColor(tl, TFT_MAGENTA) && plausibleColor(tr, TFT_GREEN) &&
                  plausibleColor(bl, TFT_BLUE) && plausibleColor(br, TFT_WHITE);

  if (report != nullptr && report_size > 0) {
    snprintf(report, report_size,
             "rotation=%u TL=0x%04X TR=0x%04X BL=0x%04X BR=0x%04X (expected magenta/green/blue/white)",
             static_cast<unsigned>(kRotation), tl, tr, bl, br);
  }
  s_tft.fillScreen(TFT_BLACK);
  /* Repaint the whole UI after the pattern test. */
  lv_obj_invalidate(lv_display_get_screen_active(s_display));
  lv_refr_now(s_display);
  return ok;
}

bool pixelProbe(char* report, size_t report_size) {
  if (report != nullptr && report_size > 0) {
    report[0] = '\0';
  }
  if (!s_attached) {
    if (report != nullptr) {
      snprintf(report, report_size, "panel not attached");
    }
    return false;
  }
  /* Fill the WHOLE screen through LVGL (one temporary top object, no positional
     ambiguity) and read several points back from the panel's GRAM: this
     exercises object -> raster -> flush -> SPI -> GRAM including byte order. */
  lv_obj_t* screen = lv_display_get_screen_active(s_display);
  lv_obj_t* probe = lv_obj_create(screen);
  lv_obj_set_size(probe, 320, 240);
  lv_obj_set_pos(probe, 0, 0);
  lv_obj_remove_flag(probe, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_radius(probe, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(probe, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(probe, 0, LV_PART_MAIN);
  lv_obj_set_style_bg_color(probe, lv_color_hex(0xFF0000), LV_PART_MAIN); /* #FF0000 = red */
  lv_obj_set_style_bg_opa(probe, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_invalidate(screen);
  lv_refr_now(s_display);

  const uint16_t p1 = readPixelSafe(10, 10);
  const uint16_t p2 = readPixelSafe(160, 120);
  const uint16_t p3 = readPixelSafe(300, 220);
  lv_obj_delete(probe);
  lv_obj_invalidate(screen);
  lv_refr_now(s_display);

  const bool ok = plausibleColor(p1, 0xF800) && plausibleColor(p2, 0xF800) &&
                  plausibleColor(p3, 0xF800);
  if (report != nullptr && report_size > 0) {
    snprintf(report, report_size,
             "panel_id=0x%04X readback=(0x%04X,0x%04X,0x%04X) expected=0xF800 (#FF0000 red) reads=%u",
             s_panel_id, p1, p2, p3, static_cast<unsigned>(s_counters.panel_reads));
  }
  return ok;
}

void dumpPixels(char* report, size_t report_size) {
  if (report != nullptr && report_size > 0) {
    report[0] = '\0';
  }
  if (!s_attached) {
    return;
  }
  if (report == nullptr || report_size == 0) {
    return;
  }
  /* 4x3 grid of the glass (five sampled columns plus the header/status band). */
  size_t used = 0;
  const int16_t xs[] = {8, 108, 160, 212, 311};
  const int16_t ys[] = {6, 60, 150, 234};
  for (int yi = 0; yi < 4; yi += 1) {
    for (int xi = 0; xi < 5; xi += 1) {
      const int16_t x = xs[xi];
      const int16_t y = ys[yi];
      const int written = snprintf(report + used, report_size - used, "%s(%d,%d)=0x%04X",
                                   (xi == 0 && yi == 0) ? "" : " ", x, y, readPixelSafe(x, y));
      if (written <= 0 || static_cast<size_t>(written) >= report_size - used) {
        return;
      }
      used += static_cast<size_t>(written);
    }
  }
}

}  // namespace display_panel

#endif /* DISPLAY_BACKEND == DISPLAY_BACKEND_ILI9341 */
