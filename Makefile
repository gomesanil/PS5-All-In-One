# PS5 Download Manager
#   make test   host tests (clang)
#   make        the PS5 payload (needs PS5_PAYLOAD_SDK)

BUILD := build/host
CC_HOST := clang
HFLAGS := -std=c11 -Wall -Wextra -Werror -Wframe-larger-than=8192 -O1 -g -Isrc -D_DEFAULT_SOURCE

.PHONY: all ps5 test clean

all: ps5

ps5:
ifndef PS5_PAYLOAD_SDK
	$(error PS5_PAYLOAD_SDK is undefined: export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk)
endif
	$(MAKE) -f ps5.mk

test:
	@mkdir -p $(BUILD)
	$(CC_HOST) $(HFLAGS) src/spike_parse.c tests/test_spike_parse.c -o $(BUILD)/test_spike_parse
	./$(BUILD)/test_spike_parse
	$(CC_HOST) $(HFLAGS) src/log.c src/spike_parse.c src/spike.c -lpthread -o $(BUILD)/spike_host
	./$(BUILD)/spike_host

clean:
	rm -rf build
