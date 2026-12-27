GIT_VERSION := "$(shell git describe --abbrev=0 --tags 2>/dev/null || echo unknown)"
CC = gcc
CFLAGS = -Wall -Wextra -O2
REQUIRED_CFLAGS = -lwayland-client -D_POSIX_C_SOURCE=200809L -DVERSION=\"$(GIT_VERSION)\"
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
	$(CC) -o $@ $(SOURCES) -I $(INCLUDES) $(REQUIRED_CFLAGS) $(CFLAGS)

$(PROTOCOL_C) $(PROTOCOL_H): $(PROTOCOL)
	mkdir -p ./build
	wayland-scanner client-header $(PROTOCOL) $(PROTOCOL_H)
	wayland-scanner private-code $(PROTOCOL) $(PROTOCOL_C)

clean:
	rm -rf ./build

.PHONY: all debug clean
