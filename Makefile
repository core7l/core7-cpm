CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=c99
BUILD ?= build
HOST_BUILD ?= $(BUILD)
TARGET_BUILD ?= $(BUILD)
HOST_PROG := $(HOST_BUILD)/cpm
CORE7_CC ?=
TARGET_PROG := $(TARGET_BUILD)/cpm

.PHONY: all host target check install clean

all: host

host: $(HOST_PROG)

$(HOST_PROG): cpm.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Werror -fno-common $< -o $@

target: cpm.c
	@test -n "$(CORE7_CC)" || { echo 'set CORE7_CC to build the static Core7 target' >&2; exit 1; }
	@mkdir -p $(dir $(TARGET_PROG))
	$(CORE7_CC) -static $(CFLAGS) $< -o $(TARGET_PROG)

check: host
	@./test.sh $(HOST_PROG)

install: target
	install -d $(DESTDIR)/usr/bin
	install -m 0755 $(TARGET_PROG) $(DESTDIR)/usr/bin/cpm

clean:
	rm -rf $(BUILD)
