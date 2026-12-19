#include "ps5disp_proto.h"

#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BENCH_SLOTS 4
#define BENCH_XFER PS5DISP_XFER_SIZE
#define BENCH_HDR PS5DISP_HDR_SIZE
#define BENCH_PAYLOAD (BENCH_XFER - BENCH_HDR)

struct options {
  double seconds;
  double wait_seconds;
  const char *dev_path;
  int quiet;
};

struct found_dev {
  char path[256];
  uint8_t config_value;
  uint8_t interface_num;
  uint8_t ep_out_addr;
  uint8_t ep_out_num;
  uint8_t ep_in_addr;
  uint16_t ep_out_mps;
  uint16_t ep_in_mps;
  uint16_t vendor;
  uint16_t product;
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

static uint16_t rd16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int parse_config(const uint8_t *buf, size_t len, uint8_t *cfg_value,
                        uint8_t *iface_out, uint8_t *ep_out_addr,
                        uint16_t *ep_out_mps, uint8_t *ep_in_addr,
                        uint16_t *ep_in_mps) {
  size_t off = 0;
  int in_target = 0;
  int have_out = 0, have_in = 0, have_cfg = 0, have_iface = 0;
  uint8_t out_addr = 0, in_addr = 0;
  uint16_t out_mps = 0, in_mps = 0;
  uint8_t cfg = 0, iface = 0;

  while (off + 2 <= len) {
    uint8_t blen = buf[off];
    uint8_t btype = buf[off + 1];
    if (blen < 2 || off + blen > len) break;
    if (btype == UDESC_CONFIG && blen >= 9) {
      cfg = buf[off + 5];
      have_cfg = 1;
      in_target = 0;
    } else if (btype == UDESC_INTERFACE && blen >= 9) {
      uint8_t num = buf[off + 2];
      uint8_t alt = buf[off + 3];
      uint8_t nep = buf[off + 4];
      uint8_t cls = buf[off + 5];
      uint8_t sub = buf[off + 6];
      uint8_t proto = buf[off + 7];
      in_target = (alt == 0 && cls == 0xff && sub == 0x55 && proto == 0x01);
      if (in_target) {
        (void)nep;
        iface = num;
        have_iface = 1;
        have_out = have_in = 0;
      }
    } else if (btype == UDESC_ENDPOINT && blen >= 7 && in_target) {
      uint8_t addr = buf[off + 2];
      uint8_t attr = buf[off + 3];
      uint16_t mps = rd16(buf + off + 4);
      if ((attr & 0x03) != UE_BULK) {
        /* ignore non-bulk endpoints */
      } else if ((addr & 0x80) == 0) {
        out_addr = addr;
        out_mps = mps;
        have_out = 1;
      } else {
        in_addr = addr;
        in_mps = mps;
        have_in = 1;
      }
    }
    off += blen;
  }
  if (!have_cfg || !have_iface || !have_out || !have_in) return 0;
  *cfg_value = cfg;
  *iface_out = iface;
  *ep_out_addr = out_addr;
  *ep_out_mps = out_mps;
  *ep_in_addr = in_addr;
  *ep_in_mps = in_mps;
  return 1;
}

static int try_node(const char *path, struct found_dev *found, int verbose) {
  int fd = open(path, O_RDWR);
  if (fd < 0) return 0;

  struct usb_device_descriptor dd;
  memset(&dd, 0, sizeof(dd));
  if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) != 0) {
    close(fd);
    return 0;
  }

  int ncfg = dd.bNumConfigurations ? (int)dd.bNumConfigurations : 1;
  if (verbose) {
    fprintf(stderr,
            "ps5disp-bench: candidate %s vid=%04x pid=%04x configs=%d\n", path,
            (unsigned)rd16(dd.idVendor), (unsigned)rd16(dd.idProduct), ncfg);
  }

  for (int ci = 0; ci < ncfg && ci < 8; ++ci) {
    uint8_t head[9];
    memset(head, 0, sizeof(head));
    struct usb_gen_descriptor gd;
    memset(&gd, 0, sizeof(gd));
    gd.ugd_data = head;
    gd.ugd_maxlen = sizeof(head);
    gd.ugd_config_index = (uint8_t)ci;
    if (ioctl(fd, USB_GET_FULL_DESC, &gd) != 0) continue;
    uint16_t total = rd16(head + 2);
    if (total < sizeof(head) || total > 4096) continue;

    uint8_t *desc = malloc(total);
    if (!desc) continue;
    memset(desc, 0, total);
    memset(&gd, 0, sizeof(gd));
    gd.ugd_data = desc;
    gd.ugd_maxlen = total;
    gd.ugd_config_index = (uint8_t)ci;
    if (ioctl(fd, USB_GET_FULL_DESC, &gd) != 0) {
      free(desc);
      continue;
    }

    uint8_t cfg = 0, iface = 0, out_addr = 0, in_addr = 0;
    uint16_t out_mps = 0, in_mps = 0;
    int ok = parse_config(desc, total, &cfg, &iface, &out_addr, &out_mps,
                          &in_addr, &in_mps);
    free(desc);
    if (!ok) continue;

    memset(found, 0, sizeof(*found));
    snprintf(found->path, sizeof(found->path), "%s", path);
    found->config_value = cfg;
    found->interface_num = iface;
    found->ep_out_addr = out_addr;
    found->ep_out_num = (uint8_t)(out_addr & 0x0f);
    found->ep_in_addr = in_addr;
    found->ep_out_mps = out_mps;
    found->ep_in_mps = in_mps;
    found->vendor = rd16(dd.idVendor);
    found->product = rd16(dd.idProduct);

    struct usb_device_info info;
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, USB_GET_DEVICEINFO, &info) == 0) {
      fprintf(stderr,
              "ps5disp-bench: matched %s vendor=\"%s\" product=\"%s\" "
              "speed=%u\n",
              path, info.udi_vendor, info.udi_product, (unsigned)info.udi_speed);
    } else {
      fprintf(stderr, "ps5disp-bench: matched %s\n", path);
    }
    fprintf(stderr,
            "ps5disp-bench: config=%u iface=%u bulk_out=0x%02x(mps=%u) "
            "bulk_in=0x%02x(mps=%u)\n",
            (unsigned)cfg, (unsigned)iface, (unsigned)out_addr,
            (unsigned)out_mps, (unsigned)in_addr, (unsigned)in_mps);
    close(fd);
    return 1;
  }
  close(fd);
  return 0;
}

static void add_node(char nodes[][256], int *count, int max, const char *path) {
  for (int i = 0; i < *count; ++i) {
    if (!strcmp(nodes[i], path)) return;
  }
  if (*count >= max) return;
  snprintf(nodes[*count], 256, "%s", path);
  (*count)++;
}

static void scan_directory(char nodes[][256], int *count, int max,
                           const char *dirpath, int usb_dir) {
  DIR *dir = opendir(dirpath);
  if (!dir) return;
  struct dirent *de;
  while ((de = readdir(dir))) {
    const char *name = de->d_name;
    if (name[0] == '.') continue;
    int match = 0;
    if (usb_dir) {
      if (!strncmp(name, "ugen", 4) && strchr(name, '.')) match = 1;
      size_t nl = strlen(name);
      if (nl >= 5 && !strcmp(name + nl - 2, ".0")) {
        const char *d1 = strchr(name, '.');
        if (d1 && strchr(d1 + 1, '.')) match = 1;
      }
    } else {
      if (!strncmp(name, "ugen", 4) && strchr(name, '.')) match = 1;
    }
    if (!match) continue;
    char full[256];
    int n = snprintf(full, sizeof(full), "%s/%s", dirpath, name);
    if (n < 0 || (size_t)n >= sizeof(full)) continue;
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISCHR(st.st_mode)) continue;
    add_node(nodes, count, max, full);
  }
  closedir(dir);
}

static void scan_usbctl(char nodes[][256], int *count, int max) {
  int fd = open("/dev/usbctl", O_RDONLY);
  if (fd < 0) return;
  uint32_t start = 0;
  for (int page = 0; page < 8; ++page) {
    uint8_t buf[1024];
    memset(buf, 0, sizeof(buf));
    struct usb_read_dir rd;
    memset(&rd, 0, sizeof(rd));
    rd.urd_data = buf;
    rd.urd_startentry = start;
    rd.urd_maxlen = sizeof(buf);
    if (ioctl(fd, USB_READ_DIR, &rd) != 0) break;
    uint8_t *p = buf;
    int entries = 0;
    while (p + 2 <= buf + sizeof(buf) && p[0]) {
      uint8_t rec = p[0];
      if (rec < 2 || p + rec > buf + sizeof(buf)) break;
      const char *src = (const char *)(p + 1);
      if (!strncmp(src, "ugen", 4)) {
        char full[256];
        int n = snprintf(full, sizeof(full), "/dev/%s", src);
        if (n > 0 && (size_t)n < sizeof(full)) {
          struct stat st;
          if (stat(full, &st) == 0 && S_ISCHR(st.st_mode))
            add_node(nodes, count, max, full);
        }
      }
      p += rec;
      entries++;
    }
    if (!entries) break;
    start += (uint32_t)entries;
  }
  close(fd);
}

static int discover(struct found_dev *found, const struct options *opt) {
  char nodes[128][256];
  if (opt->dev_path) {
    if (try_node(opt->dev_path, found, !opt->quiet)) return 0;
    return -1;
  }
  uint64_t start = mono_ns();
  uint64_t limit = (uint64_t)(opt->wait_seconds * 1e9);
  int announced = 0;
  while (!g_stop) {
    int cnt = 0;
    memset(nodes, 0, sizeof(nodes));
    scan_directory(nodes, &cnt, 128, "/dev/usb", 1);
    scan_directory(nodes, &cnt, 128, "/dev", 0);
    scan_usbctl(nodes, &cnt, 128);
    if (!announced && !opt->quiet) {
      fprintf(stderr, "ps5disp-bench: scanning %d candidate node(s)\n", cnt);
      announced = 1;
    }
    for (int i = 0; i < cnt; ++i) {
      if (try_node(nodes[i], found, 0)) return 0;
    }
    if (mono_ns() - start >= limit) break;
    usleep(250 * 1000);
  }
  return -1;
}

static int submit_slot(int fd, struct usb_fs_endpoint *eps, int slot) {
  eps[slot].nFrames = 1;
  eps[slot].aFrames = 0;
  eps[slot].flags = USB_FS_FLAG_SINGLE_SHORT_OK;
  eps[slot].timeout = USB_FS_TIMEOUT_NONE;
  eps[slot].status = 0;
  struct usb_fs_start st;
  memset(&st, 0, sizeof(st));
  st.ep_index = (uint8_t)slot;
  if (ioctl(fd, USB_FS_START, &st) != 0) return -1;
  return 0;
}

static void fill_payload(uint8_t *buf) {
  uint32_t x = 0x9e3779b9u;
  for (uint32_t i = BENCH_HDR; i < BENCH_XFER; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    buf[i] = (uint8_t)(x & 0xffu);
  }
}

static void put_frame_header(uint8_t *buf, uint64_t seq, uint64_t now,
                             uint32_t crc) {
  struct ps5disp_hdr h;
  h.magic = PS5DISP_MAGIC;
  h.version = PS5DISP_VERSION;
  h.flags = PS5DISP_FLAG_NONE;
  h.seq = seq;
  h.payload_len = BENCH_PAYLOAD;
  h.crc32 = crc;
  h.timestamp_ns = now;
  ps5disp_hdr_encode(buf, &h);
}

static int run_bench(const struct found_dev *f, const struct options *opt) {
  int ctrl = open(f->path, O_RDWR);
  if (ctrl < 0) {
    fprintf(stderr, "ps5disp-bench: open control %s: %s\n", f->path,
            strerror(errno));
    return 1;
  }
  int data = open(f->path, O_RDWR);
  if (data < 0) {
    fprintf(stderr, "ps5disp-bench: open data %s: %s\n", f->path,
            strerror(errno));
    close(ctrl);
    return 1;
  }

  int active_cfg = 0;
  if (ioctl(ctrl, USB_GET_CONFIG, &active_cfg) != 0) {
    fprintf(stderr, "ps5disp-bench: USB_GET_CONFIG: %s\n", strerror(errno));
    close(data);
    close(ctrl);
    return 1;
  }
  if (active_cfg != (int)f->config_value) {
    int want = (int)f->config_value;
    if (ioctl(ctrl, USB_SET_CONFIG, &want) != 0) {
      fprintf(stderr, "ps5disp-bench: USB_SET_CONFIG(%d): %s\n", want,
              strerror(errno));
      close(data);
      close(ctrl);
      return 1;
    }
    fprintf(stderr, "ps5disp-bench: set configuration %d\n", want);
  }

  struct usb_fs_endpoint eps[BENCH_SLOTS];
  memset(eps, 0, sizeof(eps));
  struct usb_fs_init init;
  memset(&init, 0, sizeof(init));
  init.pEndpoints = eps;
  init.ep_index_max = BENCH_SLOTS;
  if (ioctl(data, USB_FS_INIT, &init) != 0) {
    fprintf(stderr, "ps5disp-bench: USB_FS_INIT: %s\n", strerror(errno));
    close(data);
    close(ctrl);
    return 1;
  }

  uint8_t *bufs[BENCH_SLOTS];
  void *frame_ptrs[BENCH_SLOTS][1];
  uint32_t frame_lens[BENCH_SLOTS][1];
  uint32_t frame_crc[BENCH_SLOTS];
  memset(bufs, 0, sizeof(bufs));
  int failed = 0;

  for (int i = 0; i < BENCH_SLOTS; ++i) {
    void *mem = NULL;
    if (posix_memalign(&mem, 4096, BENCH_XFER) != 0 || !mem) {
      fprintf(stderr, "ps5disp-bench: buffer allocation failed\n");
      failed = 1;
      break;
    }
    bufs[i] = mem;
    fill_payload(bufs[i]);
    frame_crc[i] = ps5disp_crc32(bufs[i] + BENCH_HDR, BENCH_PAYLOAD);
    frame_ptrs[i][0] = bufs[i];
    frame_lens[i][0] = BENCH_XFER;

    struct usb_fs_open op;
    memset(&op, 0, sizeof(op));
    op.max_bufsize = BENCH_XFER;
    op.max_frames = 1;
    op.ep_index = (uint8_t)i;
    op.ep_no = f->ep_out_num;
    if (ioctl(data, USB_FS_OPEN, &op) != 0) {
      fprintf(stderr, "ps5disp-bench: USB_FS_OPEN slot %d: %s\n", i,
              strerror(errno));
      failed = 1;
      break;
    }
    fprintf(stderr,
            "ps5disp-bench: slot %d open ep_no=%u max_bufsize=%u "
            "max_packet=%u max_frames=%u\n",
            i, (unsigned)f->ep_out_num, (unsigned)op.max_bufsize,
            (unsigned)op.max_packet_length, (unsigned)op.max_frames);
    if (op.max_bufsize < BENCH_XFER) {
      fprintf(stderr, "ps5disp-bench: slot %d buffer too small (%u < %u)\n", i,
              (unsigned)op.max_bufsize, (unsigned)BENCH_XFER);
      failed = 1;
      break;
    }
    eps[i].ppBuffer = frame_ptrs[i];
    eps[i].pLength = frame_lens[i];
  }

  int opened = 0;
  while (opened < BENCH_SLOTS && bufs[opened]) opened++;

  uint64_t seq = 0;
  if (!failed) {
    for (int i = 0; i < BENCH_SLOTS; ++i) {
      put_frame_header(bufs[i], seq++, mono_ns(), frame_crc[i]);
      if (submit_slot(data, eps, i) != 0) {
        fprintf(stderr, "ps5disp-bench: initial USB_FS_START slot %d: %s\n", i,
                strerror(errno));
        failed = 1;
        break;
      }
    }
  }

  uint64_t frames = 0, bytes = 0;
  uint64_t xfer_errors = 0, short_frames = 0, complete_errors = 0;
  uint64_t start_ns = mono_ns();
  uint64_t last_report = start_ns;
  int detached = 0;

  if (!failed) {
    fprintf(stderr,
            "ps5disp-bench: streaming %d slots x %u bytes for %.1fs\n",
            BENCH_SLOTS, (unsigned)BENCH_XFER, opt->seconds);
  }

  while (!failed && !g_stop) {
    struct pollfd pfd;
    pfd.fd = data;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 5);
    if (pr < 0) {
      if (errno == EINTR) continue;
      fprintf(stderr, "ps5disp-bench: poll: %s\n", strerror(errno));
      detached = 1;
      break;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      fprintf(stderr, "ps5disp-bench: device poll revents=0x%x\n",
              (unsigned)pfd.revents);
      detached = 1;
      break;
    }

    for (;;) {
      struct usb_fs_complete c;
      memset(&c, 0, sizeof(c));
      if (ioctl(data, USB_FS_COMPLETE, &c) != 0) {
        if (errno == EBUSY) break;
        if (errno == EINTR) continue;
        fprintf(stderr, "ps5disp-bench: USB_FS_COMPLETE: %s\n",
                strerror(errno));
        complete_errors++;
        detached = 1;
        break;
      }
      if (c.ep_index >= BENCH_SLOTS) {
        fprintf(stderr, "ps5disp-bench: bad ep_index %u\n",
                (unsigned)c.ep_index);
        xfer_errors++;
        continue;
      }
      int slot = c.ep_index;
      if (eps[slot].status != 0) {
        fprintf(stderr, "ps5disp-bench: slot %d transfer status=%d\n", slot,
                eps[slot].status);
        xfer_errors++;
        failed = 1;
        break;
      }
      uint32_t actual = frame_lens[slot][0];
      if (actual != BENCH_XFER) {
        short_frames++;
        fprintf(stderr, "ps5disp-bench: slot %d short actual=%u\n", slot,
                (unsigned)actual);
      }
      frames++;
      bytes += actual;

      put_frame_header(bufs[slot], seq++, mono_ns(), frame_crc[slot]);
      frame_lens[slot][0] = BENCH_XFER;
      if (submit_slot(data, eps, slot) != 0) {
        fprintf(stderr, "ps5disp-bench: USB_FS_START slot %d: %s\n", slot,
                strerror(errno));
        xfer_errors++;
        failed = 1;
        break;
      }
    }
    if (detached) break;

    uint64_t now = mono_ns();
    if (now - last_report >= 1000000000ull) {
      double elapsed = (double)(now - start_ns) / 1e9;
      double mbps = elapsed > 0.0 ? (double)bytes * 8.0 / (elapsed * 1e6) : 0.0;
      if (!opt->quiet) {
        fprintf(stderr,
                "ps5disp-bench: t=%.1fs frames=%llu mbps=%.2f errors=%llu\n",
                elapsed, (unsigned long long)frames, mbps,
                (unsigned long long)xfer_errors);
      }
      last_report = now;
    }
    if ((double)(now - start_ns) >= opt->seconds * 1e9) break;
  }

  uint64_t end_ns = mono_ns();
  double elapsed = (double)(end_ns - start_ns) / 1e9;
  double mbps = elapsed > 0.0 ? (double)bytes * 8.0 / (elapsed * 1e6) : 0.0;

  for (int i = 0; i < opened; ++i) {
    struct usb_fs_stop stop;
    memset(&stop, 0, sizeof(stop));
    stop.ep_index = (uint8_t)i;
    ioctl(data, USB_FS_STOP, &stop);
  }
  for (int i = 0; i < opened; ++i) {
    struct usb_fs_close cl;
    memset(&cl, 0, sizeof(cl));
    cl.ep_index = (uint8_t)i;
    ioctl(data, USB_FS_CLOSE, &cl);
  }
  struct usb_fs_uninit uninit;
  memset(&uninit, 0, sizeof(uninit));
  ioctl(data, USB_FS_UNINIT, &uninit);
  for (int i = 0; i < opened; ++i) free(bufs[i]);
  close(data);
  close(ctrl);

  int pass = !failed && !detached && frames > 0 && xfer_errors == 0 &&
             short_frames == 0 && complete_errors == 0 && !g_stop &&
             mbps > 150.0;
  fprintf(stderr,
          "SUMMARY role=bench seconds=%.3f frames=%llu bytes=%llu mbps=%.2f "
          "xfer_errors=%llu short=%llu complete_errors=%llu detached=%d\n",
          elapsed, (unsigned long long)frames, (unsigned long long)bytes, mbps,
          (unsigned long long)xfer_errors, (unsigned long long)short_frames,
          (unsigned long long)complete_errors, detached);
  fprintf(stderr, "GATE role=bench pass=%d throughput_mbps=%.2f\n", pass,
          mbps);
  return pass ? 0 : 1;
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s [--seconds N] [--wait N] [--dev PATH] [--quiet]\n",
          argv0);
}

int main(int argc, char **argv) {
  struct options opt;
  memset(&opt, 0, sizeof(opt));
  opt.seconds = 300.0;
  opt.wait_seconds = 20.0;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
      opt.seconds = strtod(argv[++i], NULL);
    } else if (!strcmp(argv[i], "--wait") && i + 1 < argc) {
      opt.wait_seconds = strtod(argv[++i], NULL);
    } else if (!strcmp(argv[i], "--dev") && i + 1 < argc) {
      opt.dev_path = argv[++i];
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

  struct found_dev found;
  memset(&found, 0, sizeof(found));
  if (discover(&found, &opt) != 0) {
    fprintf(stderr,
            "ps5disp-bench: no USB device with interface FF:55:01 found\n");
    return 1;
  }
  return run_bench(&found, &opt);
}
