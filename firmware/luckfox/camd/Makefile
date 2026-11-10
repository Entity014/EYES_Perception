# camd: Luckfox Pico Mini A camera daemon.
#   make test   build + run host unit tests (ASan/UBSan)
#   make host   build camd for this PC (runs against the board's RTSP)
#   make arm    static ARMv7 hard-float binary for the board
#   make arm-smoke  toolchain check binary (run it on the board)

BUILD   := build
CFLAGS_COMMON := -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -pthread -Wall -Wextra -Werror -Isrc -I$(BUILD)
HOST_CC := cc
HOST_CFLAGS := $(CFLAGS_COMMON) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
ARM_CC  := arm-linux-gnueabihf-gcc
ARM_CFLAGS := $(CFLAGS_COMMON) -O2 -static -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard

LIB_SRC := $(filter-out src/main.c,$(wildcard src/*.c))
TESTS   := $(patsubst test/%.c,$(BUILD)/%,$(wildcard test/test_*.c))
TEST_HELPERS := $(wildcard test/annexb.c test/fixture.c)

.PHONY: all test host arm arm-smoke clean deploy deploy-rkipc restart-rkipc
all: test

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/web_assets.c: tools/embed.py $(wildcard web/index.html) | $(BUILD)
	python3 tools/embed.py web/index.html web_index_html $@

$(BUILD)/test_%: test/test_%.c $(LIB_SRC) $(TEST_HELPERS) $(wildcard src/*.h) $(wildcard test/*.h) | $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) -Itest -o $@ $< $(LIB_SRC) $(TEST_HELPERS)

test: $(TESTS)
	@set -e; for t in $(TESTS); do echo "== $$t"; ./$$t; done

host: $(BUILD)/camd
$(BUILD)/camd: src/main.c $(LIB_SRC) $(BUILD)/web_assets.c $(wildcard src/*.h)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ src/main.c $(LIB_SRC) $(BUILD)/web_assets.c

arm: $(BUILD)/camd-arm
$(BUILD)/camd-arm: src/main.c $(LIB_SRC) $(BUILD)/web_assets.c $(wildcard src/*.h)
	$(ARM_CC) $(ARM_CFLAGS) -o $@ src/main.c $(LIB_SRC) $(BUILD)/web_assets.c

arm-smoke: $(BUILD)/arm_smoke
$(BUILD)/arm_smoke: tools/arm_smoke.c | $(BUILD)
	$(ARM_CC) $(ARM_CFLAGS) -o $@ $<

clean:
	rm -rf $(BUILD)

# ---- board (spec §8.4) ----
BOARD ?= root@172.32.0.93
SSH   ?= ssh -o ConnectTimeout=5
SCP   ?= scp -O -o ConnectTimeout=5

# Binary, wrapper, config and (once) the inittab respawn line; restarts camd (stops a recording).
deploy: $(BUILD)/camd-arm
	$(SCP) $(BUILD)/camd-arm $(BOARD):/usr/bin/camd.new
	$(SCP) deploy/camd-run $(BOARD):/usr/bin/camd-run.new
	$(SCP) deploy/camd.conf $(BOARD):/userdata/camd.conf
	$(SSH) $(BOARD) 'sh -s' < deploy/install.sh

# Push the known-good rkipc baseline and restart rkipc in the safe order.
deploy-rkipc:
	$(SCP) ../config/userdata/rkipc.ini $(BOARD):/tmp/rkipc.ini.new
	$(SCP) ../config/oem/RkLunch.sh $(BOARD):/tmp/RkLunch.sh.new
	$(SSH) $(BOARD) 'sh -s apply' < deploy/rkipc-restart.sh

# Restart rkipc without changing its files (acceptance A10).
restart-rkipc:
	$(SSH) $(BOARD) 'sh -s' < deploy/rkipc-restart.sh
