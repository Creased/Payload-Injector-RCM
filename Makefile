# Payload-Injector-RCM -- UART payload sideloader for the Nintendo Switch
# (Tegra X1 / X1+)
#
# Builds a single flat RCM payload:
#
#   build/injector.bin
#
# It waits on UART_B (Joy-Con right rail, 115200 8N1) for a host to push an
# LZ-compressed payload, verifies it (CRC32 over both the compressed stream
# and the decompressed image) and only then executes it.
#
# The Hekate source tree supplies the BDK (SoC drivers, UART, display, the
# LZ77 decompressor). It is vendored as a git submodule at
# third_party/hekate:
#
#   git submodule update --init
#
# If you already have a Hekate checkout elsewhere, point at it instead of
# cloning a second copy:
#
#   make HEKATE=../hwtest/third_party/hekate

ifeq ($(strip $(DEVKITARM)),)
$(error "Set DEVKITARM, e.g. export DEVKITARM=/opt/devkitpro/devkitARM")
endif

include $(DEVKITARM)/base_rules

# Link address. RCM injects at 0x40010000 but start.S self-relocates to
# IPL_LOAD_ADDR, so the payload runs from wherever the linker placed it.
# 0x40008000 matches Hekate and the bdk memory_map.h defaults.
IPL_LOAD_ADDR := 0x40008000
IPL_MAGIC     := 0x4A4E4954   # "TINJ"

TARGET  := injector
HEKATE  ?= third_party/hekate
BDKDIR  := $(HEKATE)/bdk
GFXDIR  := gfx
BUILD   := build
BIN     := $(BUILD)/$(TARGET).bin

ifeq ("$(wildcard $(BDKDIR)/soc/hw_init.c)","")
$(error BDK not found at $(BDKDIR). Run `git submodule update --init`, \
        or build with `make HEKATE=/path/to/hekate`)
endif

# Everything the sideloader touches: SoC bring-up, the display/console, UART,
# and the BDK's LZ77 decompressor. --gc-sections drops whatever hw_init pulls
# in but we never call.
OBJS_LIST = \
    start.o exception_handlers.o injector.o stubs.o \
    gfx.o \
    heap.o sprintf.o util.o btn.o \
    bpmp.o ccplex.o clock.o di.o i2c.o irq.o timer.o \
    mc.o sdram.o gpio.o pinmux.o pmc.o se.o uart.o \
    fuse.o \
    sdmmc.o sdmmc_driver.o sd.o \
    max7762x.o max77620-rtc.o regulator_5v.o \
    hw_init.o \
    lz.o

OBJS := $(addprefix $(BUILD)/,$(OBJS_LIST))

# The bdk subtree isn't flat, so list each leaf for VPATH. start.S,
# exception_handlers.S, diskio.c and gfx.h come from the bootloader/ side.
VPATH = . $(GFXDIR) $(BDKDIR) \
        $(BDKDIR)/display $(BDKDIR)/input $(BDKDIR)/libs/compr \
        $(BDKDIR)/libs/fatfs $(BDKDIR)/mem $(BDKDIR)/power $(BDKDIR)/rtc \
        $(BDKDIR)/sec $(BDKDIR)/soc $(BDKDIR)/storage $(BDKDIR)/thermal \
        $(BDKDIR)/utils \
        $(HEKATE)/bootloader $(HEKATE)/bootloader/gfx \
        $(HEKATE)/bootloader/libs/fatfs

# bdk/gfx_utils.h does `#include GFX_INC`; fatfs_cfg.h does `#include FFCFG_INC`.
GFX_INC   := '"gfx.h"'
FFCFG_INC := '"ffconf.h"'

DEFINES := \
    -DBL_MAGIC=$(IPL_MAGIC) \
    -DGFX_INC=$(GFX_INC) -DFFCFG_INC=$(FFCFG_INC) \
    -DBDK_MALLOC_NO_DEFRAG \
    -DDEBUG_UART_PORT=1 -DDEBUG_UART_BAUDRATE=115200 -DDEBUG_UART_INVERT=0

WARNINGS := -Wall -Wsign-compare -Wno-array-bounds -Wno-stringop-overread \
            -Wno-stringop-overflow

ARCH    := -march=armv4t -mtune=arm7tdmi -mthumb -mthumb-interwork $(WARNINGS)
CFLAGS  := $(ARCH) -O2 -g -nostdlib -ffunction-sections -fdata-sections \
           -fomit-frame-pointer -fno-inline -std=gnu11 \
           -I. -I$(BDKDIR) -I$(GFXDIR) \
           -I$(HEKATE)/bootloader/gfx \
           -I$(HEKATE)/bootloader/libs/fatfs
LDFLAGS := $(ARCH) -nostartfiles -lgcc -Wl,--nmagic,--gc-sections \
           -Xlinker --defsym=IPL_LOAD_ADDR=$(IPL_LOAD_ADDR) -T link.ld

CC      := arm-none-eabi-gcc
OBJCOPY := arm-none-eabi-objcopy

.PHONY: all clean

all: $(BIN)

$(BUILD):
	@mkdir -p $@

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) $(DEFINES) -c -o $@ $<
$(BUILD)/%.o: %.S | $(BUILD)
	$(CC) $(CFLAGS) $(DEFINES) -c -o $@ $<

$(BUILD)/$(TARGET).elf: $(OBJS) link.ld
	$(CC) $(LDFLAGS) -o $@ $(OBJS) -lgcc

$(BIN): $(BUILD)/$(TARGET).elf
	$(OBJCOPY) -O binary $< $@
	@printf '   built %s (%s bytes)\n' $@ $$(stat -c%s $@)

clean:
	rm -rf $(BUILD)
