PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
CFLAGS := -O2 -Wall -Wextra -D_GNU_SOURCE
LDFLAGS := -lkernel_sys

all: ampr-autopatch.elf

ampr-autopatch.elf: main.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f ampr-autopatch.elf

.PHONY: all clean
