#include "ps5disp_mux.h"

#include <stdlib.h>
#include <string.h>

void ps5disp_mux_batch_encode_hdr(uint8_t *out,
                                  const struct ps5disp_mux_batch_hdr *h) {
  ps5disp_putle32(out + 0, h->magic);
  ps5disp_putle16(out + 4, h->version);
  ps5disp_putle16(out + 6, h->flags);
  ps5disp_putle32(out + 8, h->body_len);
  ps5disp_putle32(out + 12, h->batch_seq);
}

void ps5disp_mux_batch_decode_hdr(const uint8_t *in,
                                  struct ps5disp_mux_batch_hdr *h) {
  h->magic = ps5disp_getle32(in + 0);
  h->version = ps5disp_getle16(in + 4);
  h->flags = ps5disp_getle16(in + 6);
  h->body_len = ps5disp_getle32(in + 8);
  h->batch_seq = ps5disp_getle32(in + 12);
}

void ps5disp_mux_rec_encode_hdr(uint8_t *out,
                                const struct ps5disp_mux_rec_hdr *r) {
  out[0] = r->op;
  out[1] = r->priority;
  ps5disp_putle16(out + 2, r->port);
  ps5disp_putle32(out + 4, r->flow_id);
  ps5disp_putle32(out + 8, r->payload_len);
  ps5disp_putle32(out + 12, r->aux);
}

void ps5disp_mux_rec_decode_hdr(const uint8_t *in,
                                struct ps5disp_mux_rec_hdr *r) {
  r->op = in[0];
  r->priority = in[1];
  r->port = ps5disp_getle16(in + 2);
  r->flow_id = ps5disp_getle32(in + 4);
  r->payload_len = ps5disp_getle32(in + 8);
  r->aux = ps5disp_getle32(in + 12);
}

void ps5disp_peer_stats_encode(uint8_t *out,
                               const struct ps5disp_peer_stats *s) {
  ps5disp_putle64(out + 0, s->tx_bytes);
  ps5disp_putle64(out + 8, s->rx_bytes);
  ps5disp_putle32(out + 16, s->usb_errors);
  ps5disp_putle32(out + 20, s->video_drops);
  ps5disp_putle32(out + 24, s->active_tcp);
  ps5disp_putle32(out + 28, s->active_udp);
  ps5disp_putle32(out + 32, s->usb_speed);
  ps5disp_putle32(out + 36, s->flags);
  ps5disp_putle64(out + 40, 0u);
}

void ps5disp_peer_stats_decode(const uint8_t *in,
                               struct ps5disp_peer_stats *s) {
  s->tx_bytes = ps5disp_getle64(in + 0);
  s->rx_bytes = ps5disp_getle64(in + 8);
  s->usb_errors = ps5disp_getle32(in + 16);
  s->video_drops = ps5disp_getle32(in + 20);
  s->active_tcp = ps5disp_getle32(in + 24);
  s->active_udp = ps5disp_getle32(in + 28);
  s->usb_speed = ps5disp_getle32(in + 32);
  s->flags = ps5disp_getle32(in + 36);
}

size_t ps5disp_mux_finalize_batch(uint8_t *buf, size_t cap, uint32_t body_len,
                                  uint32_t batch_seq, uint16_t flags,
                                  int *zlp_padded_out) {
  if (zlp_padded_out) *zlp_padded_out = 0;
  if (!buf || cap < PS5DISP_MUX_BATCH_HDR_SIZE) return 0;
  if (body_len > PS5DISP_MUX_MAX_BODY) return 0;
  size_t total = PS5DISP_MUX_BATCH_HDR_SIZE + (size_t)body_len;
  if (total > cap) return 0;

  if (total > 0 && total < PS5DISP_MUX_XFER_SIZE &&
      (total % PS5DISP_MUX_WMAXPACKET_HS) == 0u) {
    if (total + PS5DISP_MUX_REC_HDR_SIZE > cap) return 0;
    struct ps5disp_mux_rec_hdr nop;
    memset(&nop, 0, sizeof(nop));
    nop.op = MUX_OP_NOP;
    ps5disp_mux_rec_encode_hdr(buf + total, &nop);
    body_len += PS5DISP_MUX_REC_HDR_SIZE;
    total += PS5DISP_MUX_REC_HDR_SIZE;
    flags |= PS5DISP_MUX_BFLAG_ZLP_PAD;
    if (zlp_padded_out) *zlp_padded_out = 1;
  }

  struct ps5disp_mux_batch_hdr bh;
  bh.magic = PS5DISP_MUX_MAGIC;
  bh.version = PS5DISP_MUX_VERSION;
  bh.flags = flags;
  bh.body_len = body_len;
  bh.batch_seq = batch_seq;
  ps5disp_mux_batch_encode_hdr(buf, &bh);
  return total;
}

int ps5disp_mux_batch_parse(const uint8_t *buf, size_t len,
                            struct ps5disp_mux_batch_hdr *hdr_out,
                            ps5disp_mux_rec_cb cb, void *ctx) {
  if (!buf || len < PS5DISP_MUX_BATCH_HDR_SIZE) return PS5DISP_MUX_ERR_SHORT;
  struct ps5disp_mux_batch_hdr bh;
  ps5disp_mux_batch_decode_hdr(buf, &bh);
  if (hdr_out) *hdr_out = bh;
  if (bh.magic != PS5DISP_MUX_MAGIC) return PS5DISP_MUX_ERR_MAGIC;
  if (bh.version != PS5DISP_MUX_VERSION) return PS5DISP_MUX_ERR_VERSION;
  if (bh.body_len > PS5DISP_MUX_MAX_BODY) return PS5DISP_MUX_ERR_LENGTH;
  if (PS5DISP_MUX_BATCH_HDR_SIZE + (size_t)bh.body_len != len)
    return PS5DISP_MUX_ERR_LENGTH;

  /* Pre-validate all record boundaries before invoking callback. */
  size_t off = PS5DISP_MUX_BATCH_HDR_SIZE;
  while (off < len) {
    if (len - off < PS5DISP_MUX_REC_HDR_SIZE) return PS5DISP_MUX_ERR_RECORD;
    struct ps5disp_mux_rec_hdr rh;
    ps5disp_mux_rec_decode_hdr(buf + off, &rh);
    off += PS5DISP_MUX_REC_HDR_SIZE;
    if (rh.payload_len > PS5DISP_MUX_MAX_RECORD_PAYLOAD ||
        rh.payload_len > len - off)
      return PS5DISP_MUX_ERR_RECORD;
    off += rh.payload_len;
  }

  if (cb) {
    off = PS5DISP_MUX_BATCH_HDR_SIZE;
    while (off < len) {
      struct ps5disp_mux_rec_hdr rh;
      ps5disp_mux_rec_decode_hdr(buf + off, &rh);
      off += PS5DISP_MUX_REC_HDR_SIZE;
      const uint8_t *payload = buf + off;
      off += rh.payload_len;
      if (rh.op == MUX_OP_NOP) continue;
      int rc = cb(&rh, payload, ctx);
      if (rc != 0) return rc;
    }
  }
  return PS5DISP_MUX_OK;
}

static void lane_free_item(struct ps5disp_txq_item *it) {
  free(it->data);
  it->data = NULL;
  it->hdr.payload_len = 0;
}

static void lane_pop_drop(struct ps5disp_txq_lane *l) {
  if (!l->count) return;
  struct ps5disp_txq_item *it = &l->ring[l->head];
  l->bytes -= PS5DISP_MUX_REC_HDR_SIZE + (size_t)it->hdr.payload_len;
  lane_free_item(it);
  l->head = (l->head + 1u) % l->cap;
  l->count--;
}

int ps5disp_mux_txq_init(struct ps5disp_mux_txq *q) {
  static const uint32_t caps[MUX_LANE_COUNT] = {
      PS5DISP_TXQ_CAP_CTRL,
      PS5DISP_TXQ_CAP_RT,
      PS5DISP_TXQ_CAP_VIDEO,
      PS5DISP_TXQ_CAP_TCP,
  };
  memset(q, 0, sizeof(*q));
  for (int i = 0; i < MUX_LANE_COUNT; ++i) {
    q->lanes[i].ring = calloc(caps[i], sizeof(struct ps5disp_txq_item));
    if (!q->lanes[i].ring) {
      ps5disp_mux_txq_destroy(q);
      return -1;
    }
    q->lanes[i].cap = caps[i];
  }
  return 0;
}

void ps5disp_mux_txq_clear(struct ps5disp_mux_txq *q) {
  for (int i = 0; i < MUX_LANE_COUNT; ++i) {
    struct ps5disp_txq_lane *l = &q->lanes[i];
    if (!l->ring) continue;
    while (l->count) lane_pop_drop(l);
    l->head = 0;
    l->tail = 0;
    l->bytes = 0;
  }
}

void ps5disp_mux_txq_destroy(struct ps5disp_mux_txq *q) {
  ps5disp_mux_txq_clear(q);
  for (int i = 0; i < MUX_LANE_COUNT; ++i) {
    free(q->lanes[i].ring);
    q->lanes[i].ring = NULL;
    q->lanes[i].cap = 0;
  }
}

int ps5disp_mux_txq_empty(const struct ps5disp_mux_txq *q) {
  for (int i = 0; i < MUX_LANE_COUNT; ++i) {
    if (q->lanes[i].count > 0) return 0;
  }
  return 1;
}

int ps5disp_mux_txq_lane_space(const struct ps5disp_mux_txq *q, uint8_t lane) {
  if (lane >= MUX_LANE_COUNT) return 0;
  const struct ps5disp_txq_lane *l = &q->lanes[lane];
  if (l->count >= l->cap) return 0;
  return (int)(l->cap - l->count);
}

size_t ps5disp_mux_txq_total_bytes(const struct ps5disp_mux_txq *q) {
  size_t total = 0;
  for (int i = 0; i < MUX_LANE_COUNT; ++i) total += q->lanes[i].bytes;
  return total;
}

int ps5disp_mux_txq_push(struct ps5disp_mux_txq *q, uint8_t op, uint8_t lane,
                         uint16_t port, uint32_t flow_id, uint32_t aux,
                         const void *payload, uint32_t payload_len) {
  if (lane >= MUX_LANE_COUNT) return -1;
  if (payload_len > PS5DISP_MUX_MAX_RECORD_PAYLOAD) return -1;
  struct ps5disp_txq_lane *l = &q->lanes[lane];
  size_t rec_bytes = PS5DISP_MUX_REC_HDR_SIZE + (size_t)payload_len;

  if (lane == MUX_LANE_VIDEO) {
    while (l->count > 0 &&
           (l->count >= l->cap ||
            l->bytes + rec_bytes > PS5DISP_TXQ_VIDEO_MAX_BYTES)) {
      lane_pop_drop(l);
      q->video_drops_backpressure++;
    }
  } else if (l->count >= l->cap) {
    if (lane == MUX_LANE_CTRL) q->ctrl_drops++;
    else if (lane == MUX_LANE_RT) q->rt_drops++;
    else if (lane == MUX_LANE_TCP) q->tcp_drops++;
    return -1;
  }

  uint8_t *copy = NULL;
  if (payload_len > 0) {
    copy = malloc(payload_len);
    if (!copy) return -1;
    memcpy(copy, payload, payload_len);
  }

  struct ps5disp_txq_item *slot = &l->ring[l->tail];
  slot->hdr.op = op;
  slot->hdr.priority = lane;
  slot->hdr.port = port;
  slot->hdr.flow_id = flow_id;
  slot->hdr.payload_len = payload_len;
  slot->hdr.aux = aux;
  slot->data = copy;
  l->tail = (l->tail + 1u) % l->cap;
  l->count++;
  l->bytes += rec_bytes;
  return 0;
}

size_t ps5disp_mux_txq_pack_batch(struct ps5disp_mux_txq *q, uint8_t *out,
                                  size_t cap) {
  if (!out || cap < PS5DISP_MUX_XFER_SIZE) return 0;
  if (ps5disp_mux_txq_empty(q)) return 0;

  uint32_t body = 0;
  int packed = 0;
  while (packed < 4096) {
    int chosen = -1;
    for (int i = 0; i < MUX_LANE_COUNT; ++i) {
      struct ps5disp_txq_lane *l = &q->lanes[i];
      if (!l->count) continue;
      struct ps5disp_txq_item *it = &l->ring[l->head];
      size_t need = PS5DISP_MUX_REC_HDR_SIZE + (size_t)it->hdr.payload_len;
      if ((size_t)body + need <= PS5DISP_MUX_MAX_BODY) {
        chosen = i;
        break;
      }
    }
    if (chosen < 0) break;

    struct ps5disp_txq_lane *l = &q->lanes[chosen];
    struct ps5disp_txq_item *it = &l->ring[l->head];
    size_t off = PS5DISP_MUX_BATCH_HDR_SIZE + (size_t)body;
    ps5disp_mux_rec_encode_hdr(out + off, &it->hdr);
    if (it->hdr.payload_len > 0 && it->data) {
      memcpy(out + off + PS5DISP_MUX_REC_HDR_SIZE, it->data,
             it->hdr.payload_len);
    }
    body += PS5DISP_MUX_REC_HDR_SIZE + it->hdr.payload_len;
    lane_pop_drop(l);
    packed++;
  }

  if (!packed) return 0;

  int padded = 0;
  size_t wire_len = ps5disp_mux_finalize_batch(out, cap, body,
                                               q->next_batch_seq++, 0, &padded);
  if (wire_len > 0) {
    q->batches_packed++;
    if (padded) q->zlp_pads++;
  }
  return wire_len;
}

void ps5disp_lat_reset(struct ps5disp_lat_tracker *t) {
  memset(t, 0, sizeof(*t));
}

void ps5disp_lat_add(struct ps5disp_lat_tracker *t, uint32_t us) {
  t->samples[t->head] = us;
  t->head = (t->head + 1u) % PS5DISP_LAT_SAMPLES;
  if (t->count < PS5DISP_LAT_SAMPLES) t->count++;
  t->total_samples++;
  if (us > t->global_max_us) t->global_max_us = us;
}

static int cmp_u32(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a;
  uint32_t y = *(const uint32_t *)b;
  return (x > y) - (x < y);
}

void ps5disp_lat_summary(const struct ps5disp_lat_tracker *t,
                         struct ps5disp_lat_summary *out) {
  memset(out, 0, sizeof(*out));
  out->total_samples = t->total_samples;
  out->window_count = t->count;
  if (!t->count) return;

  uint32_t tmp[PS5DISP_LAT_SAMPLES];
  memcpy(tmp, t->samples, (size_t)t->count * sizeof(uint32_t));
  qsort(tmp, t->count, sizeof(uint32_t), cmp_u32);
  size_t n = t->count;
  out->p50_us = tmp[((n - 1u) * 50u) / 100u];
  out->p95_us = tmp[((n - 1u) * 95u) / 100u];
  out->p99_us = tmp[((n - 1u) * 99u) / 100u];
  out->max_us = t->global_max_us;
}
