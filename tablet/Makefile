CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE -I../common
SRCS := ps5disp_sink.c ffs_gadget.c
HDRS := ffs_gadget.h ../common/ps5disp_proto.h

NDK ?= $(HOME)/Android/Sdk/ndk/27.2.12479018
ANDROID_CC ?= $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
ANDROID_STRIP ?= $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip

all: ps5disp_sink

ps5disp_sink: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(SRCS)

ps5disp_sink-aarch64: $(SRCS) $(HDRS)
	$(ANDROID_CC) $(CFLAGS) -o $@ $(SRCS)
	$(ANDROID_STRIP) --strip-unneeded $@

android: ps5disp_sink-aarch64

clean:
	rm -f ps5disp_sink ps5disp_sink-aarch64

.PHONY: all android clean
