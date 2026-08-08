# Payload-Injector-RCM

A UART payload sideloader for the Nintendo Switch (Tegra X1 / X1+).

`injector.bin` is a small RCM payload that waits on UART for the host to push
another payload, verifies it, and runs it. It exists so an edit / build / run
cycle on real hardware needs nobody to touch the console:

```
host: send payload   ->   injector verifies it   ->   payload runs
payload prints over UART, then reboots
modchip re-injects injector on boot          ->   send the next build
```

Transfers are LZ-compressed and checked with CRC32 twice, so a corrupted or
truncated transfer fails loudly instead of the console jumping into rubbish.

## Requirements

- **A way to run the payload on every boot.** A modchip (picofly / hwfly) with
  `injector.bin` as its boot payload, or an RCM jig + `fusee-launcher` /
  TegraRcmGUI on an unpatched Erista.
- **A UART adapter on the right Joy-Con rail**, 115200 8N1. The Switch runs
  its UART at **1.8 V** — use a level shifter, do not connect a 3.3 V or 5 V
  TTL cable directly. Wiring guide:
  <https://gbatemp.net/threads/how-to-make-a-joycon-rail-uart-to-capture-boot-log.625784/>
- **Host:** Python 3 with `pyserial` (`pip install pyserial`).

## Building

The Hekate source tree supplies the BDK (SoC drivers, UART, display, and the
LZ77 decompressor) and is vendored as a git submodule:

```sh
git submodule update --init
export DEVKITARM=/opt/devkitpro/devkitARM
make
```

produces `build/injector.bin`.

If you already have a Hekate checkout, point at it instead of cloning again:

```sh
make HEKATE=/path/to/hekate
```

## Using it

Put `injector.bin` where your modchip picks it up (usually `payload.bin` on the
SD root), boot the console, and it waits on UART:

```
+READY injector 1.0
```

Then, from the host:

```sh
# send a payload and run it, then stream its output
python3 host_tools/inject.py --port COM7 hwtest.bin

# send without running
python3 host_tools/inject.py --port COM7 payload.bin --no-exec

# reboot the console (modchip re-injects injector -> ready for the next send)
python3 host_tools/inject.py --port COM7 --reboot

# ask what the injector is holding
python3 host_tools/inject.py --port COM7 --info
```

On Linux the port is typically `/dev/ttyUSB0`. `hwtest.bin` above is just an
example payload — build it from
[HWTest-RCM](https://github.com/Creased/HWTest-RCM), or send any other RCM
payload.

### Getting back to the injector

The payload has to hand control back. Rebooting is enough, because the modchip
re-injects `injector.bin` on the next boot.
[HWTest-RCM](https://github.com/Creased/HWTest-RCM) does this with its `R`
key; in your own payload it is one write:

```c
PMC(APBDEV_PMC_CNTRL) |= PMC_CNTRL_MAIN_RST;
```

Do **not** use `power_set_state(REBOOT_RCM)` — it runs `hw_deinit`, which
stalls partway through on a bare payload.

## Dumping keys (Lockpick_RCM)

Some payloads need the console's keys — hwtest, for instance, decrypts PRODINFO
to read the serial, MACs and CAL0, which needs `sd:/switch/prod.keys` for the
console it is running on. Keys are per-console, so a swapped unit carries the
previous one's SD card and the wrong keys; you have to re-dump after each swap.

[`lockpick/auto_dump.patch`](lockpick/auto_dump.patch) turns Lockpick_RCM into an
unattended payload that fits this loop. `make AUTO_DUMP=1` builds a version that
skips the menu, dumps the sysNAND keys, and PMIC power-cycles back into the
injector — no button presses. Clone, apply and build:

```sh
git clone https://github.com/saneki/Lockpick_RCM.git
cd Lockpick_RCM
git apply /path/to/Payload-Injector-RCM/lockpick/auto_dump.patch
make AUTO_DUMP=1        # -> output/Lockpick_RCM.bin
```

The patch is cut against that fork at `1e357e5` ("Support 19.0.0 keys");
shchmue's original repo is DMCA-taken-down, so this fork is what stays
reachable.

Then dump the attached console's keys and wait for it to come back on its own:

```sh
python3 host_tools/run_lockpick.py --port COM7 \
        --lockpick /path/to/Lockpick_RCM.bin
```

The keys land on the SD exactly where an interactive run would put them, so the
next payload you send picks them up. The patch touches only the `AUTO_DUMP` path,
so the same tree still builds a normal interactive Lockpick_RCM with plain `make`.

## Protocol

The host sends a one-byte command; the device answers a `+ok` / `-error` line
terminated with CRLF.

| Cmd | Meaning | Reply |
|---|---|---|
| `P` | ping | `+PONG <version>` |
| `L` | load (header + body follow) | `+RDY <n>` then `+OK <size>` / `-ERR ...` |
| `X` | execute the verified image | `+EXEC <size>` then jumps |
| `R` | reboot into RCM | `+REBOOT` |
| `I` | info | `+INFO ... chip=... loaded=...` |

`L` is followed by a 20-byte little-endian header, then `comp_size` bytes of
LZ stream:

| Offset | Field | Notes |
|---|---|---|
| 0 | `magic` | `'I','N','J','1'` (`0x314A4E49`) |
| 4 | `comp_size` | bytes of compressed stream that follow |
| 8 | `raw_size` | size after decompression |
| 12 | `crc_comp` | CRC32 of the compressed bytes |
| 16 | `crc_raw` | CRC32 of the decompressed image |

### Integrity

Two independent gates, and `X` refuses to jump unless the most recent load
passed **both**:

1. **CRC32 of the compressed stream**, checked as soon as the body arrives —
   catches anything the wire mangled.
2. **CRC32 of the decompressed image** plus an exact size match, checked after
   decompression — catches a stream that decodes without error but to the
   wrong bytes.

A failed load also invalidates whatever was loaded before it, so a botched
transfer can never leave a stale image runnable. Verified by flipping a single
bit mid-transfer:

```
+RDY 103304
-ERR comp crc 87E7A762 want A1213C30
-ERR nothing verified to run
```

Size is bounded too (`0x30000` for both the stream and the image), so a bogus
header cannot request a wild allocation.

## Compression

The codec is the Basic Compression Library LZ77 (Marcus Geelnard) that Hekate
vendors at `bdk/libs/compr/lz.c`. The BDK ships only `LZ_Uncompress()`, so the
matching compressor lives here in `host_tools/lzpack.py`.

Roughly 79% of the original size on a typical payload (130520 B -> 103304 B),
saving ~2.4 s per transfer at 115200 baud. That is this codec's floor — it is
byte-oriented with no entropy coding, so it will not reach zlib's ~62% on the
same input. It was chosen for compatibility with what the BDK can already
decode on-device, not for ratio.

`lzpack.py` can be used standalone to check a file round-trips:

```sh
python3 host_tools/lzpack.py payload.bin
```

## Layout

```
injector.c        payload: UART command loop, verification, launch
stubs.c           minerva_deinit no-op (hw_deinit is never called)
link.ld           link script
gfx/              LCD console (vendored from the Hekate bootloader)
host_tools/
  inject.py       host sideloader (pyserial)
  lzpack.py       LZ77 compressor + reference decoder
Makefile          devkitARM build
```

## Caveats

- The payload is staged in DRAM and jumped to directly. That works for any
  payload starting with the standard relocator (anything built from Hekate's
  `start.S`, including [HWTest-RCM](https://github.com/Creased/HWTest-RCM)),
  because it copies itself to its link address before running. A payload
  without a relocator that is not linked for the staging address will not run.
- The protocol was exercised end to end against the
  [RCM-Emulator](https://github.com/Creased/RCM-Emulator), whose UART RX is an
  instant FIFO. Real 115200 timing (~9 s for a 100 KB body) is not covered by
  that; the per-byte receive timeout is 3 s, which should be ample.

## Acknowledgements

- [Hekate / BDK](https://github.com/CTCaer/hekate) — SoC drivers and the LZ77
  decompressor.
- Basic Compression Library, Marcus Geelnard — the LZ77 codec itself.