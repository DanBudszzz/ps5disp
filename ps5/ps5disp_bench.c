#include "ps5_usb.h"
#include "ps5disp_mux.h"
#include "ps5disp_proto.h"
#include "ps5disp_sim_wire.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BENCH_OUT_SLOTS 4
#define BENCH_IN_SLOTS 2
#define BENCH_XFER PS5DISP_XFER_SIZE
#define BENCH_HDR PS5DISP_HDR_SIZE
#define BENCH_PAYLOAD (BENCH_XFER - BENCH_HDR)
#define BENCH_TIMEOUT_MS 5000u

struct options {
  double seconds;
  double wait_seconds;
  int rtt_probes;
  const char *dev_path;
  const char *sim_usb;
  int quiet;
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void fill_payload_seeded(uint8_t *buf, uint32_t offset, uint32_t len,
                                uint32_t seed) {
  uint32_t x = seed ? seed : 0x9e3779b9u;
  for (uint32_t i = 0; i < len; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    buf[offset + i] = (uint8_t)(x & 0xffu);
  }
}

static void put_frame_header(uint8_t *buf, uint16_t flags, uint64_t seq,
                             uint32_t payload_len, uint64_t now, uint32_t crc) {
  struct ps5disp_hdr h;
  h.magic = PS5DISP_MAGIC;
  h.version = PS5DISP_VERSION;
  h.flags = flags;
  h.seq = seq;
  h.payload_len = payload_len;
  h.crc32 = crc;
  h.timestamp_ns = now;
  ps5disp_hdr_encode(buf, &h);
}

static void load_env_and_stdin_opts(struct options *opt) {
  const char *env;
  if ((env = getenv("PS5DISP_SECONDS")) && env[0])
    opt->seconds = strtod(env, NULL);
  if ((env = getenv("PS5DISP_WAIT")) && env[0])
    opt->wait_seconds = strtod(env, NULL);
  if ((env = getenv("PS5DISP_RTT")) && env[0])
    opt->rtt_probes = (int)strtol(env, NULL, 10);
  if ((env = getenv("PS5DISP_DEV")) && env[0]) opt->dev_path = env;

  /* Allow passing options over `prospero-deploy -i` stdin (e.g. "seconds=10 rtt=200\n"). */
  if (!isatty(STDIN_FILENO)) {
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 50) > 0 && (pfd.revents & POLLIN)) {
      char line[256];
      ssize_t n = read(STDIN_FILENO, line, sizeof(line) - 1);
      if (n > 0) {
        line[n] = '\0';
        char *save = NULL;
        for (char *tok = strtok_r(line, " \t\r\n", &save); tok;
             tok = strtok_r(NULL, " \t\r\n", &save)) {
          if (!strncmp(tok, "seconds=", 8))
            opt->seconds = strtod(tok + 8, NULL);
          else if (!strncmp(tok, "wait=", 5))
            opt->wait_seconds = strtod(tok + 5, NULL);
          else if (!strncmp(tok, "rtt=", 4))
            opt->rtt_probes = (int)strtol(tok + 4, NULL, 10);
          else if (!strcmp(tok, "quiet=1"))
            opt->quiet = 1;
        }
      }
    }
  }
}

static int print_final(const struct options *opt, double elapsed,
                       uint64_t frames, uint64_t bytes, uint64_t xfer_errors,
                       uint64_t short_frames, uint64_t complete_errors,
                       int detached, int failed, int rtt_ok, int rtt_bad,
                       const struct ps5disp_lat_tracker *rtt_us) {
  double mbps = elapsed > 0.0 ? (double)bytes * 8.0 / (elapsed * 1e6) : 0.0;
  struct ps5disp_lat_summary ls;
  ps5disp_lat_summary(rtt_us, &ls);

  if (opt->rtt_probes > 0) {
    fprintf(stderr,
            "RTT probes=%d ok=%d bad=%d p50_us=%u p95_us=%u p99_us=%u max_us=%u\n",
            opt->rtt_probes, rtt_ok, rtt_bad, ls.p50_us, ls.p95_us, ls.p99_us,
            ls.max_us);
  }

  int rtt_pass = (opt->rtt_probes <= 0) ||
                 (rtt_ok == opt->rtt_probes && rtt_bad == 0);
  int pass = !failed && !detached && frames > 0 && xfer_errors == 0 &&
             short_frames == 0 && complete_errors == 0 && !g_stop &&
             mbps > 150.0 && rtt_pass;

  fprintf(stderr,
          "SUMMARY role=bench seconds=%.3f frames=%llu bytes=%llu mbps=%.2f "
          "xfer_errors=%llu short=%llu complete_errors=%llu detached=%d "
          "rtt_ok=%d rtt_bad=%d rtt_p95_us=%u\n",
          elapsed, (unsigned long long)frames, (unsigned long long)bytes, mbps,
          (unsigned long long)xfer_errors, (unsigned long long)short_frames,
          (unsigned long long)complete_errors, detached, rtt_ok, rtt_bad,
          ls.p95_us);
  fprintf(stderr,
          "GATE role=bench pass=%d throughput_mbps=%.2f rtt_ok=%d rtt_bad=%d\n",
          pass, mbps, rtt_ok, rtt_bad);
  return pass ? 0 : 1;
}

#if defined(PS5DISP_HOST_SIM)
static int run_sim_bench(const struct options *opt) {
  int fd = -1;
  uint64_t wait_start = mono_ns();
  uint64_t wait_lim = (uint64_t)(opt->wait_seconds * 1e9);
  while (!g_stop) {
    fd = ps5disp_sim_connect(opt->sim_usb);
    if (fd >= 0) break;
    if (mono_ns() - wait_start >= wait_lim) {
      fprintf(stderr, "ps5disp-bench: connect sim-usb %s failed: %s\n",
              opt->sim_usb, strerror(errno));
      return 1;
    }
    usleep(50 * 1000);
  }
  if (fd < 0) return 1;

  uint8_t *tx_bufs[BENCH_OUT_SLOTS];
  uint32_t tx_crc[BENCH_OUT_SLOTS];
  for (int i = 0; i < BENCH_OUT_SLOTS; ++i) {
    tx_bufs[i] = malloc(BENCH_XFER);
    if (!tx_bufs[i]) {
      for (int j = 0; j < i; ++j) free(tx_bufs[j]);
      close(fd);
      return 1;
    }
    fill_payload_seeded(tx_bufs[i], BENCH_HDR, BENCH_PAYLOAD,
                        0x9e3779b9u ^ ((uint32_t)(i + 1) * 0x85ebca6bu));
    tx_crc[i] = ps5disp_crc32(tx_bufs[i] + BENCH_HDR, BENCH_PAYLOAD);
  }

  uint64_t seq = 0, frames = 0, bytes = 0;
  uint64_t xfer_errors = 0, short_frames = 0, complete_errors = 0;
  int detached = 0, failed = 0;
  uint64_t start_ns = mono_ns();
  uint64_t last_report = start_ns;
  int slot = 0;

  while (!g_stop) {
    put_frame_header(tx_bufs[slot], PS5DISP_FLAG_NONE, seq++, BENCH_PAYLOAD,
                     mono_ns(), tx_crc[slot]);
    int sent = ps5disp_sim_wire_send_blocking(fd, tx_bufs[slot], BENCH_XFER,
                                              (int)BENCH_TIMEOUT_MS);
    if (sent != (int)BENCH_XFER) {
      xfer_errors++;
      detached = 1;
      break;
    }
    frames++;
    bytes += (uint64_t)sent;
    slot = (slot + 1) % BENCH_OUT_SLOTS;

    uint64_t now = mono_ns();
    if (now - last_report >= 1000000000ull && !opt->quiet) {
      double el = (double)(now - start_ns) / 1e9;
      fprintf(stderr, "ps5disp-bench: t=%.1fs frames=%llu mbps=%.2f\n", el,
              (unsigned long long)frames,
              el > 0.0 ? (double)bytes * 8.0 / (el * 1e6) : 0.0);
      last_report = now;
    }
    if ((double)(now - start_ns) >= opt->seconds * 1e9) break;
  }

  double elapsed = (double)(mono_ns() - start_ns) / 1e9;

  /* RTT echo phase (small 1056-byte frames exercising short packet + Bulk IN). */
  struct ps5disp_lat_tracker rtt_us;
  ps5disp_lat_reset(&rtt_us);
  int rtt_ok = 0, rtt_bad = 0;
  uint8_t *probe_buf = malloc(BENCH_XFER);
  uint8_t *reply_buf = malloc(BENCH_XFER);
  if (probe_buf && reply_buf && !detached && !g_stop) {
    for (int i = 0; i < opt->rtt_probes && !g_stop; ++i) {
      fill_payload_seeded(probe_buf, BENCH_HDR, PS5DISP_RTT_PROBE_PAYLOAD,
                          0x12345678u + (uint32_t)i);
      uint64_t t0 = mono_ns();
      uint64_t pseq = (uint64_t)i;
      size_t plen = ps5disp_frame_encode(
          probe_buf, BENCH_XFER, PS5DISP_FLAG_ECHO_REQ, pseq, t0,
          probe_buf + BENCH_HDR, PS5DISP_RTT_PROBE_PAYLOAD);
      uint32_t want_crc = ps5disp_getle32(probe_buf + 20);
      if (plen == 0 ||
          ps5disp_sim_wire_send_blocking(fd, probe_buf, (uint32_t)plen,
                                         2000) != (int)plen) {
        rtt_bad++;
        break;
      }
      int rlen = ps5disp_sim_wire_recv_blocking(fd, reply_buf, BENCH_XFER, 2000);
      uint64_t t1 = mono_ns();
      struct ps5disp_hdr rh;
      if (rlen == (int)plen &&
          ps5disp_frame_check(reply_buf, (size_t)rlen, &rh) ==
              PS5DISP_PARSE_OK &&
          (rh.flags & PS5DISP_FLAG_ECHO_REP) && rh.seq == pseq &&
          rh.timestamp_ns == t0 && rh.crc32 == want_crc) {
        uint64_t us = (t1 >= t0) ? (t1 - t0) / 1000ull : 0;
        ps5disp_lat_add(&rtt_us, us > UINT32_MAX ? UINT32_MAX : (uint32_t)us);
        rtt_ok++;
      } else {
        rtt_bad++;
      }
    }

    /* Send graceful end-of-stream marker. */
    size_t elen = ps5disp_frame_encode(probe_buf, BENCH_XFER,
                                       PS5DISP_FLAG_END_STREAM, seq++,
                                       mono_ns(), NULL, 0);
    if (elen > 0)
      ps5disp_sim_wire_send_blocking(fd, probe_buf, (uint32_t)elen, 1000);
  }
  free(probe_buf);
  free(reply_buf);
  for (int i = 0; i < BENCH_OUT_SLOTS; ++i) free(tx_bufs[i]);
  close(fd);
  return print_final(opt, elapsed, frames, bytes, xfer_errors, short_frames,
                     complete_errors, detached, failed, rtt_ok, rtt_bad,
                     &rtt_us);
}
#endif

#if !defined(PS5DISP_HOST_SIM)
static int run_ps5_bench(const struct ps5_usb_dev *d,
                         const struct options *opt) {
  struct ps5_usb_session sess;
  if (ps5_usb_session_open(&sess, d, BENCH_OUT_SLOTS, BENCH_IN_SLOTS,
                           BENCH_XFER, BENCH_TIMEOUT_MS) != 0) {
    return 1;
  }

  uint32_t slot_crc[BENCH_OUT_SLOTS];
  for (int i = 0; i < sess.n_out; ++i) {
    fill_payload_seeded(sess.slots[i].buf, BENCH_HDR, BENCH_PAYLOAD,
                        0x9e3779b9u ^ ((uint32_t)(i + 1) * 0x85ebca6bu));
    slot_crc[i] = ps5disp_crc32(sess.slots[i].buf + BENCH_HDR, BENCH_PAYLOAD);
  }

  uint64_t seq = 0, frames = 0, bytes = 0;
  uint64_t xfer_errors = 0, short_frames = 0, complete_errors = 0;
  int failed = 0, detached = 0;

  for (int i = 0; i < sess.n_out; ++i) {
    put_frame_header(sess.slots[i].buf, PS5DISP_FLAG_NONE, seq++, BENCH_PAYLOAD,
                     mono_ns(), slot_crc[i]);
    if (ps5_usb_submit_out(&sess, i, NULL, BENCH_XFER,
                           (uint16_t)BENCH_TIMEOUT_MS) != 0) {
      fprintf(stderr, "ps5disp-bench: initial OUT submit slot %d: %s\n", i,
              strerror(errno));
      failed = 1;
      break;
    }
  }

  uint64_t start_ns = mono_ns();
  uint64_t last_report = start_ns;
  if (!failed) {
    fprintf(stderr,
            "ps5disp-bench: streaming %d OUT slots x %u bytes for %.1fs "
            "(speed=%s fallback=%d)\n",
            sess.n_out, (unsigned)BENCH_XFER, opt->seconds,
            ps5_usb_speed_str(d->speed), sess.single_slot_fallback);
  }

  while (!failed && !g_stop) {
    struct pollfd pfd;
    pfd.fd = sess.data_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 5);
    if (pr < 0) {
      if (errno == EINTR) continue;
      detached = 1;
      break;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      detached = 1;
      break;
    }

    for (;;) {
      int is_in = 0, idx = 0, st = 0;
      uint32_t actual = 0;
      const uint8_t *rx = NULL;
      int rc = ps5_usb_complete(&sess, &is_in, &idx, &actual, &st, &rx);
      if (rc == 0) break;
      if (rc < 0) {
        complete_errors++;
        detached = 1;
        break;
      }
      if (st != USB_ERR_NORMAL_COMPLETION) {
        fprintf(stderr, "ps5disp-bench: slot %d status=%s(%d)\n", idx,
                ps5_usb_err_str(st), st);
        if (st == USB_ERR_STALLED) ps5_usb_clear_stall(&sess, idx);
        xfer_errors++;
        failed = 1;
        break;
      }
      if (is_in) continue;
      if (actual != BENCH_XFER) {
        short_frames++;
        fprintf(stderr, "ps5disp-bench: slot %d short actual=%u\n", idx,
                (unsigned)actual);
      }
      frames++;
      bytes += actual;

      uint64_t now = mono_ns();
      if ((double)(now - start_ns) < opt->seconds * 1e9 && !g_stop) {
        put_frame_header(sess.slots[idx].buf, PS5DISP_FLAG_NONE, seq++,
                         BENCH_PAYLOAD, now, slot_crc[idx]);
        if (ps5_usb_submit_out(&sess, idx, NULL, BENCH_XFER,
                               (uint16_t)BENCH_TIMEOUT_MS) != 0) {
          xfer_errors++;
          failed = 1;
          break;
        }
      }
    }
    if (detached) break;

    uint64_t now = mono_ns();
    if (now - last_report >= 1000000000ull) {
      double el = (double)(now - start_ns) / 1e9;
      if (!opt->quiet) {
        fprintf(stderr,
                "ps5disp-bench: t=%.1fs frames=%llu mbps=%.2f errors=%llu\n",
                el, (unsigned long long)frames,
                el > 0.0 ? (double)bytes * 8.0 / (el * 1e6) : 0.0,
                (unsigned long long)xfer_errors);
      }
      last_report = now;
    }
    if ((double)(now - start_ns) >= opt->seconds * 1e9) break;
  }

  double elapsed = (double)(mono_ns() - start_ns) / 1e9;

  /* Drain any remaining in-flight OUT slots before RTT phase. */
  uint64_t drain_deadline = mono_ns() + 2000000000ull;
  while (!detached && mono_ns() < drain_deadline) {
    int inflight = 0;
    for (int i = 0; i < sess.n_out; ++i)
      if (sess.slots[i].in_flight) inflight++;
    if (!inflight) break;
    struct pollfd pfd = {.fd = sess.data_fd, .events = POLLIN, .revents = 0};
    poll(&pfd, 1, 20);
    int is_in = 0, idx = 0, st = 0;
    uint32_t actual = 0;
    const uint8_t *rx = NULL;
    while (ps5_usb_complete(&sess, &is_in, &idx, &actual, &st, &rx) > 0) {
      if (!is_in && st == USB_ERR_NORMAL_COMPLETION) {
        frames++;
        bytes += actual;
      }
    }
  }

  /* RTT echo phase over Bulk OUT + Bulk IN. */
  struct ps5disp_lat_tracker rtt_us;
  ps5disp_lat_reset(&rtt_us);
  int rtt_ok = 0, rtt_bad = 0;
  if (!failed && !detached && !g_stop && sess.n_in > 0 && opt->rtt_probes > 0) {
    for (int i = 0; i < opt->rtt_probes && !g_stop; ++i) {
      uint8_t *pbuf = sess.slots[0].buf;
      fill_payload_seeded(pbuf, BENCH_HDR, PS5DISP_RTT_PROBE_PAYLOAD,
                          0x12345678u + (uint32_t)i);
      uint64_t t0 = mono_ns();
      uint64_t pseq = (uint64_t)i;
      size_t plen = ps5disp_frame_encode(
          pbuf, BENCH_XFER, PS5DISP_FLAG_ECHO_REQ, pseq, t0, pbuf + BENCH_HDR,
          PS5DISP_RTT_PROBE_PAYLOAD);
      uint32_t want_crc = ps5disp_getle32(pbuf + 20);

      if (ps5_usb_submit_in(&sess, 0, BENCH_XFER, 2000u) != 0 ||
          ps5_usb_submit_out(&sess, 0, NULL, (uint32_t)plen, 2000u) != 0) {
        rtt_bad++;
        break;
      }
      int got_reply = 0;
      int out_done = 0;
      uint64_t pdead = mono_ns() + 2500000000ull;
      while ((!got_reply || !out_done) && mono_ns() < pdead && !g_stop) {
        struct pollfd pfd = {.fd = sess.data_fd, .events = POLLIN, .revents = 0};
        poll(&pfd, 1, 10);
        int is_in = 0, idx = 0, st = 0;
        uint32_t actual = 0;
        const uint8_t *rx = NULL;
        while (ps5_usb_complete(&sess, &is_in, &idx, &actual, &st, &rx) > 0) {
          if (!is_in) {
            out_done = 1;
          } else {
            uint64_t t1 = mono_ns();
            struct ps5disp_hdr rh;
            if (st == USB_ERR_NORMAL_COMPLETION && actual == (uint32_t)plen &&
                ps5disp_frame_check(rx, actual, &rh) == PS5DISP_PARSE_OK &&
                (rh.flags & PS5DISP_FLAG_ECHO_REP) && rh.seq == pseq &&
                rh.timestamp_ns == t0 && rh.crc32 == want_crc) {
              uint64_t us = (t1 >= t0) ? (t1 - t0) / 1000ull : 0;
              ps5disp_lat_add(&rtt_us,
                              us > UINT32_MAX ? UINT32_MAX : (uint32_t)us);
              rtt_ok++;
            } else {
              rtt_bad++;
            }
            got_reply = 1;
          }
        }
      }
      if (!got_reply) rtt_bad++;
    }
  }

  /* Send graceful END_STREAM frame if OUT slot 0 is free. */
  if (!detached && sess.n_out > 0 && !sess.slots[0].in_flight) {
    size_t elen = ps5disp_frame_encode(sess.slots[0].buf, BENCH_XFER,
                                       PS5DISP_FLAG_END_STREAM, seq++,
                                       mono_ns(), NULL, 0);
    if (elen > 0 &&
        ps5_usb_submit_out(&sess, 0, NULL, (uint32_t)elen, 1000u) == 0) {
      struct pollfd pfd = {.fd = sess.data_fd, .events = POLLIN, .revents = 0};
      poll(&pfd, 1, 200);
      int is_in = 0, idx = 0, st = 0;
      uint32_t actual = 0;
      const uint8_t *rx = NULL;
      ps5_usb_complete(&sess, &is_in, &idx, &actual, &st, &rx);
    }
  }

  ps5_usb_session_close(&sess);
  return print_final(opt, elapsed, frames, bytes, xfer_errors, short_frames,
                     complete_errors, detached, failed, rtt_ok, rtt_bad,
                     &rtt_us);
}
#endif

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s [--seconds N] [--wait N] [--rtt N] [--dev PATH]\n"
          "          [--sim-usb SOCK] [--quiet]\n",
          argv0);
}

int main(int argc, char **argv) {
  struct options opt;
  memset(&opt, 0, sizeof(opt));
  opt.seconds = 300.0;
  opt.wait_seconds = 20.0;
  opt.rtt_probes = 200;

  load_env_and_stdin_opts(&opt);

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
      opt.seconds = strtod(argv[++i], NULL);
    } else if (!strcmp(argv[i], "--wait") && i + 1 < argc) {
      opt.wait_seconds = strtod(argv[++i], NULL);
    } else if (!strcmp(argv[i], "--rtt") && i + 1 < argc) {
      opt.rtt_probes = (int)strtol(argv[++i], NULL, 10);
    } else if (!strcmp(argv[i], "--dev") && i + 1 < argc) {
      opt.dev_path = argv[++i];
    } else if (!strcmp(argv[i], "--sim-usb") && i + 1 < argc) {
      opt.sim_usb = argv[++i];
    } else if (!strcmp(argv[i], "--quiet")) {
      opt.quiet = 1;
    } else {
      usage(argv[0]);
      return 2;
    }
  }
  if (opt.seconds <= 0.0) {
    fprintf(stderr, "ps5disp-bench: --seconds must be positive\n");
    return 2;
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

#if defined(PS5DISP_HOST_SIM)
  if (opt.sim_usb) return run_sim_bench(&opt);
  fprintf(stderr, "ps5disp-bench-host: pass --sim-usb SOCK\n");
  return 2;
#else
  struct ps5_usb_dev found;
  memset(&found, 0, sizeof(found));
  if (ps5_usb_discover(&found, opt.dev_path, opt.wait_seconds,
                       (volatile int *)&g_stop, opt.quiet) != 0) {
    fprintf(stderr,
            "ps5disp-bench: no USB device with interface FF:55:01 found\n");
    return 1;
  }
  return run_ps5_bench(&found, &opt);
#endif
}
