#!/usr/bin/env python3
"""10-minute stability soak for the physical panel build (ITERATION 11).

Runs without a finger: it keeps the dashboard rendering on the glass (forced with
the serial `screen dashboard` command), reads `stats` from the panel console and
polls the real HTTP API in parallel. It verifies that the display path, the Web
server and the sensor loop coexist without reset, leak or freeze.

Touch interaction during the soak (button taps, language switching) is the manual
part of the checklist; this script proves everything that can be automated.

Usage: python soak_test.py [PORT] [MINUTES]
"""
import json
import sys
import time
import urllib.request

import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM3"
MINUTES = float(sys.argv[2]) if len(sys.argv) > 2 else 10.0
API = "http://192.168.1.111/api/weather"
KEYS = {"temperature_c", "humidity_pct", "pressure_hpa", "pressure_pa", "bmp280_valid",
        "dht11_valid", "bmp280_age_ms", "dht11_age_ms", "uptime_ms"}

sys.stdout.reconfigure(encoding="utf-8", errors="replace")

stats_history = []
api_ok = 0
api_bad = 0
api_fields_ok = 0
uptimes = []

with serial.Serial(PORT, 115200, timeout=0.2) as port:
    port.setDTR(False)
    port.setRTS(False)
    time.sleep(1.0)
    port.reset_input_buffer()
    port.write(b"screen dashboard\nlang ru\n")
    port.flush()
    time.sleep(2.0)
    while port.readline():
        pass  # drain the command responses

    start = time.time()
    deadline = start + MINUTES * 60.0
    next_api = start
    next_stats = start + 1.0
    print(f"soak: {MINUTES:.0f} min, API {API}, panel console {PORT}")
    while time.time() < deadline:
        now = time.time()
        if now >= next_api:
            next_api = now + 30.0
            try:
                with urllib.request.urlopen(API, timeout=3) as response:
                    body = response.read().decode()
                    payload = json.loads(body)
                api_ok += 1
                if set(payload.keys()) == KEYS:
                    api_fields_ok += 1
                uptimes.append(payload.get("uptime_ms", 0))
            except Exception as error:  # noqa: BLE001 - report, do not crash
                api_bad += 1
                print(f"  api error: {error}")
        if now >= next_stats:
            next_stats = now + 60.0
            port.write(b"stats\n")
            port.flush()
            line = ""
            line_deadline = time.time() + 3.0
            while time.time() < line_deadline:
                raw = port.readline()
                if not raw:
                    continue
                text = raw.decode("utf-8", errors="replace").rstrip()
                if text.startswith("[PANEL] stats:"):
                    line = text
                    break
            if line:
                stats_history.append(line)
                print("  " + line)
            else:
                print("  stats: no response")
        time.sleep(0.2)

elapsed = time.time() - start

def parse(line, key):
    for token in line.replace(",", " ").split():
        if token.startswith(key + "="):
            value = token.split("=", 1)[1]
            try:
                return float(value)
            except ValueError:
                return None
    return None

passes = 0
failures = []


def check(name, ok, detail=""):
    global passes
    if ok:
        passes += 1
        print(f"  [OK]   {name}" + (f": {detail}" if detail else ""))
    else:
        failures.append(name)
        print(f"  [FAIL] {name}" + (f": {detail}" if detail else ""))


frames = [parse(line, "frames") for line in stats_history]
heaps = [parse(line, "heap") for line in stats_history]
frames = [f for f in frames if f is not None]
heaps = [h for h in heaps if h is not None]

check("ran for the requested duration", elapsed >= MINUTES * 60.0 - 5, f"{elapsed:.0f}s")
check("API answered every poll", api_bad == 0 and api_ok >= int(MINUTES * 2) - 1,
      f"ok={api_ok} bad={api_bad}")
check("API contract still has exactly 9 v1 fields", api_fields_ok == api_ok,
      f"{api_fields_ok}/{api_ok}")
check("device uptime increases monotonically (no reset)",
      len(uptimes) > 2 and all(b > a for a, b in zip(uptimes, uptimes[1:])),
      f"{len(uptimes)} samples")
check("display keeps pushing frames", len(frames) >= 2 and frames[-1] > frames[0],
      f"{frames[0] if frames else '-'} -> {frames[-1] if frames else '-'}")
if len(heaps) >= 2:
    check("heap stays stable (no leak, +/-8 KB)", abs(heaps[-1] - heaps[0]) <= 8192,
          f"{int(heaps[0])} -> {int(heaps[-1])} bytes")
else:
    check("heap stays stable (no leak, +/-8 KB)", False, "not enough samples")

print("")
print(f"soak: {passes} passed, {len(failures)} failed")
print("SOAK PASS" if not failures else "SOAK FAIL: " + ", ".join(failures))
sys.exit(0 if not failures else 1)
