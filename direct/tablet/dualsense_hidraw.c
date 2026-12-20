#include "dualsense_hidraw.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ds-hidraw: " fmt "\n", ##__VA_ARGS__)

/* ScePadButton bits matching ps5/pad.h */
#define DS_PS_CREATE   0x00001u
#define DS_PS_L3       0x00002u
#define DS_PS_R3       0x00004u
#define DS_PS_OPTIONS  0x00008u
#define DS_PS_UP       0x00010u
#define DS_PS_RIGHT    0x00020u
#define DS_PS_DOWN     0x00040u
#define DS_PS_LEFT     0x00080u
#define DS_PS_L2       0x00100u
#define DS_PS_R2       0x00200u
#define DS_PS_L1       0x00400u
#define DS_PS_R1       0x00800u
#define DS_PS_TRIANGLE 0x01000u
#define DS_PS_CIRCLE   0x02000u
#define DS_PS_CROSS    0x04000u
#define DS_PS_SQUARE   0x08000u
#define DS_PS_PS       0x10000u
#define DS_PS_TOUCHPAD 0x100000u

extern uint32_t ps5disp_crc32_nibble(const void *data, size_t len);

static uint64_t ds_mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int16_t rd_le_i16(const uint8_t *p) {
  return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int read_small_file(const char *path, char *buf, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, cap - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = '\0';
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
  return (int)n;
}

static int write_small_file(const char *path, const char *s) {
  int fd = open(path, O_WRONLY);
  if (fd < 0) return -1;
  size_t len = strlen(s);
  ssize_t w = write(fd, s, len);
  close(fd);
  return (w == (ssize_t)len) ? 0 : -1;
}

static int ff_test_bit(const unsigned long *bits, unsigned int bit) {
  const unsigned int w = (unsigned int)(sizeof(unsigned long) * 8u);
  return (int)((bits[bit / w] >> (bit % w)) & 1ul);
}

static void open_ff_and_led(struct ds_hidraw *ds) {
  /* 1. Find main DualSense gamepad evdev node supporting EV_FF / FF_RUMBLE */
  if (ds->ff_fd < 0) {
    DIR *dir = opendir("/sys/class/input");
    if (dir) {
      struct dirent *de;
      while ((de = readdir(dir)) != NULL && ds->ff_fd < 0) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char p[192], vbuf[32], pbuf[32], nbuf[128];
        snprintf(p, sizeof(p), "/sys/class/input/%s/device/id/vendor", de->d_name);
        if (read_small_file(p, vbuf, sizeof(vbuf)) <= 0) continue;
        if (strtoul(vbuf, NULL, 16) != 0x054c) continue;
        snprintf(p, sizeof(p), "/sys/class/input/%s/device/id/product", de->d_name);
        if (read_small_file(p, pbuf, sizeof(pbuf)) <= 0) continue;
        unsigned long pid = strtoul(pbuf, NULL, 16);
        if (pid != 0x0ce6 && pid != 0x0df2) continue;

        snprintf(p, sizeof(p), "/sys/class/input/%s/device/name", de->d_name);
        nbuf[0] = '\0';
        read_small_file(p, nbuf, sizeof(nbuf));
        if (strstr(nbuf, "Touchpad") != NULL || strstr(nbuf, "Motion Sensors") != NULL) {
          continue;
        }

        char evp[64];
        snprintf(evp, sizeof(evp), "/dev/input/%s", de->d_name);
        int fd = open(evp, O_RDWR | O_NONBLOCK);
        if (fd < 0) {
          LOG("open FF %s failed: %s", evp, strerror(errno));
          continue;
        }
        unsigned long ff_bits[(FF_MAX + (sizeof(unsigned long) * 8) - 1) / (sizeof(unsigned long) * 8)];
        memset(ff_bits, 0, sizeof(ff_bits));
        if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff_bits)), ff_bits) >= 0 &&
            ff_test_bit(ff_bits, FF_RUMBLE)) {
          ds->ff_fd = fd;
          ds->ff_id = -1;
          snprintf(ds->ff_path, sizeof(ds->ff_path), "%s", evp);
          LOG("evdev main opened: %s (%s)", evp, nbuf[0] ? nbuf : "DualSense");
        } else {
          close(fd);
        }
      }
      closedir(dir);
    }
  }

  /* 2. Find kernel hid-playstation RGB indicator LED under /sys/devices/virtual/misc/uhid */
  if (!ds->led_path[0]) {
    const char *uhid_root = "/sys/devices/virtual/misc/uhid";
    DIR *udir = opendir(uhid_root);
    if (udir) {
      struct dirent *ue;
      while ((ue = readdir(udir)) != NULL && !ds->led_path[0]) {
        if (strstr(ue->d_name, "054C:0CE6") == NULL &&
            strstr(ue->d_name, "054C:0DF2") == NULL) {
          continue;
        }
        char leds_dir[256];
        snprintf(leds_dir, sizeof(leds_dir), "%s/%s/leds", uhid_root, ue->d_name);
        DIR *ldir = opendir(leds_dir);
        if (!ldir) continue;
        struct dirent *le;
        while ((le = readdir(ldir)) != NULL && !ds->led_path[0]) {
          if (strstr(le->d_name, ":rgb:indicator") == NULL) continue;
          char mi[320], br[320];
          int mn = snprintf(mi, sizeof(mi), "%s/%s/multi_intensity", leds_dir, le->d_name);
          int bn = snprintf(br, sizeof(br), "%s/%s/brightness", leds_dir, le->d_name);
          if (mn > 0 && (size_t)mn < sizeof(ds->led_path) && access(mi, W_OK) == 0) {
            memcpy(ds->led_path, mi, (size_t)mn + 1);
            if (bn > 0 && (size_t)bn < sizeof(br)) {
              write_small_file(br, "255\n");
            }
            LOG("rgb led opened: %s", ds->led_path);
          }
        }
        closedir(ldir);
      }
      closedir(udir);
    }
  }
}

/* IMU-proven BT 0x31 2-byte header ("E1_HDR2_V2"):
 *   buf[0] = 0x31
 *   buf[1] = (seq << 4) | 0x02
 *   buf[2] = valid_flag0 (0x02 = HAPTICS_SELECT for rumble; 0x04/0x08 for R2/L2)
 *   buf[3] = valid_flag1 (0)
 *   buf[4] = motor_right (light)
 *   buf[5] = motor_left  (heavy)
 *   buf[12..22] = R2[11], buf[23..33] = L2[11]
 *   buf[40] = valid_flag2 (0x04 = COMPATIBLE_VIBRATION2 for rumble; 0 for triggers)
 *   buf[74..77] = IEEE CRC-32 LE over [0xA2, buf[0..73]]
 * Verified on live DualSense FW 0x010f0000:
 *   - 3-byte hdr + EV_FF: ON 1.16x-1.23x (no physical vibration)
 *   - 2-byte hdr v1 (0x03/0x00): ON 4.08x, OFF 5.80x (stuck vibrating!)
 *   - 2-byte hdr v2 (0x02/0x04): ON 3.29x (200), 2.77x (80), OFF 0.88x-1.29x (clean stop!)
 */
static int send_raw_bt_rumble(struct ds_hidraw *ds, uint8_t heavy_val, uint8_t light_val) {
  if (!ds || ds->hid_fd < 0) return -1;
  if (ds->is_bt) {
    uint8_t buf[78];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x31;
    buf[1] = (uint8_t)(((ds->out_seq++ & 0x0fu) << 4) | 0x02u);
    buf[2] = 0x02; /* HAPTICS_SELECT (do NOT set 0x01 v1 flag) */
    buf[3] = 0x00; /* valid_flag1 = 0 (do NOT disturb LEDs) */
    buf[4] = light_val;
    buf[5] = heavy_val;
    buf[40] = 0x04; /* COMPATIBLE_VIBRATION2 */
    uint8_t crc_in[75];
    crc_in[0] = 0xa2;
    memcpy(crc_in + 1, buf, 74);
    uint32_t crc = ps5disp_crc32_nibble(crc_in, sizeof(crc_in));
    buf[74] = (uint8_t)(crc & 0xffu);
    buf[75] = (uint8_t)((crc >> 8) & 0xffu);
    buf[76] = (uint8_t)((crc >> 16) & 0xffu);
    buf[77] = (uint8_t)((crc >> 24) & 0xffu);
    ssize_t w = write(ds->hid_fd, buf, sizeof(buf));
    if (w < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        LOG("raw rumble BT failed: %s", strerror(errno));
      }
      return -1;
    }
    return (w == (ssize_t)sizeof(buf)) ? 0 : -1;
  } else {
    uint8_t buf[48];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x02;
    buf[1] = 0x02; /* HAPTICS_SELECT */
    buf[2] = 0x00;
    buf[3] = light_val;
    buf[4] = heavy_val;
    buf[39] = 0x04; /* COMPATIBLE_VIBRATION2 */
    ssize_t w = write(ds->hid_fd, buf, sizeof(buf));
    if (w < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        LOG("raw rumble USB failed: %s", strerror(errno));
      }
      return -1;
    }
    return (w == (ssize_t)sizeof(buf)) ? 0 : -1;
  }
}

static int send_raw_bt_clear_once(struct ds_hidraw *ds) {
  return send_raw_bt_rumble(ds, 0, 0);
}

static int send_raw_triggers_only(struct ds_hidraw *ds, uint8_t valid_mask,
                                  const uint8_t l2[11], const uint8_t r2[11]) {
  if (!ds || ds->hid_fd < 0) return -1;
  uint8_t vf0 = 0;
  if (valid_mask & 0x01u) vf0 |= 0x08u; /* L2 trigger effect only */
  if (valid_mask & 0x02u) vf0 |= 0x04u; /* R2 trigger effect only */
  if (vf0 == 0) return 0;

  if (ds->is_bt) {
    uint8_t buf[78];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x31;
    buf[1] = (uint8_t)(((ds->out_seq++ & 0x0fu) << 4) | 0x02u);
    buf[2] = vf0;  /* ONLY 0x04/0x08: never touch rumble (0x01/0x02) */
    buf[3] = 0x00; /* valid_flag1 = 0: never touch LEDs */
    if (valid_mask & 0x02u) memcpy(buf + 12, r2, 11);
    if (valid_mask & 0x01u) memcpy(buf + 23, l2, 11);
    buf[40] = 0x00; /* valid_flag2 = 0 */
    uint8_t crc_in[75];
    crc_in[0] = 0xa2;
    memcpy(crc_in + 1, buf, 74);
    uint32_t crc = ps5disp_crc32_nibble(crc_in, sizeof(crc_in));
    buf[74] = (uint8_t)(crc & 0xffu);
    buf[75] = (uint8_t)((crc >> 8) & 0xffu);
    buf[76] = (uint8_t)((crc >> 16) & 0xffu);
    buf[77] = (uint8_t)((crc >> 24) & 0xffu);
    ssize_t w = write(ds->hid_fd, buf, sizeof(buf));
    if (w < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        LOG("raw trig BT failed: %s", strerror(errno));
      }
      return -1;
    }
    return 0;
  } else {
    uint8_t buf[48];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x02;
    buf[1] = vf0;  /* ONLY 0x04/0x08: never touch rumble */
    buf[2] = 0x00; /* valid_flag1 = 0 */
    if (valid_mask & 0x02u) memcpy(buf + 11, r2, 11);
    if (valid_mask & 0x01u) memcpy(buf + 22, l2, 11);
    buf[39] = 0x00; /* valid_flag2 = 0 */
    ssize_t w = write(ds->hid_fd, buf, sizeof(buf));
    if (w < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        LOG("raw trig USB failed: %s", strerror(errno));
      }
      return -1;
    }
    return 0;
  }
}

void ds_hidraw_init(struct ds_hidraw *ds) {
  memset(ds, 0, sizeof(*ds));
  ds->hid_fd = -1;
  ds->ff_fd = -1;
  ds->ff_id = -1;
  for (int i = 0; i < 4; ++i) ds->ev_fds[i] = -1;
  ds->batt_pct = -1;
}

static void release_grab(struct ds_hidraw *ds) {
  int released = 0;
  if (ds->ff_fd >= 0 && ds->ff_grabbed) {
    ioctl(ds->ff_fd, EVIOCGRAB, 0);
    ds->ff_grabbed = 0;
    released = 1;
  }
  for (int i = 0; i < ds->n_ev; ++i) {
    if (ds->ev_fds[i] >= 0) {
      ioctl(ds->ev_fds[i], EVIOCGRAB, 0);
      close(ds->ev_fds[i]);
      ds->ev_fds[i] = -1;
      released = 1;
    }
  }
  ds->n_ev = 0;
  if (ds->grabbed || released) {
    ds->grabbed = 0;
    LOG("EVIOCGRAB released");
  }
}

void ds_hidraw_close(struct ds_hidraw *ds) {
  if (ds->hid_fd >= 0 || ds->ff_fd >= 0) {
    ds_hidraw_stop_rumble(ds);
  }
  if (ds->hid_fd >= 0) {
    ds_hidraw_clear_triggers(ds);
  }
  if (ds->ff_fd >= 0) {
    if (ds->ff_id >= 0) {
      ioctl(ds->ff_fd, EVIOCRMFF, ds->ff_id);
      ds->ff_id = -1;
    }
    close(ds->ff_fd);
    ds->ff_fd = -1;
  }
  ds->led_path[0] = '\0';
  ds->last_rgb_valid = 0;
  release_grab(ds);
  if (ds->hid_fd >= 0) {
    close(ds->hid_fd);
    ds->hid_fd = -1;
    LOG("closed %s", ds->dev_path);
  }
  ds->vid = 0;
  ds->pid = 0;
  ds->batt_pct = -1;
  ds->rumble_active = 0;
  ds->last_heavy = 0;
  ds->last_light = 0;
  ds->last_rumble_ns = 0;
  ds->last_rumble_tx_ns = 0;
  ds->last_ff_ns = 0;
  ds->ff_grabbed = 0;
  ds->ff_path[0] = '\0';
  ds->last_trig_valid = 0;
  ds->triggers_active = 0;
  ds->last_trig_ns = 0;
  memset(ds->last_triggers, 0, sizeof(ds->last_triggers));
  ds->name[0] = '\0';
  ds->dev_path[0] = '\0';
}

void ds_hidraw_set_grab(struct ds_hidraw *ds, int want_grab) {
  if (!want_grab || ds->hid_fd < 0) {
    release_grab(ds);
    return;
  }
  if (ds->grabbed) return;

  int count = 0;
  /* Grab main DualSense evdev directly on unified ff_fd (never double-open!) */
  if (ds->ff_fd >= 0 && !ds->ff_grabbed) {
    if (ioctl(ds->ff_fd, EVIOCGRAB, 1) == 0) {
      ds->ff_grabbed = 1;
      count++;
      LOG("EVIOCGRAB locked %s (unified main)", ds->ff_path[0] ? ds->ff_path : "main");
    } else {
      LOG("EVIOCGRAB unified %s failed: %s", ds->ff_path, strerror(errno));
    }
  }

  DIR *dir = opendir("/sys/class/input");
  if (!dir) {
    if (count > 0) ds->grabbed = 1;
    return;
  }
  struct dirent *de;
  while ((de = readdir(dir)) != NULL && ds->n_ev < 4) {
    if (strncmp(de->d_name, "event", 5) != 0) continue;
    char p[160], vbuf[32], pbuf[32], nbuf[128];
    snprintf(p, sizeof(p), "/sys/class/input/%s/device/id/vendor", de->d_name);
    if (read_small_file(p, vbuf, sizeof(vbuf)) <= 0) continue;
    unsigned long vid = strtoul(vbuf, NULL, 16);
    if (vid != 0x054c) continue;
    snprintf(p, sizeof(p), "/sys/class/input/%s/device/id/product", de->d_name);
    if (read_small_file(p, pbuf, sizeof(pbuf)) <= 0) continue;
    unsigned long pid = strtoul(pbuf, NULL, 16);
    if (pid != 0x0ce6 && pid != 0x0df2) continue;

    /* Skip motion-sensors-only node and unified main ff_fd node */
    snprintf(p, sizeof(p), "/sys/class/input/%s/device/name", de->d_name);
    nbuf[0] = '\0';
    read_small_file(p, nbuf, sizeof(nbuf));
    if (strstr(nbuf, "Motion Sensors") != NULL) continue;

    char evp[64];
    snprintf(evp, sizeof(evp), "/dev/input/%s", de->d_name);
    if (ds->ff_path[0] && strcmp(evp, ds->ff_path) == 0) continue;
    int fd = open(evp, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
      LOG("open %s failed: %s", evp, strerror(errno));
      continue;
    }
    if (ioctl(fd, EVIOCGRAB, 1) != 0) {
      LOG("EVIOCGRAB %s failed: %s", evp, strerror(errno));
      close(fd);
      continue;
    }
    ds->ev_fds[ds->n_ev++] = fd;
    count++;
    LOG("EVIOCGRAB locked %s (%s)", evp, nbuf[0] ? nbuf : "DualSense");
  }
  closedir(dir);
  if (count > 0) {
    ds->grabbed = 1;
    LOG("EVIOCGRAB active on %d DualSense evdev node(s)", count);
  }
}

int ds_hidraw_scan(struct ds_hidraw *ds, uint64_t now_ns) {
  if (ds->hid_fd >= 0) return 0;
  if (ds->last_scan_ns != 0 && now_ns - ds->last_scan_ns < 1500000000ull) {
    return 0;
  }
  ds->last_scan_ns = now_ns;

  DIR *dir = opendir("/sys/class/hidraw");
  if (!dir) return 0;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    if (strncmp(de->d_name, "hidraw", 6) != 0) continue;
    char up[160], ubuf[512];
    snprintf(up, sizeof(up), "/sys/class/hidraw/%s/device/uevent", de->d_name);
    if (read_small_file(up, ubuf, sizeof(ubuf)) <= 0) continue;

    unsigned bus = 0, vid = 0, pid = 0;
    const char *id_line = strstr(ubuf, "HID_ID=");
    if (!id_line) continue;
    if (sscanf(id_line, "HID_ID=%x:%x:%x", &bus, &vid, &pid) != 3) continue;
    if (vid != 0x054c || (pid != 0x0ce6 && pid != 0x0df2)) continue;

    char dpath[64];
    snprintf(dpath, sizeof(dpath), "/dev/%s", de->d_name);
    int fd = open(dpath, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
      LOG("open %s failed: %s", dpath, strerror(errno));
      continue;
    }

    ds->hid_fd = fd;
    ds->vid = (uint16_t)vid;
    ds->pid = (uint16_t)pid;
    ds->is_bt = (bus == 0x0005u) ? 1 : 0;
    snprintf(ds->dev_path, sizeof(ds->dev_path), "%s", dpath);

    const char *nl = strstr(ubuf, "HID_NAME=");
    if (nl) {
      nl += 9;
      size_t i = 0;
      while (nl[i] && nl[i] != '\n' && nl[i] != '\r' && i + 1 < sizeof(ds->name)) {
        ds->name[i] = nl[i];
        i++;
      }
      ds->name[i] = '\0';
    } else {
      snprintf(ds->name, sizeof(ds->name), "DualSense Wireless Controller");
    }

    LOG("hidraw opened: %s (%s %04X:%04X bus=%s)", ds->dev_path, ds->name,
        ds->vid, ds->pid, ds->is_bt ? "BT" : "USB");
    open_ff_and_led(ds);
    send_raw_bt_clear_once(ds);
    closedir(dir);
    return 1;
  }
  closedir(dir);
  return 0;
}

int ds_hidraw_read_report(struct ds_hidraw *ds,
                          struct ps5disp_direct_pad_state *pad_out,
                          struct ps5disp_direct_pad_motion *mot_out,
                          int *has_motion,
                          uint64_t now_ns) {
  if (ds->hid_fd < 0) return 0;
  *has_motion = 0;
  uint8_t buf[128];
  int got = 0;

  /* Drain pending reports, keeping the freshest state for minimum latency */
  for (int iter = 0; iter < 16; ++iter) {
    ssize_t n = read(ds->hid_fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
      LOG("read %s error: %s", ds->dev_path, strerror(errno));
      ds_hidraw_close(ds);
      return -1;
    }
    if (n == 0) break;

    const uint8_t *p = NULL;
    if (buf[0] == 0x31 && n >= 78) {
      ds->is_bt = 1;
      p = buf + 2;
    } else if (buf[0] == 0x01 && n >= 64) {
      ds->is_bt = 0;
      p = buf + 1;
    } else {
      continue;
    }

    memset(pad_out, 0, sizeof(*pad_out));
    pad_out->lx = p[0];
    pad_out->ly = p[1];
    pad_out->rx = p[2];
    pad_out->ry = p[3];
    pad_out->l2 = p[4];
    pad_out->r2 = p[5];

    uint32_t btns = 0;
    uint8_t dpad = p[7] & 0x0fu;
    switch (dpad) {
      case 0: btns |= DS_PS_UP; break;
      case 1: btns |= DS_PS_UP | DS_PS_RIGHT; break;
      case 2: btns |= DS_PS_RIGHT; break;
      case 3: btns |= DS_PS_DOWN | DS_PS_RIGHT; break;
      case 4: btns |= DS_PS_DOWN; break;
      case 5: btns |= DS_PS_DOWN | DS_PS_LEFT; break;
      case 6: btns |= DS_PS_LEFT; break;
      case 7: btns |= DS_PS_UP | DS_PS_LEFT; break;
      default: break;
    }
    if (p[7] & 0x10u) btns |= DS_PS_SQUARE;
    if (p[7] & 0x20u) btns |= DS_PS_CROSS;
    if (p[7] & 0x40u) btns |= DS_PS_CIRCLE;
    if (p[7] & 0x80u) btns |= DS_PS_TRIANGLE;

    if (p[8] & 0x01u) btns |= DS_PS_L1;
    if (p[8] & 0x02u) btns |= DS_PS_R1;
    if (p[8] & 0x04u) btns |= DS_PS_L2;
    if (p[8] & 0x08u) btns |= DS_PS_R2;
    if (p[8] & 0x10u) btns |= DS_PS_CREATE;
    if (p[8] & 0x20u) btns |= DS_PS_OPTIONS;
    if (p[8] & 0x40u) btns |= DS_PS_L3;
    if (p[8] & 0x80u) btns |= DS_PS_R3;

    if (p[9] & 0x01u) btns |= DS_PS_PS;
    if (p[9] & 0x02u) btns |= DS_PS_TOUCHPAD;
    if (pad_out->l2 > 12u) btns |= DS_PS_L2;
    if (pad_out->r2 > 12u) btns |= DS_PS_R2;
    pad_out->buttons = btns;

    /* 2-finger capacitive touchpad (0..1919 x 0..1079) */
    uint8_t tc = 0;
    const uint8_t *t0 = p + 32;
    const uint8_t *t1 = p + 36;
    if ((t0[0] & 0x80u) == 0) {
      pad_out->touch0_id = t0[0] & 0x7fu;
      pad_out->touch0_x = (uint16_t)(t0[1] | (((uint16_t)t0[2] & 0x0fu) << 8));
      pad_out->touch0_y = (uint16_t)((t0[2] >> 4) | ((uint16_t)t0[3] << 4));
      tc++;
    }
    if ((t1[0] & 0x80u) == 0) {
      uint8_t id = t1[0] & 0x7fu;
      uint16_t x = (uint16_t)(t1[1] | (((uint16_t)t1[2] & 0x0fu) << 8));
      uint16_t y = (uint16_t)((t1[2] >> 4) | ((uint16_t)t1[3] << 4));
      if (tc == 0) {
        pad_out->touch0_id = id;
        pad_out->touch0_x = x;
        pad_out->touch0_y = y;
      } else {
        pad_out->touch1_id = id;
        pad_out->touch1_x = x;
        pad_out->touch1_y = y;
      }
      tc++;
    }
    pad_out->touch_count = tc;

    int blevel = (int)(p[52] & 0x0fu);
    int bpct = blevel * 10 + 5;
    if (bpct > 100) bpct = 100;
    ds->batt_pct = bpct;

    if (mot_out && now_ns - ds->last_motion_ns >= 8000000ull) {
      const float g_scale = (2000.0f / 32768.0f) * (3.14159265f / 180.0f);
      const float a_scale = 1.0f / 8192.0f;
      mot_out->gyro[0] = (float)rd_le_i16(p + 15) * g_scale;
      mot_out->gyro[1] = (float)rd_le_i16(p + 17) * g_scale;
      mot_out->gyro[2] = (float)rd_le_i16(p + 19) * g_scale;
      mot_out->accel[0] = (float)rd_le_i16(p + 21) * a_scale;
      mot_out->accel[1] = (float)rd_le_i16(p + 23) * a_scale;
      mot_out->accel[2] = (float)rd_le_i16(p + 25) * a_scale;
      *has_motion = 1;
      ds->last_motion_ns = now_ns;
    }
    got = 1;
  }

  if (got) ds->tx_reports++;
  return got;
}

int ds_hidraw_send_output(struct ds_hidraw *ds,
                          const struct ps5disp_direct_pad_output *po,
                          int rumble_en,
                          int rumble_pct,
                          int lightbar_en,
                          int triggers_en) {
  if (!ds || !po) return -1;

  if (rumble_pct < 0) rumble_pct = 0;
  if (rumble_pct > 100) rumble_pct = 100;

  /* Log first 5 non-zero trigger payloads from PS5 for inspection. */
  if (ds->trig_logged < 5) {
    int any_nz = 0;
    for (int i = 0; i < 24; ++i) {
      if (po->triggers[i] != 0) {
        any_nz = 1;
        break;
      }
    }
    if (any_nz) {
      char hbuf[80];
      int hp = 0;
      for (int i = 0; i < 24 && hp + 4 < (int)sizeof(hbuf); ++i) {
        hp += snprintf(hbuf + hp, sizeof(hbuf) - (size_t)hp, "%s%02x",
                       i ? " " : "", po->triggers[i]);
      }
      LOG("ps5-triggers[%d]: %s", ds->trig_logged, hbuf);
      ds->trig_logged++;
    }
  }

  uint8_t heavy_val = 0;
  uint8_t light_val = 0;
  if (rumble_en && rumble_pct > 0) {
    if (po->motor_heavy > 0) {
      uint32_t hv = ((uint32_t)po->motor_heavy * (uint32_t)rumble_pct + 50u) / 100u;
      if (hv == 0) hv = 1;
      if (hv > 255u) hv = 255u;
      heavy_val = (uint8_t)hv;
    }
    if (po->motor_light > 0) {
      uint32_t lv = ((uint32_t)po->motor_light * (uint32_t)rumble_pct + 50u) / 100u;
      if (lv == 0) lv = 1;
      if (lv > 255u) lv = 255u;
      light_val = (uint8_t)lv;
    }
  }

  /* 1. Rumble via IMU-proven BT 0x31 2-byte header v2 (0x02/0x04) / USB 0x02.
   *    0,0 stops immediately with zero rate-limit; non-zero updates >=25ms + 400ms keepalive. */
  if (ds->hid_fd >= 0) {
    uint64_t now = ds_mono_ns();
    if (heavy_val == 0 && light_val == 0) {
      if (ds->rumble_active || ds->last_heavy != 0 || ds->last_light != 0) {
        if (send_raw_bt_rumble(ds, 0, 0) == 0) {
          LOG("rumble-out: heavy=0 light=0 bt=%d", ds->is_bt);
          ds->rumble_active = 0;
          ds->last_heavy = 0;
          ds->last_light = 0;
          ds->last_rumble_tx_ns = now;
          ds->out_reports++;
        }
      }
    } else {
      int changed = (heavy_val != ds->last_heavy || light_val != ds->last_light);
      int need_keepalive = (now - ds->last_rumble_tx_ns >= 400000000ull);
      int rate_ok = (!ds->rumble_active || (now - ds->last_rumble_tx_ns >= 25000000ull));
      if ((changed && rate_ok) || need_keepalive) {
        if (send_raw_bt_rumble(ds, heavy_val, light_val) == 0) {
          if (changed) {
            LOG("rumble-out: heavy=%u light=%u pct=%d bt=%d",
                heavy_val, light_val, rumble_pct, ds->is_bt);
          }
          ds->rumble_active = 1;
          ds->last_heavy = heavy_val;
          ds->last_light = light_val;
          ds->last_rumble_ns = now;
          ds->last_rumble_tx_ns = now;
          ds->out_reports++;
        }
      }
    }
  }

  /* 2. Lightbar RGB via kernel hid-playstation.c leds sysfs */
  if (lightbar_en && ds->led_path[0]) {
    if (!ds->last_rgb_valid || po->color_r != ds->last_r ||
        po->color_g != ds->last_g || po->color_b != ds->last_b) {
      char rgb_buf[32];
      snprintf(rgb_buf, sizeof(rgb_buf), "%u %u %u\n",
               po->color_r, po->color_g, po->color_b);
      if (write_small_file(ds->led_path, rgb_buf) == 0) {
        ds->last_r = po->color_r;
        ds->last_g = po->color_g;
        ds->last_b = po->color_b;
        ds->last_rgb_valid = 1;
      }
    }
  }

  /* 3. Opt-in Adaptive Triggers (strictly change-driven, valid_flag0=0x0c only) */
  if (!triggers_en) {
    if (ds->triggers_active) {
      ds_hidraw_clear_triggers(ds);
    }
  } else if (ds->hid_fd >= 0) {
    uint8_t mask = po->triggers[0] & 0x03u;
    if (mask == 0) {
      if (po->triggers[1] != 0) mask |= 0x01u;
      if (po->triggers[12] != 0) mask |= 0x02u;
    }
    if (mask != 0) {
      int changed = !ds->last_trig_valid ||
                    memcmp(po->triggers, ds->last_triggers, 23) != 0;
      uint64_t now_t = ds_mono_ns();
      if (changed && (!ds->last_trig_valid || (now_t - ds->last_trig_ns >= 25000000ull))) {
        if (send_raw_triggers_only(ds, mask, po->triggers + 1, po->triggers + 12) == 0) {
          memcpy(ds->last_triggers, po->triggers, 24);
          ds->last_trig_valid = 1;
          ds->last_trig_ns = now_t;
          ds->out_reports++;
          int active = (((mask & 0x01u) && po->triggers[1] != 0x05u && po->triggers[1] != 0x00u) ||
                        ((mask & 0x02u) && po->triggers[12] != 0x05u && po->triggers[12] != 0x00u))
                           ? 1 : 0;
          ds->triggers_active = active;
          LOG("trig-out: mask=0x%x l2=%02x r2=%02x active=%d",
              mask, po->triggers[1], po->triggers[12], active);
        }
      }
    }
  }
  return 0;
}

int ds_hidraw_clear_triggers(struct ds_hidraw *ds) {
  if (!ds) return 0;
  if (ds->hid_fd < 0 || (!ds->triggers_active && !ds->last_trig_valid)) {
    ds->triggers_active = 0;
    ds->last_trig_valid = 0;
    memset(ds->last_triggers, 0, sizeof(ds->last_triggers));
    return 0;
  }
  uint8_t off11[11];
  memset(off11, 0, sizeof(off11));
  off11[0] = 0x05;
  int rc = send_raw_triggers_only(ds, 0x03u, off11, off11);
  if (rc == 0) {
    LOG("trig-clear: L2/R2 off");
    ds->out_reports++;
  }
  ds->triggers_active = 0;
  ds->last_trig_valid = 0;
  memset(ds->last_triggers, 0, sizeof(ds->last_triggers));
  return rc;
}

int ds_hidraw_set_rumble(struct ds_hidraw *ds, uint8_t heavy, uint8_t light, int rumble_pct) {
  if (!ds || ds->hid_fd < 0) return -1;
  if (rumble_pct < 0) rumble_pct = 0;
  if (rumble_pct > 100) rumble_pct = 100;
  uint8_t hv = 0, lv = 0;
  if (rumble_pct > 0) {
    if (heavy > 0) {
      uint32_t v = ((uint32_t)heavy * (uint32_t)rumble_pct + 50u) / 100u;
      hv = (uint8_t)(v == 0 ? 1u : (v > 255u ? 255u : v));
    }
    if (light > 0) {
      uint32_t v = ((uint32_t)light * (uint32_t)rumble_pct + 50u) / 100u;
      lv = (uint8_t)(v == 0 ? 1u : (v > 255u ? 255u : v));
    }
  }
  int rc = send_raw_bt_rumble(ds, hv, lv);
  if (rc == 0) {
    uint64_t now = ds_mono_ns();
    ds->rumble_active = (hv > 0 || lv > 0) ? 1 : 0;
    ds->last_heavy = hv;
    ds->last_light = lv;
    if (ds->rumble_active) ds->last_rumble_ns = now;
    ds->last_rumble_tx_ns = now;
    ds->out_reports++;
    LOG("rumble-pulse: heavy=%u light=%u pct=%d bt=%d", hv, lv, rumble_pct, ds->is_bt);
  }
  return rc;
}

int ds_hidraw_stop_rumble(struct ds_hidraw *ds) {
  if (!ds) return 0;
  int rc = 0;
  if (ds->hid_fd >= 0) {
    rc = send_raw_bt_rumble(ds, 0, 0);
  }
  if (ds->ff_fd >= 0 && ds->ff_id >= 0) {
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_FF;
    ev.code = (uint16_t)ds->ff_id;
    ev.value = 0;
    ssize_t wr = write(ds->ff_fd, &ev, sizeof(ev));
    (void)wr;
  }
  ds->rumble_active = 0;
  ds->last_heavy = 0;
  ds->last_light = 0;
  return rc;
}
