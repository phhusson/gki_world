CC ?= arm-linux-gnueabihf-gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11
LDFLAGS ?=
ifeq ($(STATIC),1)
LDFLAGS += -static
endif

TARGETS := u8500-msa u8500-copsd

.PHONY: all clean

all: $(TARGETS)

u8500-msa: u8500-msa.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

u8500-copsd: u8500-copsd.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGETS)
