#!/usr/bin/env python3
"""Push a payload to a console running injector.bin over UART.

    python3 inject.py --port COM7 build/hwtest.bin        # send + run
    python3 inject.py --port COM7 payload.bin --no-exec   # send only
    python3 inject.py --port COM7 --reboot                # back to injector
    python3 inject.py --port COM7 --info

The payload is LZ-compressed (the codec the BDK can decompress on-device) and
carries a CRC32 of both the compressed stream and the decompressed image. The
injector refuses to execute anything whose CRCs don't match, so a corrupted or
truncated transfer fails loudly instead of jumping into rubbish.

Typical loop, with hwtest as the payload: send it, read its UART output, press
'R' (or run this with --reboot) to drop back into the injector, send the next
build. Nobody has to touch the console between iterations.
"""

from __future__ import annotations

import argparse
import struct
import sys
import time
import zlib

try:
    import serial  # pyserial
except ImportError:
    sys.exit("pyserial is required:  pip install pyserial")

from lzpack import compress

MAGIC = 0x314A4E49          # 'I','N','J','1'
HDR = struct.Struct("<5I")


def read_line(port: serial.Serial, timeout: float = 5.0) -> str:
    """Read one CRLF-terminated reply line."""
    end = time.time() + timeout
    buf = bytearray()
    while time.time() < end:
        b = port.read(1)
        if not b:
            continue
        if b in (b"\r", b"\n"):
            if buf:
                return buf.decode("utf-8", "replace")
            continue
        buf += b
    return ""


def expect(port: serial.Serial, what: str, timeout: float = 5.0) -> str:
    """Wait for a reply starting with '+' or '-'; fail on '-' or silence."""
    end = time.time() + timeout
    while time.time() < end:
        line = read_line(port, timeout=max(0.1, end - time.time()))
        if not line:
            continue
        if line.startswith("-"):
            sys.exit(f"device error during {what}: {line}")
        if line.startswith("+"):
            return line
        print(f"  [device] {line}")
    sys.exit(f"timed out waiting for {what}")


def send_payload(port: serial.Serial, path: str, exec_after: bool) -> None:
    raw = open(path, "rb").read()
    packed = compress(raw)
    crc_raw = zlib.crc32(raw) & 0xFFFFFFFF
    crc_comp = zlib.crc32(packed) & 0xFFFFFFFF

    print(f"{path}: {len(raw)} B -> {len(packed)} B "
          f"({100.0 * len(packed) / len(raw):.1f}%)  crc {crc_raw:08X}")

    port.reset_input_buffer()
    port.write(b"L")
    port.write(HDR.pack(MAGIC, len(packed), len(raw), crc_comp, crc_raw))
    port.flush()
    print(" ", expect(port, "header ack"))

    # Feed the body in chunks so a USB-serial bridge isn't handed one huge
    # write; the device is reading byte-at-a-time off the FIFO.
    t0 = time.time()
    CHUNK = 1024
    for off in range(0, len(packed), CHUNK):
        port.write(packed[off:off + CHUNK])
        port.flush()
        done = min(off + CHUNK, len(packed))
        pct = 100.0 * done / len(packed)
        print(f"\r  sending {done}/{len(packed)} B ({pct:5.1f}%)", end="", flush=True)
    dt = time.time() - t0
    print(f"\r  sent {len(packed)} B in {dt:.1f}s ({len(packed)/dt/1024:.1f} KiB/s)")

    print(" ", expect(port, "load result", timeout=15.0))

    if exec_after:
        port.write(b"X")
        port.flush()
        print(" ", expect(port, "exec"))
        print("--- payload output ---")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("payload", nargs="?", help="payload .bin to send")
    ap.add_argument("--port", required=True, help="serial port (COM7, /dev/ttyUSB0)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--no-exec", action="store_true", help="load but don't run")
    ap.add_argument("--reboot", action="store_true", help="reboot the console")
    ap.add_argument("--info", action="store_true", help="query injector state")
    ap.add_argument("--follow", action="store_true",
                    help="keep printing UART output after the command")
    args = ap.parse_args()

    with serial.Serial(args.port, args.baud, timeout=0.2) as port:
        if args.info:
            port.reset_input_buffer()
            port.write(b"I")
            port.flush()
            print(expect(port, "info"))
        if args.reboot:
            port.write(b"R")
            port.flush()
            print(expect(port, "reboot"))
        if args.payload:
            send_payload(port, args.payload, exec_after=not args.no_exec)
        if args.payload and not args.no_exec or args.follow:
            try:
                while True:
                    line = read_line(port, timeout=1.0)
                    if line:
                        print(line)
            except KeyboardInterrupt:
                pass


if __name__ == "__main__":
    main()
