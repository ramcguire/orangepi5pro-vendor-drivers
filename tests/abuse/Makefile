# The abuse tests as static arm64 binaries in $(OUT_DIR)/tests (default out/tests), to run on
# the board as root. Each file's header says what it needs. CC=gcc builds them on the board.

CC = aarch64-linux-gnu-gcc
CFLAGS = -O2 -Wall -Wextra -Werror
LDFLAGS = -static
OUT_DIR ?= $(abspath $(CURDIR)/../../out)

out := $(OUT_DIR)/tests
bins := $(patsubst %.c,$(out)/%,$(wildcard *.c))

all: $(bins)

$(out)/%: %.c | $(out)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(out):
	mkdir -p $@

.PHONY: all
