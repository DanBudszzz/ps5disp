#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ffs_gadget.h"
#include "ps5disp_proto.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ps5disp-gadget: " fmt "\n", ##__VA_ARGS__)

static volatile sig_atomic_t g_guard_sig;

static void on_guard_signal(int sig) {
  g_guard_sig = sig;
}

static uint64_t mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static int path_join(char *out, size_t cap, const char *a, const char *b) {
  int n = snprintf(out, cap, "%s/%s", a, b);
  return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

static ssize_t read_file_str(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, cap ? cap - 1 : 0);
  int saved = errno;
  close(fd);
  if (n < 0) {
    errno = saved;
    return -1;
  }
  if (cap) buf[n] = '\0';
  return n;
}

static void trim(char *s) {
  size_t n = strlen(s);
  while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' ||
               s[n - 1] == '\t'))
    s[--n] = '\0';
  char *p = s;
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
  if (p != s) memmove(s, p, strlen(p) + 1);
}

static int write_file_all(const char *path, const char *data, size_t len) {
  int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
  if (fd < 0) return -1;
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, data + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      int saved = errno;
      close(fd);
      errno = saved;
      return -1;
    }
    off += (size_t)n;
  }
  return close(fd);
}

static void wakelock_acquire(struct ffs_gadget *g) {
  int fd = open("/sys/power/wake_lock", O_WRONLY | O_CLOEXEC);
  if (fd < 0) return;
  const char *tag = "ps5disp\n";
  if (write(fd, tag, strlen(tag)) > 0) g->wakelock_held = 1;
  close(fd);
}

static void wakelock_release(struct ffs_gadget *g) {
  if (!g->wakelock_held) return;
  int fd = open("/sys/power/wake_unlock", O_WRONLY | O_CLOEXEC);
  if (fd >= 0) {
    const char *tag = "ps5disp\n";
    ssize_t n = write(fd, tag, strlen(tag));
    (void)n;
    close(fd);
  }
  g->wakelock_held = 0;
}

static int mkdir_p(const char *path) {
  char tmp[512];
  if (strlen(path) >= sizeof(tmp)) return -1;
  strcpy(tmp, path);
  for (char *p = tmp + 1; *p; ++p) {
    if (*p != '/') continue;
    *p = '\0';
    if (mkdir(tmp, 0755) && errno != EEXIST) return -1;
    *p = '/';
  }
  if (mkdir(tmp, 0755) && errno != EEXIST) return -1;
  return 0;
}

static int run_cmd(char *const argv[], char *out, size_t out_cap) {
  int pipefd[2];
  if (out && pipe(pipefd) != 0) return -1;
  pid_t pid = fork();
  if (pid < 0) {
    if (out) {
      close(pipefd[0]);
      close(pipefd[1]);
    }
    return -1;
  }
  if (pid == 0) {
    if (out) {
      close(pipefd[0]);
      dup2(pipefd[1], STDOUT_FILENO);
      close(pipefd[1]);
    }
    execvp(argv[0], argv);
    _exit(127);
  }
  int status = 0;
  if (out) {
    close(pipefd[1]);
    size_t got = 0;
    while (got + 1 < out_cap) {
      ssize_t n = read(pipefd[0], out + got, out_cap - 1 - got);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      got += (size_t)n;
    }
    out[got] = '\0';
    close(pipefd[0]);
  }
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static const char *tool_path(const char *name, char *buf, size_t cap) {
  snprintf(buf, cap, "/system/bin/%s", name);
  if (access(buf, X_OK) == 0) return buf;
  return name;
}

static int setprop(const char *key, const char *value) {
  char path[128];
  const char *tool = tool_path("setprop", path, sizeof(path));
  char *const argv[] = {(char *)tool, (char *)key, (char *)value, NULL};
  return run_cmd(argv, NULL, 0);
}

static int getprop(const char *key, char *out, size_t cap) {
  char path[128];
  const char *tool = tool_path("getprop", path, sizeof(path));
  char *const argv[] = {(char *)tool, (char *)key, NULL};
  if (run_cmd(argv, out, cap) != 0) return -1;
  trim(out);
  return 0;
}

static int is_usable_udc(const char *name) {
  if (!name || !name[0]) return 0;
  if (strncmp(name, "dummy_udc", 9) == 0) return 0;
  return 1;
}

void ffs_gadget_set_udc_override(struct ffs_gadget *g, const char *udc) {
  if (!g) return;
  if (udc && udc[0])
    snprintf(g->udc_override, sizeof(g->udc_override), "%.127s", udc);
  else
    g->udc_override[0] = '\0';
}

static int snapshot_udc(struct ffs_gadget *g) {
  char path[1024], value[256];
  value[0] = '\0';
  g->orig_udc[0] = '\0';

  if (is_usable_udc(g->udc_override)) {
    snprintf(value, sizeof(value), "%.127s", g->udc_override);
  }

  /* 1. Read existing <root>/UDC. */
  if (!value[0]) {
    snprintf(path, sizeof(path), "%s/UDC", g->root);
    if (read_file_str(path, value, sizeof(value)) >= 0) {
      trim(value);
      if (is_usable_udc(value)) {
        snprintf(g->orig_udc, sizeof(g->orig_udc), "%.127s", value);
      } else {
        if (value[0]) LOG("ignoring unusable UDC '%s' from %s", value, path);
        value[0] = '\0';
      }
    }
  }

  /* 2. Try vendor.usb.controller (Android real DWC3 controller). */
  if (!value[0]) {
    char prop[128] = {0};
    if (getprop("vendor.usb.controller", prop, sizeof(prop)) == 0 &&
        is_usable_udc(prop)) {
      snprintf(value, sizeof(value), "%.127s", prop);
    } else if (prop[0]) {
      LOG("ignoring vendor.usb.controller='%s'", prop);
    }
  }

  /* 3. Scan /sys/class/udc (or PS5DISP_SYS_UDC_DIR for tests), skipping dummy_udc*. */
  if (!value[0]) {
    const char *udc_dir = getenv("PS5DISP_SYS_UDC_DIR");
    if (!udc_dir || !udc_dir[0]) udc_dir = "/sys/class/udc";
    DIR *dir = opendir(udc_dir);
    if (dir) {
      struct dirent *de;
      while ((de = readdir(dir))) {
        if (de->d_name[0] == '.') continue;
        if (!is_usable_udc(de->d_name)) {
          LOG("skipping dummy UDC entry '%s'", de->d_name);
          continue;
        }
        snprintf(value, sizeof(value), "%.127s", de->d_name);
        break;
      }
      closedir(dir);
    }
  }

  /* 4. Last-resort verified Redmi Pad Pro DWC3 controller. */
  if (!value[0]) snprintf(value, sizeof(value), "%s", PS5DISP_DEFAULT_UDC);
  snprintf(g->udc, sizeof(g->udc), "%.127s", value);
  return 0;
}

static int snapshot_config_dir(struct ffs_gadget *g) {
  char configs[1024];
  snprintf(configs, sizeof(configs), "%s/configs", g->root);
  DIR *dir = opendir(configs);
  if (!dir) return -1;
  char first[512] = {0};
  char with_f0[512] = {0};
  struct dirent *de;
  while ((de = readdir(dir))) {
    if (de->d_name[0] == '.') continue;
    char candidate[512];
    if (path_join(candidate, sizeof(candidate), configs, de->d_name)) continue;
    struct stat st;
    if (stat(candidate, &st) || !S_ISDIR(st.st_mode)) continue;
    if (!first[0]) snprintf(first, sizeof(first), "%.511s", candidate);
    char f0[512];
    if (!path_join(f0, sizeof(f0), candidate, "function0")) {
      struct stat lst;
      if (lstat(f0, &lst) == 0 && !with_f0[0])
        snprintf(with_f0, sizeof(with_f0), "%.511s", candidate);
    }
  }
  closedir(dir);
  const char *pick = with_f0[0] ? with_f0 : first;
  if (!pick[0]) return -1;
  snprintf(g->config_dir, sizeof(g->config_dir), "%.511s", pick);
  return 0;
}

int ffs_gadget_snapshot(struct ffs_gadget *g, const char *root,
                        const char *hal_service) {
  char saved_override[128];
  snprintf(saved_override, sizeof(saved_override), "%.127s", g->udc_override);
  memset(g, 0, sizeof(*g));
  g->lock_fd = -1;
  snprintf(g->udc_override, sizeof(g->udc_override), "%.127s", saved_override);
  snprintf(g->root, sizeof(g->root), "%.511s", root);
  snprintf(g->hal_service, sizeof(g->hal_service), "%.127s",
           hal_service ? hal_service : "");
  const char *mp = getenv("PS5DISP_FFS_MOUNT");
  snprintf(g->mountpoint, sizeof(g->mountpoint), "%.255s",
           (mp && mp[0]) ? mp : PS5DISP_FFS_MOUNT);
  const char *lp = getenv("PS5DISP_LOCK_PATH");
  if (lp && lp[0]) {
    snprintf(g->lock_path, sizeof(g->lock_path), "%.511s", lp);
  } else if (strcmp(g->root, PS5DISP_GADGET_ROOT) != 0) {
    path_join(g->lock_path, sizeof(g->lock_path), g->root, ".ps5disp.lock");
  } else {
    snprintf(g->lock_path, sizeof(g->lock_path), "/data/local/tmp/ps5disp.lock");
  }

  if (snapshot_config_dir(g)) {
    LOG("no config directory under %s/configs", g->root);
    return -1;
  }
  snapshot_udc(g);
  g->snapshot_ok = 1;
  LOG("snapshot config=%s udc=%s hal=%s", g->config_dir, g->udc,
      g->hal_service);
  return 0;
}

int ffs_gadget_acquire_lock(struct ffs_gadget *g) {
  if (!g || !g->lock_path[0]) return -1;
  if (g->lock_fd >= 0) return 0;
  int fd = open(g->lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    LOG("open lock %s failed: %s", g->lock_path, strerror(errno));
    return -1;
  }
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    LOG("another ps5disp instance holds %s", g->lock_path);
    close(fd);
    return -1;
  }
  char pidbuf[32];
  int pn = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)getpid());
  if (ftruncate(fd, 0) == 0 && pn > 0) {
    ssize_t wn = write(fd, pidbuf, (size_t)pn);
    (void)wn;
  }
  g->lock_fd = fd;
  return 0;
}

void ffs_gadget_release_lock(struct ffs_gadget *g) {
  if (!g || g->lock_fd < 0) return;
  flock(g->lock_fd, LOCK_UN);
  close(g->lock_fd);
  g->lock_fd = -1;
}

static int stop_hal(const struct ffs_gadget *g) {
  if (!g->hal_service[0]) return 0;
  if (setprop("ctl.stop", g->hal_service) != 0) {
    LOG("setprop ctl.stop %s failed", g->hal_service);
    return -1;
  }
  char key[160];
  snprintf(key, sizeof(key), "init.svc.%s", g->hal_service);
  for (int i = 0; i < 40; ++i) {
    char state[64];
    if (getprop(key, state, sizeof(state)) == 0) {
      if (!strcmp(state, "stopped")) {
        LOG("HAL stopped");
        return 0;
      }
    } else {
      break;
    }
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
  }
  LOG("HAL did not report stopped; continuing");
  return 0;
}

static int start_hal(const struct ffs_gadget *g) {
  if (!g->hal_service[0]) return 0;
  int rc = setprop("ctl.start", g->hal_service);
  if (rc != 0)
    LOG("setprop ctl.start %s failed", g->hal_service);
  else
    LOG("HAL restart requested");
  return rc;
}

static int unbind_udc(const struct ffs_gadget *g) {
  char path[1024];
  snprintf(path, sizeof(path), "%s/UDC", g->root);
  if (write_file_all(path, "\n", 1) != 0) {
    if (errno != EINVAL && errno != ENODEV)
      LOG("unbind UDC failed: %s", strerror(errno));
    return -1;
  }
  return 0;
}

static int bind_udc(const struct ffs_gadget *g, const char *name) {
  char path[1024];
  char value[160];
  snprintf(path, sizeof(path), "%s/UDC", g->root);
  snprintf(value, sizeof(value), "%s\n", name);
  if (write_file_all(path, value, strlen(value)) != 0) {
    LOG("bind UDC %s failed: %s", name, strerror(errno));
    return -1;
  }
  LOG("UDC bound to %s", name);
  return 0;
}

static int is_our_link(const char *linkpath) {
  char target[512];
  ssize_t n = readlink(linkpath, target, sizeof(target) - 1);
  if (n < 0) return 0;
  target[n] = '\0';
  return strstr(target, PS5DISP_FFS_FUNC) != NULL;
}

/* Remove ALL symlinks in config_dir pointing to ffs.ps5disp; never touch foreign links. */
static int remove_our_links(const struct ffs_gadget *g) {
  DIR *dir = opendir(g->config_dir);
  if (!dir) return -1;
  int rc = 0;
  struct dirent *de;
  while ((de = readdir(dir))) {
    if (de->d_name[0] == '.') continue;
    char linkpath[1024];
    if (path_join(linkpath, sizeof(linkpath), g->config_dir, de->d_name))
      continue;
    struct stat st;
    if (lstat(linkpath, &st) != 0 || !S_ISLNK(st.st_mode)) continue;
    if (!is_our_link(linkpath)) continue;
    if (unlink(linkpath) != 0) {
      LOG("unlink %s failed: %s", linkpath, strerror(errno));
      rc = -1;
    } else {
      LOG("removed %s", linkpath);
    }
  }
  closedir(dir);
  return rc;
}

static void unmount_ffs(const char *mountpoint) {
  if (umount2(mountpoint, 0) == 0) {
    LOG("unmounted %s", mountpoint);
    return;
  }
  if (errno == EINVAL || errno == ENOENT) return;
  if (umount2(mountpoint, MNT_DETACH) == 0) {
    LOG("detached %s", mountpoint);
  } else if (errno != EINVAL && errno != ENOENT) {
    LOG("unmount %s failed: %s", mountpoint, strerror(errno));
  }
}

static void remove_function_dir(const struct ffs_gadget *g) {
  char func[1024];
  if (path_join(func, sizeof(func), g->root, "functions/" PS5DISP_FFS_FUNC))
    return;
  for (int i = 0; i < 10; ++i) {
    if (rmdir(func) == 0) {
      LOG("removed %s", func);
      return;
    }
    if (errno == ENOENT) return;
    if (errno == EBUSY) {
      struct timespec ts = {0, 50 * 1000 * 1000};
      nanosleep(&ts, NULL);
      continue;
    }
    LOG("rmdir %s failed: %s", func, strerror(errno));
    return;
  }
  LOG("rmdir %s remained EBUSY after retries", func);
}

int ffs_gadget_prepare(struct ffs_gadget *g) {
  char func[1024], mountpoint_src[256];
  if (!g->snapshot_ok) return -1;

  if (stop_hal(g) != 0) return -1;
  unbind_udc(g);
  wakelock_acquire(g);

  /* Give Android's adbd time to handle USB_STATE=DISCONNECTED and reopen
   * /dev/usb-ffs/adb/ep0 before we rebind the composite gadget (only wait
   * when operating on real configfs). */
  if (strcmp(g->root, PS5DISP_GADGET_ROOT) == 0) {
    struct timespec settle = {0, 350 * 1000 * 1000};
    nanosleep(&settle, NULL);
  }

  /* Remove stale state from any earlier crashed run. */
  unmount_ffs(g->mountpoint);
  if (remove_our_links(g) != 0) return -1;
  remove_function_dir(g);

  if (path_join(func, sizeof(func), g->root, "functions/" PS5DISP_FFS_FUNC))
    return -1;
  if (mkdir(func, 0755) != 0) {
    LOG("mkdir %s failed: %s", func, strerror(errno));
    return -1;
  }
  LOG("created %s", func);

  if (mkdir_p(g->mountpoint) != 0) {
    LOG("mkdir -p %s failed: %s", g->mountpoint, strerror(errno));
    return -1;
  }
  snprintf(mountpoint_src, sizeof(mountpoint_src), "%s", PS5DISP_FFS_NAME);
  if (mount(mountpoint_src, g->mountpoint, "functionfs", 0, NULL) != 0) {
    LOG("mount functionfs %s failed: %s; retrying", g->mountpoint,
        strerror(errno));
    umount2(g->mountpoint, MNT_DETACH);
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    if (mount(mountpoint_src, g->mountpoint, "functionfs", 0, NULL) != 0) {
      LOG("mount functionfs failed: %s", strerror(errno));
      return -1;
    }
  }
  LOG("mounted functionfs %s at %s", PS5DISP_FFS_NAME, g->mountpoint);

  char ep0_path[1024];
  if (path_join(ep0_path, sizeof(ep0_path), g->mountpoint, "ep0"))
    return -1;
  int ep0 = open(ep0_path, O_RDWR | O_CLOEXEC);
  if (ep0 < 0) {
    LOG("open %s failed: %s", ep0_path, strerror(errno));
    return -1;
  }
  return ep0;
}

struct ep_desc_no_audio {
  uint8_t bLength;
  uint8_t bDescriptorType;
  uint8_t bEndpointAddress;
  uint8_t bmAttributes;
  uint8_t wMaxPacketSize[2];
  uint8_t bInterval;
} __attribute__((packed));

struct ffs_intf_desc_le {
  uint8_t bLength;
  uint8_t bDescriptorType;
  uint8_t bInterfaceNumber;
  uint8_t bAlternateSetting;
  uint8_t bNumEndpoints;
  uint8_t bInterfaceClass;
  uint8_t bInterfaceSubClass;
  uint8_t bInterfaceProtocol;
  uint8_t iInterface;
} __attribute__((packed));

struct ffs_ss_comp_le {
  uint8_t bLength;
  uint8_t bDescriptorType;
  uint8_t bMaxBurst;
  uint8_t bmAttributes;
  uint8_t wBytesPerInterval[2];
} __attribute__((packed));

struct descs_v2_wire {
  uint8_t magic[4];
  uint8_t length[4];
  uint8_t flags[4];
  uint8_t fs_count[4];
  uint8_t hs_count[4];
  uint8_t ss_count[4];
  struct {
    struct ffs_intf_desc_le intf;
    struct ep_desc_no_audio out;
    struct ep_desc_no_audio in;
  } __attribute__((packed)) fs, hs;
  struct {
    struct ffs_intf_desc_le intf;
    struct ep_desc_no_audio out;
    struct ffs_ss_comp_le out_comp;
    struct ep_desc_no_audio in;
    struct ffs_ss_comp_le in_comp;
  } __attribute__((packed)) ss;
} __attribute__((packed));

struct strings_v2_wire {
  uint8_t magic[4];
  uint8_t length[4];
  uint8_t str_count[4];
  uint8_t lang_count[4];
  uint8_t lang[2];
  char interface_name[sizeof("PS5 Disp")];
} __attribute__((packed));

_Static_assert(sizeof(struct ep_desc_no_audio) == 7, "endpoint desc must be 7B");
_Static_assert(sizeof(struct ffs_intf_desc_le) == 9, "interface desc must be 9B");
_Static_assert(sizeof(struct ffs_ss_comp_le) == 6, "ss comp desc must be 6B");
_Static_assert(sizeof(struct descs_v2_wire) == 24 + 23 + 23 + 35,
               "descs_v2_wire must be 105 bytes");
_Static_assert(sizeof(struct strings_v2_wire) == 16 + 2 + 9,
               "strings_v2_wire must be 27 bytes");

static void fill_interface(struct ffs_intf_desc_le *d) {
  d->bLength = sizeof(*d);
  d->bDescriptorType = USB_DT_INTERFACE;
  d->bInterfaceNumber = 0;
  d->bAlternateSetting = 0;
  d->bNumEndpoints = 2;
  d->bInterfaceClass = 0xff;
  d->bInterfaceSubClass = 0x55;
  d->bInterfaceProtocol = 0x01;
  d->iInterface = 1;
}

static void fill_ep(struct ep_desc_no_audio *d, uint8_t addr, uint16_t mps) {
  d->bLength = sizeof(*d);
  d->bDescriptorType = USB_DT_ENDPOINT;
  d->bEndpointAddress = addr;
  d->bmAttributes = USB_ENDPOINT_XFER_BULK;
  ps5disp_putle16(d->wMaxPacketSize, mps);
  d->bInterval = 0;
}

static void fill_ss_comp(struct ffs_ss_comp_le *d) {
  d->bLength = USB_DT_SS_EP_COMP_SIZE;
  d->bDescriptorType = USB_DT_SS_ENDPOINT_COMP;
  d->bMaxBurst = 15;
  d->bmAttributes = 0;
  ps5disp_putle16(d->wBytesPerInterval, 0);
}

size_t ffs_gadget_build_descriptors(uint8_t *buf, size_t cap) {
  struct descs_v2_wire d;
  if (!buf || cap < sizeof(d)) return 0;
  memset(&d, 0, sizeof(d));
  ps5disp_putle32(d.magic, FUNCTIONFS_DESCRIPTORS_MAGIC_V2);
  ps5disp_putle32(d.length, (uint32_t)sizeof(d));
  ps5disp_putle32(d.flags, FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
                               FUNCTIONFS_HAS_SS_DESC);
  ps5disp_putle32(d.fs_count, 3u);
  ps5disp_putle32(d.hs_count, 3u);
  ps5disp_putle32(d.ss_count, 5u);

  fill_interface(&d.fs.intf);
  fill_ep(&d.fs.out, USB_DIR_OUT | 1, 64);
  fill_ep(&d.fs.in, USB_DIR_IN | 2, 64);

  fill_interface(&d.hs.intf);
  fill_ep(&d.hs.out, USB_DIR_OUT | 1, 512);
  fill_ep(&d.hs.in, USB_DIR_IN | 2, 512);

  fill_interface(&d.ss.intf);
  fill_ep(&d.ss.out, USB_DIR_OUT | 1, 1024);
  fill_ss_comp(&d.ss.out_comp);
  fill_ep(&d.ss.in, USB_DIR_IN | 2, 1024);
  fill_ss_comp(&d.ss.in_comp);

  memcpy(buf, &d, sizeof(d));
  return sizeof(d);
}

size_t ffs_gadget_build_strings(uint8_t *buf, size_t cap) {
  struct strings_v2_wire s;
  if (!buf || cap < sizeof(s)) return 0;
  memset(&s, 0, sizeof(s));
  ps5disp_putle32(s.magic, FUNCTIONFS_STRINGS_MAGIC);
  ps5disp_putle32(s.length, (uint32_t)sizeof(s));
  ps5disp_putle32(s.str_count, 1u);
  ps5disp_putle32(s.lang_count, 1u);
  ps5disp_putle16(s.lang, 0x0409u); /* en-US */
  memcpy(s.interface_name, "PS5 Disp", sizeof("PS5 Disp"));
  memcpy(buf, &s, sizeof(s));
  return sizeof(s);
}

int ffs_gadget_write_descriptors(int ep0) {
  uint8_t desc_buf[256];
  size_t desc_len = ffs_gadget_build_descriptors(desc_buf, sizeof(desc_buf));
  if (!desc_len) return -1;

  ssize_t n = write(ep0, desc_buf, desc_len);
  if (n != (ssize_t)desc_len) {
    LOG("write descriptors failed: n=%zd errno=%s", n, strerror(errno));
    return -1;
  }

  uint8_t str_buf[128];
  size_t str_len = ffs_gadget_build_strings(str_buf, sizeof(str_buf));
  if (!str_len) return -1;

  n = write(ep0, str_buf, str_len);
  if (n != (ssize_t)str_len) {
    LOG("write strings failed: n=%zd errno=%s", n, strerror(errno));
    return -1;
  }
  LOG("FunctionFS descriptors written (FF:55:01, out=0x01 in=0x82, ss_burst=15)");
  return 0;
}

int ffs_gadget_link_and_bind(struct ffs_gadget *g) {
  char linkpath[1024];
  char slot[64];
  int found_slot = -1;

  for (int i = 0; i < 16; ++i) {
    snprintf(slot, sizeof(slot), "function%d", i);
    if (path_join(linkpath, sizeof(linkpath), g->config_dir, slot))
      return -1;
    struct stat st;
    if (lstat(linkpath, &st) != 0 && errno == ENOENT) {
      found_slot = i;
      break;
    }
  }
  if (found_slot < 0) {
    LOG("no free function0..function15 slot in %s", g->config_dir);
    return -1;
  }

  snprintf(g->link_name, sizeof(g->link_name), "function%d", found_slot);
  if (path_join(linkpath, sizeof(linkpath), g->config_dir, g->link_name))
    return -1;

  char target[1024];
  if (path_join(target, sizeof(target), g->root, "functions/" PS5DISP_FFS_FUNC))
    return -1;
  if (symlink(target, linkpath) != 0) {
    LOG("symlink %s -> %s failed: %s", linkpath, target, strerror(errno));
    g->link_name[0] = '\0';
    return -1;
  }
  LOG("linked %s -> %s", linkpath, target);
  if (bind_udc(g, g->udc) != 0) {
    unlink(linkpath);
    g->link_name[0] = '\0';
    return -1;
  }
  return 0;
}

int ffs_gadget_rebind_if_empty(struct ffs_gadget *g) {
  if (!g || !g->snapshot_ok || !g->udc[0]) return -1;
  char path[1024], cur[256];
  snprintf(path, sizeof(path), "%s/UDC", g->root);
  cur[0] = '\0';
  if (read_file_str(path, cur, sizeof(cur)) >= 0) trim(cur);
  if (cur[0] && is_usable_udc(cur)) return 0;
  LOG("UDC cleared externally (adbd reopen); rebinding %s", g->udc);
  return bind_udc(g, g->udc);
}

void ffs_gadget_restore(struct ffs_gadget *g) {
  if (!g || !g->snapshot_ok) return;
  LOG("restoring gadget state");
  unbind_udc(g);
  remove_our_links(g);
  g->link_name[0] = '\0';
  unmount_ffs(g->mountpoint);
  remove_function_dir(g);
  if (strcmp(g->root, PS5DISP_GADGET_ROOT) == 0) {
    struct timespec settle = {0, 350 * 1000 * 1000};
    nanosleep(&settle, NULL);
  }
  const char *rebind = g->orig_udc[0] ? g->orig_udc : g->udc;
  if (bind_udc(g, rebind) != 0) LOG("could not rebind original UDC %s", rebind);
  wakelock_release(g);
  start_hal(g);
  LOG("gadget restored");
}

int ffs_gadget_run_with_guardian(struct ffs_gadget *g, ffs_worker_fn fn,
                                 void *ctx) {
  if (!g || !g->snapshot_ok || !fn) return 1;
  if (ffs_gadget_acquire_lock(g) != 0) return 1;

  int notify[2];
  if (pipe(notify) != 0) {
    perror("pipe");
    ffs_gadget_release_lock(g);
    return 1;
  }
  fcntl(notify[0], F_SETFL, O_NONBLOCK);
  fcntl(notify[0], F_SETFD, FD_CLOEXEC);
  fcntl(notify[1], F_SETFD, FD_CLOEXEC);

  pid_t pid = fork();
  if (pid < 0) {
    perror("fork");
    close(notify[0]);
    close(notify[1]);
    ffs_gadget_release_lock(g);
    return 1;
  }

  if (pid == 0) {
    /* Worker: does not keep guardian's lock fd open. */
    close(notify[0]);
    if (g->lock_fd >= 0) {
      close(g->lock_fd);
      g->lock_fd = -1;
    }
    int rc = fn(ctx, notify[1]);
    close(notify[1]);
    _exit(rc);
  }

  /* Guardian: catch termination signals WITHOUT SA_RESTART, forward them to
   * the worker, escalate to SIGKILL after 3s, and ALWAYS restore gadget state. */
  close(notify[1]);
  g_guard_sig = 0;
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_guard_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);

  int modified = 0;
  int forwarded = 0;
  int escalated = 0;
  uint64_t fwd_ms = 0;
  int pipe_open = 1;
  int child_done = 0;
  int status = 0;

  while (!child_done) {
    if (pipe_open) {
      struct pollfd pfd;
      pfd.fd = notify[0];
      pfd.events = POLLIN;
      pfd.revents = 0;
      int pr = poll(&pfd, 1, 50);
      if (pr > 0) {
        char buf[64];
        for (;;) {
          ssize_t n = read(notify[0], buf, sizeof(buf));
          if (n > 0) {
            for (ssize_t i = 0; i < n; ++i) {
              if (buf[i] == 'M') modified = 1;
            }
          } else if (n == 0) {
            pipe_open = 0;
            break;
          } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
          } else if (errno != EINTR) {
            pipe_open = 0;
            break;
          }
        }
      }
    } else {
      struct timespec ts = {0, 25 * 1000 * 1000};
      nanosleep(&ts, NULL);
    }

    int sig = g_guard_sig;
    if (sig != 0 && !forwarded) {
      LOG("guardian forwarding signal %d to worker pid=%ld", sig, (long)pid);
      kill(pid, sig);
      forwarded = 1;
      fwd_ms = mono_ms();
    } else if (forwarded && !escalated && mono_ms() - fwd_ms >= 3000ull) {
      LOG("worker pid=%ld did not exit within 3s; sending SIGKILL", (long)pid);
      kill(pid, SIGKILL);
      escalated = 1;
    }

    pid_t wr = waitpid(pid, &status, WNOHANG);
    if (wr == pid) {
      child_done = 1;
    } else if (wr < 0 && errno != EINTR) {
      child_done = 1;
    }
  }

  /* Drain any final modification marker bytes. */
  if (pipe_open) {
    char buf[64];
    for (;;) {
      ssize_t n = read(notify[0], buf, sizeof(buf));
      if (n > 0) {
        for (ssize_t i = 0; i < n; ++i) {
          if (buf[i] == 'M') modified = 1;
        }
      } else {
        break;
      }
    }
  }
  close(notify[0]);

  if (modified) ffs_gadget_restore(g);
  ffs_gadget_release_lock(g);

  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
  return 1;
}
