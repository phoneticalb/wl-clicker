GIT_VERSION := "$(shell git describe --abbrev=0 --tags 2>/dev/null || echo unknown)"
CFLAGS ?= -Wall -Wextra -O2
WAYLAND_CFLAGS := $(shell pkg-config --cflags wayland-client 2>/dev/null)
WAYLAND_LIBS := $(shell pkg-config --libs wayland-client 2>/dev/null || echo -lwayland-client)
REQUIRED_CFLAGS = $(WAYLAND_CFLAGS) -D_GNU_SOURCE -DVERSION=\"$(GIT_VERSION)\"
BINARY = ./build/wl-clicker
SOURCES = ./main.c ./build/wlr-virtual-pointer.c
INCLUDES = ./build
PROTOCOL = ./wlr-virtual-pointer-unstable-v1.xml
PROTOCOL_C = ./build/wlr-virtual-pointer.c
PROTOCOL_H = ./build/wlr-virtual-pointer.h

all: $(BINARY)

debug: CFLAGS += -g
debug: $(BINARY)

$(BINARY): $(SOURCES) $(PROTOCOL_C) $(PROTOCOL_H)
	mkdir -p ./build
	$(CC) -o $@ $(SOURCES) -I $(INCLUDES) $(REQUIRED_CFLAGS) $(CFLAGS) $(LDFLAGS) $(WAYLAND_LIBS)

$(PROTOCOL_C) $(PROTOCOL_H) &: $(PROTOCOL)
	mkdir -p ./build
	wayland-scanner client-header $(PROTOCOL) $(PROTOCOL_H)
	wayland-scanner private-code $(PROTOCOL) $(PROTOCOL_C)

clean:
	rm -rf ./build

.PHONY: all debug clean
