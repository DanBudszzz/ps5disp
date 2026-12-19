#ifndef PS5DISP_HTTP_UI_H
#define PS5DISP_HTTP_UI_H

#include "ps5disp_mux.h"

#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#define HTTP_UI_MAX_CLIENTS 8
#define HTTP_UI_MAX_PORTS (PS5DISP_NUM_TCP_PORTS + PS5DISP_NUM_UDP_PORTS)
#define HTTP_UI_MAX_EVENTS 64
#define HTTP_UI_HIST_LEN 60

struct mux_port_stat {
  char proto[4];
  uint16_t port;
  const char *role;
  const char *lane;
  uint32_t active_flows;
  uint64_t tx_bytes;
  uint64_t rx_bytes;
  uint64_t tx_pkts;
  uint64_t rx_pkts;
};

struct mux_event {
  uint64_t ts_ms;
  char level[8];
  char msg[160];
};

struct mux_hist_pt {
  uint32_t t_s;
  double tx_mbps;
  double rx_mbps;
  uint32_t rtt_p95_us;
  uint32_t video_drops;
  char event[32];
};

struct mux_telemetry {
  /* Link / hardware */
  const char *link_state; /* "connected", "waiting", "reconnecting", "disabled" */
  const char *usb_speed;  /* "high", "super", "full", "unknown" */
  uint32_t session_epoch;
  double uptime_s;
  uint32_t reconnects;
  const char *udc;
  const char *config_link;
  int wakelock;
  int sim_mode;

  /* Throughput */
  double tx_mbps;
  double rx_mbps;
  double peak_tx_mbps;
  double peak_rx_mbps;
  uint64_t total_tx_bytes;
  uint64_t total_rx_bytes;

  /* Latency */
  struct ps5disp_lat_summary rtt;
  double budget_ms;

  /* On-demand 50-packet probe */
  const char *probe_state; /* "idle", "running", "done" */
  uint32_t probe_sent;
  uint32_t probe_ok;
  uint32_t probe_target;
  struct ps5disp_lat_summary probe_rtt;

  /* Integrity */
  uint64_t batches_tx;
  uint64_t batches_rx;
  uint64_t frame_errors;
  uint64_t usb_errors;
  uint64_t video_drops_backpressure;
  uint64_t zlp_pads;

  /* Peer */
  int ps5_connected;
  struct ps5disp_peer_stats ps5;

  /* Port matrix */
  struct mux_port_stat ports[HTTP_UI_MAX_PORTS];

  /* 60s history ring */
  struct mux_hist_pt hist[HTTP_UI_HIST_LEN];
  int hist_head;
  int hist_count;

  /* Event ring */
  struct mux_event events[HTTP_UI_MAX_EVENTS];
  int event_head;
  int event_count;
};

struct http_ui_callbacks {
  void *ctx;
  const struct mux_telemetry *(*get_telemetry)(void *ctx);
  int (*on_probe)(void *ctx);
  void (*on_reset)(void *ctx);
  void (*on_reconnect)(void *ctx);
};

struct http_ui_client {
  int fd;
  int is_sse;
  char req[4096];
  size_t req_len;
  uint8_t *resp;
  size_t resp_len;
  size_t resp_sent;
  uint64_t last_sse_ns;
};

struct http_ui_server {
  int listen_fd;
  uint16_t port;
  const char *ui_dir;
  struct http_ui_callbacks cb;
  struct http_ui_client clients[HTTP_UI_MAX_CLIENTS];
};

int http_ui_start(struct http_ui_server *s, const char *bind_addr,
                  uint16_t port, const char *ui_dir,
                  const struct http_ui_callbacks *cb);
void http_ui_stop(struct http_ui_server *s);

/* Integrate into caller's poll() array. Returns number of entries added. */
int http_ui_fill_pollfds(const struct http_ui_server *s, struct pollfd *fds,
                         int max_fds);
/* Process ready pollfd entries starting at start_idx, plus 500ms SSE ticks. */
void http_ui_service(struct http_ui_server *s, const struct pollfd *fds,
                     int start_idx, int count, uint64_t now_ns);

/* Helper to format status JSON (exposed for tests/diagnostics). */
char *http_ui_format_status_json(const struct mux_telemetry *t,
                                  size_t *len_out);

#endif /* PS5DISP_HTTP_UI_H */
