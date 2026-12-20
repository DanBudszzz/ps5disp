#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

extern uint32_t ps5disp_crc32_nibble(const void *data, size_t len);

static uint64_t mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static int16_t rd_le_i16(const uint8_t *p) {
  return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int find_led_path(char *out, size_t cap) {
  const char *root = "/sys/devices/virtual/misc/uhid";
  DIR *udir = opendir(root);
  if (!udir) return -1;
  struct dirent *ue;
  int found = -1;
  while ((ue = readdir(udir)) != NULL && found < 0) {
    if (!strstr(ue->d_name, "054C:0CE6") && !strstr(ue->d_name, "054C:0DF2")) continue;
    char ldir_p[256];
    snprintf(ldir_p, sizeof(ldir_p), "%s/%s/leds", root, ue->d_name);
    DIR *ldir = opendir(ldir_p);
    if (!ldir) continue;
    struct dirent *le;
    while ((le = readdir(ldir)) != NULL) {
      if (!strstr(le->d_name, ":rgb:indicator")) continue;
      snprintf(out, cap, "%s/%s/multi_intensity", ldir_p, le->d_name);
      found = 0;
      break;
    }
    closedir(ldir);
  }
  closedir(udir);
  return found;
}

static void write_str(const char *path, const char *s) {
  int fd = open(path, O_WRONLY);
  if (fd >= 0) {
    ssize_t w = write(fd, s, strlen(s));
    (void)w;
    close(fd);
  }
}

static void sample_hp_imu(int hid_fd, int duration_ms,
                          double *hp_acc_mg, double *hp_gyr_dps, int *ns) {
  uint64_t end = mono_ms() + (uint64_t)duration_ms;
  double ax[256], ay[256], az[256];
  double gx[256], gy[256], gz[256];
  int n = 0;
  uint8_t buf[128];

  while (read(hid_fd, buf, sizeof(buf)) > 0) {}

  while (mono_ms() < end && n < 256) {
    struct pollfd pfd = {hid_fd, POLLIN, 0};
    int rem = (int)(end - mono_ms());
    if (rem <= 0) break;
    if (poll(&pfd, 1, rem > 20 ? 20 : rem) <= 0) continue;
    ssize_t r = read(hid_fd, buf, sizeof(buf));
    if (r < 64) continue;
    const uint8_t *p = NULL;
    if (buf[0] == 0x31 && r >= 78) p = buf + 2;
    else if (buf[0] == 0x01 && r >= 64) p = buf + 1;
    else continue;

    /* Note: linux hid-playstation.c struct dualsense_input_report:
     * gyro[0..2] at p+15..20, accel[0..2] at p+21..26. */
    gx[n] = (double)rd_le_i16(p + 15) * (2000.0 / 32768.0);
    gy[n] = (double)rd_le_i16(p + 17) * (2000.0 / 32768.0);
    gz[n] = (double)rd_le_i16(p + 19) * (2000.0 / 32768.0);
    ax[n] = (double)rd_le_i16(p + 21) * (1000.0 / 8192.0);
    ay[n] = (double)rd_le_i16(p + 23) * (1000.0 / 8192.0);
    az[n] = (double)rd_le_i16(p + 25) * (1000.0 / 8192.0);
    n++;
  }
  if (ns) *ns = n;
  if (n < 3) {
    *hp_acc_mg = -1.0;
    *hp_gyr_dps = -1.0;
    return;
  }
  double sa = 0.0, sg = 0.0;
  for (int i = 1; i < n; ++i) {
    double dax = ax[i] - ax[i - 1], day = ay[i] - ay[i - 1], daz = az[i] - az[i - 1];
    double dgx = gx[i] - gx[i - 1], dgy = gy[i] - gy[i - 1], dgz = gz[i] - gz[i - 1];
    sa += dax * dax + day * day + daz * daz;
    sg += dgx * dgx + dgy * dgy + dgz * dgz;
  }
  *hp_acc_mg = sqrt(sa / (double)(n - 1));
  *hp_gyr_dps = sqrt(sg / (double)(n - 1));
}

static void trace_marker(const char *msg) {
  int fd = open("/sys/kernel/tracing/trace_marker", O_WRONLY);
  if (fd >= 0) {
    ssize_t w = write(fd, msg, strlen(msg));
    (void)w;
    close(fd);
  }
}

static uint8_t g_seq = 0;

static void send_bt_hdr3(int hid_fd, uint8_t vf0, uint8_t vf2,
                         uint8_t heavy, uint8_t light) {
  uint8_t buf[78];
  memset(buf, 0, sizeof(buf));
  buf[0] = 0x31;
  buf[1] = (uint8_t)((g_seq++ & 0x0fu) << 4);
  buf[2] = 0x10;
  buf[3] = vf0;
  buf[5] = light;
  buf[6] = heavy;
  buf[41] = vf2;
  uint8_t crc_in[75];
  crc_in[0] = 0xa2;
  memcpy(crc_in + 1, buf, 74);
  uint32_t crc = ps5disp_crc32_nibble(crc_in, sizeof(crc_in));
  buf[74] = (uint8_t)(crc & 0xffu);
  buf[75] = (uint8_t)((crc >> 8) & 0xffu);
  buf[76] = (uint8_t)((crc >> 16) & 0xffu);
  buf[77] = (uint8_t)((crc >> 24) & 0xffu);
  ssize_t w = write(hid_fd, buf, sizeof(buf));
  printf("  hdr3 vf0=0x%02x vf2=0x%02x H=%u L=%u wr=%zd errno=%d\n",
         vf0, vf2, heavy, light, w, w < 0 ? errno : 0);
}

static void send_bt_hdr2(int hid_fd, uint8_t vf0, uint8_t vf2,
                         uint8_t heavy, uint8_t light) {
  uint8_t buf[78];
  memset(buf, 0, sizeof(buf));
  buf[0] = 0x31;
  buf[1] = (uint8_t)(((g_seq++ & 0x0fu) << 4) | 0x02u);
  buf[2] = vf0;
  buf[4] = light;
  buf[5] = heavy;
  buf[40] = vf2;
  uint8_t crc_in[75];
  crc_in[0] = 0xa2;
  memcpy(crc_in + 1, buf, 74);
  uint32_t crc = ps5disp_crc32_nibble(crc_in, sizeof(crc_in));
  buf[74] = (uint8_t)(crc & 0xffu);
  buf[75] = (uint8_t)((crc >> 8) & 0xffu);
  buf[76] = (uint8_t)((crc >> 16) & 0xffu);
  buf[77] = (uint8_t)((crc >> 24) & 0xffu);
  ssize_t w = write(hid_fd, buf, sizeof(buf));
  printf("  hdr2 vf0=0x%02x vf2=0x%02x H=%u L=%u wr=%zd errno=%d\n",
         vf0, vf2, heavy, light, w, w < 0 ? errno : 0);
}

static int send_ev_ff(int ff_fd, int *ff_id, uint16_t strong, uint16_t weak) {
  if (strong == 0 && weak == 0) {
    if (*ff_id < 0) return 0;
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_FF;
    ev.code = (uint16_t)*ff_id;
    ev.value = 0;
    ssize_t wr = write(ff_fd, &ev, sizeof(ev));
    printf("  evff stop wr=%zd errno=%d\n", wr, wr < 0 ? errno : 0);
    return wr < 0 ? -1 : 0;
  }
  struct ff_effect eff;
  memset(&eff, 0, sizeof(eff));
  eff.type = FF_RUMBLE;
  eff.id = (int16_t)*ff_id;
  eff.u.rumble.strong_magnitude = strong;
  eff.u.rumble.weak_magnitude = weak;
  eff.replay.length = 1000;
  eff.replay.delay = 0;
  if (ioctl(ff_fd, EVIOCSFF, &eff) != 0) {
    printf("  evff EVIOCSFF errno=%d (%s)\n", errno, strerror(errno));
    return -1;
  }
  *ff_id = eff.id;
  struct input_event play;
  memset(&play, 0, sizeof(play));
  play.type = EV_FF;
  play.code = (uint16_t)*ff_id;
  play.value = 1;
  ssize_t wr = write(ff_fd, &play, sizeof(play));
  printf("  evff play id=%d wr=%zd errno=%d\n", *ff_id, wr, wr < 0 ? errno : 0);
  return wr < 0 ? -1 : 0;
}

static void report(const char *tag, double ba, double bg, double oa, double og, double fa, double fg, int n1, int n2, int n3) {
  printf("RESULT %-20s | BASE acc=%6.1f gyr=%5.1f (%d) | ON acc=%6.1f [%.2fx] gyr=%5.1f [%.2fx] (%d) | OFF acc=%6.1f [%.2fx] gyr=%5.1f (%d)\n",
         tag, ba, bg, n1, oa, ba > 0 ? oa / ba : 0, og, bg > 0 ? og / bg : 0, n2, fa, ba > 0 ? fa / ba : 0, fg, n3);
}

static void run_ff(const char *tag, int hid_fd, int ff_fd, int *ff_id) {
  char m[64];
  snprintf(m, sizeof(m), "BEGIN_%s\n", tag);
  trace_marker(m);
  double ba, bg, oa, og, fa, fg;
  int n1, n2, n3;
  sample_hp_imu(hid_fd, 350, &ba, &bg, &n1);
  send_ev_ff(ff_fd, ff_id, 0xffff, 0xffff);
  usleep(50000);
  sample_hp_imu(hid_fd, 350, &oa, &og, &n2);
  send_ev_ff(ff_fd, ff_id, 0, 0);
  usleep(150000);
  sample_hp_imu(hid_fd, 350, &fa, &fg, &n3);
  report(tag, ba, bg, oa, og, fa, fg, n1, n2, n3);
}

static void run_bt(const char *tag, int hid_fd, int hdr3, uint8_t vf0, uint8_t vf2, uint8_t h, uint8_t l) {
  char m[64];
  snprintf(m, sizeof(m), "BEGIN_%s\n", tag);
  trace_marker(m);
  double ba, bg, oa, og, fa, fg;
  int n1, n2, n3;
  sample_hp_imu(hid_fd, 350, &ba, &bg, &n1);
  if (hdr3) send_bt_hdr3(hid_fd, vf0, vf2, h, l);
  else send_bt_hdr2(hid_fd, vf0, vf2, h, l);
  usleep(50000);
  sample_hp_imu(hid_fd, 350, &oa, &og, &n2);
  if (hdr3) send_bt_hdr3(hid_fd, vf0, vf2, 0, 0);
  else send_bt_hdr2(hid_fd, vf0, vf2, 0, 0);
  usleep(150000);
  sample_hp_imu(hid_fd, 350, &fa, &fg, &n3);
  report(tag, ba, bg, oa, og, fa, fg, n1, n2, n3);
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  int hid_fd = open("/dev/hidraw0", O_RDWR | O_NONBLOCK);
  int ff_fd = open("/dev/input/event11", O_RDWR | O_NONBLOCK);
  if (hid_fd < 0 || ff_fd < 0) {
    perror("open hidraw/event11");
    return 1;
  }
  int ff_id = -1;

  char led_p[256] = {0};
  if (find_led_path(led_p, sizeof(led_p)) == 0) {
    trace_marker("BEGIN_L0_LED_SANITY\n");
    write_str(led_p, "0 255 0\n");
    usleep(250000);
    write_str(led_p, "0 0 255\n");
    usleep(250000);
    printf("L0_LED_SANITY wrote green->blue to %s\n", led_p);
  }

  run_ff("A_EVFF_UNGRAB", hid_fd, ff_fd, &ff_id);

  ioctl(ff_fd, EVIOCGRAB, 1);
  run_ff("B_EVFF_SAME_GRAB", hid_fd, ff_fd, &ff_id);
  ioctl(ff_fd, EVIOCGRAB, 0);

  int gfd = open("/dev/input/event11", O_RDONLY | O_NONBLOCK);
  if (gfd >= 0) ioctl(gfd, EVIOCGRAB, 1);
  run_ff("C_EVFF_SEP_GRAB", hid_fd, ff_fd, &ff_id);
  if (gfd >= 0) { ioctl(gfd, EVIOCGRAB, 0); close(gfd); }

  run_bt("D1_HDR3_V2_200", hid_fd, 1, 0x02, 0x04, 200, 200);
  run_bt("D1_HDR3_V2_80",  hid_fd, 1, 0x02, 0x04, 80, 80);
  run_bt("D2_HDR3_V1_200", hid_fd, 1, 0x03, 0x00, 200, 200);
  run_bt("E1_HDR2_V2_200", hid_fd, 0, 0x02, 0x04, 200, 200);
  run_bt("E1_HDR2_V2_80",  hid_fd, 0, 0x02, 0x04, 80, 80);
  run_bt("E2_HDR2_V1_200", hid_fd, 0, 0x03, 0x00, 200, 200);

  trace_marker("END_PROBE\n");
  send_bt_hdr3(hid_fd, 0x03, 0x04, 0, 0);
  send_bt_hdr2(hid_fd, 0x03, 0x04, 0, 0);
  if (ff_id >= 0) {
    send_ev_ff(ff_fd, &ff_id, 0, 0);
    ioctl(ff_fd, EVIOCRMFF, ff_id);
  }
  close(ff_fd);
  close(hid_fd);
  return 0;
}
