#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ffs_aio.h"
#include "ffs_gadget.h"
#include "ps5disp_mux.h"
#include "ps5disp_proto.h"
#include "ps5disp_sim_wire.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ps5disp-sink: " fmt "\n", ##__VA_ARGS__)

#define SINK_RX_SLOTS 4
#define SINK_TX_SLOTS 2

struct options {
  const char *root;
  const char *service;
  const char *udc;
  const char *sim_usb;
  double seconds;
  int quiet;
  int no_gadget;
  int stop_on_eos;
};

struct sink_stats {
  uint64_t frames_ok;
  uint64_t frames_total;
  uint64_t bytes;
  uint64_t bad_magic;
  uint64_t bad_crc;
  uint64_t bad_length;
  uint64_t short_frames;
  uint64_t read_errors;
  uint64_t echo_replied;
  uint64_t echo_dropped;
  uint64_t first_frame_ns;
  uint64_t last_frame_ns;
  uint64_t win_start_ns;
  uint64_t win_bytes;
  double min_window_mbps;
  double max_window_mbps;
  int have_window;
  int saw_eos;
  struct ps5disp_seq_stats seq;
  struct ps5disp_lat_tracker gap_us;
};

struct worker_ctx {
  const struct options *opt;
  struct ffs_gadget *g;
};

static volatile sig_atomic_t g_stop;
static int g_sigpipe[2] = {-1, -1};

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
  uint8_t b = 1;
  if (g_sigpipe[1] >= 0) {
    ssize_t n = write(g_sigpipe[1], &b, 1);
    (void)n;
  }
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void make_signal_pipe(void) {
  if (pipe(g_sigpipe) != 0) {
    g_sigpipe[0] = g_sigpipe[1] = -1;
    return;
  }
  fcntl(g_sigpipe[0], F_SETFL, O_NONBLOCK);
  fcntl(g_sigpipe[1], F_SETFL, O_NONBLOCK);
  fcntl(g_sigpipe[0], F_SETFD, FD_CLOEXEC);
  fcntl(g_sigpipe[1], F_SETFD, FD_CLOEXEC);

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
}

static void close_signal_pipe(void) {
  if (g_sigpipe[0] >= 0) close(g_sigpipe[0]);
  if (g_sigpipe[1] >= 0) close(g_sigpipe[1]);
  g_sigpipe[0] = g_sigpipe[1] = -1;
}

static int open_ep(const struct ffs_gadget *g, const char *name, int flags) {
  char path[512];
  int n = snprintf(path, sizeof(path), "%s/%s", g->mountpoint, name);
  if (n < 0 || (size_t)n >= sizeof(path)) return -1;
  return open(path, flags | O_CLOEXEC);
}

static double active_mbps(const struct sink_stats *st) {
  if (!st->first_frame_ns || st->last_frame_ns <= st->first_frame_ns)
    return 0.0;
  double dt = (double)(st->last_frame_ns - st->first_frame_ns) / 1e9;
  return dt > 0.0 ? (double)st->bytes * 8.0 / (dt * 1e6) : 0.0;
}

static void print_progress(const struct sink_stats *st, uint64_t now,
                           uint64_t start, int quiet) {
  if (quiet) return;
  double elapsed = (double)(now - start) / 1e9;
  double mbps = active_mbps(st);
  fprintf(stderr,
          "ps5disp-sink: t=%.1fs frames=%llu mbps=%.2f dropped=%llu "
          "bad_magic=%llu bad_crc=%llu bad_len=%llu short=%llu echoes=%llu errs=%llu\n",
          elapsed, (unsigned long long)st->frames_ok, mbps,
          (unsigned long long)st->seq.dropped,
          (unsigned long long)st->bad_magic,
          (unsigned long long)st->bad_crc,
          (unsigned long long)st->bad_length,
          (unsigned long long)st->short_frames,
          (unsigned long long)st->echo_replied,
          (unsigned long long)st->read_errors);
}

static void record_window(struct sink_stats *st, uint64_t now) {
  if (!st->win_start_ns) {
    st->win_start_ns = now;
    st->win_bytes = 0;
    return;
  }
  uint64_t dt_ns = now - st->win_start_ns;
  if (dt_ns >= 1000000000ull) {
    double mbps = (double)st->win_bytes * 8.0 / ((double)dt_ns / 1e3);
    if (!st->have_window) {
      st->min_window_mbps = mbps;
      st->max_window_mbps = mbps;
      st->have_window = 1;
    } else {
      if (mbps < st->min_window_mbps) st->min_window_mbps = mbps;
      if (mbps > st->max_window_mbps) st->max_window_mbps = mbps;
    }
    st->win_start_ns = now;
    st->win_bytes = 0;
  }
}

/* Returns 1 if an echo reply was prepared in echo_out (*echo_len set). */
static int handle_frame(struct sink_stats *st, const uint8_t *buf, size_t len,
                        uint64_t now, uint8_t *echo_out, size_t *echo_len) {
  *echo_len = 0;
  st->frames_total++;
  struct ps5disp_hdr h;
  enum ps5disp_parse_result rc = ps5disp_frame_check(buf, len, &h);
  switch (rc) {
    case PS5DISP_PARSE_OK:
      break;
    case PS5DISP_PARSE_MAGIC:
      st->bad_magic++;
      return 0;
    case PS5DISP_PARSE_CRC:
      st->bad_crc++;
      return 0;
    case PS5DISP_PARSE_SHORT:
      st->short_frames++;
      return 0;
    case PS5DISP_PARSE_LENGTH:
    case PS5DISP_PARSE_VERSION:
      st->bad_length++;
      return 0;
  }

  if (h.flags & PS5DISP_FLAG_ECHO_REQ) {
    size_t elen = ps5disp_frame_encode(
        echo_out, PS5DISP_XFER_SIZE, PS5DISP_FLAG_ECHO_REP, h.seq,
        h.timestamp_ns, buf + PS5DISP_HDR_SIZE, h.payload_len);
    if (elen > 0) {
      *echo_len = elen;
      return 1;
    }
    return 0;
  }
  if (h.flags & PS5DISP_FLAG_END_STREAM) {
    st->saw_eos = 1;
    return 0;
  }

  if (!st->first_frame_ns) {
    st->first_frame_ns = now;
    st->win_start_ns = now;
  } else if (now > st->last_frame_ns) {
    uint64_t gap = (now - st->last_frame_ns) / 1000ull;
    if (gap > UINT32_MAX) gap = UINT32_MAX;
    ps5disp_lat_add(&st->gap_us, (uint32_t)gap);
  }
  st->last_frame_ns = now;
  st->bytes += (uint64_t)len;
  st->win_bytes += (uint64_t)len;
  record_window(st, now);

  st->frames_ok++;
  ps5disp_seq_update(&st->seq, h.seq);
  return 0;
}

static int print_summary_and_gate(const struct sink_stats *st,
                                  uint64_t start_ns, uint64_t end_ns,
                                  int failed) {
  double wall_s = (double)(end_ns - start_ns) / 1e9;
  double active_s =
      (st->first_frame_ns && st->last_frame_ns > st->first_frame_ns)
          ? (double)(st->last_frame_ns - st->first_frame_ns) / 1e9
          : wall_s;
  double mbps = active_mbps(st);
  struct ps5disp_lat_summary gap;
  ps5disp_lat_summary(&st->gap_us, &gap);

  int pass = !failed && st->frames_ok > 0 && st->read_errors == 0 &&
             st->bad_magic == 0 && st->bad_crc == 0 && st->bad_length == 0 &&
             st->short_frames == 0 && st->seq.dropped == 0 &&
             st->seq.duplicate_or_reordered == 0 && mbps > 150.0;

  fprintf(stderr,
          "SUMMARY role=sink seconds=%.3f active_s=%.3f frames=%llu bytes=%llu "
          "mbps=%.2f min_mbps=%.2f max_mbps=%.2f dropped=%llu duplicate=%llu "
          "bad_magic=%llu bad_crc=%llu bad_length=%llu short=%llu "
          "read_errors=%llu echo_replied=%llu echo_dropped=%llu "
          "gap_p50_us=%u gap_p95_us=%u gap_p99_us=%u gap_max_us=%u\n",
          wall_s, active_s, (unsigned long long)st->frames_ok,
          (unsigned long long)st->bytes, mbps,
          st->have_window ? st->min_window_mbps : mbps,
          st->have_window ? st->max_window_mbps : mbps,
          (unsigned long long)st->seq.dropped,
          (unsigned long long)st->seq.duplicate_or_reordered,
          (unsigned long long)st->bad_magic, (unsigned long long)st->bad_crc,
          (unsigned long long)st->bad_length,
          (unsigned long long)st->short_frames,
          (unsigned long long)st->read_errors,
          (unsigned long long)st->echo_replied,
          (unsigned long long)st->echo_dropped, gap.p50_us, gap.p95_us,
          gap.p99_us, gap.max_us);
  fprintf(stderr, "GATE role=sink pass=%d throughput_mbps=%.2f\n", pass, mbps);
  return pass ? 0 : 1;
}

static int run_sim_loop(const struct options *opt) {
  int fd = -1;
  uint64_t wait_start = mono_ns();
  while (!g_stop) {
    fd = ps5disp_sim_connect(opt->sim_usb);
    if (fd >= 0) break;
    if (mono_ns() - wait_start > 10000000000ull) {
      LOG("connect sim-usb %s timed out: %s", opt->sim_usb, strerror(errno));
      return 1;
    }
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
  }
  if (fd < 0) return 1;

  struct ps5disp_sim_wire wire;
  ps5disp_sim_wire_init(&wire, fd);
  uint8_t *rx_buf = malloc(PS5DISP_XFER_SIZE);
  uint8_t *echo_buf = malloc(PS5DISP_XFER_SIZE);
  if (!rx_buf || !echo_buf) {
    free(rx_buf);
    free(echo_buf);
    ps5disp_sim_wire_close(&wire);
    return 1;
  }

  struct sink_stats st;
  memset(&st, 0, sizeof(st));
  ps5disp_seq_reset(&st.seq);
  ps5disp_lat_reset(&st.gap_us);

  uint64_t start = mono_ns();
  uint64_t last_report = start;
  int failed = 0;

  while (!g_stop) {
    struct pollfd fds[2];
    nfds_t nfds = 0;
    fds[nfds].fd = wire.fd;
    fds[nfds].events = POLLIN | (ps5disp_sim_wire_want_write(&wire) ? POLLOUT : 0);
    nfds++;
    if (g_sigpipe[0] >= 0) {
      fds[nfds].fd = g_sigpipe[0];
      fds[nfds].events = POLLIN;
      nfds++;
    }
    int pr = poll(fds, nfds, 100);
    if (pr < 0) {
      if (errno == EINTR) continue;
      st.read_errors++;
      failed = 1;
      break;
    }
    if (g_sigpipe[0] >= 0) {
      uint8_t drain[16];
      while (read(g_sigpipe[0], drain, sizeof(drain)) > 0) {
      }
    }
    if (g_stop) break;

    if (fds[0].revents & POLLOUT) {
      if (ps5disp_sim_wire_flush(&wire) < 0) {
        LOG("sim-usb TX error");
        break;
      }
    }
    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      for (;;) {
        int n = ps5disp_sim_wire_recv(&wire, rx_buf, PS5DISP_XFER_SIZE);
        if (n == 0) break;
        if (n < 0) {
          /* Peer EOF after receiving EOS is clean shutdown. */
          if (!st.saw_eos) {
            LOG("sim-usb closed");
          }
          goto done;
        }
        size_t echo_len = 0;
        uint64_t now = mono_ns();
        if (handle_frame(&st, rx_buf, (size_t)n, now, echo_buf, &echo_len)) {
          if (ps5disp_sim_wire_send_blocking(wire.fd, echo_buf,
                                             (uint32_t)echo_len, 2000) > 0) {
            st.echo_replied++;
          } else {
            st.echo_dropped++;
          }
        }
        if (opt->stop_on_eos && st.saw_eos) goto done;
      }
    }

    uint64_t now = mono_ns();
    if (opt->seconds > 0.0 && (double)(now - start) >= opt->seconds * 1e9)
      break;
    if (now - last_report >= 1000000000ull) {
      print_progress(&st, now, start, opt->quiet);
      last_report = now;
    }
  }

done:
  free(rx_buf);
  free(echo_buf);
  ps5disp_sim_wire_close(&wire);
  return print_summary_and_gate(&st, start, mono_ns(), failed);
}

static int run_ffs_worker(void *vctx, int notify_fd) {
  struct worker_ctx *wctx = (struct worker_ctx *)vctx;
  const struct options *opt = wctx->opt;
  struct ffs_gadget *g = wctx->g;

  make_signal_pipe();

  if (opt->sim_usb) {
    /* Allow guardian/configfs test with --sim-usb + --root. */
    if (!opt->no_gadget) {
      const char mark = 'M';
      ssize_t wn = write(notify_fd, &mark, 1);
      (void)wn;
      int ep0 = ffs_gadget_prepare(g);
      if (ep0 >= 0) close(ep0);
    }
    int rc = run_sim_loop(opt);
    close_signal_pipe();
    return rc;
  }

  const char mark = 'M';
  ssize_t wn = write(notify_fd, &mark, 1);
  (void)wn;

  int ep0 = ffs_gadget_prepare(g);
  if (ep0 < 0) {
    LOG("gadget prepare failed");
    close_signal_pipe();
    return 1;
  }
  if (ffs_gadget_write_descriptors(ep0) != 0) {
    close(ep0);
    close_signal_pipe();
    return 1;
  }
  int ep0_flags = fcntl(ep0, F_GETFL, 0);
  if (ep0_flags >= 0) fcntl(ep0, F_SETFL, ep0_flags | O_NONBLOCK);

  int ep_out = open_ep(g, "ep1", O_RDONLY);
  if (ep_out < 0) {
    LOG("open ep1 (bulk OUT) failed: %s", strerror(errno));
    close(ep0);
    close_signal_pipe();
    return 1;
  }
  int ep_in = open_ep(g, "ep2", O_WRONLY);
  if (ep_in < 0) {
    LOG("open ep2 (bulk IN) failed: %s", strerror(errno));
    close(ep_out);
    close(ep0);
    close_signal_pipe();
    return 1;
  }

  struct ffs_aio aio;
  if (ffs_aio_init(&aio, ep_out, ep_in, SINK_RX_SLOTS, SINK_TX_SLOTS,
                   PS5DISP_XFER_SIZE) != 0) {
    LOG("FunctionFS AIO init failed");
    close(ep_in);
    close(ep_out);
    close(ep0);
    close_signal_pipe();
    return 1;
  }

  if (ffs_gadget_link_and_bind(g) != 0) {
    LOG("link/bind failed");
    ffs_aio_destroy(&aio);
    close(ep_in);
    close(ep_out);
    close(ep0);
    close_signal_pipe();
    return 1;
  }

  uint8_t *echo_buf = malloc(PS5DISP_XFER_SIZE);
  if (!echo_buf) {
    ffs_aio_destroy(&aio);
    close(ep_in);
    close(ep_out);
    close(ep0);
    close_signal_pipe();
    return 1;
  }

  struct ffs_ep0_state ep0_st;
  memset(&ep0_st, 0, sizeof(ep0_st));
  int rx_armed = 0;

  struct sink_stats st;
  memset(&st, 0, sizeof(st));
  ps5disp_seq_reset(&st.seq);
  ps5disp_lat_reset(&st.gap_us);

  uint64_t start = mono_ns();
  uint64_t last_report = start;
  uint64_t last_rebind_ns = start;
  int rebind_tries = 0;
  int failed = 0;

  while (!g_stop) {
    /* Poll ONLY ep0, aio eventfd, and sigpipe — never ep1/ep2 directly. */
    struct pollfd fds[3];
    nfds_t nfds = 0;
    fds[nfds].fd = ep0;
    fds[nfds].events = POLLIN;
    nfds++;
    fds[nfds].fd = aio.efd;
    fds[nfds].events = POLLIN;
    nfds++;
    if (g_sigpipe[0] >= 0) {
      fds[nfds].fd = g_sigpipe[0];
      fds[nfds].events = POLLIN;
      nfds++;
    }

    int pr = poll(fds, nfds, 200);
    if (pr < 0) {
      if (errno == EINTR) continue;
      LOG("poll failed: %s", strerror(errno));
      st.read_errors++;
      failed = 1;
      break;
    }
    if (g_sigpipe[0] >= 0) {
      uint8_t drain[16];
      while (read(g_sigpipe[0], drain, sizeof(drain)) > 0) {
      }
    }
    if (g_stop) break;

    if (fds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
      int prev_enabled = ep0_st.enabled;
      if (ffs_ep0_drain(ep0, &ep0_st, opt->quiet) < 0) {
        st.read_errors++;
        failed = 1;
        break;
      }
      if (ep0_st.enabled && !rx_armed) {
        if (ffs_aio_arm_rx(&aio) == 0) {
          rx_armed = 1;
          LOG("armed %d AIO RX slots on ep1", SINK_RX_SLOTS);
        } else {
          st.read_errors++;
          failed = 1;
          break;
        }
      } else if (!ep0_st.enabled && prev_enabled && rx_armed) {
        LOG("host disabled/unbound interface; cancelling AIO");
        ffs_aio_cancel_all(&aio);
        rx_armed = 0;
      }
    }

    if (fds[1].revents & POLLIN) {
      struct ffs_aio_event evs[FFS_AIO_MAX_SLOTS * 2];
      int n = ffs_aio_reap(&aio, evs, FFS_AIO_MAX_SLOTS * 2);
      uint64_t now = mono_ns();
      for (int i = 0; i < n; ++i) {
        if (evs[i].is_tx) {
          if (evs[i].res < 0 && evs[i].res != -ESHUTDOWN &&
              evs[i].res != -ECANCELED) {
            LOG("AIO TX slot %d error=%lld", evs[i].slot,
                (long long)evs[i].res);
          }
          continue;
        }
        if (evs[i].res < 0) {
          if (evs[i].res == -ESHUTDOWN || evs[i].res == -ECANCELED ||
              evs[i].res == -ECONNRESET) {
            rx_armed = 0;
            continue;
          }
          LOG("AIO RX slot %d error=%lld", evs[i].slot, (long long)evs[i].res);
          st.read_errors++;
          continue;
        }
        if (evs[i].res > 0) {
          size_t echo_len = 0;
          if (handle_frame(&st, evs[i].rx_data, (size_t)evs[i].res, now,
                           echo_buf, &echo_len)) {
            int tslot = ffs_aio_find_free_tx(&aio);
            if (tslot >= 0 &&
                ffs_aio_submit_tx(&aio, tslot, echo_buf, echo_len) == 0) {
              st.echo_replied++;
            } else {
              st.echo_dropped++;
            }
          }
        }
        if (rx_armed && ep0_st.enabled) {
          if (ffs_aio_rearm_rx_slot(&aio, evs[i].slot) != 0) {
            st.read_errors++;
            failed = 1;
            break;
          }
        }
        if (opt->stop_on_eos && st.saw_eos) {
          g_stop = 1;
          break;
        }
      }
    }

    if (failed) break;
    uint64_t now = mono_ns();
    if (!ep0_st.enabled && ep0_st.unbound && rebind_tries < 6 &&
        now - last_rebind_ns >= 500000000ull) {
      if (ffs_gadget_rebind_if_empty(g) == 0) rebind_tries++;
      last_rebind_ns = now;
    }
    if (opt->seconds > 0.0 && (double)(now - start) >= opt->seconds * 1e9)
      break;
    if (now - last_report >= 1000000000ull) {
      print_progress(&st, now, start, opt->quiet);
      last_report = now;
    }
  }

  free(echo_buf);
  ffs_aio_destroy(&aio);
  close(ep_in);
  close(ep_out);
  close(ep0);
  close_signal_pipe();
  return print_summary_and_gate(&st, start, mono_ns(), failed);
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s [--seconds N] [--root PATH] [--service NAME] [--udc NAME]\n"
          "          [--sim-usb SOCK] [--no-gadget] [--stop-on-eos] [--quiet]\n",
          argv0);
}

int main(int argc, char **argv) {
  struct options opt;
  memset(&opt, 0, sizeof(opt));
  opt.root = PS5DISP_GADGET_ROOT;
  opt.service = PS5DISP_HAL_SERVICE;
  opt.seconds = 0.0;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
      opt.seconds = strtod(argv[++i], NULL);
    } else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
      opt.root = argv[++i];
    } else if (!strcmp(argv[i], "--service") && i + 1 < argc) {
      opt.service = argv[++i];
    } else if (!strcmp(argv[i], "--udc") && i + 1 < argc) {
      opt.udc = argv[++i];
    } else if (!strcmp(argv[i], "--sim-usb") && i + 1 < argc) {
      opt.sim_usb = argv[++i];
    } else if (!strcmp(argv[i], "--no-gadget")) {
      opt.no_gadget = 1;
    } else if (!strcmp(argv[i], "--stop-on-eos")) {
      opt.stop_on_eos = 1;
    } else if (!strcmp(argv[i], "--quiet")) {
      opt.quiet = 1;
    } else {
      usage(argv[0]);
      return 2;
    }
  }

  signal(SIGPIPE, SIG_IGN);

  if (opt.no_gadget) {
    if (!opt.sim_usb) {
      fprintf(stderr, "ps5disp-sink: --no-gadget requires --sim-usb\n");
      return 2;
    }
    make_signal_pipe();
    int rc = run_sim_loop(&opt);
    close_signal_pipe();
    return rc;
  }

  struct ffs_gadget g;
  memset(&g, 0, sizeof(g));
  if (opt.udc) ffs_gadget_set_udc_override(&g, opt.udc);
  if (ffs_gadget_snapshot(&g, opt.root, opt.service) != 0) {
    LOG("gadget snapshot failed");
    return 1;
  }

  struct worker_ctx wctx = {.opt = &opt, .g = &g};
  return ffs_gadget_run_with_guardian(&g, run_ffs_worker, &wctx);
}
