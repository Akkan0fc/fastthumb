CC           ?= cc
CFLAGS       ?= -O2 -Wall -Wextra -std=c11
LDFLAGS      ?= -ldl -lm
PREFIX       ?= $(HOME)/.local
MPV_DIR      ?= $(HOME)/.config/mpv
SYSTEM_DAV1D ?= 0

ifeq ($(SYSTEM_DAV1D),1)
CFLAGS  += -DFASTTHUMB_USE_SYSTEM_DAV1D=1 $(shell pkg-config --cflags dav1d)
LDFLAGS += $(shell pkg-config --libs dav1d)
endif

.PHONY: all install install-mpv clean

all: fastthumb

fastthumb: src/fastthumb.c
	$(CC) $(CFLAGS) -o fastthumb src/fastthumb.c $(LDFLAGS)

install: fastthumb
	install -d "$(PREFIX)/bin"
	install -m 755 fastthumb "$(PREFIX)/bin/fastthumb"

install-mpv: fastthumb
	install -d "$(MPV_DIR)/fastthumb" "$(MPV_DIR)/scripts" "$(MPV_DIR)/script-opts"
	install -m 755 fastthumb "$(MPV_DIR)/fastthumb/fastthumb"
	install -m 644 mpv/scripts/thumbfast.lua "$(MPV_DIR)/scripts/thumbfast.lua"
	install -m 644 mpv/scripts/mpv_opt.lua "$(MPV_DIR)/scripts/mpv_opt.lua"
	@test -f "$(MPV_DIR)/script-opts/thumbfast.conf" || install -m 644 mpv/script-opts/thumbfast.conf "$(MPV_DIR)/script-opts/thumbfast.conf"
	@test -f "$(MPV_DIR)/script-opts/mpv_opt.conf" || install -m 644 mpv/script-opts/mpv_opt.conf "$(MPV_DIR)/script-opts/mpv_opt.conf"

clean:
	rm -f fastthumb fastthumb.exe
