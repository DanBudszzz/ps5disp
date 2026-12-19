/*
 * ps5_direct_disp.elf — Path B zero-Sunshine direct PS5 Avcap2 -> USB-C sender.
 *
 * Streams raw Annex-B HEVC/H.264 access units and 48 kHz stereo signed-16 LE
 * PCM straight from ProsperoSunshine's GPL-3.0 capture.c into raw FreeBSD ugen
 * async Bulk OUT transfers (FF:55:01, "PS5V" wire framing), completely bypassing
 * Sunshine, ENet, FEC, RTSP, and UDP/TCP multiplexing.
 */

#include "ps5disp_direct_proto.h"
#include "ps5_usb.h"
#include "capture.h"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ps5-direct: " fmt "\n", ##__VA_ARGS__)
#define PS5_DIRECT_PIDFILE "/data/ps5disp_direct.pid"

#define OUT_SLOTS 4
#define IN_SLOTS 2
#define USB_TIMEOUT_MS 2000u
#define MAX_AU_BYTES (2u * 1024u * 1024u)
#define MAX_CSD_BYTES 4096u
#define AUDIO_BUF_BYTES 8192u

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void pidfile_takeover(void) {
  pid_t me = getpid();
  FILE *rf = fopen(PS5_DIRECT_PIDFILE, "r");
  if (rf) {
    long old_l = 0;
    if (fscanf(rf, "%ld", &old_l) == 1 && old_l > 1 && (pid_t)old_l != me) {
      pid_t old_pid = (pid_t)old_l;
      if (kill(old_pid, 0) == 0) {
        LOG("replacing previous ps5_direct_disp pid=%ld", old_l);
        kill(old_pid, SIGTERM);
        int alive = 1;
        for (int i = 0; i < 30; ++i) {
          usleep(50 * 1000);
          if (kill(old_pid, 0) != 0) {
            alive = 0;
            break;
          }
        }
        if (alive) {
          kill(old_pid, SIGKILL);
          usleep(100 * 1000);
        }
      }
    }
    fclose(rf);
  }
  FILE *wf = fopen(PS5_DIRECT_PIDFILE, "w");
  if (wf) {
    fprintf(wf, "%ld\n", (long)me);
    fclose(wf);
  }
}

static void pidfile_release(void) {
  pid_t me = getpid();
  FILE *rf = fopen(PS5_DIRECT_PIDFILE, "r");
  if (!rf) return;
  long cur = 0;
  int ours = (fscanf(rf, "%ld", &cur) == 1 && (pid_t)cur == me);
  fclose(rf);
  if (ours) unlink(PS5_DIRECT_PIDFILE);
}

static double measure_tsc_ticks_per_ms(void) {
  /* Approximate using monotonic clock if needed; capture.c accepts 0 to skip phase fit. */
  return 0.0;
}

/* Scan Annex-B buffer for IDR / parameter set NAL types. */
static void scan_annexb_flags(const uint8_t *buf, size_t len, int is_hevc,
                              int *has_idr, int *has_sps) {
  *has_idr = 0;
  *has_sps = 0;
  size_t i = 0;
  while (i + 4 < len) {
    if (buf[i] == 0 && buf[i + 1] == 0) {
      size_t start = 0;
      if (buf[i + 2] == 1) {
        start = i + 3;
      } else if (i + 4 < len && buf[i + 2] == 0 && buf[i + 3] == 1) {
        start = i + 4;
      }
      if (start > 0 && start < len) {
        uint8_t b = buf[start];
        if (is_hevc) {
          uint8_t nt = (uint8_t)((b >> 1) & 0x3fu);
          if (nt == 19 || nt == 20 || nt == 21) *has_idr = 1;
          if (nt == 32 || nt == 33 || nt == 34) *has_sps = 1;
        } else {
          uint8_t nt = (uint8_t)(b & 0x1fu);
          if (nt == 5) *has_idr = 1;
          if (nt == 7 || nt == 8) *has_sps = 1;
        }
        i = start + 1;
        continue;
      }
    }
    i++;
  }
}

static int find_free_out(const struct ps5_usb_session *s) {
  for (int i = 0; i < s->n_out; ++i) {
    if (s->slots[i].opened && !s->slots[i].in_flight) return i;
  }
  return -1;
}

/* Wait for at least one Bulk OUT slot to complete (handling IN replies along the way). */
struct direct_ctx {
  struct ps5_usb_session *sess;
  ps_capture *cap;
  int is_hevc;
  int is_hdr;
  uint32_t width;
  uint32_t height;
  uint32_t fps;
  uint32_t session_epoch;
  uint8_t csd[MAX_CSD_BYTES];
  size_t csd_len;
  int need_config;
  int need_keyframe;
  uint64_t usb_errors;
  uint64_t tx_bytes;
  uint64_t pong_sent;
  int detached;
};

static int send_pkt_blocking(struct direct_ctx *c, uint8_t op, uint16_t flags,
                             uint32_t seq, uint32_t aux, uint64_t pts_us,
                             const void *payload, uint32_t payload_len,
                             int allow_wait);

static void handle_in_bytes(struct direct_ctx *c, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off + PS5DISP_DIRECT_HDR_SIZE <= len) {
    struct ps5disp_direct_hdr h;
    if (ps5disp_direct_decode_hdr(buf + off, &h) != 0) break;
    size_t rec_len = PS5DISP_DIRECT_HDR_SIZE + (size_t)h.payload_len;
    if (off + rec_len > len) break;
    if (h.op == DIRECT_OP_HELLO || h.op == DIRECT_OP_KEYFRAME_REQ) {
      c->need_config = 1;
      c->need_keyframe = 1;
    } else if (h.op == DIRECT_OP_PING) {
      send_pkt_blocking(c, DIRECT_OP_PONG, 0, h.seq, h.aux, h.pts_us, NULL, 0, 0);
      c->pong_sent++;
    }
    off += rec_len;
  }
}

static int drain_completions(struct direct_ctx *c) {
  int did = 0;
  for (;;) {
    int is_in = 0, idx = 0, st = 0;
    uint32_t actual = 0;
    const uint8_t *rx = NULL;
    int rc = ps5_usb_complete(c->sess, &is_in, &idx, &actual, &st, &rx);
    if (rc == 0) break;
    if (rc < 0) {
      c->usb_errors++;
      c->detached = 1;
      return -1;
    }
    did++;
    if (st != USB_ERR_NORMAL_COMPLETION) {
      if (st == USB_ERR_TIMEOUT && is_in) {
        if (ps5_usb_submit_in(c->sess, idx, PS5DISP_DIRECT_XFER_SIZE, 0) != 0) {
          c->detached = 1;
          return -1;
        }
        continue;
      }
      if (st == USB_ERR_STALLED) {
        ps5_usb_clear_stall(c->sess, is_in ? (c->sess->n_out + idx) : idx);
      }
      c->usb_errors++;
      c->detached = 1;
      LOG("USB %s[%d] status=%s", is_in ? "IN" : "OUT", idx, ps5_usb_err_str(st));
      return -1;
    }
    if (is_in) {
      if (actual > 0 && rx) handle_in_bytes(c, rx, actual);
      if (ps5_usb_submit_in(c->sess, idx, PS5DISP_DIRECT_XFER_SIZE, 0) != 0) {
        c->usb_errors++;
        c->detached = 1;
        return -1;
      }
    }
  }
  return did;
}

static int wait_free_out(struct direct_ctx *c) {
  uint64_t t0 = mono_ns();
  while (!g_stop && !c->detached) {
    int slot = find_free_out(c->sess);
    if (slot >= 0) return slot;
    if (drain_completions(c) < 0) return -1;
    if (mono_ns() - t0 > 2000000000ull) {
      c->detached = 1;
      return -1;
    }
    usleep(50);
  }
  return -1;
}

static int send_pkt_blocking(struct direct_ctx *c, uint8_t op, uint16_t flags,
                             uint32_t seq, uint32_t aux, uint64_t pts_us,
                             const void *payload, uint32_t payload_len,
                             int allow_wait) {
  if (c->detached) return -1;
  int slot = find_free_out(c->sess);
  if (slot < 0) {
    if (!allow_wait) return -1;
    slot = wait_free_out(c);
    if (slot < 0) return -1;
  }
  uint8_t *dst = c->sess->slots[slot].buf;
  size_t len = ps5disp_direct_append(dst, 0, PS5DISP_DIRECT_XFER_SIZE, op, flags,
                                     seq, aux, pts_us, payload, payload_len);
  if (!len) return -1;
  len = ps5disp_direct_zlp_pad(dst, len, PS5DISP_DIRECT_XFER_SIZE);
  if (ps5_usb_submit_out(c->sess, slot, NULL, (uint32_t)len,
                         (uint16_t)USB_TIMEOUT_MS) != 0) {
    c->usb_errors++;
    c->detached = 1;
    return -1;
  }
  c->tx_bytes += len;
  return 0;
}

static int send_video_au(struct direct_ctx *c, const uint8_t *au, size_t au_len,
                         uint32_t seq, uint64_t pts_us, int is_key) {
  size_t pos = 0;
  int first = 1;
  while (pos < au_len && !g_stop && !c->detached) {
    size_t chunk = au_len - pos;
    if (chunk > PS5DISP_DIRECT_MAX_PAYLOAD) chunk = PS5DISP_DIRECT_MAX_PAYLOAD;
    int last = (pos + chunk == au_len);
    uint16_t flags = 0;
    if (is_key) flags |= DIRECT_VFLAG_KEYFRAME;
    if (first) flags |= DIRECT_VFLAG_FIRST_CHUNK;
    if (last) flags |= DIRECT_VFLAG_LAST_CHUNK;
    if (send_pkt_blocking(c, DIRECT_OP_VIDEO_AU, flags, seq, (uint32_t)au_len,
                          pts_us, au + pos, (uint32_t)chunk, 1) != 0) {
      return -1;
    }
    pos += chunk;
    first = 0;
  }
  return 0;
}

static uint32_t res_to_w(uint32_t r) {
  switch (r) {
    case 1: return 640;
    case 2: return 960;
    case 3: return 1280;
    case 4: return 1920;
    case 5: return 2560;
    case 6: return 3840;
    default: return 1920;
  }
}

static uint32_t res_to_h(uint32_t r) {
  switch (r) {
    case 1: return 360;
    case 2: return 540;
    case 3: return 720;
    case 4: return 1080;
    case 5: return 1440;
    case 6: return 2160;
    default: return 1080;
  }
}

static ps_capture *open_avcap(int want_hevc, int want_1440p, uint32_t avg_bps,
                              uint32_t peak_bps, int *out_is_hevc,
                              uint32_t *out_res) {
  int switches[5] = {1, 1, 1, 1, 0}; /* HEVC, HDR, LARGE, BITRATE, SMALL */
  ps_capture_set_experimental(switches, "/data/ps5disp_direct_exp");
  ps_capture_set_start_phase(1);
  ps_capture_set_ticks_per_ms(measure_tsc_ticks_per_ms());

  uint32_t res = want_1440p ? 5u : 4u;
  ps_capture_set_video_mode(res, 1u /*60fps*/);
  ps_capture_set_codec(want_hevc ? 1u : 0u);
  ps_capture_set_ten_bit(0u);
  ps_capture_set_opening_bitrate(avg_bps, peak_bps);

  ps_capture *cap = NULL;
  if (ps_capture_open_or_fall_back(&cap) == 0 && cap) {
    *out_is_hevc = want_hevc ? 1 : 0;
    *out_res = ps_capture_video_resolution();
    return cap;
  }
  if (want_hevc) {
    LOG("HEVC open failed, falling back to H.264 1080p60");
    ps_capture_set_video_mode(4u, 1u);
    ps_capture_set_codec(0u);
    ps_capture_set_ten_bit(0u);
    ps_capture_set_opening_bitrate(avg_bps > 50000000u ? 50000000u : avg_bps,
                                   peak_bps > 75000000u ? 75000000u : peak_bps);
    if (ps_capture_open_or_fall_back(&cap) == 0 && cap) {
      *out_is_hevc = 0;
      *out_res = ps_capture_video_resolution();
      return cap;
    }
  }
  return NULL;
}

int main(int argc, char **argv) {
  int want_hevc = 1;
  int want_1440p = 0;
  uint32_t bitrate_mbps = 80;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--h264")) want_hevc = 0;
    else if (!strcmp(argv[i], "--hevc")) want_hevc = 1;
    else if (!strcmp(argv[i], "--1440p")) want_1440p = 1;
    else if (!strcmp(argv[i], "--mbps") && i + 1 < argc) {
      long v = strtol(argv[++i], NULL, 10);
      if (v >= 10 && v <= 150) bitrate_mbps = (uint32_t)v;
    }
  }

  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  pidfile_takeover();

  uint8_t *raw_buf = malloc(MAX_AU_BYTES);
  uint8_t *au_buf = malloc(MAX_AU_BYTES + MAX_CSD_BYTES);
  uint8_t *audio_buf = malloc(AUDIO_BUF_BYTES);
  if (!raw_buf || !au_buf || !audio_buf) {
    LOG("OOM");
    free(raw_buf);
    free(au_buf);
    free(audio_buf);
    pidfile_release();
    return 1;
  }

  uint32_t session_epoch = 0;
  while (!g_stop) {
    struct ps5_usb_dev dev;
    memset(&dev, 0, sizeof(dev));
    if (ps5_usb_discover(&dev, NULL, 1.0, (volatile int *)&g_stop, 0) != 0) {
      usleep(200 * 1000);
      continue;
    }

    struct ps5_usb_session sess;
    if (ps5_usb_session_open(&sess, &dev, OUT_SLOTS, IN_SLOTS,
                             PS5DISP_DIRECT_XFER_SIZE, USB_TIMEOUT_MS) != 0) {
      usleep(250 * 1000);
      continue;
    }

    int is_hevc = want_hevc;
    uint32_t actual_res = 4;
    uint32_t avg_bps = bitrate_mbps * 1000000u;
    uint32_t peak_bps = avg_bps + avg_bps / 2u;
    if (peak_bps > 150000000u) peak_bps = 150000000u;

    ps_capture *cap =
        open_avcap(want_hevc, want_1440p, avg_bps, peak_bps, &is_hevc, &actual_res);
    if (!cap) {
      const char *step = "unknown";
      int rc = ps_capture_last_failure(&step);
      LOG("Avcap2 open failed at step=%s rc=0x%x; retrying in 1s", step,
          (unsigned)rc);
      ps5_usb_session_close(&sess);
      sleep(1);
      continue;
    }

    int audio_ok = (ps_capture_audio_open(cap, 0u /*raw PCM*/, 0u, 1u /*10ms*/) == 0);
    LOG("Avcap2 LIVE: %s %ux%u@60 %u Mbps audio_pcm=%d",
        is_hevc ? "HEVC" : "H.264", res_to_w(actual_res), res_to_h(actual_res),
        bitrate_mbps, audio_ok);

    struct direct_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sess = &sess;
    ctx.cap = cap;
    ctx.is_hevc = is_hevc;
    ctx.width = res_to_w(actual_res);
    ctx.height = res_to_h(actual_res);
    ctx.fps = 60;
    ctx.session_epoch = ++session_epoch;
    ctx.need_config = 1;
    ctx.need_keyframe = 1;

    int csd_n = ps_capture_headers(cap, ctx.csd, sizeof(ctx.csd));
    if (csd_n > 0) ctx.csd_len = (size_t)csd_n;
    LOG("CSD bytes=%zu", ctx.csd_len);

    for (int i = 0; i < sess.n_in; ++i) {
      ps5_usb_submit_in(&sess, i, PS5DISP_DIRECT_XFER_SIZE, 0);
    }
    send_pkt_blocking(&ctx, DIRECT_OP_HELLO, 0, 0, ctx.session_epoch,
                      mono_ns() / 1000ull, NULL, 0, 1);

    uint32_t video_seq = 0, audio_seq = 0;
    uint64_t stat_t0 = mono_ns();
    uint64_t stat_frames = 0, stat_audio = 0, stat_bytes0 = ctx.tx_bytes;

    while (!g_stop && !ctx.detached) {
      if (drain_completions(&ctx) < 0) break;

      if (ctx.need_config) {
        ctx.need_config = 0;
        uint16_t cf = ctx.is_hevc ? DIRECT_CFG_HEVC : 0;
        if (ctx.is_hdr) cf |= DIRECT_CFG_HDR;
        uint32_t wh = (ctx.width << 16) | (ctx.height & 0xffffu);
        uint64_t fr = ((uint64_t)ctx.fps << 32) | 48000ull;
        send_pkt_blocking(&ctx, DIRECT_OP_CONFIG, cf, 0, wh, fr, ctx.csd,
                          (uint32_t)ctx.csd_len, 1);
      }
      if (ctx.need_keyframe) {
        ctx.need_keyframe = 0;
        ps_capture_request_keyframe(cap);
      }

      int did_work = 0;

      /* Drain raw PCM audio first (tiny packets, zero latency). */
      if (audio_ok) {
        uint8_t ahdr[0x10];
        for (int a = 0; a < 4 && !ctx.detached; ++a) {
          int an = ps_capture_audio_read(cap, audio_buf, AUDIO_BUF_BYTES, ahdr);
          if (an <= 0) break;
          did_work = 1;
          stat_audio++;
          uint32_t sr_ch = (48000u << 16) | 2u;
          send_pkt_blocking(&ctx, DIRECT_OP_AUDIO_PCM, 0, ++audio_seq, sr_ch,
                            mono_ns() / 1000ull, audio_buf, (uint32_t)an, 0);
        }
      }

      /* Read next Annex-B video access unit. */
      int vn = 0;
      if (ctx.is_hevc) {
        uint8_t desc2[0x88];
        vn = ps_capture_read2(cap, raw_buf, MAX_AU_BYTES, desc2);
      } else {
        uint8_t desc1[0x70];
        vn = ps_capture_read(cap, raw_buf, MAX_AU_BYTES, desc1);
      }
      if (vn < 0) {
        LOG("Avcap2 read error rc=%d; reopening", vn);
        break;
      }
      if (vn > 0) {
        did_work = 1;
        uint64_t pts_us = mono_ns() / 1000ull;
        int has_idr = 0, has_sps = 0;
        scan_annexb_flags(raw_buf, (size_t)vn, ctx.is_hevc, &has_idr, &has_sps);
        const uint8_t *send_ptr = raw_buf;
        size_t send_len = (size_t)vn;
        if (has_idr && !has_sps && ctx.csd_len > 0) {
          memcpy(au_buf, ctx.csd, ctx.csd_len);
          memcpy(au_buf + ctx.csd_len, raw_buf, (size_t)vn);
          send_ptr = au_buf;
          send_len = ctx.csd_len + (size_t)vn;
        }
        send_video_au(&ctx, send_ptr, send_len, ++video_seq, pts_us, has_idr);
        stat_frames++;
      }

      uint64_t now = mono_ns();
      if (now - stat_t0 >= 1000000000ull) {
        double dt = (double)(now - stat_t0) * 1e-9;
        double mbps = (double)(ctx.tx_bytes - stat_bytes0) * 8.0 / dt / 1e6;
        LOG("t=%.1fs fps=%.1f mbps=%.2f audio=%llu pongs=%llu usb_errs=%llu",
            dt, (double)stat_frames / dt, mbps,
            (unsigned long long)stat_audio,
            (unsigned long long)ctx.pong_sent,
            (unsigned long long)ctx.usb_errors);
        stat_t0 = now;
        stat_frames = 0;
        stat_audio = 0;
        stat_bytes0 = ctx.tx_bytes;
      }

      if (!did_work) usleep(250);
    }

    if (audio_ok) ps_capture_audio_close(cap);
    ps_capture_close(cap);
    ps5_usb_session_close(&sess);
    if (!g_stop) usleep(200 * 1000);
  }

  free(audio_buf);
  free(au_buf);
  free(raw_buf);
  pidfile_release();
  return 0;
}
