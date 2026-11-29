#!/usr/bin/env python3
"""Send lines to the ESP32 serial console and print the responses.

Usage: python serial_cmd.py COM3 "cmd1" "cmd2" ... [--wait S]

The port is opened after a short settle, commands are sent one by one with a
pause, and everything the board prints is echoed. The panel build answers with
[PANEL] lines; readback commands (probe/dump) prove what is really on the glass.
"""
import sys
import time

import serial

args = [a for a in sys.argv[1:] if not a.startswith("--")]
wait = 2.5
for a in sys.argv[1:]:
    if a.startswith("--wait="):
        wait = float(a.split("=", 1)[1])
port_name = args[0]
commands = args[1:]

sys.stdout.reconfigure(encoding="utf-8", errors="replace")

with serial.Serial(port_name, 115200, timeout=0.2) as port:
    port.setDTR(False)
    port.setRTS(False)
    time.sleep(1.0)
    port.reset_input_buffer()
    # Settle: the board may have just rebooted from the upload.
    deadline = time.time() + 3.0
    while time.time() < deadline:
        line = port.readline()
        if line:
            print("  boot: " + line.decode("utf-8", errors="replace").rstrip())

    for command in commands:
        print(f">>> {command}")
        port.write((command + "\n").encode())
        port.flush()
        deadline = time.time() + wait
        while time.time() < deadline:
            line = port.readline()
            if not line:
                continue
            text = line.decode("utf-8", errors="replace").rstrip()
            if text:
                print("  " + text)
