#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ffs_gadget.h"
#include <linux/usb/functionfs.h>
#include "ps5disp_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ps5disp-sink: " fmt "\n", ##__VA_ARGS__)

struct options {
  const char *root;
  const char *service;
  double seconds;
  int quiet;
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
  struct ps5disp_seq_stats seq;
};

static volatile sig_atomic_t g_stop;
static int g_sigpipe[2] = {-1, -1};
static int g_quiet_global;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
  uint8_t b = 1;
  ssize_t n = write(g_sigpipe[1], &b, 1);
  (void)n;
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
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
}

static int open_ep(const struct ffs_gadget *g, const char *name, int flags) {
  char path[512];
  int n = snprintf(path, sizeof(path), "%s/%s", g->mountpoint, name);
  if (n < 0 || (size_t)n >= sizeof(path)) return -1;
  return open(path, flags | O_CLOEXEC);
}

static void handle_ep0_event(int ep0, const struct usb_functionfs_event *ev) {
  switch (ev->type) {
    case FUNCTIONFS_BIND:
      if (!g_quiet_global) LOG("ep0: bind");
      break;
    case FUNCTIONFS_UNBIND:
      LOG("ep0: unbind");
      break;
    case FUNCTIONFS_ENABLE:
      LOG("ep0: enable (host configured interface)");
      break;
    case FUNCTIONFS_DISABLE:
      LOG("ep0: disable");
      break;
    case FUNCTIONFS_SUSPEND:
      LOG("ep0: suspend");
      break;
    case FUNCTIONFS_RESUME:
      LOG("ep0: resume");
      break;
    case FUNCTIONFS_SETUP: {
      uint8_t type = ev->u.setup.bRequestType;
      LOG("ep0: setup type=%02x req=%02x val=%04x idx=%04x len=%04x",
          type, ev->u.setup.bRequest, ev->u.setup.wValue,
          ev->u.setup.wIndex, ev->u.setup.wLength);
      char dummy;
      if (type & 0x80) {
        /* IN setup without a handler: read() on ep0 stalls it. */
        ssize_t n = read(ep0, &dummy, 0);
        (void)n;
      } else {
        /* OUT setup without a handler: write() on ep0 stalls it. */
        ssize_t n = write(ep0, &dummy, 0);
        (void)n;
      }
      break;
    }
    default:
      LOG("ep0: unknown event %u", ev->type);
      break;
  }
}

static void print_progress(const struct sink_stats *st, double elapsed,
                           int quiet) {
  if (quiet) return;
  double mbps =
      elapsed > 0.0 ? (double)st->bytes * 8.0 / (elapsed * 1e6) : 0.0;
  fprintf(stderr,
          "ps5disp-sink: t=%.1fs frames=%llu mbps=%.2f dropped=%llu "
          "bad_magic=%llu bad_crc=%llu bad_len=%llu short=%llu errs=%llu\n",
          elapsed, (unsigned long long)st->frames_ok, mbps,
          (unsigned long long)st->seq.dropped,
          (unsigned long long)st->bad_magic,
          (unsigned long long)st->bad_crc,
          (unsigned long long)st->bad_length,
          (unsigned long long)st->short_frames,
          (unsigned long long)st->read_errors);
}

static int process_frame(struct sink_stats *st, const uint8_t *buf,
                         size_t len) {
  st->frames_total++;
  struct ps5disp_hdr h;
  enum ps5disp_parse_result rc = ps5disp_frame_check(buf, len, &h);
  switch (rc) {
    case PS5DISP_PARSE_OK:
      st->frames_ok++;
      ps5disp_seq_update(&st->seq, h.seq);
      return 0;
    case PS5DISP_PARSE_MAGIC:
      st->bad_magic++;
      return -1;
    case PS5DISP_PARSE_CRC:
      st->bad_crc++;
      return -1;
    case PS5DISP_PARSE_SHORT:
      st->short_frames++;
      return -1;
    case PS5DISP_PARSE_LENGTH:
    case PS5DISP_PARSE_VERSION:
      st->bad_length++;
      return -1;
  }
  st->bad_length++;
  return -1;
}

static int worker(const struct options *opt, struct ffs_gadget *g,
                  int notify_fd) {
  g_quiet_global = opt->quiet;
  make_signal_pipe();

  const char mark = 'M';
  ssize_t wn = write(notify_fd, &mark, 1);
  (void)wn;

  int ep0 = ffs_gadget_prepare(g);
  if (ep0 < 0) {
    LOG("gadget prepare failed");
    return 1;
  }
  if (ffs_gadget_write_descriptors(ep0) != 0) {
    close(ep0);
    return 1;
  }
  int ep_out = open_ep(g, "ep1", O_RDONLY);
  if (ep_out < 0) {
    LOG("open ep1 (bulk OUT) failed: %s", strerror(errno));
    close(ep0);
    return 1;
  }
  int ep_in = open_ep(g, "ep2", O_WRONLY);
  if (ep_in < 0) {
    LOG("open ep2 (bulk IN) failed: %s", strerror(errno));
    close(ep_out);
    close(ep0);
    return 1;
  }
  if (ffs_gadget_link_and_bind(g) != 0) {
    LOG("link/bind failed");
    close(ep_in);
    close(ep_out);
    close(ep0);
    return 1;
  }

  uint8_t *buf = malloc(PS5DISP_XFER_SIZE);
  if (!buf) {
    LOG("out of memory");
    close(ep_in);
    close(ep_out);
    close(ep0);
    return 1;
  }

  struct sink_stats st;
  memset(&st, 0, sizeof(st));
  ps5disp_seq_reset(&st.seq);

  uint64_t start = mono_ns();
  uint64_t last_report = start;
  int exit_code = 0;
  int failed = 0;

  while (!g_stop) {
    struct pollfd fds[3];
    nfds_t nfds = 0;
    fds[nfds].fd = ep0;
    fds[nfds].events = POLLIN;
    nfds++;
    fds[nfds].fd = ep_out;
    fds[nfds].events = POLLIN;
    nfds++;
    if (g_sigpipe[0] >= 0) {
      fds[nfds].fd = g_sigpipe[0];
      fds[nfds].events = POLLIN;
      nfds++;
    }

    int pr = poll(fds, nfds, 250);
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

    for (nfds_t i = 0; i < nfds; ++i) {
      if (!(fds[i].revents & (POLLIN | POLLERR | POLLHUP))) continue;
      if (fds[i].fd == ep0) {
        struct usb_functionfs_event ev;
        memset(&ev, 0, sizeof(ev));
        ssize_t n = read(ep0, &ev, sizeof(ev));
        if (n == (ssize_t)sizeof(ev))
          handle_ep0_event(ep0, &ev);
        else if (n < 0 && errno != EINTR && errno != EAGAIN)
          LOG("ep0 read: %s", strerror(errno));
      } else if (fds[i].fd == ep_out) {
        if (fds[i].revents & POLLERR) {
          LOG("bulk OUT endpoint error");
          st.read_errors++;
          failed = 1;
          break;
        }
        ssize_t n = read(ep_out, buf, PS5DISP_XFER_SIZE);
        if (n < 0) {
          if (errno == EINTR) continue;
          LOG("bulk OUT read failed (event: %s)", strerror(errno));
          st.read_errors++;
          failed = 1;
          break;
        }
        if (n > 0) {
          st.bytes += (uint64_t)n;
          process_frame(&st, buf, (size_t)n);
        }
      }
    }
    if (failed) break;

    uint64_t now = mono_ns();
    if (opt->seconds > 0.0 && (double)(now - start) >= opt->seconds * 1e9)
      break;
    if (now - last_report >= 1000000000ull) {
      print_progress(&st, (double)(now - start) / 1e9, opt->quiet);
      last_report = now;
    }
  }

  uint64_t end = mono_ns();
  double elapsed = (double)(end - start) / 1e9;
  double mbps = elapsed > 0.0 ? (double)st.bytes * 8.0 / (elapsed * 1e6) : 0.0;
  int pass = st.frames_ok > 0 && st.read_errors == 0 && st.bad_magic == 0 &&
             st.bad_crc == 0 && st.bad_length == 0 && st.short_frames == 0 &&
             st.seq.dropped == 0 && st.seq.duplicate_or_reordered == 0 &&
             mbps > 150.0;

  fprintf(stderr,
          "SUMMARY role=sink seconds=%.3f frames=%llu bytes=%llu mbps=%.2f "
          "dropped=%llu duplicate=%llu bad_magic=%llu bad_crc=%llu "
          "bad_length=%llu short=%llu read_errors=%llu\n",
          elapsed, (unsigned long long)st.frames_ok,
          (unsigned long long)st.bytes, mbps,
          (unsigned long long)st.seq.dropped,
          (unsigned long long)st.seq.duplicate_or_reordered,
          (unsigned long long)st.bad_magic, (unsigned long long)st.bad_crc,
          (unsigned long long)st.bad_length,
          (unsigned long long)st.short_frames,
          (unsigned long long)st.read_errors);
  fprintf(stderr, "GATE role=sink pass=%d throughput_mbps=%.2f\n", pass,
          mbps);

  if (failed || !pass) exit_code = 1;
  free(buf);
  close(ep_in);
  close(ep_out);
  close(ep0);
  return exit_code;
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s [--seconds N] [--root PATH] [--service NAME] [--quiet]\n",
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
    } else if (!strcmp(argv[i], "--quiet")) {
      opt.quiet = 1;
    } else {
      usage(argv[0]);
      return 2;
    }
  }

  signal(SIGPIPE, SIG_IGN);

  struct ffs_gadget g;
  if (ffs_gadget_snapshot(&g, opt.root, opt.service) != 0) {
    LOG("gadget snapshot failed");
    return 1;
  }

  int notify[2];
  if (pipe(notify) != 0) {
    perror("pipe");
    return 1;
  }

  pid_t pid = fork();
  if (pid < 0) {
    perror("fork");
    return 1;
  }
  if (pid > 0) {
    /* Guardian: never dies on terminal signals before restoring the gadget. */
    close(notify[1]);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    int modified = 0;
    char c;
    while (read(notify[0], &c, 1) > 0) {
      if (c == 'M') modified = 1;
    }
    close(notify[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (modified) ffs_gadget_restore(&g);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
    return 1;
  }

  close(notify[0]);
  int rc = worker(&opt, &g, notify[1]);
  close(notify[1]);
  _exit(rc);
}
