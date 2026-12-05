# MicWatch build.
#   make            tray daemon without libc (x86_64)
#   make LIBC=1     tray daemon linked to the system C library (any architecture)
#   make install DESTDIR=... PREFIX=/usr
#
# The settings window is Python (micwatch/), installed by the packaging
# scripts next to the daemon as micwatch-settings.

PREFIX ?= /usr
BINDIR ?= $(PREFIX)/bin
CC ?= cc

WARN = -Wall -Wextra -Wno-unused-function -Wshadow -Wformat=2
BASE = -Os -std=gnu11 $(WARN) -fno-asynchronous-unwind-tables -fno-unwind-tables \
       -fno-ident -ffunction-sections -fdata-sections
ifeq ($(LIBC),1)
CFLAGS_MW = $(BASE) -DMW_LIBC -D_FORTIFY_SOURCE=2 -fstack-protector-strong
LDFLAGS_MW = -Wl,--gc-sections -Wl,-z,relro,-z,now -s -lm
else
CFLAGS_MW = $(BASE) -ffreestanding -fno-builtin -fno-stack-protector -fno-pie \
            -fno-tree-loop-distribute-patterns -fcf-protection=none
LDFLAGS_MW = -nostdlib -static -no-pie -Wl,--gc-sections -Wl,--build-id=none \
             -Wl,-z,noexecstack -Wl,-z,norelro -s
endif

HEADERS = src/rt.h src/mwmath.h src/dbus.h src/pulse.h src/json.h src/draw.h src/keys.h

all: build/micwatch

build/micwatch: src/micwatch.c $(HEADERS)
	@mkdir -p build
	$(CC) $(CFLAGS_MW) -o $@ src/micwatch.c $(LDFLAGS_MW)

install: all
	install -Dm755 build/micwatch $(DESTDIR)$(BINDIR)/micwatch

clean:
	rm -rf build

.PHONY: all install clean
