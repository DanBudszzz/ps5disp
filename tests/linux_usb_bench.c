#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ps5disp_mux.h"
#include "ps5disp_proto.h"

#include <errno.h>
#include <libusb.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define OUT_SLOTS 4
#define XFER_SIZE PS5DISP_XFER_SIZE
#define HDR_SIZE PS5DISP_HDR_SIZE
#define PAYLOAD_SIZE (XFER_SIZE - HDR_SIZE)
#define XFER_TIMEOUT_MS 5000

struct found_ep {
  libusb_device *dev;
  uint8_t iface_num;
  uint8_t ep_out;
  uint8_t ep_in;
  uint16_t ep_out_mps;
  uint16_t ep_in_mps;
  uint16_t vid;
  uint16_t pid;
  int speed;
};

struct bench_ctx {
  int stop_submitting;
  int fatal_err;
  double seconds;
  uint64_t start_ns;
  uint64_t last_report_ns;
  uint64_t seq;
  uint64_t frames;
  uint64_t bytes;
  uint64_t xfer_errors;
  uint64_t short_frames;
  int in_flight;
  uint8_t *bufs[OUT_SLOTS];
  uint32_t crcs[OUT_SLOTS];
  struct libusb_transfer *xfers[OUT_SLOTS];
  int quiet;
};

static volatile sig_atomic_t g_stop;

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *speed_name(int sp) {
  switch (sp) {
    case LIBUSB_SPEED_LOW: return "low";
    case LIBUSB_SPEED_FULL: return "full";
    case LIBUSB_SPEED_HIGH: return "high";
    case LIBUSB_SPEED_SUPER: return "super";
    case LIBUSB_SPEED_SUPER_PLUS: return "super-plus";
    default: return "unknown";
  }
}

static void fill_payload_seeded(uint8_t *buf, uint32_t off, uint32_t len,
                                uint32_t seed) {
  uint32_t x = seed ? seed : 0x9e3779b9u;
  for (uint32_t i = 0; i < len; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    buf[off + i] = (uint8_t)(x & 0xffu);
  }
}

static void put_hdr(uint8_t *buf, uint16_t flags, uint64_t seq, uint32_t plen,
                    uint64_t now, uint32_t crc) {
  struct ps5disp_hdr h = {
      .magic = PS5DISP_MAGIC,
      .version = PS5DISP_VERSION,
      .flags = flags,
      .seq = seq,
      .payload_len = plen,
      .crc32 = crc,
      .timestamp_ns = now,
  };
  ps5disp_hdr_encode(buf, &h);
}

static int find_ps5disp_dev(libusb_context *ctx, struct found_ep *out) {
  libusb_device **list = NULL;
  ssize_t cnt = libusb_get_device_list(ctx, &list);
  if (cnt < 0) return -1;
  int found = 0;

  for (ssize_t i = 0; i < cnt && !found; ++i) {
    struct libusb_device_descriptor dd;
    if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
    struct libusb_config_descriptor *cfg = NULL;
    if (libusb_get_active_config_descriptor(list[i], &cfg) != 0) continue;

    for (uint8_t ii = 0; ii < cfg->bNumInterfaces && !found; ++ii) {
      const struct libusb_interface *intf = &cfg->interface[ii];
      for (int ai = 0; ai < intf->num_altsetting && !found; ++ai) {
        const struct libusb_interface_descriptor *id = &intf->altsetting[ai];
        if (id->bAlternateSetting != 0 || id->bInterfaceClass != 0xff ||
            id->bInterfaceSubClass != 0x55 || id->bInterfaceProtocol != 0x01)
          continue;
        uint8_t ep_out = 0, ep_in = 0;
        uint16_t out_mps = 0, in_mps = 0;
        for (uint8_t ei = 0; ei < id->bNumEndpoints; ++ei) {
          const struct libusb_endpoint_descriptor *ep = &id->endpoint[ei];
          if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) !=
              LIBUSB_TRANSFER_TYPE_BULK)
            continue;
          if ((ep->bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) ==
              LIBUSB_ENDPOINT_OUT) {
            ep_out = ep->bEndpointAddress;
            out_mps = ep->wMaxPacketSize;
          } else {
            ep_in = ep->bEndpointAddress;
            in_mps = ep->wMaxPacketSize;
          }
        }
        if (ep_out && ep_in) {
          memset(out, 0, sizeof(*out));
          out->dev = libusb_ref_device(list[i]);
          out->iface_num = id->bInterfaceNumber;
          out->ep_out = ep_out;
          out->ep_in = ep_in;
          out->ep_out_mps = out_mps;
          out->ep_in_mps = in_mps;
          out->vid = dd.idVendor;
          out->pid = dd.idProduct;
          out->speed = libusb_get_device_speed(list[i]);
          found = 1;
        }
      }
    }
    libusb_free_config_descriptor(cfg);
  }
  libusb_free_device_list(list, 1);
  return found ? 0 : -1;
}

static void LIBUSB_CALL on_out_done(struct libusb_transfer *x) {
  struct bench_ctx *b = (struct bench_ctx *)x->user_data;
  b->in_flight--;

  if (x->status != LIBUSB_TRANSFER_COMPLETED) {
    fprintf(stderr, "linux-usb-bench: transfer status=%s (%d)\n",
            libusb_error_name(x->status), x->status);
    b->xfer_errors++;
    b->fatal_err = 1;
    b->stop_submitting = 1;
    return;
  }
  if (x->actual_length != XFER_SIZE) {
    fprintf(stderr, "linux-usb-bench: short OUT actual=%d\n", x->actual_length);
    b->short_frames++;
  }
  b->frames++;
  b->bytes += (uint64_t)x->actual_length;

  uint64_t now = mono_ns();
  if ((double)(now - b->start_ns) >= b->seconds * 1e9 || g_stop) {
    b->stop_submitting = 1;
    return;
  }
  if (!b->stop_submitting) {
    int slot = -1;
    for (int i = 0; i < OUT_SLOTS; ++i) {
      if (b->xfers[i] == x) {
        slot = i;
        break;
      }
    }
    if (slot >= 0) {
      put_hdr(b->bufs[slot], PS5DISP_FLAG_NONE, b->seq++, PAYLOAD_SIZE, now,
              b->crcs[slot]);
      int rc = libusb_submit_transfer(x);
      if (rc == 0) {
        b->in_flight++;
      } else {
        fprintf(stderr, "linux-usb-bench: resubmit slot %d: %s\n", slot,
                libusb_error_name(rc));
        b->xfer_errors++;
        b->fatal_err = 1;
        b->stop_submitting = 1;
      }
    }
  }
}

int main(int argc, char **argv) {
  double seconds = 15.0;
  double wait_s = 10.0;
  int rtt_probes = 200;
  int quiet = 0;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
      seconds = strtod(argv[++i], NULL);
    else if (!strcmp(argv[i], "--wait") && i + 1 < argc)
      wait_s = strtod(argv[++i], NULL);
    else if (!strcmp(argv[i], "--rtt") && i + 1 < argc)
      rtt_probes = (int)strtol(argv[++i], NULL, 10);
    else if (!strcmp(argv[i], "--quiet"))
      quiet = 1;
    else {
      fprintf(stderr, "usage: %s [--seconds N] [--wait N] [--rtt N] [--quiet]\n",
              argv[0]);
      return 2;
    }
  }

  signal(SIGINT, on_sig);
  signal(SIGTERM, on_sig);

  libusb_context *ctx = NULL;
  if (libusb_init(&ctx) != 0) {
    fprintf(stderr, "linux-usb-bench: libusb_init failed\n");
    return 1;
  }

  struct found_ep fe;
  memset(&fe, 0, sizeof(fe));
  uint64_t w0 = mono_ns();
  int found = 0;
  while (!g_stop) {
    if (find_ps5disp_dev(ctx, &fe) == 0) {
      found = 1;
      break;
    }
    if ((double)(mono_ns() - w0) >= wait_s * 1e9) break;
    usleep(150 * 1000);
  }
  if (!found) {
    fprintf(stderr, "linux-usb-bench: no USB device with FF:55:01 found\n");
    libusb_exit(ctx);
    return 1;
  }

  fprintf(stderr,
          "linux-usb-bench: matched %04x:%04x speed=%s iface=%u "
          "ep_out=0x%02x(mps=%u) ep_in=0x%02x(mps=%u)\n",
          fe.vid, fe.pid, speed_name(fe.speed), fe.iface_num, fe.ep_out,
          fe.ep_out_mps, fe.ep_in, fe.ep_in_mps);

  libusb_device_handle *h = NULL;
  int rc = libusb_open(fe.dev, &h);
  libusb_unref_device(fe.dev);
  if (rc != 0) {
    fprintf(stderr, "linux-usb-bench: libusb_open: %s\n", libusb_error_name(rc));
    libusb_exit(ctx);
    return 1;
  }

  /* Claim ONLY the FF:55:01 interface; never touch interface 0 (ffs.adb). */
  rc = libusb_claim_interface(h, fe.iface_num);
  if (rc != 0) {
    fprintf(stderr, "linux-usb-bench: libusb_claim_interface(%u): %s\n",
            fe.iface_num, libusb_error_name(rc));
    libusb_close(h);
    libusb_exit(ctx);
    return 1;
  }

  struct bench_ctx b;
  memset(&b, 0, sizeof(b));
  b.seconds = seconds;
  b.quiet = quiet;

  for (int i = 0; i < OUT_SLOTS; ++i) {
    b.bufs[i] = malloc(XFER_SIZE);
    b.xfers[i] = libusb_alloc_transfer(0);
    if (!b.bufs[i] || !b.xfers[i]) {
      b.fatal_err = 1;
      break;
    }
    fill_payload_seeded(b.bufs[i], HDR_SIZE, PAYLOAD_SIZE,
                        0x9e3779b9u ^ ((uint32_t)(i + 1) * 0x85ebca6bu));
    b.crcs[i] = ps5disp_crc32(b.bufs[i] + HDR_SIZE, PAYLOAD_SIZE);
    libusb_fill_bulk_transfer(b.xfers[i], h, fe.ep_out, b.bufs[i], XFER_SIZE,
                              on_out_done, &b, XFER_TIMEOUT_MS);
  }

  b.start_ns = mono_ns();
  b.last_report_ns = b.start_ns;
  if (!b.fatal_err) {
    for (int i = 0; i < OUT_SLOTS; ++i) {
      put_hdr(b.bufs[i], PS5DISP_FLAG_NONE, b.seq++, PAYLOAD_SIZE, mono_ns(),
              b.crcs[i]);
      rc = libusb_submit_transfer(b.xfers[i]);
      if (rc != 0) {
        fprintf(stderr, "linux-usb-bench: initial submit slot %d: %s\n", i,
                libusb_error_name(rc));
        b.fatal_err = 1;
        b.stop_submitting = 1;
        break;
      }
      b.in_flight++;
    }
  }

  while (b.in_flight > 0) {
    struct timeval tv = {0, 50000};
    rc = libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    if (rc != 0 && rc != LIBUSB_ERROR_INTERRUPTED) {
      fprintf(stderr, "linux-usb-bench: handle_events: %s\n",
              libusb_error_name(rc));
      b.fatal_err = 1;
      break;
    }
    uint64_t now = mono_ns();
    if (!b.quiet && now - b.last_report_ns >= 1000000000ull) {
      double el = (double)(now - b.start_ns) / 1e9;
      fprintf(stderr, "linux-usb-bench: t=%.1fs frames=%llu mbps=%.2f errs=%llu\n",
              el, (unsigned long long)b.frames,
              el > 0.0 ? (double)b.bytes * 8.0 / (el * 1e6) : 0.0,
              (unsigned long long)b.xfer_errors);
      b.last_report_ns = now;
    }
  }

  double elapsed = (double)(mono_ns() - b.start_ns) / 1e9;
  double mbps = elapsed > 0.0 ? (double)b.bytes * 8.0 / (elapsed * 1e6) : 0.0;

  /* Bidirectional RTT echo probe phase over physical ep_out + ep_in. */
  struct ps5disp_lat_tracker rtt_us;
  ps5disp_lat_reset(&rtt_us);
  int rtt_ok = 0, rtt_bad = 0;
  uint8_t *pbuf = malloc(XFER_SIZE);
  uint8_t *rbuf = malloc(XFER_SIZE);
  if (!b.fatal_err && !g_stop && pbuf && rbuf && rtt_probes > 0) {
    for (int i = 0; i < rtt_probes && !g_stop; ++i) {
      fill_payload_seeded(pbuf, HDR_SIZE, PS5DISP_RTT_PROBE_PAYLOAD,
                          0x12345678u + (uint32_t)i);
      uint64_t t0 = mono_ns();
      uint64_t pseq = (uint64_t)i;
      size_t plen = ps5disp_frame_encode(
          pbuf, XFER_SIZE, PS5DISP_FLAG_ECHO_REQ, pseq, t0, pbuf + HDR_SIZE,
          PS5DISP_RTT_PROBE_PAYLOAD);
      uint32_t want_crc = ps5disp_getle32(pbuf + 20);
      int actual_out = 0, actual_in = 0;
      int rc_out = libusb_bulk_transfer(h, fe.ep_out, pbuf, (int)plen,
                                        &actual_out, 2000);
      if (rc_out != 0 || actual_out != (int)plen) {
        fprintf(stderr, "linux-usb-bench: RTT OUT %d: %s actual=%d\n", i,
                libusb_error_name(rc_out), actual_out);
        rtt_bad++;
        break;
      }
      int rc_in = libusb_bulk_transfer(h, fe.ep_in, rbuf, XFER_SIZE, &actual_in,
                                       2000);
      uint64_t t1 = mono_ns();
      struct ps5disp_hdr rh;
      if (rc_in == 0 && actual_in == (int)plen &&
          ps5disp_frame_check(rbuf, (size_t)actual_in, &rh) ==
              PS5DISP_PARSE_OK &&
          (rh.flags & PS5DISP_FLAG_ECHO_REP) && rh.seq == pseq &&
          rh.timestamp_ns == t0 && rh.crc32 == want_crc) {
        uint64_t us = (t1 >= t0) ? (t1 - t0) / 1000ull : 0;
        ps5disp_lat_add(&rtt_us, us > UINT32_MAX ? UINT32_MAX : (uint32_t)us);
        rtt_ok++;
      } else {
        fprintf(stderr, "linux-usb-bench: RTT IN %d: %s actual=%d\n", i,
                libusb_error_name(rc_in), actual_in);
        rtt_bad++;
      }
    }
  }

  /* Graceful END_STREAM frame so tablet sink closes active window cleanly. */
  if (!b.fatal_err && pbuf) {
    size_t elen = ps5disp_frame_encode(pbuf, XFER_SIZE, PS5DISP_FLAG_END_STREAM,
                                       b.seq++, mono_ns(), NULL, 0);
    int actual = 0;
    if (elen > 0)
      libusb_bulk_transfer(h, fe.ep_out, pbuf, (int)elen, &actual, 1000);
  }

  struct ps5disp_lat_summary ls;
  ps5disp_lat_summary(&rtt_us, &ls);
  if (rtt_probes > 0) {
    fprintf(stderr,
            "RTT probes=%d ok=%d bad=%d p50_us=%u p95_us=%u p99_us=%u max_us=%u\n",
            rtt_probes, rtt_ok, rtt_bad, ls.p50_us, ls.p95_us, ls.p99_us,
            ls.max_us);
  }

  int pass = !b.fatal_err && !g_stop && b.frames > 0 && b.xfer_errors == 0 &&
             b.short_frames == 0 && mbps > 150.0 &&
             (rtt_probes <= 0 || (rtt_ok == rtt_probes && rtt_bad == 0));

  fprintf(stderr,
          "SUMMARY role=linux-bench speed=%s ep_out=0x%02x ep_in=0x%02x "
          "seconds=%.3f frames=%llu bytes=%llu mbps=%.2f xfer_errors=%llu "
          "short=%llu rtt_ok=%d rtt_bad=%d rtt_p95_us=%u\n",
          speed_name(fe.speed), fe.ep_out, fe.ep_in, elapsed,
          (unsigned long long)b.frames, (unsigned long long)b.bytes, mbps,
          (unsigned long long)b.xfer_errors, (unsigned long long)b.short_frames,
          rtt_ok, rtt_bad, ls.p95_us);
  fprintf(stderr,
          "GATE role=linux-bench pass=%d throughput_mbps=%.2f rtt_ok=%d rtt_bad=%d\n",
          pass, mbps, rtt_ok, rtt_bad);

  free(pbuf);
  free(rbuf);
  for (int i = 0; i < OUT_SLOTS; ++i) {
    if (b.xfers[i]) libusb_free_transfer(b.xfers[i]);
    free(b.bufs[i]);
  }
  libusb_release_interface(h, fe.iface_num);
  libusb_close(h);
  libusb_exit(ctx);
  return pass ? 0 : 1;
}
