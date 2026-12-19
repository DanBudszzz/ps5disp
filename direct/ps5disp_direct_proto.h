#ifndef PS5DISP_DIRECT_PROTO_H
#define PS5DISP_DIRECT_PROTO_H

/*
 * Direct Path B wire protocol ("PS5V") for zero-Sunshine, zero-ENet/UDP
 * PS5 Avcap2 -> USB-C FunctionFS -> Android AMediaCodec + AAudio display.
 *
 * Every USB bulk transfer (<= 65536 B) contains one or more packed 28-byte
 * little-endian records:
 *   [0..3]   magic       = 0x50533556 ("PS5V")
 *   [4]      version     = 1
 *   [5]      op          = DIRECT_OP_*
 *   [6..7]   flags       = op-specific bitmask
 *   [8..11]  seq         = frame / audio sequence number
 *   [12..15] aux         = op-specific u32 (total AU len, W<<16|H, SR<<16|ch, tag)
 *   [16..23] pts_us      = sender monotonic microseconds (or fps/rate on CONFIG)
 *   [24..27] payload_len = bytes following header (<= 65508)
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS5DISP_DIRECT_MAGIC 0x50533556u /* "PS5V" */
#define PS5DISP_DIRECT_VERSION 1u
#define PS5DISP_DIRECT_HDR_SIZE 28u
#define PS5DISP_DIRECT_XFER_SIZE 65536u
#define PS5DISP_DIRECT_MAX_PAYLOAD (PS5DISP_DIRECT_XFER_SIZE - PS5DISP_DIRECT_HDR_SIZE)
#define PS5DISP_DIRECT_TCP_PORT 47950u

enum {
  DIRECT_OP_NOP = 0,
  DIRECT_OP_HELLO = 1,
  DIRECT_OP_CONFIG = 2,
  DIRECT_OP_VIDEO_AU = 3,
  DIRECT_OP_AUDIO_PCM = 4,
  DIRECT_OP_PING = 5,
  DIRECT_OP_PONG = 6,
  DIRECT_OP_KEYFRAME_REQ = 7,
};

/* DIRECT_OP_CONFIG flags */
#define DIRECT_CFG_HEVC 0x0001u
#define DIRECT_CFG_HDR  0x0002u

/* DIRECT_OP_VIDEO_AU flags */
#define DIRECT_VFLAG_KEYFRAME    0x0001u
#define DIRECT_VFLAG_FIRST_CHUNK 0x0002u
#define DIRECT_VFLAG_LAST_CHUNK  0x0004u

struct ps5disp_direct_hdr {
  uint32_t magic;
  uint8_t version;
  uint8_t op;
  uint16_t flags;
  uint32_t seq;
  uint32_t aux;
  uint64_t pts_us;
  uint32_t payload_len;
};

static inline void ps5disp_dir_wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void ps5disp_dir_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void ps5disp_dir_wr64(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i) p[i] = (uint8_t)((v >> (i * 8)) & 0xffu);
}

static inline uint16_t ps5disp_dir_rd16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t ps5disp_dir_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint64_t ps5disp_dir_rd64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= ((uint64_t)p[i] << (i * 8));
  return v;
}

static inline void ps5disp_direct_encode_hdr(uint8_t out[PS5DISP_DIRECT_HDR_SIZE],
                                             const struct ps5disp_direct_hdr *h) {
  ps5disp_dir_wr32(out + 0, PS5DISP_DIRECT_MAGIC);
  out[4] = PS5DISP_DIRECT_VERSION;
  out[5] = h->op;
  ps5disp_dir_wr16(out + 6, h->flags);
  ps5disp_dir_wr32(out + 8, h->seq);
  ps5disp_dir_wr32(out + 12, h->aux);
  ps5disp_dir_wr64(out + 16, h->pts_us);
  ps5disp_dir_wr32(out + 24, h->payload_len);
}

static inline int ps5disp_direct_decode_hdr(const uint8_t in[PS5DISP_DIRECT_HDR_SIZE],
                                            struct ps5disp_direct_hdr *h) {
  h->magic = ps5disp_dir_rd32(in + 0);
  h->version = in[4];
  h->op = in[5];
  h->flags = ps5disp_dir_rd16(in + 6);
  h->seq = ps5disp_dir_rd32(in + 8);
  h->aux = ps5disp_dir_rd32(in + 12);
  h->pts_us = ps5disp_dir_rd64(in + 16);
  h->payload_len = ps5disp_dir_rd32(in + 24);
  if (h->magic != PS5DISP_DIRECT_MAGIC) return -1;
  if (h->version != PS5DISP_DIRECT_VERSION) return -2;
  if (h->payload_len > PS5DISP_DIRECT_MAX_PAYLOAD) return -3;
  return 0;
}

/*
 * Pack a single record into buf[off..cap). Returns new offset, or 0 if it
 * doesn't fit.
 */
static inline size_t ps5disp_direct_append(uint8_t *buf, size_t off, size_t cap,
                                           uint8_t op, uint16_t flags,
                                           uint32_t seq, uint32_t aux,
                                           uint64_t pts_us,
                                           const void *payload,
                                           uint32_t payload_len) {
  size_t need = PS5DISP_DIRECT_HDR_SIZE + (size_t)payload_len;
  if (payload_len > PS5DISP_DIRECT_MAX_PAYLOAD || off + need > cap) return 0;
  struct ps5disp_direct_hdr h;
  memset(&h, 0, sizeof(h));
  h.op = op;
  h.flags = flags;
  h.seq = seq;
  h.aux = aux;
  h.pts_us = pts_us;
  h.payload_len = payload_len;
  ps5disp_direct_encode_hdr(buf + off, &h);
  if (payload_len > 0 && payload) {
    memcpy(buf + off + PS5DISP_DIRECT_HDR_SIZE, payload, payload_len);
  }
  return off + need;
}

/*
 * ZLP-avoidance for USB 2.0 High-Speed (wMaxPacketSize=512): if a bulk
 * transfer length is an exact multiple of 512 and strictly below 65536,
 * append a 28-byte DIRECT_OP_NOP record so the transfer ends with a short
 * packet (28 % 512 != 0).
 */
static inline size_t ps5disp_direct_zlp_pad(uint8_t *buf, size_t len, size_t cap) {
  if (len > 0 && len < PS5DISP_DIRECT_XFER_SIZE && (len % 512u) == 0) {
    if (len + PS5DISP_DIRECT_HDR_SIZE <= cap) {
      size_t nl = ps5disp_direct_append(buf, len, cap, DIRECT_OP_NOP, 0, 0, 0,
                                        0, NULL, 0);
      if (nl > 0) return nl;
    }
  }
  return len;
}

#ifdef __cplusplus
}
#endif

#endif /* PS5DISP_DIRECT_PROTO_H */
