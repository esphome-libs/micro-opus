#!/usr/bin/env python3
"""Reset the board, then log its output until PROBE_DONE (or a crash / timeout).

    python capture.py PORT OUT_PREFIX [--timeout SECONDS]

Writes OUT_PREFIX.log (everything) and OUT_PREFIX.csv (the CSV header and rows).
"""
import argparse
import sys
import time

import serial

ap = argparse.ArgumentParser()
ap.add_argument("port")
ap.add_argument("out")
ap.add_argument("--timeout", type=float, default=4 * 3600)
ap.add_argument("--no-reset", action="store_true")
a = ap.parse_args()

ser = serial.Serial(a.port, 115200, timeout=1)
if not a.no_reset:
    # esptool's hard reset: works for both the CP210x auto-reset circuit and USB-Serial-JTAG
    ser.dtr = False
    ser.rts = True
    time.sleep(0.2)
    ser.rts = False

start = time.time()
last = start
rows = 0
with open(a.out + ".log", "w") as log, open(a.out + ".csv", "w") as csv:
    buf = b""
    while True:
        chunk = ser.read(4096)
        now = time.time()
        if chunk:
            last = now
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode("utf-8", "replace").rstrip("\r")
                log.write(line + "\n")
                log.flush()
                if line.startswith(("kind,", "enc,", "dec,")):
                    csv.write(line + "\n")
                    csv.flush()
                    rows += 1
                elif line.startswith(("PROBE_", "# progress", "variant=", "free:", "state:", "chip ", "worker")):
                    print(line, flush=True)
                if line.startswith("PROBE_DONE") or line.startswith("PROBE_FAILED"):
                    print(f"{rows - 1} rows -> {a.out}.csv")
                    sys.exit(0 if line.startswith("PROBE_DONE") else 1)
                if "Guru Meditation" in line or "abort()" in line or "Rebooting..." in line:
                    # The board restarts the run after a crash; don't mix two runs in one CSV
                    print("CRASH: " + line, flush=True)
                    sys.exit(3)
        if now - start > a.timeout or now - last > 600:
            print(f"timeout after {now - start:.0f} s ({rows} rows)")
            sys.exit(2)
