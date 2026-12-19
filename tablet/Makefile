CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE -I../common
HOST_CFLAGS := $(CFLAGS)
HOST_LDFLAGS :=
ifeq ($(ASAN),1)
HOST_CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
HOST_LDFLAGS += -fsanitize=address,undefined
endif

COMMON_SRCS := ../common/ps5disp_crc32.c ../common/ps5disp_mux.c ../common/ps5disp_sim_wire.c
COMMON_HDRS := ../common/ps5disp_proto.h ../common/ps5disp_mux.h ../common/ps5disp_sim_wire.h
GADGET_SRCS := ffs_gadget.c ffs_aio.c
GADGET_HDRS := ffs_gadget.h ffs_aio.h
UI_SRCS := ../ui/index.html ../ui/styles.css ../ui/app.js ../scripts/embed_ui.py

NDK ?= $(HOME)/Android/Sdk/ndk/27.2.12479018
ANDROID_CC ?= $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
ANDROID_STRIP ?= $(NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip

all: ps5disp_sink tablet_usb_mux

ui_bundle.h: $(UI_SRCS)
	python3 ../scripts/embed_ui.py

ps5disp_sink: ps5disp_sink.c $(GADGET_SRCS) $(GADGET_HDRS) $(COMMON_SRCS) $(COMMON_HDRS)
	$(CC) $(CFLAGS) -o $@ ps5disp_sink.c $(GADGET_SRCS) $(COMMON_SRCS)

tablet_usb_mux: tablet_usb_mux.c http_ui.c http_ui.h ui_bundle.h $(GADGET_SRCS) $(GADGET_HDRS) $(COMMON_SRCS) $(COMMON_HDRS)
	$(CC) $(HOST_CFLAGS) -o $@ tablet_usb_mux.c http_ui.c $(GADGET_SRCS) $(COMMON_SRCS) $(HOST_LDFLAGS)

ps5disp_sink-aarch64: ps5disp_sink.c $(GADGET_SRCS) $(GADGET_HDRS) $(COMMON_SRCS) $(COMMON_HDRS)
	$(ANDROID_CC) $(CFLAGS) -o $@ ps5disp_sink.c $(GADGET_SRCS) $(COMMON_SRCS)
	$(ANDROID_STRIP) --strip-unneeded $@

tablet_usb_mux-aarch64: tablet_usb_mux.c http_ui.c http_ui.h ui_bundle.h $(GADGET_SRCS) $(GADGET_HDRS) $(COMMON_SRCS) $(COMMON_HDRS)
	$(ANDROID_CC) $(CFLAGS) -o $@ tablet_usb_mux.c http_ui.c $(GADGET_SRCS) $(COMMON_SRCS)
	$(ANDROID_STRIP) --strip-unneeded $@

android: ps5disp_sink-aarch64 tablet_usb_mux-aarch64

clean:
	rm -f ps5disp_sink tablet_usb_mux ps5disp_sink-aarch64 tablet_usb_mux-aarch64 ui_bundle.h

.PHONY: all android clean
