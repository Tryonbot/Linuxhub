# lite-desktop Makefile
# 默认本地编译（用于逻辑验证）；交叉编译请用 scripts/build-aarch64.sh
#
# 纯 C11，仅依赖 libc / pthread，无任何第三方库。

CC      ?= cc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE
INCLUDES = -Iinclude -Ivendor/producer -Ivendor/common

SRC = \
    src/main.c \
    src/ld_gfx.c \
    src/ld_shell.c \
    vendor/producer/display_producer.c \
    vendor/common/socket_utils.c

LDLIBS = -lpthread

.PHONY: all clean

all: lite-desktop

lite-desktop: $(SRC)
	$(CC) $(CFLAGS) $(INCLUDES) $(SRC) -o $@ $(LDLIBS)

clean:
	rm -f lite-desktop *.o
