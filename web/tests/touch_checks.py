#!/usr/bin/env python3
"""Touch-subsystem checks for ITERATION 11 (XPT2046 + LVGL 9 indev).

Run:  python web/tests/touch_checks.py <firmware-root>

These are contract/static checks: they prove the implementation shape that the
hardware tests depend on. The finger-dependent behaviour (raw accuracy, real
button taps) cannot be automated on this bench and is covered by the on-device
`touch selftest`, `navtest` and the manual checklist in the README.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ".")
TOUCH_H = (ROOT / "src" / "touch_panel.h").read_text(encoding="utf-8")
TOUCH = (ROOT / "src" / "touch_panel.cpp").read_text(encoding="utf-8")
PANEL = (ROOT / "src" / "display_panel.cpp").read_text(encoding="utf-8")
UI = (ROOT / "include" / "lvgl_ui.h").read_text(encoding="utf-8")
CORE = (ROOT / "include" / "weather_core.h").read_text(encoding="utf-8")
INI = (ROOT / "platformio.ini").read_text(encoding="utf-8")
I18N = (ROOT / "include" / "i18n.h").read_text(encoding="utf-8")

passed = 0
failed = 0


def check(name, ok, detail=""):
    global passed, failed
    if ok:
        passed += 1
        print(f"  [OK]   {name}" + (f": {detail}" if detail else ""))
    else:
        failed += 1
        print(f"  [FAIL] {name}" + (f": {detail}" if detail else ""))


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//.*", "", text)


TOUCH_CODE = strip_comments(TOUCH)

print("touch checks")

# 1. wiring: dedicated T_CS, optional T_IRQ, shared SPI pins
check("T_CS is GPIO33 and T_IRQ is GPIO32",
      "-DTOUCH_CS=33" in INI and "-DTOUCH_IRQ=32" in INI,
      "build flags")
check("touch SPI is slower than the display (2.5 MHz vs 40 MHz)",
      "-DSPI_TOUCH_FREQUENCY=2500000" in INI and "-DSPI_FREQUENCY=40000000" in INI)
check("touch reuses TFT_eSPI's bus-safe transaction layer",
      "getTouchRaw(" in TOUCH_CODE and "TFT_eSPI" in TOUCH_H)

# 2. LVGL 9 pointer input device
check("LVGL indev is created as a pointer device",
      "lv_indev_create()" in TOUCH_CODE and "LV_INDEV_TYPE_POINTER" in TOUCH_CODE and
      "lv_indev_set_read_cb" in TOUCH_CODE)
check("read callback reports pressed/released states",
      "LV_INDEV_STATE_PRESSED" in TOUCH_CODE and "LV_INDEV_STATE_RELEASED" in TOUCH_CODE)
check("coordinates are clamped to the 320x240 logical area",
      "kWidth - 1" in TOUCH_CODE and "kHeight - 1" in TOUCH_CODE)

# 3. no blocking loops / no ISR work
check("no SPI work in an ISR", "ISR" not in TOUCH_CODE and "attachInterrupt" not in TOUCH_CODE)
check("no busy-wait loops in the touch path",
      "while (true)" not in TOUCH_CODE and "for (;;)" not in TOUCH_CODE and
      "while (!" not in TOUCH_CODE,
      "only the bounded median insertion loop remains")
check("the raw read path performs a fixed number of SPI transactions",
      "for (int i = 0; i < 5; i += 1)" in TOUCH_CODE and "getTouchRawZ()" in TOUCH_CODE)
check("touch reads are bounded (median of 5, no unbounded sample loop)",
      "for (int i = 0; i < 5; i += 1)" in TOUCH_CODE and "medianOf(sx, 5)" in TOUCH_CODE)

# 4. filtering, pressure and rejection
check("pressure threshold rejects non-touch readings", "kPressureMin" in TOUCH_CODE)
check("open-circuit raw values are rejected", "kRawMin" in TOUCH_CODE and "kRawMax" in TOUCH_CODE)
check("median filter is used for raw coordinates", "medianOf(" in TOUCH_CODE)
check("debounce requires consecutive stable samples", "kSettleSamples" in TOUCH_CODE)

# 5. calibration
check("calibration uses five points (four corners + centre)",
      "kCalibrationPoints = 5" in TOUCH_CODE and "kTargets" in TOUCH_CODE)
check("calibration is a least-squares affine fit",
      "fitAffine(" in TOUCH_CODE and "solve3(" in TOUCH_CODE)
check("calibration residual is validated before saving",
      "maxResidual(" in TOUCH_CODE and "kCalibrationTolerancePx" in TOUCH_CODE)
check("calibration has a verification (tap-the-dots) phase",
      "kVerify" in TOUCH_CODE and "kTestTolerancePx" in TOUCH_CODE and "verify" in TOUCH_CODE)
check("calibration is persisted in NVS via Preferences with a version",
      "Preferences" in TOUCH and "kCalibrationVersion" in TOUCH_CODE and
      'putBytes("cal"' in TOUCH_CODE)
check("calibration can be reset", "remove(\"cal\")" in TOUCH_CODE)

# 6. serial commands required by the iteration
for command in ["touch status", "raw", "calibrate", "calibration reset", "verify", "selftest"]:
    token = command.replace("touch ", "")
    check(f"serial command '{command}' is handled", f'"{token}"' in TOUCH_CODE)

# 7. UI: touch navigation and language toggle
check("five mode buttons are real LVGL buttons with CLICKED handlers",
      "nav_button_event_cb" in UI and "LV_EVENT_CLICKED" in UI)
check("language toggle exists in the shared UI and is clickable",
      "nav_language_event_cb" in UI and "ui.nav_lang" in UI and "LV_EVENT_CLICKED" in UI)
check("language toggle lives in the header layout (visible in every mode)",
      "header_lang" in CORE and "layout.header_lang" in UI)
check("mode segments stay wide enough for the short labels",
      "kDisplayModeCount" in CORE and "displayModeShortId" in UI)
check("language screen closes only by a real selection (no touch -> fallback only)",
      "!s_touch_ready && now - s_language_screen_ms" in PANEL)
check("calibration overlay is shown at first boot when uncalibrated",
      "startCalibration()" in PANEL and "!touch_panel::calibrated()" in PANEL)

# 8. same actions for mouse and touch (one UI, shared events)
check("panel and simulator drive the same shared UI (no second interface)",
      "ws_ui::ui_build" in PANEL and "ws_ui::ui_update(" in PANEL)
check("touch module never touches sensors/Wi-Fi/HTTP",
      all(token not in TOUCH_CODE for token in
          ["Adafruit_BMP280", "DHTesp", "WiFi.", "WebServer", "Wire."]))

# 9. diagnostics used by the physical verification
check("hit-test diagnostic exists for all five buttons + language",
      "navHitTest()" in PANEL and "lv_indev_search_obj" in PANEL)
check("on-device maths self-test exists", "bool selfTest()" in TOUCH_CODE)

# 10. localisation: the toggle advertises the target locale code
check("language toggle caption switches RU/EN", '(locale == Locale::kEn) ? "RU" : "EN"' in UI)
check("short RU numeric label is abbreviated to fit the segment (5 glyphs)",
      '{"ЧИСЛ", "NUM"}' in I18N)

# 11. ITERATION 11.1 regressions (SPI bus discipline + LVGL input lifecycle)
check("both chip selects are claimed HIGH before the first SPI transaction",
      "prepareBus();" in PANEL and PANEL.index("prepareBus();") < PANEL.index("s_tft.init();"))
check("bus claiming never reconfigures SCK/MOSI/MISO (IO-mux safe)",
      "pinMode(TFT_SCLK" not in PANEL and "pinMode(TFT_MOSI" not in PANEL and
      "pinMode(TFT_MISO" not in PANEL and "pinMode(TOUCH_CS, OUTPUT)" in PANEL)
check("display init is verified via GRAM and retried at most once",
      "verifyPanelGram()" in PANEL and PANEL.count("s_tft.init();") == 2)
check("rotation is set to landscape before the GRAM verification",
      PANEL.index("setRotation(kRotation)") < PANEL.index("display_ok = verifyPanelGram()"))
check("touch polling is unconditional (no IRQ-gated sample skipping)",
      "pollSample(uint16_t* x, uint16_t* y, uint16_t* z) { return readRaw(x, y, z); }" in TOUCH_CODE
      and "counter & 0x07" not in TOUCH_CODE)
# screen order inside the touch module
idx_show = TOUCH_CODE.index("showMainScreen();", TOUCH_CODE.index("void finishCalibration"))
idx_destroy = TOUCH_CODE.index("destroyCalibrationUi();", TOUCH_CODE.index("void finishCalibration"))
check("calibration exit: load main screen, then delete the overlay screen", idx_show < idx_destroy)
check("LVGL indev state is reset after the calibration screens",
      "lv_indev_reset(" in TOUCH_CODE and "resetInput()" in TOUCH_CODE)
check("touch debug overlay exists and is opt-in",
      'strcmp(cursor, "debug on")' in TOUCH_CODE and 'strcmp(cursor, "debug off")' in TOUCH_CODE
      and "lv_display_get_layer_top" in TOUCH_CODE)
check("SPI diagnostic covers colours, checkerboard, grid and TFT/touch alternation",
      "spiDiagnostic()" in PANEL and "checkerboard" in PANEL and "pixel grid" in PANEL
      and "tft <-> touch alternation" in PANEL)
check("ten-hard-reset test is committed", (ROOT / "web" / "tests" / "cold_boot_test.py").exists())
check("debounce is testable and covered by the on-device self-test",
      "updateDebounce(" in TOUCH_CODE and "debounce: three stable samples fire exactly once" in TOUCH)
print("")
print(f"touch checks: {passed} passed, {failed} failed")
sys.exit(0 if failed == 0 else 1)
