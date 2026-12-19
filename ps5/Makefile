PS5_HOST ?= ps5
PS5_PORT ?= 9021

HOST_CC ?= cc
HOST_CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE -DPS5DISP_HOST_SIM=1 -I../common
ifeq ($(ASAN),1)
HOST_CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
HOST_LDFLAGS += -fsanitize=address,undefined
endif

COMMON_SRCS := ../common/ps5disp_crc32.c ../common/ps5disp_mux.c ../common/ps5disp_sim_wire.c
COMMON_HDRS := ../common/ps5disp_proto.h ../common/ps5disp_mux.h ../common/ps5disp_sim_wire.h

BENCH_ELFS := ps5disp_bench.elf
MUX_ELFS := ps5_usb_mux.elf
HOST_BINS := ps5disp_bench-host ps5_usb_mux-host

all: ps5

ps5: $(BENCH_ELFS) $(MUX_ELFS)

host: $(HOST_BINS)

ps5disp_bench-host: ps5disp_bench.c ps5_usb.c ps5_usb.h $(COMMON_SRCS) $(COMMON_HDRS)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ ps5disp_bench.c ps5_usb.c $(COMMON_SRCS) $(HOST_LDFLAGS)

ps5_usb_mux-host: ps5_usb_mux.c ps5_usb.c ps5_usb.h $(COMMON_SRCS) $(COMMON_HDRS)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ ps5_usb_mux.c ps5_usb.c $(COMMON_SRCS) $(HOST_LDFLAGS)

# Only load prospero.mk when building PS5 ELF targets so `make host` works standalone.
ifeq ($(filter host clean,$(MAKECMDGOALS)),)
ifndef PS5_PAYLOAD_SDK
$(error PS5_PAYLOAD_SDK is undefined; export PS5_PAYLOAD_SDK to the ps5-payload-sdk checkout)
endif

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

PS5_CFLAGS := -O2 -g -Wall -Wextra -Werror -std=c11 -I../common

$(BENCH_ELFS): ps5disp_bench.c ps5_usb.c ps5_usb.h $(COMMON_SRCS) $(COMMON_HDRS)
	$(CC) $(PS5_CFLAGS) -o $@ ps5disp_bench.c ps5_usb.c $(COMMON_SRCS)

$(MUX_ELFS): ps5_usb_mux.c ps5_usb.c ps5_usb.h $(COMMON_SRCS) $(COMMON_HDRS)
	$(CC) $(PS5_CFLAGS) -o $@ ps5_usb_mux.c ps5_usb.c $(COMMON_SRCS)

test: $(BENCH_ELFS)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(BENCH_ELFS)
endif

clean:
	rm -f $(BENCH_ELFS) $(MUX_ELFS) $(HOST_BINS)

.PHONY: all ps5 host clean test
