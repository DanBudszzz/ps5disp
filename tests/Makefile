CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE -DPS5DISP_HOST_SIM=1 \
          -I../common -I../ps5 -I../tablet \
          -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS ?= -fsanitize=address,undefined

COMMON_SRCS := ../common/ps5disp_crc32.c ../common/ps5disp_mux.c
COMMON_HDRS := ../common/ps5disp_proto.h ../common/ps5disp_mux.h

all: test_proto test_ffs_descs usb_wire_sim
	./test_proto
	./test_ffs_descs

test_proto: test_proto.c ../ps5/ps5_usb.c ../ps5/ps5_usb.h $(COMMON_SRCS) $(COMMON_HDRS)
	$(CC) $(CFLAGS) -o $@ test_proto.c ../ps5/ps5_usb.c $(COMMON_SRCS) $(LDFLAGS)

test_ffs_descs: test_ffs_descs.c ../tablet/ffs_gadget.c ../tablet/ffs_gadget.h $(COMMON_SRCS) $(COMMON_HDRS)
	$(CC) $(CFLAGS) -o $@ test_ffs_descs.c ../tablet/ffs_gadget.c $(COMMON_SRCS) $(LDFLAGS)

usb_wire_sim: usb_wire_sim.c ../common/ps5disp_proto.h
	$(CC) $(CFLAGS) -o $@ usb_wire_sim.c $(LDFLAGS)

LINUX_USB_CFLAGS := -O2 -g -Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE -I../common $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
LINUX_USB_LIBS := $(shell pkg-config --libs libusb-1.0 2>/dev/null)

linux-usb: linux_usb_bench linux_usb_mux

linux_usb_bench: linux_usb_bench.c $(COMMON_SRCS) $(COMMON_HDRS)
	$(CC) $(LINUX_USB_CFLAGS) -o $@ linux_usb_bench.c $(COMMON_SRCS) $(LINUX_USB_LIBS)

linux_usb_mux: linux_usb_mux.c $(COMMON_SRCS) $(COMMON_HDRS)
	$(CC) $(LINUX_USB_CFLAGS) -o $@ linux_usb_mux.c $(COMMON_SRCS) $(LINUX_USB_LIBS)

clean:
	rm -f test_proto test_ffs_descs usb_wire_sim linux_usb_bench linux_usb_mux

.PHONY: all linux-usb clean
