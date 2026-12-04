# Host tests for the shared link code (ASan + UBSan). make test
CC ?= cc
CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -Ispilink -Irelay
BUILD := build

all: test
test: $(BUILD)/test_spilink $(BUILD)/test_relay $(BUILD)/test_wifipolicy
	@set -e; for t in $^; do echo "== $$t"; ./$$t; done

$(BUILD)/test_spilink: test/test_spilink.c spilink/spilink.c spilink/spilink.h test/test.h test/bus.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test/test_spilink.c spilink/spilink.c

$(BUILD)/test_relay: test/test_relay.c relay/relay.c relay/relay.h spilink/spilink.c spilink/spilink.h test/test.h test/bus.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test/test_relay.c relay/relay.c spilink/spilink.c

$(BUILD)/test_wifipolicy: test/test_wifipolicy.c wifipolicy/wifipolicy.c wifipolicy/wifipolicy.h test/test.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test/test_wifipolicy.c wifipolicy/wifipolicy.c

$(BUILD):
	mkdir -p $(BUILD)
clean:
	rm -rf $(BUILD)
.PHONY: all test clean
