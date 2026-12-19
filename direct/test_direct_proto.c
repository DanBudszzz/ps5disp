#include "ps5disp_direct_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__);                  \
      return 1;                                                                \
    }                                                                          \
  } while (0)

int main(void) {
  uint8_t buf[PS5DISP_DIRECT_XFER_SIZE];

  /* 1. Header roundtrip */
  const uint8_t payload[] = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01};
  size_t off = ps5disp_direct_append(
      buf, 0, sizeof(buf), DIRECT_OP_VIDEO_AU,
      DIRECT_VFLAG_KEYFRAME | DIRECT_VFLAG_FIRST_CHUNK | DIRECT_VFLAG_LAST_CHUNK,
      42u, 123456u, 9876543210123ull, payload, (uint32_t)sizeof(payload));
  CHECK(off == PS5DISP_DIRECT_HDR_SIZE + sizeof(payload), "append len");

  struct ps5disp_direct_hdr h;
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == 0, "decode ok");
  CHECK(h.magic == PS5DISP_DIRECT_MAGIC, "magic");
  CHECK(h.version == PS5DISP_DIRECT_VERSION, "version");
  CHECK(h.op == DIRECT_OP_VIDEO_AU, "op");
  CHECK(h.flags == (DIRECT_VFLAG_KEYFRAME | DIRECT_VFLAG_FIRST_CHUNK |
                    DIRECT_VFLAG_LAST_CHUNK),
        "flags");
  CHECK(h.seq == 42u, "seq");
  CHECK(h.aux == 123456u, "aux");
  CHECK(h.pts_us == 9876543210123ull, "pts_us");
  CHECK(h.payload_len == sizeof(payload), "payload_len");
  CHECK(memcmp(buf + PS5DISP_DIRECT_HDR_SIZE, payload, sizeof(payload)) == 0,
        "payload bytes");

  /* 2. Bad magic / version / oversize rejected */
  buf[0] ^= 0xff;
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == -1, "bad magic");
  buf[0] ^= 0xff;
  buf[4] = 99;
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == -2, "bad version");
  buf[4] = PS5DISP_DIRECT_VERSION;
  ps5disp_dir_wr32(buf + 24, PS5DISP_DIRECT_MAX_PAYLOAD + 1u);
  CHECK(ps5disp_direct_decode_hdr(buf, &h) == -3, "oversize payload");

  /* 3. ZLP sweep across all 512-byte boundaries 0..65536 */
  for (size_t n = 0; n <= PS5DISP_DIRECT_XFER_SIZE; ++n) {
    memset(buf, 0xaa, sizeof(buf));
    size_t out = ps5disp_direct_zlp_pad(buf, n, sizeof(buf));
    CHECK(out <= PS5DISP_DIRECT_XFER_SIZE, "zlp bound");
    if (n > 0 && n < PS5DISP_DIRECT_XFER_SIZE && (n % 512u) == 0) {
      CHECK(out == n + PS5DISP_DIRECT_HDR_SIZE, "zlp padded");
      CHECK((out % 512u) != 0, "zlp no longer 512-multiple");
      CHECK(ps5disp_direct_decode_hdr(buf + n, &h) == 0, "zlp nop valid");
      CHECK(h.op == DIRECT_OP_NOP && h.payload_len == 0, "zlp nop fields");
    } else {
      CHECK(out == n, "zlp untouched");
    }
  }

  printf("all ps5disp_direct_proto tests passed (incl. full 0..65536 ZLP sweep)\n");
  return 0;
}
