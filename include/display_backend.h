#pragma once

// =============================================================================
// display_backend.h — compile-time display backend selection.
//
//   0 = NONE     headless: the station, the API and the Web UI are complete, the
//                layout chain is exercised and its draw primitives are counted.
//                This is the shipped default and the release-candidate config.
//   1 = ILI9341  physical 2.4" 240x320 SPI panel driven by LVGL 9 (src/display_panel.*).
//
// Both share ONE architecture (see src/main.cpp):
//   WeatherModel -> PresentationModel -> DisplayMode -> DisplayRenderer
//                                                          -> DisplayBackend
// and with the panel the renderer *is* the shared UI from include/lvgl_ui.h —
// there is no second, panel-specific interface.
// =============================================================================

#define DISPLAY_BACKEND_NONE 0
#define DISPLAY_BACKEND_ILI9341 1

#ifndef DISPLAY_BACKEND
#define DISPLAY_BACKEND DISPLAY_BACKEND_NONE
#endif

#if DISPLAY_BACKEND != DISPLAY_BACKEND_NONE && DISPLAY_BACKEND != DISPLAY_BACKEND_ILI9341
#error "Unknown DISPLAY_BACKEND value (expected DISPLAY_BACKEND_NONE or DISPLAY_BACKEND_ILI9341)."
#endif
