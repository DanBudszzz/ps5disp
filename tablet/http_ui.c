#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "http_ui.h"

#if __has_include("ui_bundle.h")
#include "ui_bundle.h"
#define HAVE_UI_BUNDLE 1
#else
#define HAVE_UI_BUNDLE 0
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define SSE_INTERVAL_NS 500000000ull

struct strbuf {
  char *buf;
  size_t len;
  size_t cap;
  int oom;
};

static void sb_init(struct strbuf *sb, size_t init_cap) {
  sb->buf = malloc(init_cap);
  sb->len = 0;
  sb->cap = sb->buf ? init_cap : 0;
  sb->oom = sb->buf ? 0 : 1;
  if (sb->buf) sb->buf[0] = '\0';
}

static void sb_reserve(struct strbuf *sb, size_t extra) {
  if (sb->oom) return;
  if (sb->len + extra + 1u <= sb->cap) return;
  size_t ncap = sb->cap ? sb->cap * 2u : 1024u;
  while (ncap < sb->len + extra + 1u) ncap *= 2u;
  char *nb = realloc(sb->buf, ncap);
  if (!nb) {
    sb->oom = 1;
    return;
  }
  sb->buf = nb;
  sb->cap = ncap;
}

static void sb_printf(struct strbuf *sb, const char *fmt, ...) {
  if (sb->oom) return;
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int need = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (need < 0) {
    va_end(ap2);
    sb->oom = 1;
    return;
  }
  sb_reserve(sb, (size_t)need);
  if (!sb->oom) {
    vsnprintf(sb->buf + sb->len, (size_t)need + 1u, fmt, ap2);
    sb->len += (size_t)need;
  }
  va_end(ap2);
}

static void sb_json_str(struct strbuf *sb, const char *s) {
  sb_printf(sb, "\"");
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
      if (*p == '"' || *p == '\\')
        sb_printf(sb, "\\%c", *p);
      else if (*p == '\n')
        sb_printf(sb, "\\n");
      else if (*p == '\r')
        sb_printf(sb, "\\r");
      else if (*p == '\t')
        sb_printf(sb, "\\t");
      else if (*p < 0x20)
        sb_printf(sb, "\\u%04x", (unsigned)*p);
      else
        sb_printf(sb, "%c", *p);
    }
  }
  sb_printf(sb, "\"");
}

char *http_ui_format_status_json(const struct mux_telemetry *t,
                                  size_t *len_out) {
  struct strbuf sb;
  sb_init(&sb, 8192);

  sb_printf(&sb, "{\"link\":{\"state\":");
  sb_json_str(&sb, t->link_state ? t->link_state : "waiting");
  sb_printf(&sb, ",\"usb_speed\":");
  sb_json_str(&sb, t->usb_speed ? t->usb_speed : "unknown");
  sb_printf(&sb, ",\"session_epoch\":%u,\"uptime_s\":%.1f,\"reconnects\":%u,"
                 "\"udc\":",
            t->session_epoch, t->uptime_s, t->reconnects);
  sb_json_str(&sb, t->udc ? t->udc : "");
  sb_printf(&sb, ",\"config_link\":");
  sb_json_str(&sb, t->config_link ? t->config_link : "");
  sb_printf(&sb, ",\"wakelock\":%s,\"sim_mode\":%s},",
            t->wakelock ? "true" : "false", t->sim_mode ? "true" : "false");

  sb_printf(&sb, "\"throughput\":{\"tx_mbps\":%.2f,\"rx_mbps\":%.2f,"
                 "\"peak_tx_mbps\":%.2f,\"peak_rx_mbps\":%.2f,"
                 "\"total_tx_bytes\":%llu,\"total_rx_bytes\":%llu,"
                 "\"history\":[",
            t->tx_mbps, t->rx_mbps, t->peak_tx_mbps, t->peak_rx_mbps,
            (unsigned long long)t->total_tx_bytes,
            (unsigned long long)t->total_rx_bytes);

  int hstart =
      (t->hist_count < HTTP_UI_HIST_LEN) ? 0 : t->hist_head;
  for (int i = 0; i < t->hist_count; ++i) {
    const struct mux_hist_pt *pt =
        &t->hist[(hstart + i) % HTTP_UI_HIST_LEN];
    if (i > 0) sb_printf(&sb, ",");
    sb_printf(&sb,
              "{\"t\":%u,\"tx_mbps\":%.2f,\"rx_mbps\":%.2f,"
              "\"rtt_p95_us\":%u,\"video_drops\":%u,\"event\":",
              pt->t_s, pt->tx_mbps, pt->rx_mbps, pt->rtt_p95_us,
              pt->video_drops);
    sb_json_str(&sb, pt->event);
    sb_printf(&sb, "}");
  }
  sb_printf(&sb, "]},");

  sb_printf(&sb,
            "\"latency\":{\"rtt_p50_us\":%u,\"rtt_p95_us\":%u,"
            "\"rtt_p99_us\":%u,\"rtt_max_us\":%u,\"samples\":%llu,"
            "\"budget_ms\":%.1f,\"probe_state\":",
            t->rtt.p50_us, t->rtt.p95_us, t->rtt.p99_us, t->rtt.max_us,
            (unsigned long long)t->rtt.total_samples,
            t->budget_ms > 0.0 ? t->budget_ms : 20.0);
  sb_json_str(&sb, t->probe_state ? t->probe_state : "idle");
  sb_printf(&sb,
            ",\"probe_sent\":%u,\"probe_ok\":%u,\"probe_target\":%u,"
            "\"probe_p50_us\":%u,\"probe_p95_us\":%u,\"probe_p99_us\":%u,"
            "\"probe_max_us\":%u},",
            t->probe_sent, t->probe_ok, t->probe_target, t->probe_rtt.p50_us,
            t->probe_rtt.p95_us, t->probe_rtt.p99_us, t->probe_rtt.max_us);

  sb_printf(&sb,
            "\"integrity\":{\"batches_tx\":%llu,\"batches_rx\":%llu,"
            "\"frame_errors\":%llu,\"usb_errors\":%llu,"
            "\"video_drops_backpressure\":%llu,\"zlp_pads\":%llu},",
            (unsigned long long)t->batches_tx,
            (unsigned long long)t->batches_rx,
            (unsigned long long)t->frame_errors,
            (unsigned long long)t->usb_errors,
            (unsigned long long)t->video_drops_backpressure,
            (unsigned long long)t->zlp_pads);

  sb_printf(&sb, "\"ports\":[");
  for (int i = 0; i < HTTP_UI_MAX_PORTS; ++i) {
    const struct mux_port_stat *p = &t->ports[i];
    if (i > 0) sb_printf(&sb, ",");
    sb_printf(&sb, "{\"proto\":");
    sb_json_str(&sb, p->proto);
    sb_printf(&sb, ",\"port\":%u,\"role\":", (unsigned)p->port);
    sb_json_str(&sb, p->role);
    sb_printf(&sb, ",\"lane\":");
    sb_json_str(&sb, p->lane);
    sb_printf(&sb,
              ",\"active_flows\":%u,\"tx_bytes\":%llu,\"rx_bytes\":%llu,"
              "\"tx_pkts\":%llu,\"rx_pkts\":%llu,\"state\":",
              p->active_flows, (unsigned long long)p->tx_bytes,
              (unsigned long long)p->rx_bytes, (unsigned long long)p->tx_pkts,
              (unsigned long long)p->rx_pkts);
    sb_json_str(&sb, p->active_flows > 0
                         ? "active"
                         : ((p->tx_pkts || p->rx_pkts) ? "seen" : "idle"));
    sb_printf(&sb, "}");
  }
  sb_printf(&sb, "],");

  sb_printf(&sb,
            "\"ps5\":{\"connected\":%s,\"target_host\":\"127.0.0.1\","
            "\"tx_bytes\":%llu,\"rx_bytes\":%llu,\"usb_errors\":%u,"
            "\"video_drops\":%u,\"active_tcp\":%u,\"active_udp\":%u},",
            t->ps5_connected ? "true" : "false",
            (unsigned long long)t->ps5.tx_bytes,
            (unsigned long long)t->ps5.rx_bytes, t->ps5.usb_errors,
            t->ps5.video_drops, t->ps5.active_tcp, t->ps5.active_udp);

  sb_printf(&sb, "\"events\":[");
  int estart =
      (t->event_count < HTTP_UI_MAX_EVENTS) ? 0 : t->event_head;
  for (int i = 0; i < t->event_count; ++i) {
    const struct mux_event *e =
        &t->events[(estart + i) % HTTP_UI_MAX_EVENTS];
    if (i > 0) sb_printf(&sb, ",");
    sb_printf(&sb, "{\"ts_ms\":%llu,\"level\":",
              (unsigned long long)e->ts_ms);
    sb_json_str(&sb, e->level);
    sb_printf(&sb, ",\"msg\":");
    sb_json_str(&sb, e->msg);
    sb_printf(&sb, "}");
  }
  sb_printf(&sb, "]}\n");

  if (sb.oom) {
    free(sb.buf);
    if (len_out) *len_out = 0;
    return NULL;
  }
  if (len_out) *len_out = sb.len;
  return sb.buf;
}

static void client_close(struct http_ui_client *c) {
  if (c->fd >= 0) close(c->fd);
  free(c->resp);
  memset(c, 0, sizeof(*c));
  c->fd = -1;
}

static int client_queue(struct http_ui_client *c, const void *data,
                        size_t len) {
  if (c->resp_sent > 0 && c->resp_sent == c->resp_len) {
    free(c->resp);
    c->resp = NULL;
    c->resp_len = 0;
    c->resp_sent = 0;
  }
  size_t rem = c->resp_len - c->resp_sent;
  if (rem + len > 512u * 1024u) return -1;
  uint8_t *nb = realloc(c->resp, c->resp_len + len);
  if (!nb) return -1;
  memcpy(nb + c->resp_len, data, len);
  c->resp = nb;
  c->resp_len += len;
  return 0;
}

static void client_flush(struct http_ui_client *c) {
  while (c->fd >= 0 && c->resp_sent < c->resp_len) {
    ssize_t n = send(c->fd, c->resp + c->resp_sent, c->resp_len - c->resp_sent,
#ifdef MSG_NOSIGNAL
                     MSG_NOSIGNAL
#else
                     0
#endif
    );
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      client_close(c);
      return;
    }
    if (n == 0) {
      client_close(c);
      return;
    }
    c->resp_sent += (size_t)n;
  }
  if (c->fd >= 0 && c->resp_sent == c->resp_len && !c->is_sse) {
    client_close(c);
  }
}

static void send_http_response(struct http_ui_client *c, const char *status,
                               const char *ctype, const char *extra_hdr,
                               const void *body, size_t body_len) {
  char hdr[512];
  int hn = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 %s\r\n"
                    "Content-Type: %s\r\n"
                    "Content-Length: %zu\r\n"
                    "X-Content-Type-Options: nosniff\r\n"
                    "Cache-Control: no-store\r\n"
                    "%s"
                    "Connection: close\r\n\r\n",
                    status, ctype, body_len, extra_hdr ? extra_hdr : "");
  if (hn > 0 && client_queue(c, hdr, (size_t)hn) == 0 &&
      (body_len == 0 || client_queue(c, body, body_len) == 0)) {
    client_flush(c);
  } else {
    client_close(c);
  }
}

static uint8_t *load_file_bytes(const char *dir, const char *name,
                                size_t *len_out) {
  char path[512];
  int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
  if (n < 0 || (size_t)n >= sizeof(path)) return NULL;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  size_t cap = 65536, len = 0;
  uint8_t *buf = malloc(cap);
  if (!buf) {
    close(fd);
    return NULL;
  }
  for (;;) {
    if (len + 4096 > cap) {
      cap *= 2u;
      if (cap > 2u * 1024u * 1024u) {
        free(buf);
        close(fd);
        return NULL;
      }
      uint8_t *nb = realloc(buf, cap);
      if (!nb) {
        free(buf);
        close(fd);
        return NULL;
      }
      buf = nb;
    }
    ssize_t r = read(fd, buf + len, cap - len);
    if (r < 0) {
      if (errno == EINTR) continue;
      free(buf);
      close(fd);
      return NULL;
    }
    if (r == 0) break;
    len += (size_t)r;
  }
  close(fd);
  *len_out = len;
  return buf;
}

static void push_sse_event(struct http_ui_server *s, struct http_ui_client *c,
                           uint64_t now_ns) {
  const struct mux_telemetry *t = s->cb.get_telemetry(s->cb.ctx);
  size_t jlen = 0;
  char *json = http_ui_format_status_json(t, &jlen);
  if (!json) return;
  const char *pre = "event: status\ndata: ";
  const char *suf = "\n";
  if (client_queue(c, pre, strlen(pre)) == 0 &&
      client_queue(c, json, jlen) == 0 &&
      client_queue(c, suf, strlen(suf)) == 0) {
    c->last_sse_ns = now_ns;
    client_flush(c);
  } else {
    client_close(c);
  }
  free(json);
}

static void handle_request(struct http_ui_server *s, struct http_ui_client *c,
                           uint64_t now_ns) {
  char method[16] = {0}, path[256] = {0};
  if (sscanf(c->req, "%15s %255s", method, path) != 2) {
    send_http_response(c, "400 Bad Request", "text/plain", NULL, "bad request",
                       11);
    return;
  }
  char *q = strchr(path, '?');
  if (q) *q = '\0';

  if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
    if (s->ui_dir && s->ui_dir[0]) {
      size_t flen = 0;
      uint8_t *fb = load_file_bytes(s->ui_dir, "index.html", &flen);
      if (fb) {
        send_http_response(c, "200 OK", "text/html; charset=utf-8", NULL, fb,
                           flen);
        free(fb);
        return;
      }
    }
#if HAVE_UI_BUNDLE
    send_http_response(c, "200 OK", "text/html; charset=utf-8", NULL,
                       ps5disp_ui_html, ps5disp_ui_html_len);
#else
    const char *msg = "<!doctype html><html><body>ps5disp UI bundle missing</body></html>";
    send_http_response(c, "200 OK", "text/html; charset=utf-8", NULL, msg,
                       strlen(msg));
#endif
    return;
  }

  if (!strcmp(method, "GET") && !strcmp(path, "/styles.css") && s->ui_dir) {
    size_t flen = 0;
    uint8_t *fb = load_file_bytes(s->ui_dir, "styles.css", &flen);
    if (fb) {
      send_http_response(c, "200 OK", "text/css; charset=utf-8", NULL, fb, flen);
      free(fb);
      return;
    }
  }
  if (!strcmp(method, "GET") && !strcmp(path, "/app.js") && s->ui_dir) {
    size_t flen = 0;
    uint8_t *fb = load_file_bytes(s->ui_dir, "app.js", &flen);
    if (fb) {
      send_http_response(c, "200 OK", "application/javascript; charset=utf-8",
                         NULL, fb, flen);
      free(fb);
      return;
    }
  }

  if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
    const struct mux_telemetry *t = s->cb.get_telemetry(s->cb.ctx);
    size_t jlen = 0;
    char *json = http_ui_format_status_json(t, &jlen);
    if (!json) {
      send_http_response(c, "500 Internal Server Error", "application/json",
                         NULL, "{\"error\":\"oom\"}\n", 16);
      return;
    }
    send_http_response(c, "200 OK", "application/json", NULL, json, jlen);
    free(json);
    return;
  }

  if (!strcmp(method, "GET") && !strcmp(path, "/api/diagnostics")) {
    const struct mux_telemetry *t = s->cb.get_telemetry(s->cb.ctx);
    size_t jlen = 0;
    char *json = http_ui_format_status_json(t, &jlen);
    if (!json) {
      send_http_response(c, "500 Internal Server Error", "application/json",
                         NULL, "{\"error\":\"oom\"}\n", 16);
      return;
    }
    send_http_response(
        c, "200 OK", "application/json",
        "Content-Disposition: attachment; filename=\"ps5disp-diagnostics.json\"\r\n",
        json, jlen);
    free(json);
    return;
  }

  if (!strcmp(method, "GET") && !strcmp(path, "/api/stream")) {
    const char *hdr = "HTTP/1.1 200 OK\r\n"
                      "Content-Type: text/event-stream\r\n"
                      "Cache-Control: no-cache\r\n"
                      "X-Content-Type-Options: nosniff\r\n"
                      "Connection: keep-alive\r\n\r\n";
    c->is_sse = 1;
    if (client_queue(c, hdr, strlen(hdr)) == 0) {
      push_sse_event(s, c, now_ns);
    } else {
      client_close(c);
    }
    return;
  }

  if (!strcmp(method, "POST") && !strcmp(path, "/api/probe")) {
    int rc = s->cb.on_probe ? s->cb.on_probe(s->cb.ctx) : -1;
    if (rc == 0) {
      const char *ok = "{\"ok\":true,\"started\":true,\"target_probes\":50}\n";
      send_http_response(c, "200 OK", "application/json", NULL, ok, strlen(ok));
    } else {
      const char *err =
          "{\"ok\":false,\"error\":\"USB link disconnected; connect PS5 cable first\"}\n";
      send_http_response(c, "409 Conflict", "application/json", NULL, err,
                         strlen(err));
    }
    return;
  }

  if (!strcmp(method, "POST") && !strcmp(path, "/api/reset-stats")) {
    if (s->cb.on_reset) s->cb.on_reset(s->cb.ctx);
    const char *ok = "{\"ok\":true}\n";
    send_http_response(c, "200 OK", "application/json", NULL, ok, strlen(ok));
    return;
  }

  if (!strcmp(method, "POST") && !strcmp(path, "/api/reconnect")) {
    if (s->cb.on_reconnect) s->cb.on_reconnect(s->cb.ctx);
    const char *ok = "{\"ok\":true}\n";
    send_http_response(c, "200 OK", "application/json", NULL, ok, strlen(ok));
    return;
  }

  const char *nf = "{\"error\":\"not found\"}\n";
  send_http_response(c, "404 Not Found", "application/json", NULL, nf,
                     strlen(nf));
}

int http_ui_start(struct http_ui_server *s, const char *bind_addr,
                  uint16_t port, const char *ui_dir,
                  const struct http_ui_callbacks *cb) {
  memset(s, 0, sizeof(*s));
  s->listen_fd = -1;
  s->port = port;
  s->ui_dir = ui_dir;
  s->cb = *cb;
  for (int i = 0; i < HTTP_UI_MAX_CLIENTS; ++i) s->clients[i].fd = -1;

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  fcntl(fd, F_SETFD, FD_CLOEXEC);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (inet_pton(AF_INET, bind_addr ? bind_addr : "127.0.0.1",
                &addr.sin_addr) != 1) {
    close(fd);
    return -1;
  }
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  if (listen(fd, 8) != 0) {
    close(fd);
    return -1;
  }
  s->listen_fd = fd;
  return 0;
}

void http_ui_stop(struct http_ui_server *s) {
  if (!s) return;
  for (int i = 0; i < HTTP_UI_MAX_CLIENTS; ++i) client_close(&s->clients[i]);
  if (s->listen_fd >= 0) {
    close(s->listen_fd);
    s->listen_fd = -1;
  }
}

int http_ui_fill_pollfds(const struct http_ui_server *s, struct pollfd *fds,
                         int max_fds) {
  if (!s || s->listen_fd < 0 || max_fds <= 0) return 0;
  int n = 0;
  fds[n].fd = s->listen_fd;
  fds[n].events = POLLIN;
  fds[n].revents = 0;
  n++;
  for (int i = 0; i < HTTP_UI_MAX_CLIENTS && n < max_fds; ++i) {
    if (s->clients[i].fd < 0) continue;
    fds[n].fd = s->clients[i].fd;
    fds[n].events = POLLIN | (s->clients[i].resp_sent < s->clients[i].resp_len
                                  ? POLLOUT
                                  : 0);
    fds[n].revents = 0;
    n++;
  }
  return n;
}

void http_ui_service(struct http_ui_server *s, const struct pollfd *fds,
                     int start_idx, int count, uint64_t now_ns) {
  if (!s || s->listen_fd < 0) return;

  for (int k = 0; k < count; ++k) {
    const struct pollfd *p = &fds[start_idx + k];
    if (p->fd == s->listen_fd && (p->revents & POLLIN)) {
      for (;;) {
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        int fl = fcntl(cfd, F_GETFL, 0);
        if (fl >= 0) fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
        fcntl(cfd, F_SETFD, FD_CLOEXEC);
        int placed = 0;
        for (int i = 0; i < HTTP_UI_MAX_CLIENTS; ++i) {
          if (s->clients[i].fd < 0) {
            memset(&s->clients[i], 0, sizeof(s->clients[i]));
            s->clients[i].fd = cfd;
            placed = 1;
            break;
          }
        }
        if (!placed) close(cfd);
      }
      continue;
    }

    for (int i = 0; i < HTTP_UI_MAX_CLIENTS; ++i) {
      struct http_ui_client *c = &s->clients[i];
      if (c->fd != p->fd || c->fd < 0) continue;
      if (p->revents & (POLLERR | POLLHUP)) {
        client_close(c);
        break;
      }
      if (p->revents & POLLOUT) {
        client_flush(c);
        if (c->fd < 0) break;
      }
      if (p->revents & POLLIN) {
        char tmp[1024];
        ssize_t n = read(c->fd, tmp, sizeof(tmp));
        if (n <= 0) {
          if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
            client_close(c);
          break;
        }
        if (c->is_sse) break;
        if (c->req_len + (size_t)n >= sizeof(c->req)) {
          send_http_response(c, "413 Payload Too Large", "text/plain", NULL,
                             "too large", 9);
          break;
        }
        memcpy(c->req + c->req_len, tmp, (size_t)n);
        c->req_len += (size_t)n;
        c->req[c->req_len] = '\0';
        if (strstr(c->req, "\r\n\r\n") || strstr(c->req, "\n\n")) {
          handle_request(s, c, now_ns);
        }
      }
      break;
    }
  }

  for (int i = 0; i < HTTP_UI_MAX_CLIENTS; ++i) {
    struct http_ui_client *c = &s->clients[i];
    if (c->fd >= 0 && c->is_sse &&
        now_ns - c->last_sse_ns >= SSE_INTERVAL_NS) {
      push_sse_event(s, c, now_ns);
    }
  }
}
