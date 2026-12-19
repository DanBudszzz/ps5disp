#include "ps5disp_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond, msg)                                                        \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);          \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static void test_crc(void) {
  const char *v = "123456789";
  uint32_t crc = ps5disp_crc32(v, 9);
  CHECK(crc == 0xCBF43926u, "crc32 standard check vector");
}

static void test_frame_roundtrip(void) {
  uint8_t buf[PS5DISP_XFER_SIZE];
  for (size_t i = PS5DISP_HDR_SIZE; i < sizeof(buf); ++i)
    buf[i] = (uint8_t)(i * 37u + 11u);
  uint32_t crc = ps5disp_crc32(buf + PS5DISP_HDR_SIZE, PS5DISP_MAX_PAYLOAD);
  struct ps5disp_hdr h = {
      .magic = PS5DISP_MAGIC,
      .version = PS5DISP_VERSION,
      .flags = PS5DISP_FLAG_NONE,
      .seq = 0x1122334455667788ull,
      .payload_len = PS5DISP_MAX_PAYLOAD,
      .crc32 = crc,
      .timestamp_ns = 0x9988776655443322ull,
  };
  ps5disp_hdr_encode(buf, &h);

  struct ps5disp_hdr out;
  CHECK(ps5disp_frame_check(buf, sizeof(buf), &out) == PS5DISP_PARSE_OK,
        "valid frame accepted");
  CHECK(out.seq == h.seq && out.crc32 == h.crc32 &&
            out.timestamp_ns == h.timestamp_ns &&
            out.payload_len == h.payload_len,
        "header fields survive encode/decode");

  buf[0] ^= 0xff;
  CHECK(ps5disp_frame_check(buf, sizeof(buf), NULL) == PS5DISP_PARSE_MAGIC,
        "bad magic rejected");
  buf[0] ^= 0xff;

  uint8_t saved = buf[PS5DISP_HDR_SIZE];
  buf[PS5DISP_HDR_SIZE] ^= 0x01;
  CHECK(ps5disp_frame_check(buf, sizeof(buf), NULL) == PS5DISP_PARSE_CRC,
        "bad payload crc rejected");
  buf[PS5DISP_HDR_SIZE] = saved;

  CHECK(ps5disp_frame_check(buf, PS5DISP_HDR_SIZE - 1, NULL) ==
            PS5DISP_PARSE_SHORT,
        "short frame rejected");
  CHECK(ps5disp_frame_check(buf, PS5DISP_HDR_SIZE + 4, NULL) ==
            PS5DISP_PARSE_LENGTH,
        "length mismatch rejected");

  buf[4] = 0x02;
  CHECK(ps5disp_frame_check(buf, sizeof(buf), NULL) ==
            PS5DISP_PARSE_VERSION,
        "bad version rejected");
}

static void test_sequence(void) {
  struct ps5disp_seq_stats s;
  ps5disp_seq_reset(&s);
  ps5disp_seq_update(&s, 0);
  ps5disp_seq_update(&s, 1);
  ps5disp_seq_update(&s, 2);
  CHECK(s.dropped == 0 && s.received == 3 && s.expected == 3,
        "ordered sequence has no drops");

  ps5disp_seq_update(&s, 4); /* missing 3 */
  CHECK(s.dropped == 1 && s.received == 4 && s.expected == 5,
        "gap counted as dropped");

  ps5disp_seq_update(&s, 2);
  CHECK(s.duplicate_or_reordered == 1, "old sequence counted as duplicate");

  ps5disp_seq_update(&s, 5);
  CHECK(s.received == 5 && s.expected == 6 && s.dropped == 1,
        "stream resumes after gap");
}

int main(void) {
  test_crc();
  test_frame_roundtrip();
  test_sequence();
  if (failures) {
    fprintf(stderr, "%d test(s) failed\n", failures);
    return 1;
  }
  puts("all ps5disp protocol tests passed");
  return 0;
}
