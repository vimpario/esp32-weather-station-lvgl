#!/usr/bin/env python3
"""Ten consecutive hard resets with the display AND touch lines connected.

ITERATION 11.1: the user reported random coloured noise / missing image at
power-on when the touch SPI lines are attached. This test resets the board ten
times through the EN line (USB serial DTR/RTS, the same reset the auto-reset
circuit uses), waits for a full boot and asserts, per boot:

  * the panel INIT + GRAM verification passes (the firmware's own check),
  * the panel readback confirms the controller,
  * the XPT2046 layer is up,
  * Wi-Fi and the HTTP server start,
  * there is exactly one boot banner (no reboot loop),
  * no panic / no abort in the log,
  * the API answers afterwards.

The serial port stays OPEN for the whole run: opening/closing it toggles DTR/RTS
and can pulse EN, which made a single API probe fail deterministically.

Usage: python cold_boot_test.py [PORT] [COUNT]
"""
import json
import sys
import time
import urllib.request

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM3"
COUNT = int(sys.argv[2]) if len(sys.argv) > 2 else 10
API = "http://192.168.1.111/api/weather"
KEYS = {"temperature_c", "humidity_pct", "pressure_hpa", "pressure_pa", "bmp280_valid",
        "dht11_valid", "bmp280_age_ms", "dht11_age_ms", "uptime_ms"}
sys.stdout.reconfigure(encoding="utf-8", errors="replace")


def one_boot(port, index):
    """One EN reset + boot capture. `port` must already be open."""
    port.setDTR(False)
    port.setRTS(True)
    time.sleep(0.15)
    port.setRTS(False)
    time.sleep(0.3)
    port.reset_input_buffer()
    lines = []
    deadline = time.time() + 11.0
    while time.time() < deadline:
        raw = port.readline()
        if not raw:
            continue
        text = raw.decode("utf-8", errors="replace").rstrip()
        if text:
            lines.append(text)
    joined = "\n".join(lines)
    result = {
        "init_pass": "[DISPLAY] init + GRAM verification: PASS" in joined,
        "retry_used": "repeating the documented init sequence once" in joined,
        "confirmed": "[DISPLAY] panel readback: CONFIRMED" in joined,
        "touch_up": "[TOUCH] XPT2046 layer ready" in joined,
        "wifi": "[WIFI] connected" in joined,
        "http": "[HTTP] server started" in joined,
        "single_boot": joined.count("[BOOT] ESP32 Weather Station") == 1,
        "panic": any(marker in joined for marker in
                     ("Guru Meditation", "abort()", "Backtrace:", "rst:0x")),
        "errors": [line for line in lines if "[ERROR]" in line],
    }
    # The server is up (logged), but the first request can race the Wi-Fi settle:
    # retry a few times before calling it a failure.
    result["api"] = False
    for _ in range(6):
        try:
            request = urllib.request.Request(API, headers={"Connection": "close"})
            with urllib.request.urlopen(request, timeout=5) as response:
                payload = json.loads(response.read().decode())
            result["api"] = set(payload.keys()) == KEYS
            if result["api"]:
                break
        except Exception:  # noqa: BLE001 - a failed API is a test failure, not a crash
            time.sleep(2.0)
    return result, lines


passed = 0
print(f"cold-boot test: {COUNT} hard resets on {PORT}, touch lines connected")
with serial.Serial(PORT, 115200, timeout=0.2) as session:
    for i in range(1, COUNT + 1):
        result, lines = one_boot(session, i)
        ok = all(value for key, value in result.items()
                 if key not in ("retry_used", "errors", "panic")) and not result["panic"]
        if ok:
            passed += 1
        summary = " ".join([
            f"init={int(result['init_pass'])}",
            f"retry={int(result['retry_used'])}",
            f"confirmed={int(result['confirmed'])}",
            f"touch={int(result['touch_up'])}",
            f"wifi={int(result['wifi'])}",
            f"http={int(result['http'])}",
            f"single_boot={int(result['single_boot'])}",
            f"panic={int(result['panic'])}",
            f"api={int(result['api'])}",
            f"errors={len(result['errors'])}",
        ])
        print(f"  [{i:2}/{COUNT}] {'PASS' if ok else 'FAIL'}  {summary}")
        if not ok:
            for line in lines[-14:]:
                print("          " + line)
print("")
print(f"cold-boot test: {passed}/{COUNT} PASS")
sys.exit(0 if passed == COUNT else 1)
