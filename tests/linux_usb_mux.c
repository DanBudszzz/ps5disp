#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ps5disp_mux.h"
#include "ps5disp_proto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <libusb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "linux-usb-mux: " fmt "\n", ##__VA_ARGS__)

#define MAX_TCP_FLOWS 32
#define MAX_UDP_FLOWS 64
#define TCP_READ_CHUNK 16384
#define USB_RX_SLOTS 4
#define USB_TX_SLOTS 4
#define STATS_INTERVAL_NS 500000000ull
#define UDP_IDLE_NS 60000000000ull

struct tcp_flow {
  int used;
  int fd;
  uint32_t flow_id;
  uint16_t svc_port;
  int connecting;
  int local_fin;
  int remote_fin;
  int fin_shutdown_done;
  uint32_t send_win;
  uint32_t recv_unacked;
  uint8_t *tx_buf;
  size_t tx_len;
  size_t tx_cap;
  size_t tx_off;
};

struct udp_flow {
  int used;
  int fd;
  uint32_t flow_id;
  uint16_t svc_port;
  uint64_t last_active_ns;
};

struct xfer_slot {
  struct libusb_transfer *x;
  uint8_t *buf;
  int in_flight;
  int is_rx;
  void *owner;
};

struct lmux_state {
  struct in_addr target_addr;
  int port_offset;
  int quiet;
  struct ps5disp_mux_txq txq;
  struct tcp_flow tcp[MAX_TCP_FLOWS];
  struct udp_flow udp[MAX_UDP_FLOWS];
  uint32_t session_epoch;
  uint32_t peer_epoch;
  uint64_t tx_bytes;
  uint64_t rx_bytes;
  uint32_t usb_errors;
  uint32_t usb_speed;
  uint64_t bad_batches;
  uint64_t last_stats_ns;
  uint64_t last_rx_ns;
  int detached;
  struct xfer_slot rx[USB_RX_SLOTS];
  struct xfer_slot tx[USB_TX_SLOTS];
  int rx_inflight;
  int tx_inflight;
  uint8_t ep_out;
  uint8_t ep_in;
};

static volatile sig_atomic_t g_stop;

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void set_nb(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void tcp_flow_close(struct tcp_flow *f) {
  if (!f->used) return;
  if (f->fd >= 0) close(f->fd);
  free(f->tx_buf);
  memset(f, 0, sizeof(*f));
  f->fd = -1;
}

static void udp_flow_close(struct udp_flow *u) {
  if (!u->used) return;
  if (u->fd >= 0) close(u->fd);
  memset(u, 0, sizeof(*u));
  u->fd = -1;
}

static void close_all_flows(struct lmux_state *m) {
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) tcp_flow_close(&m->tcp[i]);
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) udp_flow_close(&m->udp[i]);
  ps5disp_mux_txq_clear(&m->txq);
}

static int is_allowed_tcp_port(uint16_t port) {
  for (int i = 0; i < PS5DISP_NUM_TCP_PORTS; ++i)
    if (ps5disp_tcp_ports[i] == port) return 1;
  return 0;
}

static int is_allowed_udp_port(uint16_t port) {
  for (int i = 0; i < PS5DISP_NUM_UDP_PORTS; ++i)
    if (ps5disp_udp_ports[i] == port) return 1;
  return 0;
}

static struct tcp_flow *find_tcp(struct lmux_state *m, uint32_t flow_id) {
  for (int i = 0; i < MAX_TCP_FLOWS; ++i)
    if (m->tcp[i].used && m->tcp[i].flow_id == flow_id) return &m->tcp[i];
  return NULL;
}

static struct tcp_flow *alloc_tcp(struct lmux_state *m) {
  for (int i = 0; i < MAX_TCP_FLOWS; ++i)
    if (!m->tcp[i].used) return &m->tcp[i];
  return NULL;
}

static int tcp_enqueue(struct tcp_flow *f, const uint8_t *d, size_t len) {
  if (!len) return 0;
  size_t avail = f->tx_len - f->tx_off;
  if (f->tx_off > 0 && (f->tx_off >= 65536 || avail == 0)) {
    if (avail > 0) memmove(f->tx_buf, f->tx_buf + f->tx_off, avail);
    f->tx_len = avail;
    f->tx_off = 0;
  }
  if (f->tx_len + len > f->tx_cap) {
    size_t ncap = f->tx_cap ? f->tx_cap * 2u : 32768u;
    while (ncap < f->tx_len + len) ncap *= 2u;
    if (ncap > 2u * 1024u * 1024u) return -1;
    uint8_t *nb = realloc(f->tx_buf, ncap);
    if (!nb) return -1;
    f->tx_buf = nb;
    f->tx_cap = ncap;
  }
  memcpy(f->tx_buf + f->tx_len, d, len);
  f->tx_len += len;
  return 0;
}

static void tcp_flush(struct lmux_state *m, struct tcp_flow *f) {
  while (f->used && f->fd >= 0 && !f->connecting && f->tx_off < f->tx_len) {
    ssize_t n = send(f->fd, f->tx_buf + f->tx_off, f->tx_len - f->tx_off,
                     MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, f->svc_port,
                           f->flow_id, 0, NULL, 0);
      tcp_flow_close(f);
      return;
    }
    if (n == 0) break;
    f->tx_off += (size_t)n;
    f->recv_unacked += (uint32_t)n;
    if (f->recv_unacked >= PS5DISP_MUX_TCP_WIN_UPDATE_THRESH) {
      ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_WINDOW, MUX_LANE_CTRL,
                           f->svc_port, f->flow_id, f->recv_unacked, NULL, 0);
      f->recv_unacked = 0;
    }
  }
  if (f->used && f->tx_off == f->tx_len) {
    f->tx_off = 0;
    f->tx_len = 0;
    if (f->recv_unacked > 0 && f->remote_fin) {
      ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_WINDOW, MUX_LANE_CTRL,
                           f->svc_port, f->flow_id, f->recv_unacked, NULL, 0);
      f->recv_unacked = 0;
    }
    if (f->remote_fin && !f->fin_shutdown_done && f->fd >= 0) {
      shutdown(f->fd, SHUT_WR);
      f->fin_shutdown_done = 1;
      if (f->local_fin) tcp_flow_close(f);
    }
  }
}

static struct udp_flow *get_udp(struct lmux_state *m, uint16_t svc_port,
                                uint32_t flow_id, uint64_t now) {
  int free_idx = -1, oldest = 0;
  uint64_t oldest_ns = UINT64_MAX;
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    if (m->udp[i].used && m->udp[i].svc_port == svc_port &&
        m->udp[i].flow_id == flow_id) {
      m->udp[i].last_active_ns = now;
      return &m->udp[i];
    }
    if (!m->udp[i].used && free_idx < 0) free_idx = i;
    if (m->udp[i].used && m->udp[i].last_active_ns < oldest_ns) {
      oldest_ns = m->udp[i].last_active_ns;
      oldest = i;
    }
  }
  int idx = free_idx >= 0 ? free_idx : oldest;
  if (m->udp[idx].used) udp_flow_close(&m->udp[idx]);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return NULL;
  set_nb(fd);
  int bs = 2 * 1024 * 1024;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bs, sizeof(bs));
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bs, sizeof(bs));
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_addr = m->target_addr;
  dst.sin_port = htons((uint16_t)(svc_port + m->port_offset));
  if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
    close(fd);
    return NULL;
  }
  m->udp[idx].used = 1;
  m->udp[idx].fd = fd;
  m->udp[idx].flow_id = flow_id;
  m->udp[idx].svc_port = svc_port;
  m->udp[idx].last_active_ns = now;
  return &m->udp[idx];
}

static void send_hello(struct lmux_state *m) {
  uint8_t pl[8];
  ps5disp_putle32(pl, m->session_epoch);
  ps5disp_putle32(pl + 4, m->usb_speed);
  ps5disp_mux_txq_push(&m->txq, MUX_OP_HELLO, MUX_LANE_CTRL, 0, 0,
                       m->session_epoch, pl, sizeof(pl));
}

static void send_stats(struct lmux_state *m) {
  struct ps5disp_peer_stats st;
  memset(&st, 0, sizeof(st));
  st.tx_bytes = m->tx_bytes;
  st.rx_bytes = m->rx_bytes;
  st.usb_errors = m->usb_errors;
  st.video_drops = (uint32_t)m->txq.video_drops_backpressure;
  for (int i = 0; i < MAX_TCP_FLOWS; ++i)
    if (m->tcp[i].used) st.active_tcp++;
  for (int i = 0; i < MAX_UDP_FLOWS; ++i)
    if (m->udp[i].used) st.active_udp++;
  st.usb_speed = m->usb_speed;
  uint8_t pl[PS5DISP_PEER_STATS_SIZE];
  ps5disp_peer_stats_encode(pl, &st);
  ps5disp_mux_txq_push(&m->txq, MUX_OP_STATS, MUX_LANE_CTRL, 0, 0, 0, pl,
                       sizeof(pl));
}

static int on_rec(const struct ps5disp_mux_rec_hdr *rec,
                  const uint8_t *payload, void *ctx) {
  struct lmux_state *m = (struct lmux_state *)ctx;
  uint64_t now = mono_ns();
  m->last_rx_ns = now;

  switch (rec->op) {
    case MUX_OP_HELLO:
      if (m->peer_epoch != rec->aux) {
        if (!m->quiet)
          LOG("peer HELLO epoch=%u (was %u)", rec->aux, m->peer_epoch);
        close_all_flows(m);
        m->peer_epoch = rec->aux;
        send_hello(m);
      }
      break;
    case MUX_OP_PING:
      ps5disp_mux_txq_push(&m->txq, MUX_OP_PONG, MUX_LANE_CTRL, rec->port,
                           rec->flow_id, rec->aux, payload, rec->payload_len);
      break;
    case MUX_OP_TCP_OPEN: {
      if (!is_allowed_tcp_port(rec->port)) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, rec->port,
                             rec->flow_id, 0, NULL, 0);
        break;
      }
      struct tcp_flow *old = find_tcp(m, rec->flow_id);
      if (old) tcp_flow_close(old);
      struct tcp_flow *f = alloc_tcp(m);
      if (!f) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, rec->port,
                             rec->flow_id, 0, NULL, 0);
        break;
      }
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd < 0) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, rec->port,
                             rec->flow_id, 0, NULL, 0);
        break;
      }
      set_nb(fd);
      int one = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      struct sockaddr_in dst;
      memset(&dst, 0, sizeof(dst));
      dst.sin_family = AF_INET;
      dst.sin_addr = m->target_addr;
      dst.sin_port = htons((uint16_t)(rec->port + m->port_offset));
      int cr = connect(fd, (struct sockaddr *)&dst, sizeof(dst));
      if (cr < 0 && errno != EINPROGRESS) {
        close(fd);
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, rec->port,
                             rec->flow_id, 0, NULL, 0);
        break;
      }
      memset(f, 0, sizeof(*f));
      f->used = 1;
      f->fd = fd;
      f->flow_id = rec->flow_id;
      f->svc_port = rec->port;
      f->connecting = (cr < 0);
      f->send_win = rec->aux ? rec->aux : PS5DISP_MUX_TCP_INIT_WIN;
      if (!f->connecting) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_OPEN_OK, MUX_LANE_CTRL,
                             f->svc_port, f->flow_id, PS5DISP_MUX_TCP_INIT_WIN,
                             NULL, 0);
      }
      break;
    }
    case MUX_OP_TCP_DATA: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (!f) break;
      if (tcp_enqueue(f, payload, rec->payload_len) != 0) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL,
                             f->svc_port, f->flow_id, 0, NULL, 0);
        tcp_flow_close(f);
        break;
      }
      tcp_flush(m, f);
      break;
    }
    case MUX_OP_TCP_WINDOW: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (f) f->send_win += rec->aux;
      break;
    }
    case MUX_OP_TCP_FIN: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (f) {
        f->remote_fin = 1;
        tcp_flush(m, f);
      }
      break;
    }
    case MUX_OP_TCP_RST: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (f) tcp_flow_close(f);
      break;
    }
    case MUX_OP_UDP_DATA: {
      if (!is_allowed_udp_port(rec->port) || rec->payload_len == 0) break;
      struct udp_flow *u = get_udp(m, rec->port, rec->flow_id, now);
      if (u) {
        ssize_t s = send(u->fd, payload, rec->payload_len, MSG_NOSIGNAL);
        (void)s;
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

static void LIBUSB_CALL on_usb_rx(struct libusb_transfer *x) {
  struct xfer_slot *sl = (struct xfer_slot *)x->user_data;
  struct lmux_state *m = (struct lmux_state *)sl->owner;
  sl->in_flight = 0;
  m->rx_inflight--;

  if (x->status == LIBUSB_TRANSFER_CANCELLED) return;
  if (x->status != LIBUSB_TRANSFER_COMPLETED) {
    if (x->status != LIBUSB_TRANSFER_TIMED_OUT) {
      m->usb_errors++;
      m->detached = 1;
      return;
    }
  } else if (x->actual_length > 0) {
    struct ps5disp_mux_batch_hdr bh;
    if (ps5disp_mux_batch_parse(sl->buf, (size_t)x->actual_length, &bh, on_rec,
                                m) == PS5DISP_MUX_OK) {
      m->rx_bytes += (uint64_t)x->actual_length;
    } else {
      m->bad_batches++;
    }
  }

  if (!m->detached && !g_stop) {
    int rc = libusb_submit_transfer(x);
    if (rc == 0) {
      sl->in_flight = 1;
      m->rx_inflight++;
    } else {
      m->usb_errors++;
      m->detached = 1;
    }
  }
}

static void LIBUSB_CALL on_usb_tx(struct libusb_transfer *x) {
  struct xfer_slot *sl = (struct xfer_slot *)x->user_data;
  struct lmux_state *m = (struct lmux_state *)sl->owner;
  sl->in_flight = 0;
  m->tx_inflight--;

  if (x->status == LIBUSB_TRANSFER_CANCELLED) return;
  if (x->status != LIBUSB_TRANSFER_COMPLETED) {
    m->usb_errors++;
    m->detached = 1;
  }
}

static int find_dev(libusb_context *ctx, libusb_device **dev_out,
                    uint8_t *iface_out, uint8_t *ep_out, uint8_t *ep_in,
                    int *speed_out) {
  libusb_device **list = NULL;
  ssize_t cnt = libusb_get_device_list(ctx, &list);
  if (cnt < 0) return -1;
  int found = 0;
  for (ssize_t i = 0; i < cnt && !found; ++i) {
    struct libusb_config_descriptor *cfg = NULL;
    if (libusb_get_active_config_descriptor(list[i], &cfg) != 0) continue;
    for (uint8_t ii = 0; ii < cfg->bNumInterfaces && !found; ++ii) {
      for (int ai = 0; ai < cfg->interface[ii].num_altsetting && !found; ++ai) {
        const struct libusb_interface_descriptor *id =
            &cfg->interface[ii].altsetting[ai];
        if (id->bAlternateSetting != 0 || id->bInterfaceClass != 0xff ||
            id->bInterfaceSubClass != 0x55 || id->bInterfaceProtocol != 0x01)
          continue;
        uint8_t eo = 0, ei = 0;
        for (uint8_t k = 0; k < id->bNumEndpoints; ++k) {
          const struct libusb_endpoint_descriptor *ep = &id->endpoint[k];
          if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) !=
              LIBUSB_TRANSFER_TYPE_BULK)
            continue;
          if ((ep->bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) ==
              LIBUSB_ENDPOINT_OUT)
            eo = ep->bEndpointAddress;
          else
            ei = ep->bEndpointAddress;
        }
        if (eo && ei) {
          *dev_out = libusb_ref_device(list[i]);
          *iface_out = id->bInterfaceNumber;
          *ep_out = eo;
          *ep_in = ei;
          *speed_out = libusb_get_device_speed(list[i]);
          found = 1;
        }
      }
    }
    libusb_free_config_descriptor(cfg);
  }
  libusb_free_device_list(list, 1);
  return found ? 0 : -1;
}

static void pump_sockets(struct lmux_state *m, uint64_t now) {
  struct pollfd fds[MAX_TCP_FLOWS + MAX_UDP_FLOWS];
  int kind[MAX_TCP_FLOWS + MAX_UDP_FLOWS];
  int idx[MAX_TCP_FLOWS + MAX_UDP_FLOWS];
  nfds_t nfds = 0;

  int tcp_space = ps5disp_mux_txq_lane_space(&m->txq, MUX_LANE_TCP);
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) {
    struct tcp_flow *f = &m->tcp[i];
    if (!f->used || f->fd < 0) continue;
    short ev = 0;
    if (f->connecting) ev = POLLOUT;
    else {
      if (!f->local_fin && f->send_win > 0 && tcp_space > 0) ev |= POLLIN;
      if (f->tx_off < f->tx_len) ev |= POLLOUT;
    }
    if (!ev) continue;
    fds[nfds] = (struct pollfd){f->fd, ev, 0};
    kind[nfds] = 1;
    idx[nfds] = i;
    nfds++;
  }
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    struct udp_flow *u = &m->udp[i];
    if (!u->used || u->fd < 0) continue;
    if (now - u->last_active_ns > UDP_IDLE_NS) {
      udp_flow_close(u);
      continue;
    }
    fds[nfds] = (struct pollfd){u->fd, POLLIN, 0};
    kind[nfds] = 2;
    idx[nfds] = i;
    nfds++;
  }
  if (!nfds) return;
  int pr = poll(fds, nfds, 0);
  if (pr <= 0) return;

  uint8_t io_buf[PS5DISP_MUX_MAX_RECORD_PAYLOAD];
  for (nfds_t k = 0; k < nfds; ++k) {
    if (!fds[k].revents) continue;
    if (kind[k] == 1) {
      struct tcp_flow *f = &m->tcp[idx[k]];
      if (!f->used) continue;
      if (f->connecting && (fds[k].revents & (POLLOUT | POLLERR | POLLHUP))) {
        int err = 0;
        socklen_t el = sizeof(err);
        if (getsockopt(f->fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err) {
          ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL,
                               f->svc_port, f->flow_id, 0, NULL, 0);
          tcp_flow_close(f);
          continue;
        }
        f->connecting = 0;
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_OPEN_OK, MUX_LANE_CTRL,
                             f->svc_port, f->flow_id, PS5DISP_MUX_TCP_INIT_WIN,
                             NULL, 0);
      }
      if (f->used && (fds[k].revents & POLLOUT)) tcp_flush(m, f);
      if (f->used && (fds[k].revents & (POLLIN | POLLHUP | POLLERR)) &&
          !f->local_fin && f->send_win > 0 &&
          ps5disp_mux_txq_lane_space(&m->txq, MUX_LANE_TCP) > 0) {
        size_t maxr = f->send_win < TCP_READ_CHUNK ? f->send_win : TCP_READ_CHUNK;
        ssize_t n = recv(f->fd, io_buf, maxr, 0);
        if (n > 0) {
          if (ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_DATA, MUX_LANE_TCP,
                                   f->svc_port, f->flow_id, 0, io_buf,
                                   (uint32_t)n) == 0)
            f->send_win -= (uint32_t)n;
        } else if (n == 0) {
          f->local_fin = 1;
          ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_FIN, MUX_LANE_CTRL,
                               f->svc_port, f->flow_id, 0, NULL, 0);
          if (f->fin_shutdown_done) tcp_flow_close(f);
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL,
                               f->svc_port, f->flow_id, 0, NULL, 0);
          tcp_flow_close(f);
        }
      }
    } else {
      struct udp_flow *u = &m->udp[idx[k]];
      if (!u->used) continue;
      uint8_t lane = ps5disp_mux_udp_lane(u->svc_port);
      for (int burst = 0; burst < 32; ++burst) {
        ssize_t n = recv(u->fd, io_buf, sizeof(io_buf), 0);
        if (n <= 0) break;
        u->last_active_ns = now;
        ps5disp_mux_txq_push(&m->txq, MUX_OP_UDP_DATA, lane, u->svc_port,
                             u->flow_id, 0, io_buf, (uint32_t)n);
      }
    }
  }
}

int main(int argc, char **argv) {
  const char *target = "127.0.0.1";
  int port_offset = 0;
  int quiet = 0;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--target-host") && i + 1 < argc) target = argv[++i];
    else if (!strcmp(argv[i], "--port-offset") && i + 1 < argc)
      port_offset = (int)strtol(argv[++i], NULL, 10);
    else if (!strcmp(argv[i], "--quiet")) quiet = 1;
    else {
      fprintf(stderr,
              "usage: %s [--target-host IP] [--port-offset N] [--quiet]\n",
              argv[0]);
      return 2;
    }
  }

  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, on_sig);
  signal(SIGTERM, on_sig);

  struct lmux_state m;
  memset(&m, 0, sizeof(m));
  m.port_offset = port_offset;
  m.quiet = quiet;
  if (inet_pton(AF_INET, target, &m.target_addr) != 1) return 2;
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) m.tcp[i].fd = -1;
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) m.udp[i].fd = -1;
  if (ps5disp_mux_txq_init(&m.txq) != 0) return 1;

  libusb_context *ctx = NULL;
  if (libusb_init(&ctx) != 0) {
    ps5disp_mux_txq_destroy(&m.txq);
    return 1;
  }

  while (!g_stop) {
    libusb_device *dev = NULL;
    uint8_t iface = 0, ep_out = 0, ep_in = 0;
    int sp = 0;
    if (find_dev(ctx, &dev, &iface, &ep_out, &ep_in, &sp) != 0) {
      usleep(150 * 1000);
      continue;
    }
    libusb_device_handle *h = NULL;
    int rc = libusb_open(dev, &h);
    libusb_unref_device(dev);
    if (rc != 0) {
      usleep(200 * 1000);
      continue;
    }
    if (libusb_claim_interface(h, iface) != 0) {
      libusb_close(h);
      usleep(200 * 1000);
      continue;
    }

    m.ep_out = ep_out;
    m.ep_in = ep_in;
    m.usb_speed = (sp >= LIBUSB_SPEED_SUPER) ? 5u : 3u;
    m.session_epoch++;
    if (!m.session_epoch) m.session_epoch = 1;
    m.peer_epoch = 0;
    m.detached = 0;
    m.last_rx_ns = mono_ns();
    m.last_stats_ns = m.last_rx_ns;
    close_all_flows(&m);
    LOG("connected iface=%u ep_out=0x%02x ep_in=0x%02x speed=%u epoch=%u",
        iface, ep_out, ep_in, m.usb_speed, m.session_epoch);

    for (int i = 0; i < USB_RX_SLOTS; ++i) {
      m.rx[i].buf = malloc(PS5DISP_MUX_XFER_SIZE);
      m.rx[i].x = libusb_alloc_transfer(0);
      m.rx[i].is_rx = 1;
      m.rx[i].owner = &m;
      libusb_fill_bulk_transfer(m.rx[i].x, h, ep_in, m.rx[i].buf,
                                PS5DISP_MUX_XFER_SIZE, on_usb_rx, &m.rx[i],
                                500);
      if (libusb_submit_transfer(m.rx[i].x) == 0) {
        m.rx[i].in_flight = 1;
        m.rx_inflight++;
      } else {
        m.detached = 1;
      }
    }
    for (int i = 0; i < USB_TX_SLOTS; ++i) {
      m.tx[i].buf = malloc(PS5DISP_MUX_XFER_SIZE);
      m.tx[i].x = libusb_alloc_transfer(0);
      m.tx[i].is_rx = 0;
      m.tx[i].owner = &m;
      m.tx[i].in_flight = 0;
    }

    send_hello(&m);

    while (!g_stop && !m.detached) {
      uint64_t now = mono_ns();
      if (now - m.last_stats_ns >= STATS_INTERVAL_NS) {
        send_stats(&m);
        m.last_stats_ns = now;
      }

      /* Pack up to 2 TX batches per tick so RT packets preempt video. */
      int packed_this_tick = 0;
      for (int i = 0; i < USB_TX_SLOTS && packed_this_tick < 2 &&
                      !ps5disp_mux_txq_empty(&m.txq);
           ++i) {
        if (m.tx[i].in_flight) continue;
        size_t wlen = ps5disp_mux_txq_pack_batch(&m.txq, m.tx[i].buf,
                                                 PS5DISP_MUX_XFER_SIZE);
        if (!wlen) break;
        libusb_fill_bulk_transfer(m.tx[i].x, h, ep_out, m.tx[i].buf, (int)wlen,
                                  on_usb_tx, &m.tx[i], 2000);
        if (libusb_submit_transfer(m.tx[i].x) == 0) {
          m.tx[i].in_flight = 1;
          m.tx_inflight++;
          m.tx_bytes += (uint64_t)wlen;
          packed_this_tick++;
        } else {
          m.usb_errors++;
          m.detached = 1;
          break;
        }
      }

      struct timeval tv = {0, ps5disp_mux_txq_empty(&m.txq) ? 1000 : 0};
      rc = libusb_handle_events_timeout_completed(ctx, &tv, NULL);
      if (rc != 0 && rc != LIBUSB_ERROR_INTERRUPTED) {
        m.detached = 1;
        break;
      }
      pump_sockets(&m, mono_ns());
    }

    for (int i = 0; i < USB_RX_SLOTS; ++i)
      if (m.rx[i].in_flight) libusb_cancel_transfer(m.rx[i].x);
    for (int i = 0; i < USB_TX_SLOTS; ++i)
      if (m.tx[i].in_flight) libusb_cancel_transfer(m.tx[i].x);
    uint64_t cdead = mono_ns() + 1000000000ull;
    while ((m.rx_inflight > 0 || m.tx_inflight > 0) && mono_ns() < cdead) {
      struct timeval tv = {0, 20000};
      libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    }
    for (int i = 0; i < USB_RX_SLOTS; ++i) {
      if (m.rx[i].x) libusb_free_transfer(m.rx[i].x);
      free(m.rx[i].buf);
      m.rx[i].x = NULL;
      m.rx[i].buf = NULL;
    }
    for (int i = 0; i < USB_TX_SLOTS; ++i) {
      if (m.tx[i].x) libusb_free_transfer(m.tx[i].x);
      free(m.tx[i].buf);
      m.tx[i].x = NULL;
      m.tx[i].buf = NULL;
    }
    m.rx_inflight = 0;
    m.tx_inflight = 0;
    close_all_flows(&m);
    libusb_release_interface(h, iface);
    libusb_close(h);
    if (!g_stop) {
      LOG("disconnected; waiting for re-enumeration");
      usleep(200 * 1000);
    }
  }

  libusb_exit(ctx);
  ps5disp_mux_txq_destroy(&m.txq);
  return 0;
}
