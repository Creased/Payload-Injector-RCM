#!/usr/bin/env python3
"""Dump a console's keys unattended, then return to the injector.

    python3 run_lockpick.py --port COM7 --lockpick Lockpick_RCM.bin

Sends an AUTO_DUMP build of Lockpick_RCM to a console running injector.bin,
runs it, and waits for the console to power-cycle back into the injector on its
own. Nobody has to touch the console: the AUTO_DUMP patch (lockpick/auto_dump.patch
in this repo) skips Lockpick's menu, dumps the sysNAND keys to
sd:/switch/prod.keys, and triggers a PMIC power cycle so the modchip re-injects
the injector.

The point is to get prod.keys for whichever console is currently on the bench,
so a following payload (e.g. hwtest) can decode that console's PRODINFO/CAL0.
Swapped consoles carry the previous unit's SD card, so re-run this after every
swap.

Wire and power as for inject.py (1.8 V UART on the Joy-Con rail, a modchip or
RCM jig to run injector.bin on boot).
"""

from __future__ import annotations

import argparse
import sys
import time
import zlib

try:
    import serial  # pyserial
except ImportError:
    sys.exit("pyserial is required:  pip install pyserial")

# Single-source the wire protocol from inject.py so this can never drift from
# the injector's header format or compression codec.
from inject import MAGIC, HDR, compress, expect


def send_and_dump(port: serial.Serial, lockpick_path: str, timeout: float) -> bool:
    raw = open(lockpick_path, "rb").read()
    packed = compress(raw)
    crc_raw = zlib.crc32(raw) & 0xFFFFFFFF
    crc_comp = zlib.crc32(packed) & 0xFFFFFFFF

    print(f"{lockpick_path}: {len(raw)} B -> {len(packed)} B")

    port.reset_input_buffer()
    port.write(b"L")
    port.write(HDR.pack(MAGIC, len(packed), len(raw), crc_comp, crc_raw))
    port.flush()
    print(" ", expect(port, "header ack"))

    t0 = time.time()
    for off in range(0, len(packed), 1024):
        port.write(packed[off:off + 1024])
        port.flush()
    print(f"  body sent in {time.time() - t0:.1f}s")
    print(" ", expect(port, "load result", timeout=15.0))

    # Run it. Lockpick dumps keys and power-cycles itself, so instead of
    # streaming its output we watch for the injector's banner to reappear,
    # which means the console rebooted and the modchip re-injected.
    port.write(b"X")
    port.flush()
    print("  dumping keys; waiting for the console to return to the injector...")

    end = time.time() + timeout
    buf = bytearray()
    while time.time() < end:
        b = port.read(4096)
        if not b:
            continue
        buf += b
        if b"+READY injector" in buf:
            print(f"  injector returned after {time.time() - t0:.0f}s")
            return True
    return False


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", required=True, help="serial port (COM7, /dev/ttyUSB0)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--lockpick", default="Lockpick_RCM.bin",
                    help="AUTO_DUMP build of Lockpick_RCM (default: Lockpick_RCM.bin)")
    ap.add_argument("--timeout", type=float, default=180.0,
                    help="seconds to wait for the console to return (default: 180)")
    args = ap.parse_args()

    with serial.Serial(args.port, args.baud, timeout=0.2) as port:
        ok = send_and_dump(port, args.lockpick, args.timeout)

    if ok:
        print("done: prod.keys is on the SD for the console currently attached")
    else:
        sys.exit("timed out: the console did not return to the injector "
                  "(is this an AUTO_DUMP build? did the dump succeed?)")


if __name__ == "__main__":
    main()
