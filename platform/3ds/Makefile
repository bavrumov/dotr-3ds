# Headless duel on the 3DS: the C that the host build generated (build/w2c, from wasm2c) plus the
# host layer in platform/host, compiled with devkitARM into dotr-headless.3dsx.
#
#   cmake -S . -B build && cmake --build build -j    # generates build/w2c (macOS)
#   make -C platform/3ds -j                          # needs devkitPro with the 3ds-dev group
#
# Copy dotr-headless.3dsx to sdmc:/3ds/, and the game's ELF (the decomp's out/ntsc-u/SLUS_205.15)
# and the .iso to sdmc:/3ds/dotr/. Neither is part of the build. The log is also written to
# sdmc:/3ds/dotr/dotr-headless.log.

-include local.mk # your own settings (not tracked), e.g. APP_AUTHOR := Your Name
APP_AUTHOR ?= dotr-3ds contributors
DEVKITPRO ?= /opt/devkitpro
DEVKITARM ?= $(DEVKITPRO)/devkitARM
CTRULIB := $(DEVKITPRO)/libctru
CC := $(DEVKITARM)/bin/arm-none-eabi-gcc
3DSXTOOL := $(DEVKITPRO)/tools/bin/3dsxtool
PICASSO := $(DEVKITPRO)/tools/bin/picasso
BIN2S := $(DEVKITPRO)/tools/bin/bin2s

ROOT := ../..
HOSTBUILD ?= $(ROOT)/build
W2C := $(HOSTBUILD)/w2c
ifeq ($(wildcard $(W2C)/dotr-config.mk),)
$(error $(W2C)/dotr-config.mk is missing: run the host CMake build first)
endif
include $(W2C)/dotr-config.mk

OUT := build
TARGET := dotr-headless
SD_DIR ?= sdmc:/3ds/dotr

ARCH := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
DEFS := -D__3DS__ -DDOTR_WASM_STACK=$(DOTR_WASM_STACK) -DDOTR_MODULE_SIZE=$(DOTR_MODULE_SIZE) \
	-DWASM_RT_USE_MMAP=0 -DWASM_RT_MEMCHECK_BOUNDS_CHECK=1 \
	-DDOTR_SD_DIR='"$(SD_DIR)"' -DDOTR_DEFAULT_ELF='"$(SD_DIR)/SLUS_205.15"' \
	-DDOTR_DEFAULT_ISO_DIR='"$(SD_DIR)"'
# DOTR_SEG_CHECK=1 checks every memory access against the mapped regions (slower).
ifeq ($(DOTR_SEG_CHECK),1)
DEFS += -DDOTR_SEG_CHECK
endif
INCS := -Iinclude -I$(OUT) -I$(W2C) -I$(WASM_RT_INCLUDE) -I$(WASM_RT_SRC) -I$(ROOT)/platform/host -I$(CTRULIB)/include
CFLAGS := $(ARCH) -O2 -g -MMD -MP -std=gnu11 -ffunction-sections -fdata-sections $(DEFS) $(INCS)
LDFLAGS := $(ARCH) -specs=3dsx.specs -g -Wl,--gc-sections -L$(CTRULIB)/lib

GAME_C := $(sort $(wildcard $(W2C)/game_*.c))
OBJS := $(patsubst $(W2C)/%.c,$(OUT)/%.o,$(GAME_C)) \
	$(OUT)/main.o $(OUT)/iso.o $(OUT)/sound.o $(OUT)/segmem.o $(OUT)/gs.o $(OUT)/memcard.o $(OUT)/vu1.o $(OUT)/vu1_hle.o $(OUT)/gs_hw.o $(OUT)/gs_thread.o $(OUT)/gs_c3d.o $(OUT)/gs_shbin.o $(OUT)/bench3ds.o $(OUT)/wasm-rt-impl.o

# Homebrew Launcher icon: icon/local.png if present (gitignored; make it with tools/make-icon.sh
# from your own image), otherwise the original placeholder icon/default.png.
SMDHTOOL := $(DEVKITPRO)/tools/bin/smdhtool
ICON := $(firstword $(wildcard icon/local.png) icon/default.png)

.PHONY: all clean
all: $(TARGET).3dsx

$(OUT)/$(TARGET).smdh: $(ICON) Makefile | $(OUT)
	$(SMDHTOOL) --create "DotR 3DS" "Duelists of the Roses port (headless)" "$(APP_AUTHOR)" $(ICON) $@

$(TARGET).3dsx: $(OUT)/$(TARGET).elf $(OUT)/$(TARGET).smdh
	$(3DSXTOOL) $< $@ --smdh=$(OUT)/$(TARGET).smdh

$(OUT)/$(TARGET).elf: $(OBJS)
	$(CC) $(LDFLAGS) $^ -lcitro2d -lcitro3d -lctru -lm -o $@

$(OUT)/game_%.o: $(W2C)/game_%.c $(W2C)/game-impl.h | $(OUT)
	$(CC) $(CFLAGS) -w -c $< -o $@

# The GS vertex shaders, assembled and embedded (gs_shbin, gs_shbin_size): DVLE 0 is gs.v.pica
# (2D), DVLE 1 mesh.v.pica (VU1 batches).
$(OUT)/gs_shbin.o $(OUT)/gs_shbin.h: shaders/gs.v.pica shaders/mesh.v.pica | $(OUT)
	$(PICASSO) -o $(OUT)/gs.shbin shaders/gs.v.pica shaders/mesh.v.pica
	cd $(OUT) && $(BIN2S) -a 4 -H gs_shbin.h gs.shbin > gs_shbin.s
	$(CC) $(ARCH) -c $(OUT)/gs_shbin.s -o $(OUT)/gs_shbin.o

$(OUT)/gs_c3d.o: $(OUT)/gs_shbin.h

$(OUT)/%.o: $(ROOT)/platform/host/%.c | $(OUT)
	$(CC) $(CFLAGS) -Wall -Wextra -c $< -o $@

$(OUT)/wasm-rt-impl.o: $(WASM_RT_SRC)/wasm-rt-impl.c | $(OUT)
	$(CC) $(CFLAGS) -w -DWASM_RT_TRAP_HANDLER=dotr_trap_handler \
		-include $(ROOT)/platform/host/trap_handler.h -c $< -o $@

$(OUT):
	mkdir -p $@

-include $(OBJS:.o=.d)

clean:
	rm -rf $(OUT) $(TARGET).3dsx
