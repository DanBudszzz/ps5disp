#ifndef PS5DISP_DUALSENSE_HIDRAW_H
#define PS5DISP_DUALSENSE_HIDRAW_H

#include "ps5disp_direct_proto.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ds_hidraw {
  int hid_fd;
  int ff_fd;
  int ff_id;
  int ff_grabbed;
  char ff_path[64];
  int ev_fds[4];
  int n_ev;
  int grabbed;
  int is_bt;
  uint8_t out_seq;
  uint16_t vid;
  uint16_t pid;
  int batt_pct;
  int rumble_active;
  uint8_t last_heavy;
  uint8_t last_light;
  uint8_t last_r, last_g, last_b;
  int last_rgb_valid;
  int trig_logged;
  uint8_t last_triggers[24];
  int last_trig_valid;
  int triggers_active;
  uint64_t last_trig_ns;
  uint64_t last_rumble_ns;
  uint64_t last_rumble_tx_ns;
  uint64_t last_ff_ns;
  char led_path[192];
  char name[96];
  char dev_path[64];
  uint64_t tx_reports;
  uint64_t out_reports;
  uint64_t last_scan_ns;
  uint64_t last_motion_ns;
};

void ds_hidraw_init(struct ds_hidraw *ds);
void ds_hidraw_close(struct ds_hidraw *ds);
/* Returns 1 if newly opened, 0 otherwise. Safe to call repeatedly. */
int ds_hidraw_scan(struct ds_hidraw *ds, uint64_t now_ns);
/* Grab or release DualSense evdev nodes (blocks Android PS button & mouse cursor). */
void ds_hidraw_set_grab(struct ds_hidraw *ds, int want_grab);
/* Returns >0 if a pad state was decoded, 0 on EAGAIN/unsupported report, -1 on detach/error. */
int ds_hidraw_read_report(struct ds_hidraw *ds,
                          struct ps5disp_direct_pad_state *pad_out,
                          struct ps5disp_direct_pad_motion *mot_out,
                          int *has_motion,
                          uint64_t now_ns);
/* Sends scaled rumble (IMU-proven BT 0x31 hdr2 v2 / USB 0x02) + lightbar (kernel leds) + opt-in adaptive triggers (valid_flag0=0x0c only). */
int ds_hidraw_send_output(struct ds_hidraw *ds,
                          const struct ps5disp_direct_pad_output *po,
                          int rumble_en,
                          int rumble_pct,
                          int lightbar_en,
                          int triggers_en);
/* Direct scaled rumble pulse (used by Launcher Test Rumble button). */
int ds_hidraw_set_rumble(struct ds_hidraw *ds, uint8_t heavy, uint8_t light, int rumble_pct);
/* Immediately zeroes both rumble motors. */
int ds_hidraw_stop_rumble(struct ds_hidraw *ds);
/* Cleanly resets L2/R2 adaptive triggers to off (0x05) without touching rumble or LEDs. */
int ds_hidraw_clear_triggers(struct ds_hidraw *ds);

#ifdef __cplusplus
}
#endif

#endif /* PS5DISP_DUALSENSE_HIDRAW_H */
