# lite-desktop Makefile
# 默认本地编译（用于逻辑验证）；交叉编译请用 scripts/build-aarch64.sh
#
# C11 + libwayland-server（官方 rootfs 自带 1.22.0），无 wlroots/X11/GBM/EGL。

CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE
INCLUDES = -Iinclude -Ivendor/producer -Ivendor/common -Iprotocol

SRC = \
    src/main.c \
    src/ld_gfx.c \
    src/ld_shell.c \
    src/ld_apps.c \
    src/ld_wayland.c \
    protocol/wayland-protocol.c \
    protocol/xdg-shell-protocol.c \
    vendor/producer/display_producer.c \
    vendor/common/socket_utils.c

LDLIBS = -lpthread -lwayland-server -lm

.PHONY: all clean

all: lite-desktop

lite-desktop: $(SRC) $(wildcard include/*.h) $(wildcard protocol/*.h)
	$(CC) $(CFLAGS) $(INCLUDES) $(SRC) -o $@ $(LDLIBS)

clean:
	rm -f lite-desktop *.o
