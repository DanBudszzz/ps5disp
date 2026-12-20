/*
 * ps5disp_direct_daemon — Path B FunctionFS AIO <-> 127.0.0.1:47950 TCP bridge.
 *
 * Runs as root (under the existing crash-safe ffs_gadget guardian) and streams
 * raw "PS5V" records from ep1 directly to the unprivileged Ps5DispDirect.apk
 * viewer over loopback TCP (127.0.0.1:47950, TCP_NODELAY, 4 MiB buffers),
 * avoiding Android SELinux untrusted_app -> ksu unix_stream_socket denials.
 */

#include "ps5disp_direct_proto.h"
#include "dualsense_hidraw.h"
#include "ffs_aio.h"
#include "ffs_gadget.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ps5disp-direct-d: " fmt "\n", ##__VA_ARGS__)
#define CLIENT_TX_RING_CAP (2u * 1024u * 1024u)
#define SILICON_TCP_LOW_LAT_PATH "/proc/sys/net/ipv4/tcp_low_latency"
#define SILICON_CPU4_MIN_FREQ_PATH "/sys/devices/system/cpu/cpu4/cpufreq/scaling_min_freq"
#define SILICON_CPU4_MAX_FREQ_PATH "/sys/devices/system/cpu/cpu4/cpufreq/scaling_max_freq"
#define SILICON_CPU4_AVAIL_FREQ_PATH "/sys/devices/system/cpu/cpu4/cpufreq/scaling_available_frequencies"
#define SILICON_CPU4_BOOST_FREQ "1900800"
#define SILICON_CPU0_MIN_FREQ_PATH "/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq"
#define SILICON_CPU0_MAX_FREQ_PATH "/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq"
#define SILICON_CPU0_AVAIL_FREQ_PATH "/sys/devices/system/cpu/cpu0/cpufreq/scaling_available_frequencies"
#define SILICON_CPU0_BOOST_FREQ "1324800"

struct silicon_tune {
  int saved_tcp_low_lat;
  int have_tcp_low_lat;
  char saved_cpu4_min[32];
  char boost_cpu4_freq[32];
  int have_cpu4_min;
  int cpu4_boosted;
  char saved_cpu0_min[32];
  char boost_cpu0_freq[32];
  int have_cpu0_min;
  int cpu0_boosted;
  pid_t irqbal_pid;
  int irqbal_paused;
  int streaming_want;
  int irq_dwc3;
  int irq_vidc;
  char saved_dwc3_aff[32];
  int have_dwc3_aff;
  char saved_vidc_aff[32];
  int have_vidc_aff;
  long ncpus;
  uint64_t last_refresh_ns;
};

static int read_sys_str(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, cap - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = '\0';
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
    buf[--n] = '\0';
  }
  return (int)n;
}

static int write_sys_str(const char *path, const char *val) {
  int fd = open(path, O_WRONLY);
  if (fd < 0) return -1;
  size_t len = strlen(val);
  ssize_t w = write(fd, val, len);
  close(fd);
  return (w == (ssize_t)len) ? 0 : -1;
}

static int pin_pid_mask(pid_t pid, unsigned int mask) {
  cpu_set_t set;
  CPU_ZERO(&set);
  for (int i = 0; i < 32; ++i) {
    if (mask & (1u << i)) CPU_SET(i, &set);
  }
  return sched_setaffinity(pid, sizeof(set), &set);
}

static int find_irq_by_name(const char *needle) {
  FILE *f = fopen("/proc/interrupts", "r");
  if (!f) return -1;
  char line[512];
  int found = -1;
  while (fgets(line, sizeof(line), f)) {
    if (strstr(line, needle) == NULL) continue;
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (!isdigit((unsigned char)*p)) continue;
    char *colon = strchr(p, ':');
    if (!colon) continue;
    int irq = (int)strtol(p, NULL, 10);
    if (irq > 0) {
      found = irq;
      break;
    }
  }
  fclose(f);
  return found;
}

static int find_comm_pid(const char *match, int prefix_match) {
  DIR *dir = opendir("/proc");
  if (!dir) return -1;
  struct dirent *de;
  int found = -1;
  size_t mlen = strlen(match);
  while ((de = readdir(dir)) != NULL) {
    if (!isdigit((unsigned char)de->d_name[0])) continue;
    char path[96], comm[64];
    snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
    if (read_sys_str(path, comm, sizeof(comm)) <= 0) continue;
    if (prefix_match ? (strncmp(comm, match, mlen) == 0) : (strcmp(comm, match) == 0)) {
      found = (int)strtol(de->d_name, NULL, 10);
      break;
    }
  }
  closedir(dir);
  return found;
}

static int find_cmdline_pid(const char *needle) {
  DIR *dir = opendir("/proc");
  if (!dir) return -1;
  struct dirent *de;
  int found = -1;
  while ((de = readdir(dir)) != NULL) {
    if (!isdigit((unsigned char)de->d_name[0])) continue;
    char path[96], cmd[256];
    snprintf(path, sizeof(path), "/proc/%s/cmdline", de->d_name);
    int fd = open(path, O_RDONLY);
    if (fd < 0) continue;
    ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
    close(fd);
    if (n <= 0) continue;
    for (ssize_t i = 0; i < n; ++i) {
      if (cmd[i] == '\0') cmd[i] = ' ';
    }
    cmd[n] = '\0';
    if (strstr(cmd, needle) != NULL) {
      found = (int)strtol(de->d_name, NULL, 10);
      break;
    }
  }
  closedir(dir);
  return found;
}

static void pin_process_tasks(pid_t pid, unsigned int mask, int *pinned_out) {
  char tpath[96];
  snprintf(tpath, sizeof(tpath), "/proc/%d/task", (int)pid);
  DIR *dir = opendir(tpath);
  if (!dir) return;
  struct dirent *de;
  int count = 0;
  while ((de = readdir(dir)) != NULL) {
    if (!isdigit((unsigned char)de->d_name[0])) continue;
    pid_t tid = (pid_t)strtol(de->d_name, NULL, 10);
    if (pin_pid_mask(tid, mask) == 0) count++;
  }
  closedir(dir);
  if (pinned_out) *pinned_out = count;
}

static void silicon_tune_irq(int irq, const char *hex_aff, unsigned int cpu_mask,
                             int rt_prio, char *saved_aff, size_t saved_cap,
                             int *have_saved, int *tid_out) {
  if (tid_out) *tid_out = -1;
  if (irq <= 0) return;
  char path[96];
  snprintf(path, sizeof(path), "/proc/irq/%d/smp_affinity", irq);
  if (have_saved && !*have_saved && saved_aff && saved_cap > 0) {
    if (read_sys_str(path, saved_aff, saved_cap) > 0) *have_saved = 1;
  }
  write_sys_str(path, hex_aff);
  char needle[32];
  snprintf(needle, sizeof(needle), "irq/%d-", irq);
  int tid = find_comm_pid(needle, 1);
  if (tid > 0) {
    pin_pid_mask((pid_t)tid, cpu_mask);
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = rt_prio;
    sched_setscheduler((pid_t)tid, SCHED_FIFO, &sp);
    if (tid_out) *tid_out = tid;
  }
}

static void pin_app_ps5_threads(unsigned int mask) {
  int app_pid = find_cmdline_pid("com.ps5disp.direct");
  if (app_pid <= 0) return;
  char tpath[96];
  snprintf(tpath, sizeof(tpath), "/proc/%d/task", app_pid);
  DIR *dir = opendir(tpath);
  if (!dir) return;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    if (!isdigit((unsigned char)de->d_name[0])) continue;
    char cpath[128], comm[64];
    snprintf(cpath, sizeof(cpath), "%s/%s/comm", tpath, de->d_name);
    if (read_sys_str(cpath, comm, sizeof(comm)) <= 0) continue;
    if (strncmp(comm, "ps5-", 4) == 0) {
      pid_t tid = (pid_t)strtol(de->d_name, NULL, 10);
      pin_pid_mask(tid, mask);
    }
  }
  closedir(dir);
}

static void pick_boost_freq(const char *avail_path, const char *max_path,
                            const char *preferred, int pct_num, int pct_den,
                            char *out, size_t out_cap) {
  snprintf(out, out_cap, "%s", preferred);
  char avail[512], maxb[32];
  if (read_sys_str(avail_path, avail, sizeof(avail)) > 0 &&
      strstr(avail, preferred) == NULL &&
      read_sys_str(max_path, maxb, sizeof(maxb)) > 0) {
    long target = (strtol(maxb, NULL, 10) * pct_num) / pct_den;
    long best = 0, best_diff = 0x7fffffffL;
    char *p = avail;
    while (*p) {
      while (*p == ' ' || *p == '\t') p++;
      if (!isdigit((unsigned char)*p)) break;
      long f = strtol(p, &p, 10);
      long diff = (f >= target) ? (f - target) : (target - f);
      if (best == 0 || diff < best_diff) {
        best = f;
        best_diff = diff;
      }
    }
    if (best > 0) snprintf(out, out_cap, "%ld", best);
  }
}

static void irqbalance_set_paused(struct silicon_tune *st, int pause) {
  if (pause) {
    if (st->irqbal_paused) return;
    int pid = find_comm_pid("msm_irqbalance", 0);
    if (pid > 0 && kill((pid_t)pid, SIGSTOP) == 0) {
      st->irqbal_pid = (pid_t)pid;
      st->irqbal_paused = 1;
      LOG("silicon tune: paused msm_irqbalance pid=%d", pid);
    }
  } else {
    if (!st->irqbal_paused) return;
    pid_t p = st->irqbal_pid > 0 ? st->irqbal_pid
                                 : (pid_t)find_comm_pid("msm_irqbalance", 0);
    if (p > 0) {
      kill(p, SIGCONT);
      LOG("silicon tune: resumed msm_irqbalance pid=%d", (int)p);
    }
    st->irqbal_paused = 0;
    st->irqbal_pid = 0;
  }
}

static void silicon_tune_refresh(struct silicon_tune *st, uint64_t now_ns);

static void silicon_tune_init(struct silicon_tune *st) {
  memset(st, 0, sizeof(*st));
  st->irq_dwc3 = -1;
  st->irq_vidc = -1;
  st->ncpus = sysconf(_SC_NPROCESSORS_CONF);

  /* Self-pin daemon worker to big cores 4..7, SCHED_FIFO 50, mlockall. */
  if (st->ncpus >= 8) {
    pin_pid_mask(0, 0xf0u);
  }
  struct sched_param sp;
  memset(&sp, 0, sizeof(sp));
  sp.sched_priority = 50;
  int fifo_rc = sched_setscheduler(0, SCHED_FIFO, &sp);
  int mlock_rc = mlockall(MCL_CURRENT | MCL_FUTURE);

  /* Save & enable tcp_low_latency=1 */
  char buf[32];
  if (read_sys_str(SILICON_TCP_LOW_LAT_PATH, buf, sizeof(buf)) > 0) {
    st->saved_tcp_low_lat = (int)strtol(buf, NULL, 10);
    st->have_tcp_low_lat = 1;
    write_sys_str(SILICON_TCP_LOW_LAT_PATH, "1");
  }

  /* Save cpu4 & cpu0 scaling_min_freq & pick optimal boost freqs dynamically. */
  if (read_sys_str(SILICON_CPU4_MIN_FREQ_PATH, st->saved_cpu4_min,
                   sizeof(st->saved_cpu4_min)) > 0) {
    st->have_cpu4_min = 1;
    pick_boost_freq(SILICON_CPU4_AVAIL_FREQ_PATH, SILICON_CPU4_MAX_FREQ_PATH,
                    SILICON_CPU4_BOOST_FREQ, 8, 10,
                    st->boost_cpu4_freq, sizeof(st->boost_cpu4_freq));
  }
  if (read_sys_str(SILICON_CPU0_MIN_FREQ_PATH, st->saved_cpu0_min,
                   sizeof(st->saved_cpu0_min)) > 0) {
    st->have_cpu0_min = 1;
    pick_boost_freq(SILICON_CPU0_AVAIL_FREQ_PATH, SILICON_CPU0_MAX_FREQ_PATH,
                    SILICON_CPU0_BOOST_FREQ, 68, 100,
                    st->boost_cpu0_freq, sizeof(st->boost_cpu0_freq));
  }

  st->irq_dwc3 = find_irq_by_name("dwc3");
  st->irq_vidc = find_irq_by_name("msm-vidc");
  int dwc3_tid = -1, vidc_tid = -1, hwcodec_tasks = 0;
  if (st->ncpus >= 8) {
    silicon_tune_irq(st->irq_dwc3, "10", 0x10u, 55, st->saved_dwc3_aff,
                     sizeof(st->saved_dwc3_aff), &st->have_dwc3_aff, &dwc3_tid);
    silicon_tune_irq(st->irq_vidc, "20", 0x20u, 52, st->saved_vidc_aff,
                     sizeof(st->saved_vidc_aff), &st->have_vidc_aff, &vidc_tid);
    int hw_pid = find_cmdline_pid("media.hwcodec");
    if (hw_pid > 0) pin_process_tasks((pid_t)hw_pid, 0xf0u, &hwcodec_tasks);
  }
  LOG("silicon tune: ncpu=%ld fifo_rc=%d mlock_rc=%d dwc3_irq=%d(tid=%d->cpu4) "
      "vidc_irq=%d(tid=%d->cpu5) hwcodec_pinned=%d tcp_ll=1 cpu4_saved=%s cpu0_saved=%s",
      st->ncpus, fifo_rc, mlock_rc, st->irq_dwc3, dwc3_tid,
      st->irq_vidc, vidc_tid, hwcodec_tasks,
      st->have_cpu4_min ? st->saved_cpu4_min : "n/a",
      st->have_cpu0_min ? st->saved_cpu0_min : "n/a");
}

static void silicon_tune_set_streaming(struct silicon_tune *st, int active) {
  st->streaming_want = active ? 1 : 0;
  if (active) {
    irqbalance_set_paused(st, 1);
    if (st->have_cpu4_min && !st->cpu4_boosted) {
      const char *bf = st->boost_cpu4_freq[0] ? st->boost_cpu4_freq : SILICON_CPU4_BOOST_FREQ;
      if (write_sys_str(SILICON_CPU4_MIN_FREQ_PATH, bf) == 0) {
        st->cpu4_boosted = 1;
        LOG("silicon tune: cpu4 scaling_min_freq boosted -> %s", bf);
      }
    }
    if (st->have_cpu0_min && !st->cpu0_boosted) {
      const char *bf0 = st->boost_cpu0_freq[0] ? st->boost_cpu0_freq : SILICON_CPU0_BOOST_FREQ;
      if (write_sys_str(SILICON_CPU0_MIN_FREQ_PATH, bf0) == 0) {
        st->cpu0_boosted = 1;
        LOG("silicon tune: cpu0 scaling_min_freq boosted -> %s", bf0);
      }
    }
    st->last_refresh_ns = 0;
    silicon_tune_refresh(st, 0);
  } else {
    if (st->have_cpu4_min && st->cpu4_boosted) {
      if (write_sys_str(SILICON_CPU4_MIN_FREQ_PATH, st->saved_cpu4_min) == 0) {
        st->cpu4_boosted = 0;
        LOG("silicon tune: cpu4 scaling_min_freq restored -> %s", st->saved_cpu4_min);
      }
    }
    if (st->have_cpu0_min && st->cpu0_boosted) {
      if (write_sys_str(SILICON_CPU0_MIN_FREQ_PATH, st->saved_cpu0_min) == 0) {
        st->cpu0_boosted = 0;
        LOG("silicon tune: cpu0 scaling_min_freq restored -> %s", st->saved_cpu0_min);
      }
    }
    irqbalance_set_paused(st, 0);
  }
}

static void silicon_tune_refresh(struct silicon_tune *st, uint64_t now_ns) {
  if (st->ncpus < 8) return;
  uint64_t interval_ns = st->streaming_want ? 2000000000ull : 5000000000ull;
  if (now_ns != 0 && st->last_refresh_ns != 0 && now_ns - st->last_refresh_ns < interval_ns) return;
  st->last_refresh_ns = now_ns;

  /* Re-pin self to big cores 4..7 in case Android/HyperOS reset affinity to ff. */
  pin_pid_mask(0, 0xf0u);

  if (st->streaming_want) {
    irqbalance_set_paused(st, 1);
    char cur[32];
    if (st->have_cpu4_min) {
      const char *bf = st->boost_cpu4_freq[0] ? st->boost_cpu4_freq : SILICON_CPU4_BOOST_FREQ;
      if (read_sys_str(SILICON_CPU4_MIN_FREQ_PATH, cur, sizeof(cur)) > 0 && strcmp(cur, bf) != 0) {
        write_sys_str(SILICON_CPU4_MIN_FREQ_PATH, bf);
      }
    }
    if (st->have_cpu0_min) {
      const char *bf0 = st->boost_cpu0_freq[0] ? st->boost_cpu0_freq : SILICON_CPU0_BOOST_FREQ;
      if (read_sys_str(SILICON_CPU0_MIN_FREQ_PATH, cur, sizeof(cur)) > 0 && strcmp(cur, bf0) != 0) {
        write_sys_str(SILICON_CPU0_MIN_FREQ_PATH, bf0);
      }
    }
  }

  /* Re-discover dwc3 IRQ in case cable replug re-spawned the threaded IRQ. */
  if (st->irq_dwc3 <= 0) st->irq_dwc3 = find_irq_by_name("dwc3");
  if (st->irq_vidc <= 0) st->irq_vidc = find_irq_by_name("msm-vidc");
  silicon_tune_irq(st->irq_dwc3, "10", 0x10u, 55, st->saved_dwc3_aff,
                   sizeof(st->saved_dwc3_aff), &st->have_dwc3_aff, NULL);
  silicon_tune_irq(st->irq_vidc, "20", 0x20u, 52, st->saved_vidc_aff,
                   sizeof(st->saved_vidc_aff), &st->have_vidc_aff, NULL);
  int hw_pid = find_cmdline_pid("media.hwcodec");
  if (hw_pid > 0) pin_process_tasks((pid_t)hw_pid, 0xf0u, NULL);
  if (st->streaming_want) pin_app_ps5_threads(0xf0u);
}

static void silicon_tune_restore(struct silicon_tune *st) {
  silicon_tune_set_streaming(st, 0);
  if (st->have_tcp_low_lat) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", st->saved_tcp_low_lat);
    write_sys_str(SILICON_TCP_LOW_LAT_PATH, buf);
    st->have_tcp_low_lat = 0;
  }
  if (st->have_dwc3_aff && st->irq_dwc3 > 0) {
    char path[96];
    snprintf(path, sizeof(path), "/proc/irq/%d/smp_affinity", st->irq_dwc3);
    write_sys_str(path, st->saved_dwc3_aff);
    st->have_dwc3_aff = 0;
  }
  if (st->have_vidc_aff && st->irq_vidc > 0) {
    char path[96];
    snprintf(path, sizeof(path), "/proc/irq/%d/smp_affinity", st->irq_vidc);
    write_sys_str(path, st->saved_vidc_aff);
    st->have_vidc_aff = 0;
  }
  munlockall();
  LOG("silicon tune: restored defaults");
}

static volatile sig_atomic_t g_stop = 0;
static int g_sigpipe[2] = {-1, -1};

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
  if (g_sigpipe[1] >= 0) {
    char b = 1;
    ssize_t r = write(g_sigpipe[1], &b, 1);
    (void)r;
  }
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int open_tcp_listener(uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  set_nonblock(fd);
  struct sockaddr_in sin;
  memset(&sin, 0, sizeof(sin));
  sin.sin_family = AF_INET;
  sin.sin_port = htons(port);
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 ||
      listen(fd, 4) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

struct worker_opts {
  struct ffs_gadget *g;
  const char *root;
  const char *service;
  const char *udc;
  uint16_t tcp_port;
};

struct direct_daemon {
  struct ffs_gadget *g;
  struct worker_opts *opt;
  int listen_fd;
  int client_fd;
  uint8_t *tx_ring; /* simple linear staging buffer for partial TCP sends */
  size_t tx_off;
  size_t tx_len;
  uint8_t last_cfg[PS5DISP_DIRECT_HDR_SIZE + 4096];
  size_t last_cfg_len;
  uint8_t last_host_info[PS5DISP_DIRECT_HDR_SIZE + 2048];
  size_t last_host_info_len;
  uint8_t client_rx[8192];
  size_t client_rx_len;
  struct ds_hidraw ds;
  struct ps5disp_direct_daemon_cfg cfg;
  struct silicon_tune stune;
  int pad_only_mode;
  int streaming_active;
  int usb_enabled;
  uint64_t test_rumble_end_ns;
  uint64_t rx_bytes;
  uint64_t rx_frames;
  uint64_t rx_audio;
  uint64_t tx_pad;
  uint64_t drop_pkts;
  uint64_t usb_errs;
};

static int daemon_effective_rumble_pct(const struct ps5disp_direct_daemon_cfg *c) {
  if (!c) return 100;
  if (!(c->flags & DIRECT_DCFG_FLAG_RUMBLE_PCT)) return 100;
  return c->rumble_pct > 100u ? 100 : (int)c->rumble_pct;
}

static void client_queue_bytes(struct direct_daemon *d, const uint8_t *data,
                               size_t len, int is_critical);

static void send_daemon_status(struct direct_daemon *d) {
  if (d->client_fd < 0) return;
  char json[PS5DISP_DIRECT_DAEMON_STAT_MAX];
  int n = snprintf(
      json, sizeof(json),
      "{\"hidraw\":%d,\"grabbed\":%d,\"bt\":%d,\"vid\":%u,\"pid\":%u,"
      "\"batt\":%d,\"pad_only\":%d,\"usb_en\":%d,\"rumble_pct\":%d,\"triggers_en\":%d,"
      "\"hid_tx\":%llu,\"hid_out\":%llu,"
      "\"name\":\"%s\"}",
      d->ds.hid_fd >= 0 ? 1 : 0,
      d->ds.grabbed ? 1 : 0,
      d->ds.is_bt ? 1 : 0,
      (unsigned)d->ds.vid,
      (unsigned)d->ds.pid,
      d->ds.batt_pct,
      d->pad_only_mode ? 1 : 0,
      d->usb_enabled ? 1 : 0,
      daemon_effective_rumble_pct(&d->cfg),
      d->cfg.triggers_en ? 1 : 0,
      (unsigned long long)d->ds.tx_reports,
      (unsigned long long)d->ds.out_reports,
      d->ds.name[0] ? d->ds.name : "");
  if (n <= 0 || (size_t)n >= sizeof(json)) return;
  uint8_t pkt[PS5DISP_DIRECT_HDR_SIZE + PS5DISP_DIRECT_DAEMON_STAT_MAX];
  size_t len = ps5disp_direct_append(pkt, 0, sizeof(pkt),
                                     DIRECT_OP_DAEMON_STATUS, 0, 0, 0,
                                     mono_ns() / 1000ull, json, (uint32_t)n);
  if (len > 0) client_queue_bytes(d, pkt, len, 1);
}

static void send_usb_record(struct ffs_aio *aio, uint8_t op, uint16_t flags,
                            uint32_t seq, uint32_t aux, uint64_t pts_us,
                            const void *payload, uint32_t payload_len) {
  int slot = ffs_aio_find_free_tx(aio);
  if (slot < 0) return;
  uint8_t *dst = aio->tx[slot].buf;
  size_t len = ps5disp_direct_append(dst, 0, PS5DISP_DIRECT_XFER_SIZE, op, flags,
                                     seq, aux, pts_us, payload, payload_len);
  if (!len) return;
  len = ps5disp_direct_zlp_pad(dst, len, PS5DISP_DIRECT_XFER_SIZE);
  ffs_aio_submit_tx(aio, slot, NULL, len);
}

static void send_usb_ctrl(struct ffs_aio *aio, uint8_t op, uint32_t seq,
                          uint32_t aux, uint64_t pts_us) {
  send_usb_record(aio, op, 0, seq, aux, pts_us, NULL, 0);
}

static void send_usb_query_info(struct ffs_aio *aio) {
  struct ps5disp_direct_stream_ctrl sc;
  memset(&sc, 0, sizeof(sc));
  sc.action = DIRECT_CTRL_QUERY_INFO;
  uint8_t sbuf[PS5DISP_DIRECT_STREAM_CTRL_SIZE];
  ps5disp_direct_encode_stream_ctrl(sbuf, &sc);
  send_usb_record(aio, DIRECT_OP_STREAM_CTRL, 0, 0, 0, mono_ns() / 1000ull,
                  sbuf, sizeof(sbuf));
}

static void client_close(struct direct_daemon *d) {
  if (d->client_fd >= 0) {
    close(d->client_fd);
    d->client_fd = -1;
  }
  d->tx_off = 0;
  d->tx_len = 0;
  d->client_rx_len = 0;
  d->streaming_active = 0;
  silicon_tune_set_streaming(&d->stune, 0);
  if (!d->pad_only_mode) {
    ds_hidraw_stop_rumble(&d->ds);
    ds_hidraw_clear_triggers(&d->ds);
    d->cfg.hidraw_forward = 0;
    ds_hidraw_set_grab(&d->ds, 0);
  }
}

static void client_flush_tx(struct direct_daemon *d) {
  if (d->client_fd < 0 || d->tx_off >= d->tx_len) return;
  ssize_t n = send(d->client_fd, d->tx_ring + d->tx_off,
                   d->tx_len - d->tx_off, MSG_NOSIGNAL);
  if (n > 0) {
    d->tx_off += (size_t)n;
    if (d->tx_off >= d->tx_len) {
      d->tx_off = 0;
      d->tx_len = 0;
    }
  } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
    LOG("viewer disconnected on send: %s", strerror(errno));
    client_close(d);
  }
}

static void client_queue_bytes(struct direct_daemon *d, const uint8_t *data,
                               size_t len, int is_critical) {
  if (d->client_fd < 0 || len == 0) return;
  /* Fast path: if ring is empty, send directly without copy. */
  if (d->tx_len == 0) {
    ssize_t n = send(d->client_fd, data, len, MSG_NOSIGNAL);
    if (n == (ssize_t)len) return;
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      client_close(d);
      return;
    }
    if (n > 0) {
      data += (size_t)n;
      len -= (size_t)n;
    }
  }
  /* Compact if needed */
  if (d->tx_off > 0) {
    size_t rem = d->tx_len - d->tx_off;
    if (rem > 0) memmove(d->tx_ring, d->tx_ring + d->tx_off, rem);
    d->tx_off = 0;
    d->tx_len = rem;
  }
  if (d->tx_len + len <= CLIENT_TX_RING_CAP) {
    memcpy(d->tx_ring + d->tx_len, data, len);
    d->tx_len += len;
  } else if (is_critical && len <= CLIENT_TX_RING_CAP) {
    /* Make room for CONFIG/HELLO by resetting stale video buffer */
    memcpy(d->tx_ring, data, len);
    d->tx_off = 0;
    d->tx_len = len;
    d->drop_pkts++;
  } else {
    d->drop_pkts++;
  }
}

static void handle_usb_rx(struct direct_daemon *d, struct ffs_aio *aio,
                          const uint8_t *buf, size_t len) {
  d->rx_bytes += len;
  size_t off = 0;
  while (off + PS5DISP_DIRECT_HDR_SIZE <= len) {
    struct ps5disp_direct_hdr h;
    if (ps5disp_direct_decode_hdr(buf + off, &h) != 0) break;
    size_t rec_len = PS5DISP_DIRECT_HDR_SIZE + (size_t)h.payload_len;
    if (off + rec_len > len) break;

    if (h.op == DIRECT_OP_NOP) {
      off += rec_len;
      continue;
    }
    if (h.op == DIRECT_OP_CONFIG && rec_len <= sizeof(d->last_cfg)) {
      memcpy(d->last_cfg, buf + off, rec_len);
      d->last_cfg_len = rec_len;
      client_queue_bytes(d, buf + off, rec_len, 1);
    } else if (h.op == DIRECT_OP_VIDEO_AU) {
      if (h.flags & DIRECT_VFLAG_LAST_CHUNK) d->rx_frames++;
      client_queue_bytes(d, buf + off, rec_len,
                         (h.flags & DIRECT_VFLAG_KEYFRAME) ? 1 : 0);
    } else if (h.op == DIRECT_OP_AUDIO_PCM) {
      d->rx_audio++;
      client_queue_bytes(d, buf + off, rec_len, 1);
    } else if (h.op == DIRECT_OP_PING) {
      send_usb_ctrl(aio, DIRECT_OP_PONG, h.seq, h.aux, h.pts_us);
    } else if (h.op == DIRECT_OP_PONG) {
      client_queue_bytes(d, buf + off, rec_len, 1);
    } else if (h.op == DIRECT_OP_HOST_INFO && rec_len <= sizeof(d->last_host_info)) {
      memcpy(d->last_host_info, buf + off, rec_len);
      d->last_host_info_len = rec_len;
      client_queue_bytes(d, buf + off, rec_len, 1);
    } else if (h.op == DIRECT_OP_PAD_OUTPUT) {
      struct ps5disp_direct_pad_output po;
      int decoded = (ps5disp_direct_decode_pad_output(
                         buf + off + PS5DISP_DIRECT_HDR_SIZE,
                         h.payload_len, &po) == 0);
      if (d->ds.hid_fd >= 0 && d->cfg.hidraw_forward && decoded) {
        int pct = daemon_effective_rumble_pct(&d->cfg);
        ds_hidraw_send_output(&d->ds, &po, d->cfg.rumble_en, pct,
                              d->cfg.lightbar_en, d->cfg.triggers_en);
      } else {
        if (d->ds.hid_fd >= 0 && d->ds.rumble_active && decoded &&
            po.motor_heavy == 0 && po.motor_light == 0) {
          ds_hidraw_stop_rumble(&d->ds);
        }
        client_queue_bytes(d, buf + off, rec_len, 1);
      }
    } else if (h.op == DIRECT_OP_HELLO) {
      d->last_cfg_len = 0;
      send_usb_query_info(aio);
    }
    off += rec_len;
  }
}

static void handle_client_rx(struct direct_daemon *d, struct ffs_aio *aio) {
  if (d->client_fd < 0) return;
  ssize_t n = recv(d->client_fd, d->client_rx + d->client_rx_len,
                   sizeof(d->client_rx) - d->client_rx_len, 0);
  if (n == 0) {
    LOG("viewer closed connection");
    client_close(d);
    return;
  }
  if (n < 0) {
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      client_close(d);
    }
    return;
  }
  d->client_rx_len += (size_t)n;
  size_t off = 0;
  while (off + PS5DISP_DIRECT_HDR_SIZE <= d->client_rx_len) {
    struct ps5disp_direct_hdr h;
    if (ps5disp_direct_decode_hdr(d->client_rx + off, &h) != 0) {
      d->client_rx_len = 0;
      return;
    }
    size_t rec_len = PS5DISP_DIRECT_HDR_SIZE + (size_t)h.payload_len;
    if (off + rec_len > d->client_rx_len) break;
    const uint8_t *pl = d->client_rx + off + PS5DISP_DIRECT_HDR_SIZE;
    if (h.op == DIRECT_OP_KEYFRAME_REQ) {
      send_usb_ctrl(aio, DIRECT_OP_KEYFRAME_REQ, h.seq, h.aux, mono_ns() / 1000ull);
    } else if (h.op == DIRECT_OP_PING) {
      send_usb_ctrl(aio, DIRECT_OP_PING, h.seq, h.aux, h.pts_us);
    } else if (h.op == DIRECT_OP_PAD_STATE || h.op == DIRECT_OP_PAD_MOTION ||
               h.op == DIRECT_OP_STREAM_CTRL) {
      if (h.op == DIRECT_OP_STREAM_CTRL) {
        struct ps5disp_direct_stream_ctrl sc;
        if (ps5disp_direct_decode_stream_ctrl(pl, h.payload_len, &sc) == 0) {
          d->pad_only_mode = (sc.action == DIRECT_CTRL_PAD_ONLY) ? 1 : 0;
          if (sc.action == DIRECT_CTRL_START) {
            d->streaming_active = 1;
            silicon_tune_set_streaming(&d->stune, 1);
            silicon_tune_refresh(&d->stune, 0);
          } else if (sc.action == DIRECT_CTRL_STOP || sc.action == DIRECT_CTRL_PAD_ONLY) {
            d->streaming_active = 0;
            silicon_tune_set_streaming(&d->stune, 0);
            if (sc.action == DIRECT_CTRL_STOP) {
              ds_hidraw_stop_rumble(&d->ds);
              ds_hidraw_clear_triggers(&d->ds);
            }
          }
        }
      }
      send_usb_record(aio, h.op, h.flags, h.seq, h.aux, h.pts_us, pl,
                      h.payload_len);
      if (h.op == DIRECT_OP_PAD_STATE) d->tx_pad++;
    } else if (h.op == DIRECT_OP_DAEMON_CFG) {
      struct ps5disp_direct_daemon_cfg dc;
      if (ps5disp_direct_decode_daemon_cfg(pl, h.payload_len, &dc) == 0) {
        int want_test_pulse = (dc.flags & DIRECT_DCFG_FLAG_TEST_RUMBLE) ? 1 : 0;
        dc.flags &= (uint8_t)~DIRECT_DCFG_FLAG_TEST_RUMBLE;
        uint8_t prev_fwd = d->cfg.hidraw_forward;
        uint8_t prev_rumble = d->cfg.rumble_en;
        int prev_pct = daemon_effective_rumble_pct(&d->cfg);
        uint8_t prev_trig = d->cfg.triggers_en;
        d->cfg = dc;
        int new_pct = daemon_effective_rumble_pct(&d->cfg);
        if (want_test_pulse && d->ds.hid_fd >= 0 && new_pct > 0) {
          ds_hidraw_set_rumble(&d->ds, 200, 140, new_pct);
          d->test_rumble_end_ns = mono_ns() + 240000000ull;
        } else if ((prev_fwd && !dc.hidraw_forward) ||
                   (prev_rumble && !dc.rumble_en) ||
                   (prev_pct > 0 && new_pct == 0)) {
          d->test_rumble_end_ns = 0;
          ds_hidraw_stop_rumble(&d->ds);
        }
        if ((prev_fwd && !dc.hidraw_forward) || (prev_trig && !dc.triggers_en)) {
          ds_hidraw_clear_triggers(&d->ds);
        }
        ds_hidraw_set_grab(&d->ds, dc.hidraw_forward && dc.grab_evdev);
        LOG("daemon cfg: fwd=%u grab=%u rumble=%u(%d%%) light=%u trig=%u gyro=%u%s",
            dc.hidraw_forward, dc.grab_evdev, dc.rumble_en, new_pct,
            dc.lightbar_en, dc.triggers_en, dc.gyro_en,
            want_test_pulse ? " [TEST_RUMBLE]" : "");
        send_daemon_status(d);
      }
    }
    off += rec_len;
  }
  if (off > 0 && off < d->client_rx_len) {
    memmove(d->client_rx, d->client_rx + off, d->client_rx_len - off);
    d->client_rx_len -= off;
  } else if (off >= d->client_rx_len) {
    d->client_rx_len = 0;
  }
}

static int run_worker(void *ctx, int notify_fd) {
  struct worker_opts *opt = (struct worker_opts *)ctx;
  struct ffs_gadget *g = opt->g;
  if (pipe(g_sigpipe) == 0) {
    set_nonblock(g_sigpipe[0]);
    set_nonblock(g_sigpipe[1]);
  }
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_sig;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);

  struct direct_daemon d;
  memset(&d, 0, sizeof(d));
  d.g = g;
  d.opt = opt;
  d.listen_fd = -1;
  d.client_fd = -1;
  ds_hidraw_init(&d.ds);
  d.cfg.rumble_en = 1;
  d.cfg.rumble_pct = 100;
  d.cfg.flags = DIRECT_DCFG_FLAG_RUMBLE_PCT;
  d.cfg.lightbar_en = 1;
  d.cfg.triggers_en = 0;
  d.cfg.grab_evdev = 1;
  d.tx_ring = malloc(CLIENT_TX_RING_CAP);
  if (!d.tx_ring) {
    LOG("OOM");
    return 1;
  }

  d.listen_fd = open_tcp_listener(opt->tcp_port);
  if (d.listen_fd < 0) {
    LOG("listen 127.0.0.1:%u failed: %s", (unsigned)opt->tcp_port, strerror(errno));
    free(d.tx_ring);
    return 1;
  }
  LOG("listening on 127.0.0.1:%u", (unsigned)opt->tcp_port);

  if (notify_fd >= 0) {
    char tok = '1';
    ssize_t wr = write(notify_fd, &tok, 1);
    (void)wr;
  }
  int ep0 = ffs_gadget_prepare(g);
  if (ep0 < 0) {
    LOG("ffs_gadget_prepare failed");
    close(d.listen_fd);
    free(d.tx_ring);
    return 1;
  }
  if (ffs_gadget_write_descriptors(ep0) != 0) {
    LOG("ffs_gadget_write_descriptors failed");
    close(ep0);
    close(d.listen_fd);
    free(d.tx_ring);
    return 1;
  }
  char p_out[320], p_in[320];
  snprintf(p_out, sizeof(p_out), "%s/ep1", g->mountpoint);
  snprintf(p_in, sizeof(p_in), "%s/ep2", g->mountpoint);
  int ep_out = open(p_out, O_RDONLY | O_NONBLOCK);
  int ep_in = open(p_in, O_WRONLY | O_NONBLOCK);
  if (ep_out < 0 || ep_in < 0) {
    LOG("open %s / %s failed: %s", p_out, p_in, strerror(errno));
    if (ep_out >= 0) close(ep_out);
    if (ep_in >= 0) close(ep_in);
    close(ep0);
    close(d.listen_fd);
    free(d.tx_ring);
    return 1;
  }
  set_nonblock(ep0);

  if (ffs_gadget_link_and_bind(g) != 0) {
    LOG("ffs_gadget_link_and_bind failed");
    close(ep_out);
    close(ep_in);
    close(ep0);
    close(d.listen_fd);
    free(d.tx_ring);
    return 1;
  }

  struct ffs_aio aio;
  if (ffs_aio_init(&aio, ep_out, ep_in, 8, 4, PS5DISP_DIRECT_XFER_SIZE) != 0) {
    LOG("ffs_aio_init failed");
    close(ep_out);
    close(ep_in);
    close(ep0);
    close(d.listen_fd);
    free(d.tx_ring);
    return 1;
  }

  silicon_tune_init(&d.stune);

  struct ffs_ep0_state ep0_st;
  memset(&ep0_st, 0, sizeof(ep0_st));
  int rx_armed = 0;
  int rebind_tries = 0;
  uint64_t last_rebind_ns = 0;
  uint64_t stat_t0 = mono_ns();
  uint64_t stat_b0 = 0, stat_f0 = 0, stat_a0 = 0;

  while (!g_stop) {
    struct pollfd pfds[6];
    nfds_t n = 0;
    int idx_ep0 = (int)n;
    pfds[n].fd = ep0;
    pfds[n].events = POLLIN;
    pfds[n].revents = 0;
    n++;

    int idx_aio = (int)n;
    pfds[n].fd = aio.efd;
    pfds[n].events = POLLIN;
    pfds[n].revents = 0;
    n++;

    int idx_sig = (int)n;
    pfds[n].fd = g_sigpipe[0];
    pfds[n].events = POLLIN;
    pfds[n].revents = 0;
    n++;

    int idx_lst = (int)n;
    pfds[n].fd = d.listen_fd;
    pfds[n].events = POLLIN;
    pfds[n].revents = 0;
    n++;

    int idx_cli = -1;
    if (d.client_fd >= 0) {
      idx_cli = (int)n;
      pfds[n].fd = d.client_fd;
      pfds[n].events = POLLIN | ((d.tx_off < d.tx_len) ? POLLOUT : 0);
      pfds[n].revents = 0;
      n++;
    }

    int idx_hid = -1;
    if (d.ds.hid_fd >= 0) {
      idx_hid = (int)n;
      pfds[n].fd = d.ds.hid_fd;
      pfds[n].events = POLLIN;
      pfds[n].revents = 0;
      n++;
    }

    int timeout = (d.tx_off < d.tx_len) ? 0 : 10;
    poll(pfds, n, timeout);

    if (pfds[idx_sig].revents & POLLIN) {
      char drain[16];
      while (read(g_sigpipe[0], drain, sizeof(drain)) > 0) {}
    }

    if (pfds[idx_ep0].revents & (POLLIN | POLLERR | POLLHUP)) {
      int prev_en = ep0_st.enabled;
      if (ffs_ep0_drain(ep0, &ep0_st, 0) < 0) break;
      d.usb_enabled = ep0_st.enabled ? 1 : 0;
      if (ep0_st.enabled && !rx_armed) {
        if (ffs_aio_arm_rx(&aio) == 0) {
          rx_armed = 1;
          rebind_tries = 0;
          send_usb_ctrl(&aio, DIRECT_OP_HELLO, 0, ep0_st.enable_count, mono_ns() / 1000ull);
          LOG("USB enabled; armed 8 AIO RX slots");
          send_daemon_status(&d);
        }
      } else if (!ep0_st.enabled && prev_en && rx_armed) {
        ds_hidraw_stop_rumble(&d.ds);
        ds_hidraw_clear_triggers(&d.ds);
        ffs_aio_cancel_all(&aio);
        rx_armed = 0;
        LOG("USB disabled; waiting for host");
        send_daemon_status(&d);
      }
    }

    uint64_t now = mono_ns();
    if (d.test_rumble_end_ns != 0 && now >= d.test_rumble_end_ns) {
      d.test_rumble_end_ns = 0;
      ds_hidraw_stop_rumble(&d.ds);
      LOG("test rumble pulse stopped");
    }
    if (d.ds.hid_fd >= 0 && d.ds.rumble_active && d.test_rumble_end_ns == 0 &&
        (now - d.ds.last_rumble_ns >= 1000000000ull)) {
      ds_hidraw_stop_rumble(&d.ds);
      LOG("rumble watchdog: auto-stopped stale rumble");
    }
    silicon_tune_refresh(&d.stune, now);
    if (ds_hidraw_scan(&d.ds, now)) {
      if (d.cfg.hidraw_forward && d.cfg.grab_evdev) {
        ds_hidraw_set_grab(&d.ds, 1);
      }
      send_daemon_status(&d);
    }

    if (idx_hid >= 0 && (pfds[idx_hid].revents & (POLLIN | POLLERR | POLLHUP))) {
      struct ps5disp_direct_pad_state ps;
      struct ps5disp_direct_pad_motion pm;
      int has_mot = 0;
      int rc = ds_hidraw_read_report(&d.ds, &ps, &pm, &has_mot, now);
      if (rc > 0 && d.cfg.hidraw_forward && rx_armed && ep0_st.enabled) {
        uint8_t pbuf[PS5DISP_DIRECT_PAD_STATE_SIZE];
        ps5disp_direct_encode_pad(pbuf, &ps);
        send_usb_record(&aio, DIRECT_OP_PAD_STATE, 0,
                        (uint32_t)d.ds.tx_reports, 0, now / 1000ull,
                        pbuf, sizeof(pbuf));
        d.tx_pad++;
        if (has_mot && d.cfg.gyro_en) {
          uint8_t mbuf[PS5DISP_DIRECT_PAD_MOTION_SIZE];
          ps5disp_direct_encode_motion(mbuf, &pm);
          send_usb_record(&aio, DIRECT_OP_PAD_MOTION, 0,
                          (uint32_t)d.ds.tx_reports, 0, now / 1000ull,
                          mbuf, sizeof(mbuf));
        }
      } else if (rc < 0) {
        send_daemon_status(&d);
      }
    }

    if (!ep0_st.enabled && ep0_st.unbound && rebind_tries < 6 &&
        now - last_rebind_ns >= 500000000ull) {
      if (ffs_gadget_rebind_if_empty(g) == 0) {
        rebind_tries++;
        LOG("UDC cleared externally; rebound %s", g->udc);
      }
      last_rebind_ns = now;
    }

    if (pfds[idx_lst].revents & POLLIN) {
      int cfd = accept(d.listen_fd, NULL, NULL);
      if (cfd >= 0) {
        int one = 1;
        int bsz = 4 * 1024 * 1024;
        set_nonblock(cfd);
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef TCP_QUICKACK
        setsockopt(cfd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
        setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &bsz, sizeof(bsz));
        setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &bsz, sizeof(bsz));
        client_close(&d);
        d.client_fd = cfd;
        LOG("viewer connected fd=%d", cfd);
        if (d.last_host_info_len > 0) {
          client_queue_bytes(&d, d.last_host_info, d.last_host_info_len, 1);
        }
        if (d.last_cfg_len > 0) {
          client_queue_bytes(&d, d.last_cfg, d.last_cfg_len, 1);
        }
        if (rx_armed) {
          send_usb_query_info(&aio);
        }
        send_daemon_status(&d);
      }
    }

    if (idx_cli >= 0 && (pfds[idx_cli].revents & POLLIN)) {
      handle_client_rx(&d, &aio);
    }
    if (d.client_fd >= 0 && d.tx_off < d.tx_len) {
      client_flush_tx(&d);
    }

    if (pfds[idx_aio].revents & POLLIN) {
      struct ffs_aio_event evs[FFS_AIO_MAX_SLOTS * 2];
      int cnt = ffs_aio_reap(&aio, evs, FFS_AIO_MAX_SLOTS * 2);
      for (int i = 0; i < cnt; ++i) {
        if (evs[i].is_tx) {
          if (evs[i].res < 0 && evs[i].res != -ESHUTDOWN &&
              evs[i].res != -ECANCELED) {
            d.usb_errs++;
          }
          continue;
        }
        if (evs[i].res > 0) {
          handle_usb_rx(&d, &aio, evs[i].rx_data, (size_t)evs[i].res);
        } else if (evs[i].res < 0 && evs[i].res != -ESHUTDOWN &&
                   evs[i].res != -ECANCELED && evs[i].res != -ECONNRESET) {
          d.usb_errs++;
        }
        if (rx_armed && ep0_st.enabled) {
          if (ffs_aio_rearm_rx_slot(&aio, evs[i].slot) != 0) d.usb_errs++;
        }
      }
    }

    if (now - stat_t0 >= 1000000000ull) {
      double dt = (double)(now - stat_t0) * 1e-9;
      double mbps = (double)(d.rx_bytes - stat_b0) * 8.0 / dt / 1e6;
      if (mbps > 0.01 || d.rx_frames != stat_f0 || d.ds.hid_fd >= 0) {
        LOG("t=%.1fs rx=%.2f Mbps fps=%.1f audio=%llu drops=%llu errs=%llu cli=%d hid=%d grab=%d hid_tx=%llu",
            dt, mbps, (double)(d.rx_frames - stat_f0) / dt,
            (unsigned long long)(d.rx_audio - stat_a0),
            (unsigned long long)d.drop_pkts,
            (unsigned long long)d.usb_errs,
            d.client_fd >= 0 ? 1 : 0,
            d.ds.hid_fd >= 0 ? 1 : 0,
            d.ds.grabbed ? 1 : 0,
            (unsigned long long)d.ds.tx_reports);
      }
      send_daemon_status(&d);
      stat_t0 = now;
      stat_b0 = d.rx_bytes;
      stat_f0 = d.rx_frames;
      stat_a0 = d.rx_audio;
    }
  }

  silicon_tune_restore(&d.stune);
  ds_hidraw_close(&d.ds);
  client_close(&d);
  ffs_aio_destroy(&aio);
  close(ep_in);
  close(ep_out);
  close(ep0);
  close(d.listen_fd);
  free(d.tx_ring);
  return 0;
}

int main(int argc, char **argv) {
  struct worker_opts opt;
  memset(&opt, 0, sizeof(opt));
  opt.root = PS5DISP_GADGET_ROOT;
  opt.service = PS5DISP_HAL_SERVICE;
  opt.tcp_port = (uint16_t)PS5DISP_DIRECT_TCP_PORT;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--port") && i + 1 < argc) {
      opt.tcp_port = (uint16_t)strtol(argv[++i], NULL, 10);
    } else if (!strcmp(argv[i], "--udc") && i + 1 < argc) {
      opt.udc = argv[++i];
    } else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
      opt.root = argv[++i];
    } else if (!strcmp(argv[i], "--service") && i + 1 < argc) {
      opt.service = argv[++i];
    }
  }

  struct ffs_gadget g;
  memset(&g, 0, sizeof(g));
  if (opt.udc) ffs_gadget_set_udc_override(&g, opt.udc);
  if (ffs_gadget_snapshot(&g, opt.root, opt.service) != 0) {
    LOG("ffs_gadget_snapshot failed");
    return 1;
  }
  opt.g = &g;
  int rc = ffs_gadget_run_with_guardian(&g, run_worker, &opt);
  /* Guardian safety net: ensure msm_irqbalance is never left SIGSTOPped. */
  int ib_pid = find_comm_pid("msm_irqbalance", 0);
  if (ib_pid > 0) kill((pid_t)ib_pid, SIGCONT);
  return rc;
}
