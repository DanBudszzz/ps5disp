#include "ffs_gadget.h"
#include "ps5disp_proto.h"

#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);          \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static int validate_desc_set(const uint8_t *p, size_t avail, uint32_t count,
                             uint16_t expect_mps, int is_ss, size_t *used) {
  size_t off = 0;
  int seen_intf = 0, seen_out = 0, seen_in = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (avail - off < 2) return -1;
    uint8_t len = p[off];
    uint8_t dtype = p[off + 1];
    if (len < 2 || len > avail - off) return -1;
    if (dtype == USB_DT_INTERFACE) {
      CHECK(len == 9, "interface desc len == 9");
      CHECK(p[off + 4] == 2, "bNumEndpoints == 2");
      CHECK(p[off + 5] == 0xff && p[off + 6] == 0x55 && p[off + 7] == 0x01,
            "interface class FF:55:01");
      CHECK(p[off + 8] == 1, "iInterface == 1");
      seen_intf++;
    } else if (dtype == USB_DT_ENDPOINT) {
      CHECK(len == 7, "endpoint desc len == 7");
      uint8_t addr = p[off + 2];
      uint8_t attr = p[off + 3];
      uint16_t mps = ps5disp_getle16(p + off + 4);
      CHECK((attr & 0x03) == USB_ENDPOINT_XFER_BULK, "bulk transfer type");
      CHECK(mps == expect_mps, "endpoint wMaxPacketSize matches speed");
      if (addr == 0x01) seen_out++;
      else if (addr == 0x82) seen_in++;
      else CHECK(0, "unexpected endpoint address");
    } else if (dtype == USB_DT_SS_ENDPOINT_COMP) {
      CHECK(is_ss && len == 6, "SS companion desc len == 6");
      CHECK(p[off + 2] == 15, "SS bMaxBurst == 15");
    } else {
      CHECK(0, "unexpected descriptor type");
    }
    off += len;
  }
  CHECK(seen_intf == 1 && seen_out == 1 && seen_in == 1,
        "descriptor set has 1 intf + OUT 0x01 + IN 0x82");
  *used = off;
  return 0;
}

int main(void) {
  uint8_t dbuf[256];
  size_t dlen = ffs_gadget_build_descriptors(dbuf, sizeof(dbuf));
  CHECK(dlen == 105, "FunctionFS V2 descriptors exactly 105 bytes");

  uint32_t magic = ps5disp_getle32(dbuf + 0);
  uint32_t length = ps5disp_getle32(dbuf + 4);
  uint32_t flags = ps5disp_getle32(dbuf + 8);
  uint32_t fs_cnt = ps5disp_getle32(dbuf + 12);
  uint32_t hs_cnt = ps5disp_getle32(dbuf + 16);
  uint32_t ss_cnt = ps5disp_getle32(dbuf + 20);

  CHECK(magic == FUNCTIONFS_DESCRIPTORS_MAGIC_V2, "FFS V2 magic");
  CHECK(length == dlen, "FFS V2 header length matches payload");
  CHECK(flags == (FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
                  FUNCTIONFS_HAS_SS_DESC),
        "FFS V2 has FS+HS+SS flags");
  CHECK(fs_cnt == 3 && hs_cnt == 3 && ss_cnt == 5, "descriptor counts 3/3/5");

  size_t off = 24, used = 0;
  CHECK(validate_desc_set(dbuf + off, dlen - off, fs_cnt, 64, 0, &used) == 0,
        "FS descriptors valid");
  off += used;
  CHECK(validate_desc_set(dbuf + off, dlen - off, hs_cnt, 512, 0, &used) == 0,
        "HS descriptors valid");
  off += used;
  CHECK(validate_desc_set(dbuf + off, dlen - off, ss_cnt, 1024, 1, &used) == 0,
        "SS descriptors valid");
  off += used;
  CHECK(off == dlen, "no trailing garbage bytes in descriptors");

  uint8_t sbuf[128];
  size_t slen = ffs_gadget_build_strings(sbuf, sizeof(sbuf));
  CHECK(slen == 27, "FunctionFS strings exactly 27 bytes");
  CHECK(ps5disp_getle32(sbuf + 0) == FUNCTIONFS_STRINGS_MAGIC,
        "FFS strings magic");
  CHECK(ps5disp_getle32(sbuf + 4) == slen, "FFS strings length");
  CHECK(ps5disp_getle32(sbuf + 8) == 1 && ps5disp_getle32(sbuf + 12) == 1,
        "1 string, 1 lang");
  CHECK(ps5disp_getle16(sbuf + 16) == 0x0409u, "lang en-US (0x0409)");
  CHECK(strcmp((const char *)(sbuf + 18), "PS5 Disp") == 0,
        "interface string is PS5 Disp");

  if (failures) {
    fprintf(stderr, "%d descriptor test(s) failed\n", failures);
    return 1;
  }
  puts("FunctionFS V2 descriptor byte-level verification passed");
  return 0;
}
