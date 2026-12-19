#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ffs_gadget.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ps5disp-sink: " fmt "\n", ##__VA_ARGS__)

static int path_join(char *out, size_t cap, const char *a, const char *b) {
  int n = snprintf(out, cap, "%s/%s", a, b);
  return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

static ssize_t read_file(const char *path, char *buf, size_t cap) {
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

static int write_file(const char *path, const char *data, size_t len) {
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
  int rc = close(fd);
  return rc;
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

static int snapshot_udc(struct ffs_gadget *g) {
  char path[1024], value[256];
  snprintf(path, sizeof(path), "%s/UDC", g->root);
  value[0] = '\0';
  if (read_file(path, value, sizeof(value)) >= 0) trim(value);
  if (!value[0]) {
    DIR *dir = opendir("/sys/class/udc");
    if (dir) {
      struct dirent *de;
      while ((de = readdir(dir))) {
        if (de->d_name[0] == '.') continue;
        snprintf(value, sizeof(value), "%.255s", de->d_name);
        break;
      }
      closedir(dir);
    }
  }
  if (!value[0]) snprintf(value, sizeof(value), "a600000.dwc3");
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
  memset(g, 0, sizeof(*g));
  snprintf(g->root, sizeof(g->root), "%.511s", root);
  snprintf(g->hal_service, sizeof(g->hal_service), "%.127s", hal_service);
  const char *mp = getenv("PS5DISP_FFS_MOUNT");
  snprintf(g->mountpoint, sizeof(g->mountpoint), "%.255s",
           (mp && mp[0]) ? mp : PS5DISP_FFS_MOUNT);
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
  if (rc != 0) LOG("setprop ctl.start %s failed", g->hal_service);
  else LOG("HAL restart requested");
  return rc;
}

static int unbind_udc(const struct ffs_gadget *g) {
  char path[1024];
  snprintf(path, sizeof(path), "%s/UDC", g->root);
  if (write_file(path, "\n", 1) != 0) {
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
  if (write_file(path, value, strlen(value)) != 0) {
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

static int remove_link_if_ours(const struct ffs_gadget *g) {
  char linkpath[512];
  if (path_join(linkpath, sizeof(linkpath), g->config_dir, "function1"))
    return -1;
  struct stat st;
  if (lstat(linkpath, &st) != 0) {
    if (errno == ENOENT) return 0;
    return -1;
  }
  if (!is_our_link(linkpath)) {
    LOG("refusing to remove foreign %s", linkpath);
    return -1;
  }
  if (unlink(linkpath) != 0) {
    LOG("unlink %s failed: %s", linkpath, strerror(errno));
    return -1;
  }
  LOG("removed %s", linkpath);
  return 0;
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
  char func[512];
  if (path_join(func, sizeof(func), g->root, "functions/" PS5DISP_FFS_FUNC))
    return;
  if (rmdir(func) == 0) {
    LOG("removed %s", func);
  } else if (errno != ENOENT) {
    LOG("rmdir %s failed: %s", func, strerror(errno));
  }
}

int ffs_gadget_prepare(struct ffs_gadget *g) {
  char func[512], mountpoint_src[512];
  if (!g->snapshot_ok) return -1;

  if (stop_hal(g) != 0) return -1;
  unbind_udc(g);

  /* Remove stale state from an earlier run. */
  unmount_ffs(g->mountpoint);
  if (remove_link_if_ours(g) != 0) return -1;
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
  uint16_t wMaxPacketSize;
  uint8_t bInterval;
} __attribute__((packed));

static void fill_interface(struct usb_interface_descriptor *d) {
  memset(d, 0, sizeof(*d));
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
  memset(d, 0, sizeof(*d));
  d->bLength = sizeof(*d);
  d->bDescriptorType = USB_DT_ENDPOINT;
  d->bEndpointAddress = addr;
  d->bmAttributes = USB_ENDPOINT_XFER_BULK;
  d->wMaxPacketSize = mps;
  d->bInterval = 0;
}

static void fill_ss_comp(struct usb_ss_ep_comp_descriptor *d) {
  memset(d, 0, sizeof(*d));
  d->bLength = USB_DT_SS_EP_COMP_SIZE;
  d->bDescriptorType = USB_DT_SS_ENDPOINT_COMP;
  d->bMaxBurst = 0;
  d->bmAttributes = 0;
  d->wBytesPerInterval = 0;
}

struct descs_v2 {
  struct usb_functionfs_descs_head_v2 header;
  uint32_t fs_count;
  uint32_t hs_count;
  uint32_t ss_count;
  struct {
    struct usb_interface_descriptor intf;
    struct ep_desc_no_audio out;
    struct ep_desc_no_audio in;
  } __attribute__((packed)) fs, hs;
  struct {
    struct usb_interface_descriptor intf;
    struct ep_desc_no_audio out;
    struct usb_ss_ep_comp_descriptor out_comp;
    struct ep_desc_no_audio in;
    struct usb_ss_ep_comp_descriptor in_comp;
  } __attribute__((packed)) ss;
} __attribute__((packed));

struct strings_v2 {
  struct usb_functionfs_strings_head header;
  uint16_t lang;
  char interface_name[sizeof("PS5 Disp")];
} __attribute__((packed));

int ffs_gadget_write_descriptors(int ep0) {
  struct descs_v2 d;
  memset(&d, 0, sizeof(d));
  d.header.magic = FUNCTIONFS_DESCRIPTORS_MAGIC_V2;
  d.header.length = sizeof(d);
  d.header.flags = FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
                   FUNCTIONFS_HAS_SS_DESC;
  d.fs_count = 3;
  d.hs_count = 3;
  d.ss_count = 5;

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

  ssize_t n = write(ep0, &d, sizeof(d));
  if (n != (ssize_t)sizeof(d)) {
    LOG("write descriptors failed: n=%zd errno=%s", n, strerror(errno));
    return -1;
  }

  struct strings_v2 s;
  memset(&s, 0, sizeof(s));
  s.header.magic = FUNCTIONFS_STRINGS_MAGIC;
  s.header.length = sizeof(s);
  s.header.str_count = 1;
  s.header.lang_count = 1;
  s.lang = 0x0409; /* en-US */
  memcpy(s.interface_name, "PS5 Disp", sizeof("PS5 Disp"));
  n = write(ep0, &s, sizeof(s));
  if (n != (ssize_t)sizeof(s)) {
    LOG("write strings failed: n=%zd errno=%s", n, strerror(errno));
    return -1;
  }
  LOG("FunctionFS descriptors written (FF:55:01, out=0x01 in=0x82)");
  return 0;
}

int ffs_gadget_link_and_bind(struct ffs_gadget *g) {
  char linkpath[512];
  if (path_join(linkpath, sizeof(linkpath), g->config_dir, "function1"))
    return -1;
  if (symlink("../../functions/" PS5DISP_FFS_FUNC, linkpath) != 0) {
    LOG("symlink %s failed: %s", linkpath, strerror(errno));
    return -1;
  }
  LOG("linked %s -> ../../functions/%s", linkpath, PS5DISP_FFS_FUNC);
  if (bind_udc(g, g->udc) != 0) {
    unlink(linkpath);
    return -1;
  }
  return 0;
}

void ffs_gadget_restore(struct ffs_gadget *g) {
  if (!g || !g->snapshot_ok) return;
  LOG("restoring gadget state");
  unbind_udc(g);
  remove_link_if_ours(g);
  unmount_ffs(g->mountpoint);
  remove_function_dir(g);
  if (bind_udc(g, g->udc) != 0) LOG("could not rebind original UDC");
  start_hal(g);
  LOG("gadget restored");
}
