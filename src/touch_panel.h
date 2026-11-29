#pragma once

// =============================================================================
// touch_panel.h — XPT2046-compatible resistive touch (ITERATION 11).
//
// Hardware (fixed by the iteration):
//   T_CLK = GPIO18  (shared with the display's SCK)
//   T_DIN = GPIO23  (shared with MOSI)
//   T_DO  = GPIO19  (shared with MISO)
//   T_CS  = GPIO33  (dedicated, managed by TFT_eSPI's touch layer)
//   T_IRQ = GPIO32  (optional gate: low while the panel is touched)
//
// Responsibilities:
//   * raw sampling through TFT_eSPI's XPT2046 code (it already switches CS and
//     opens a 2.5 MHz SPI transaction, so the display and touch never collide);
//   * filtering (median + outlier rejection), pressure validation, debounce;
//   * affine calibration raw -> logical 320x240, stored in NVS (Preferences)
//     with a versioned structure;
//   * LVGL 9 pointer input device (LV_INDEV_TYPE_POINTER + read_cb);
//   * a calibration UI (5 crosshairs + verification taps);
//   * serial commands for diagnostics/calibration.
//
// This module never touches sensors, Wi-Fi or HTTP: it only turns touches into
// LVGL input, and LVGL events drive the same shared UI the PC simulator uses.
// =============================================================================

#include "display_backend.h"

#if DISPLAY_BACKEND == DISPLAY_BACKEND_ILI9341

#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"

namespace touch_panel {

struct Status {
  bool present;        /* the controller answered plausibly at least once */
  bool calibrated;     /* a valid affine calibration is stored and active */
  bool pressed;        /* current debounced state */
  bool calibration_active;
  uint16_t raw_x, raw_y, raw_z;
  int16_t x, y;        /* logical coordinates (valid when pressed) */
  uint32_t samples;
  uint32_t presses;
  uint32_t rejected;
  bool irq_low;
  const char* state;   /* calibration state name */
};

/* `display` is the LVGL display created by the ILI9341 backend. Returns true
 * when the LVGL input device was registered (the controller itself may still be
 * unconfirmed until the first real touch). */
bool begin(lv_display_t* display);

/* Calibration state machine; call from the main loop. */
void service();

/* Consumes a serial line if it starts with "touch". Returns true when handled. */
bool handleCommand(char* line);

/* Diagnostics for the boot log and the console. */
Status status();
const char* lastError();
void resetCalibration();

/* True once while the calibration screen is showing. */
bool calibrationActive();

/* Starts the 5-point calibration UI (also used at first boot). */
bool startCalibration();

/* True when the LVGL input device was registered. */
bool indevReady();

/* True when a valid calibration is loaded from NVS or was just saved. */
bool calibrated();

/* True while the on-glass debug overlay and the UI event log are enabled
 * (`touch debug on`). */
bool debugEnabled();

/* One filtered raw sample for diagnostics (no state change). */
bool diagnosticRaw(uint16_t* x, uint16_t* y, uint16_t* z);

/* Clears LVGL indev press/active-object state (used when screens are replaced). */
void resetInput();

/* True when the caller should show the language selector after calibration. */
bool consumeCalibrationJustFinished();

/* Synthetic, hardware-independent self-tests of the maths and the filter.
 * Prints results and returns true when all pass. Available as `touch selftest`. */
bool selfTest();

}  // namespace touch_panel

#endif /* DISPLAY_BACKEND == DISPLAY_BACKEND_ILI9341 */
