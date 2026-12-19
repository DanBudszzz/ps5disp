#ifndef PS5DISP_PROTO_H
#define PS5DISP_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define PS5DISP_MAGIC 0x50533544u /* "PS5D" */
#define PS5DISP_VERSION 1u
#define PS5DISP_HDR_SIZE 32u
#define PS5DISP_XFER_SIZE 65536u
#define PS5DISP_MAX_PAYLOAD (PS5DISP_XFER_SIZE - PS5DISP_HDR_SIZE)

#define PS5DISP_FLAG_NONE 0u

/*
 * Every bulk transfer carries exactly one frame.  The frame is a 32-byte
 * header followed by payload_len bytes of payload.  The header is laid out
 * explicitly in little-endian byte order by the helpers below so that the
 * PS5 (x86-64) and tablet (aarch64) do not depend on struct padding.
 */
struct ps5disp_hdr {
  uint32_t magic;
  uint16_t version;
  uint16_t flags;
  uint64_t seq;
  uint32_t payload_len;
  uint32_t crc32;
  uint64_t timestamp_ns;
};

_Static_assert(sizeof(struct ps5disp_hdr) == PS5DISP_HDR_SIZE,
               "ps5disp header must be 32 bytes");

enum ps5disp_parse_result {
  PS5DISP_PARSE_OK = 0,
  PS5DISP_PARSE_SHORT = -1,
  PS5DISP_PARSE_MAGIC = -2,
  PS5DISP_PARSE_VERSION = -3,
  PS5DISP_PARSE_LENGTH = -4,
  PS5DISP_PARSE_CRC = -5,
};

static inline uint32_t ps5disp_getle32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint64_t ps5disp_getle64(const uint8_t *p) {
  return (uint64_t)ps5disp_getle32(p) |
         ((uint64_t)ps5disp_getle32(p + 4) << 32);
}

static inline void ps5disp_putle16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)(v >> 8);
}

static inline void ps5disp_putle32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)(v >> 24);
}

static inline void ps5disp_putle64(uint8_t *p, uint64_t v) {
  ps5disp_putle32(p, (uint32_t)(v & 0xffffffffu));
  ps5disp_putle32(p + 4, (uint32_t)(v >> 32));
}

/* Standard CRC-32 (IEEE 802.3, reflected, polynomial 0xEDB88320). */
static const uint32_t ps5disp_crc_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

static inline uint32_t ps5disp_crc32(const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  uint32_t crc = 0xffffffffu;
  for (size_t i = 0; i < len; ++i) {
    crc ^= p[i];
    crc = (crc >> 4) ^ ps5disp_crc_nibble[crc & 0x0fu];
    crc = (crc >> 4) ^ ps5disp_crc_nibble[crc & 0x0fu];
  }
  return ~crc;
}

static inline void ps5disp_hdr_encode(uint8_t *out,
                                      const struct ps5disp_hdr *h) {
  ps5disp_putle32(out + 0, h->magic);
  ps5disp_putle16(out + 4, h->version);
  ps5disp_putle16(out + 6, h->flags);
  ps5disp_putle64(out + 8, h->seq);
  ps5disp_putle32(out + 16, h->payload_len);
  ps5disp_putle32(out + 20, h->crc32);
  ps5disp_putle64(out + 24, h->timestamp_ns);
}

static inline void ps5disp_hdr_decode(const uint8_t *in,
                                      struct ps5disp_hdr *h) {
  h->magic = ps5disp_getle32(in + 0);
  h->version = (uint16_t)((uint16_t)in[4] | ((uint16_t)in[5] << 8));
  h->flags = (uint16_t)((uint16_t)in[6] | ((uint16_t)in[7] << 8));
  h->seq = ps5disp_getle64(in + 8);
  h->payload_len = ps5disp_getle32(in + 16);
  h->crc32 = ps5disp_getle32(in + 20);
  h->timestamp_ns = ps5disp_getle64(in + 24);
}

/* Parse and integrity-check a complete frame (header + payload). */
static inline enum ps5disp_parse_result
ps5disp_frame_check(const uint8_t *frame, size_t len,
                    struct ps5disp_hdr *out) {
  if (len < PS5DISP_HDR_SIZE) return PS5DISP_PARSE_SHORT;
  struct ps5disp_hdr h;
  ps5disp_hdr_decode(frame, &h);
  if (out) *out = h;
  if (h.magic != PS5DISP_MAGIC) return PS5DISP_PARSE_MAGIC;
  if (h.version != PS5DISP_VERSION) return PS5DISP_PARSE_VERSION;
  if (h.payload_len > PS5DISP_MAX_PAYLOAD) return PS5DISP_PARSE_LENGTH;
  if ((size_t)h.payload_len + PS5DISP_HDR_SIZE != len)
    return PS5DISP_PARSE_LENGTH;
  if (ps5disp_crc32(frame + PS5DISP_HDR_SIZE, h.payload_len) != h.crc32)
    return PS5DISP_PARSE_CRC;
  return PS5DISP_PARSE_OK;
}

struct ps5disp_seq_stats {
  int started;
  uint64_t expected;
  uint64_t received;
  uint64_t dropped;
  uint64_t duplicate_or_reordered;
};

static inline void ps5disp_seq_reset(struct ps5disp_seq_stats *s) {
  s->started = 0;
  s->expected = 0;
  s->received = 0;
  s->dropped = 0;
  s->duplicate_or_reordered = 0;
}

static inline void ps5disp_seq_update(struct ps5disp_seq_stats *s,
                                      uint64_t seq) {
  if (!s->started) {
    s->started = 1;
    s->expected = seq;
  }
  if (seq == s->expected) {
    s->received++;
    s->expected++;
  } else if (seq > s->expected) {
    s->dropped += seq - s->expected;
    s->received++;
    s->expected = seq + 1;
  } else {
    s->duplicate_or_reordered++;
  }
}

#endif /* PS5DISP_PROTO_H */
