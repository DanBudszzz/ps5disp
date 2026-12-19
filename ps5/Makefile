PS5_HOST ?= ps5
PS5_PORT ?= 9021

ifndef PS5_PAYLOAD_SDK
$(error PS5_PAYLOAD_SDK is undefined; export PS5_PAYLOAD_SDK to the ps5-payload-sdk checkout)
endif

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

CFLAGS := -O2 -g -Wall -Wextra -Werror -std=c11 -I../common
ELF := ps5disp_bench.elf

all: $(ELF)

$(ELF): ps5disp_bench.c ../common/ps5disp_proto.h
	$(CC) $(CFLAGS) -o $@ ps5disp_bench.c

clean:
	rm -f $(ELF)

test: $(ELF)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)

.PHONY: all clean test
