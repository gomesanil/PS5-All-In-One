# PS5 Download Manager: PS5 payload build (ps5-payload-sdk)

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

VERSION   := $(shell sed -E -n 's/.*define PSDM_VERSION[[:space:]]+"([^"]+)".*/\1/p' src/version.h | tr -d '\r')
BUILD_NUM := $(shell sed -E -n 's/.*define PSDM_BUILD[[:space:]]+([0-9]+).*/\1/p' src/version.h | tr -d '\r')
ELF       := dist/PS5-Download-Manager-$(VERSION)-b$(BUILD_NUM).elf
BUILD     := build/ps5

CFLAGS    := -std=c11 -Wall -Wextra -Wframe-larger-than=8192 -O2 -Isrc
CFLAGS    += -DPSDM_VERSION='"$(VERSION)"' -DPSDM_BUILD=$(BUILD_NUM)
LDLIBS    += -lSceHttp -lSceSsl -lSceNet

SRCS := src/log.c src/spike_parse.c src/spike.c

OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(SRCS))
HEADERS := $(wildcard src/*.h)

$(ELF): $(OBJS)
	@mkdir -p dist
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)
	@echo "[+] Built $@"

$(BUILD)/%.o: src/%.c $(HEADERS) $(BUILD)/version.stamp
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

# The label and number are compiled in: a stamp rebuilds when they change
$(BUILD)/version.stamp: FORCE
	@mkdir -p $(BUILD)
	@echo '$(VERSION) $(BUILD_NUM)' | cmp -s - $@ || echo '$(VERSION) $(BUILD_NUM)' > $@
FORCE:

clean:
	rm -rf $(BUILD)

.PHONY: clean FORCE
