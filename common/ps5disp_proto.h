#ifndef PS5DISP_PROTO_H
#define PS5DISP_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS5DISP_MAGIC 0x50533544u /* "PS5D" */
#define PS5DISP_VERSION 1u
#define PS5DISP_HDR_SIZE 32u
#define PS5DISP_XFER_SIZE 65536u
#define PS5DISP_MAX_PAYLOAD (PS5DISP_XFER_SIZE - PS5DISP_HDR_SIZE)

#define PS5DISP_FLAG_NONE 0u
#define PS5DISP_FLAG_ECHO_REQ 1u   /* PS5 -> tablet RTT probe */
#define PS5DISP_FLAG_ECHO_REP 2u   /* tablet -> PS5 RTT echo reply */
#define PS5DISP_FLAG_END_STREAM 4u /* graceful end-of-soak marker */

#define PS5DISP_RTT_PROBE_PAYLOAD 1024u /* 1056B on wire (not % 512) */

/*
 * Every bulk transfer carries exactly one frame: a 32-byte little-endian
 * header followed by payload_len bytes of payload. Explicit byte shifts avoid
 * struct-padding or alignment assumptions between PS5 (x86-64) and tablet
 * (aarch64).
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

static inline uint16_t ps5disp_getle16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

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

/* IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320). */
uint32_t ps5disp_crc32(const void *data, size_t len);
uint32_t ps5disp_crc32_nibble(const void *data, size_t len);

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
  h->version = ps5disp_getle16(in + 4);
  h->flags = ps5disp_getle16(in + 6);
  h->seq = ps5disp_getle64(in + 8);
  h->payload_len = ps5disp_getle32(in + 16);
  h->crc32 = ps5disp_getle32(in + 20);
  h->timestamp_ns = ps5disp_getle64(in + 24);
}

/* Encode a full frame (header + optional payload) into out; returns bytes written or 0 on overflow. */
static inline size_t ps5disp_frame_encode(uint8_t *out, size_t cap,
                                          uint16_t flags, uint64_t seq,
                                          uint64_t timestamp_ns,
                                          const void *payload,
                                          uint32_t payload_len) {
  if (payload_len > PS5DISP_MAX_PAYLOAD) return 0;
  size_t total = PS5DISP_HDR_SIZE + (size_t)payload_len;
  if (cap < total) return 0;
  if (payload_len > 0 && payload) {
    if (out + PS5DISP_HDR_SIZE != (const uint8_t *)payload)
      memmove(out + PS5DISP_HDR_SIZE, payload, payload_len);
  }
  struct ps5disp_hdr h;
  h.magic = PS5DISP_MAGIC;
  h.version = PS5DISP_VERSION;
  h.flags = flags;
  h.seq = seq;
  h.payload_len = payload_len;
  h.crc32 = payload_len ? ps5disp_crc32(out + PS5DISP_HDR_SIZE, payload_len)
                        : 0u;
  h.timestamp_ns = timestamp_ns;
  ps5disp_hdr_encode(out, &h);
  return total;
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
  uint32_t expected_crc =
      h.payload_len ? ps5disp_crc32(frame + PS5DISP_HDR_SIZE, h.payload_len)
                    : 0u;
  if (expected_crc != h.crc32) return PS5DISP_PARSE_CRC;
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

#ifdef __cplusplus
}
#endif

#endif /* PS5DISP_PROTO_H */
