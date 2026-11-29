#pragma once

// =============================================================================
// display_panel.h — ILI9341 panel backend (DISPLAY_BACKEND=1 only).
//
// Responsibility split, enforced by this interface:
//   * the station (src/main.cpp) owns sensors, Wi-Fi, HTTP and the PresentationModel;
//   * this module knows the panel: SPI, ILI9341 init, rotation, LVGL display,
//     the flush callback, the shared UI instance and a small on-panel history
//     ring. It never reads a sensor, never touches WiFi/WebServer and never
//     formats a measurement itself — it renders what it is given.
//
// Everything rendered here is the SAME shared UI the PC simulator renders
// (include/lvgl_ui.h + include/weather_core.h + include/i18n.h + lib/ws_fonts),
// so the panel cannot drift from the simulator.
//
// The input path is the USB serial console (parsed here, fed by main.cpp):
//   mode numeric|horizontal|bars|gauges|history
//   lang ru|en
//   screen lang|dashboard
//   probe      re-read the panel id + pixel readback (physical self-check)
//   stats      frames, pixels pushed, fps, heap, locale, mode
// The module has no touch/button input: this iteration does not wire the
// module's touch or SD pins.
// =============================================================================

#include "display_backend.h"

#if DISPLAY_BACKEND == DISPLAY_BACKEND_ILI9341

#include <stddef.h>
#include <stdint.h>

#include "i18n.h"
#include "lvgl_ui.h"
#include "weather_core.h"

/* The TFT_eSPI instance owns the shared SPI bus and the CS switching; the touch
 * module reads raw samples through it. */
class TFT_eSPI;

namespace display_panel {

/* Shared bus owner (used by the XPT2046 touch layer). */
TFT_eSPI& tft();

/* Claims the SPI bus right after reset: both chip selects driven HIGH and their
 * pins made outputs before anything (sensors, display init, touch) touches the
 * bus. Call it first in setup(). */
void prepareBus();

/* Full-screen pattern + chip-select diagnostics (`spidiag`). */
bool spiDiagnostic();

/* Returns false only when the LVGL display cannot be created at all (out of
 * memory). The SPI write path is always enabled: if the module's readback does
 * not answer, the UI is still pushed so a panel that simply lacks MISO support
 * still works.
 *
 * Because an absent panel cannot be distinguished from a write-only panel by
 * software, the station keeps running either way and `confirmed()` reports what
 * the SPI read path actually proved. Physical presence and orientation REQUire a
 * human check — see the report. */
bool begin();

/* True when the LVGL display exists and frames are being pushed over SPI. */
bool attached();

/* True only when the controller answered SPI readback (RDID4 or a written
 * pattern read back correctly). This is the strongest software proof. */
bool confirmed();

/* Panel round-trip id (0x9341 on ILI9341, 0 when the bus read is unusable). */
uint16_t panelId();

/* Drives LVGL (tick + timers) and the language-screen -> dashboard transition.
 * Call from loop() on every iteration. */
void service();

/* Renders one frame of the shared UI. `mode` is application state owned by
 * main.cpp; `status` is filled by main.cpp because it knows Wi-Fi/HTTP state. */
void renderFrame(const PresentationModel& model, DisplayMode mode,
                 const ws_ui::StatusView& status);

void setMode(DisplayMode mode);
DisplayMode mode();

void setLocale(Locale locale);
Locale locale();

/* Serial console (line oriented, non-blocking). */
void pollSerial();

const char* lastError();

struct Stats {
  uint32_t frames;        /* frames pushed into LVGL */
  uint32_t flushes;       /* flush callbacks executed */
  uint32_t pixels;        /* pixels pushed to the panel */
  uint32_t panel_reads;   /* successful readback samples */
  uint32_t heap_free;     /* ESP heap after the last frame */
  uint16_t fps_x10;       /* frames per second * 10, measured over 5 s */
};
Stats stats();

/* Physical self-checks used at boot and by `probe`. */
bool orientationSelfTest(char* report, size_t report_size);
bool pixelProbe(char* report, size_t report_size);

/* Grid readback of the glass, "(x,y)=0xRRRR ...", for the `dump` command. */
void dumpPixels(char* report, size_t report_size);

/* One [WEATHER]/[PRESENTATION]/[LVGL] block every 5 s while `touch debug on`.
 * Temporary diagnostics for the live-data path; silent otherwise. */
void dataDiagnostics(const WeatherModel& weather, const PresentationModel& model);

}  // namespace display_panel

#endif /* DISPLAY_BACKEND == DISPLAY_BACKEND_ILI9341 */
