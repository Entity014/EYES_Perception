# linkd: the Luckfox end of the C3 WiFi link. make host | arm
SHARED := ../../shared
SRC := linkd.c $(SHARED)/relay/relay.c $(SHARED)/spilink/spilink.c
INC := -I$(SHARED)/relay -I$(SHARED)/spilink
BUILD := build
CFLAGS_COMMON := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror $(INC)
ARM_CC := arm-linux-gnueabihf-gcc

all: host
host: $(BUILD)/linkd
arm: $(BUILD)/linkd-arm

$(BUILD)/linkd: $(SRC) | $(BUILD)
	$(CC) $(CFLAGS_COMMON) -g -O1 -fsanitize=address,undefined -o $@ $(SRC)

$(BUILD)/linkd-arm: $(SRC) | $(BUILD)
	$(ARM_CC) $(CFLAGS_COMMON) -static -O2 -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -o $@ $(SRC)

$(BUILD):
	mkdir -p $(BUILD)
clean:
	rm -rf $(BUILD)

# ---- board ----
BOARD ?= root@172.32.0.93
SSH   ?= ssh -o ConnectTimeout=5
SCP   ?= scp -O -o ConnectTimeout=5

# Binary and wrapper, plus (once) the inittab respawn line. Needs /dev/spidev0.0 on the board.
deploy: $(BUILD)/linkd-arm
	$(SCP) $(BUILD)/linkd-arm $(BOARD):/usr/bin/linkd.new
	$(SCP) deploy/linkd-run $(BOARD):/usr/bin/linkd-run.new
	$(SSH) $(BOARD) 'sh -s' < deploy/install.sh

# 10 s of known data to the C3 and back: prints mismatches and throughput.
selftest:
	$(SSH) $(BOARD) 'sh -s' < deploy/selftest.sh

.PHONY: all host arm clean deploy selftest
