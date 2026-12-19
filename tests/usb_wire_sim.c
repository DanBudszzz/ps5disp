#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ps5disp_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SIM_QUEUE_CAP 8

struct frame_msg {
  uint8_t *buf; /* 4-byte LE len + payload */
  size_t len;
  size_t sent;
};

struct peer {
  int fd;
  uint8_t hdr[4];
  size_t hdr_got;
  uint32_t need;
  size_t got;
  uint8_t rx_buf[PS5DISP_XFER_SIZE];
  struct frame_msg txq[SIM_QUEUE_CAP];
  int head;
  int tail;
  int count;
};

static volatile sig_atomic_t g_stop;

static void on_sig(int sig) {
  (void)sig;
  g_stop = 1;
}

static void set_nb(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static int listen_unix(const char *path) {
  unlink(path);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_un a;
  memset(&a, 0, sizeof(a));
  a.sun_family = AF_UNIX;
  size_t len = strlen(path);
  if (len >= sizeof(a.sun_path)) {
    close(fd);
    return -1;
  }
  memcpy(a.sun_path, path, len + 1);
  if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 4) != 0) {
    close(fd);
    return -1;
  }
  set_nb(fd);
  return fd;
}

static void peer_reset(struct peer *p) {
  if (p->fd >= 0) close(p->fd);
  for (int i = 0; i < SIM_QUEUE_CAP; ++i) {
    free(p->txq[i].buf);
    p->txq[i].buf = NULL;
  }
  memset(p, 0, sizeof(*p));
  p->fd = -1;
}

static int peer_enqueue(struct peer *dst, const uint8_t *data, uint32_t len) {
  if (dst->fd < 0 || dst->count >= SIM_QUEUE_CAP) return -1;
  uint8_t *mem = malloc(4u + len);
  if (!mem) return -1;
  ps5disp_putle32(mem, len);
  memcpy(mem + 4u, data, len);
  struct frame_msg *m = &dst->txq[dst->tail];
  m->buf = mem;
  m->len = 4u + len;
  m->sent = 0;
  dst->tail = (dst->tail + 1) % SIM_QUEUE_CAP;
  dst->count++;
  return 0;
}

static int peer_flush(struct peer *p) {
  while (p->fd >= 0 && p->count > 0) {
    struct frame_msg *m = &p->txq[p->head];
    ssize_t n = send(p->fd, m->buf + m->sent, m->len - m->sent,
#ifdef MSG_NOSIGNAL
                     MSG_NOSIGNAL
#else
                     0
#endif
    );
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
      return -1;
    }
    if (n == 0) return -1;
    m->sent += (size_t)n;
    if (m->sent == m->len) {
      free(m->buf);
      m->buf = NULL;
      m->len = 0;
      m->sent = 0;
      p->head = (p->head + 1) % SIM_QUEUE_CAP;
      p->count--;
    }
  }
  return 1;
}

int main(int argc, char **argv) {
  const char *ps5_path = NULL;
  const char *tab_path = NULL;
  const char *ctrl_path = NULL;
  int check_zlp = 0;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--ps5") && i + 1 < argc) ps5_path = argv[++i];
    else if (!strcmp(argv[i], "--tablet") && i + 1 < argc) tab_path = argv[++i];
    else if (!strcmp(argv[i], "--ctrl") && i + 1 < argc) ctrl_path = argv[++i];
    else if (!strcmp(argv[i], "--check-zlp")) check_zlp = 1;
    else {
      fprintf(stderr,
              "usage: %s --ps5 SOCK --tablet SOCK --ctrl SOCK [--check-zlp]\n",
              argv[0]);
      return 2;
    }
  }
  if (!ps5_path || !tab_path || !ctrl_path) {
    fprintf(stderr, "usb_wire_sim: --ps5, --tablet, --ctrl are required\n");
    return 2;
  }

  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, on_sig);
  signal(SIGTERM, on_sig);

  int l_ps5 = listen_unix(ps5_path);
  int l_tab = listen_unix(tab_path);
  int l_ctrl = listen_unix(ctrl_path);
  if (l_ps5 < 0 || l_tab < 0 || l_ctrl < 0) {
    perror("listen_unix");
    if (l_ps5 >= 0) close(l_ps5);
    if (l_tab >= 0) close(l_tab);
    if (l_ctrl >= 0) close(l_ctrl);
    return 1;
  }

  struct peer ps5 = {.fd = -1};
  struct peer tab = {.fd = -1};
  int drop_mode = 0;
  uint64_t p2t_pkts = 0, p2t_bytes = 0, t2p_pkts = 0, t2p_bytes = 0;
  uint64_t zlp_violations = 0, oversize_errors = 0, disconnects = 0;

  while (!g_stop) {
    struct pollfd fds[5];
    int nfds = 0;
    int i_lps5 = nfds; fds[nfds++] = (struct pollfd){l_ps5, POLLIN, 0};
    int i_ltab = nfds; fds[nfds++] = (struct pollfd){l_tab, POLLIN, 0};
    int i_lctrl = nfds; fds[nfds++] = (struct pollfd){l_ctrl, POLLIN, 0};
    int i_ps5 = -1, i_tab = -1;
    if (ps5.fd >= 0) {
      i_ps5 = nfds;
      short ev = (ps5.count > 0 ? POLLOUT : 0);
      if (tab.fd >= 0 && tab.count < SIM_QUEUE_CAP) ev |= POLLIN;
      else if (tab.fd < 0) ev |= POLLIN;
      fds[nfds++] = (struct pollfd){ps5.fd, ev, 0};
    }
    if (tab.fd >= 0) {
      i_tab = nfds;
      short ev = (tab.count > 0 ? POLLOUT : 0);
      if (ps5.fd >= 0 && ps5.count < SIM_QUEUE_CAP) ev |= POLLIN;
      else if (ps5.fd < 0) ev |= POLLIN;
      fds[nfds++] = (struct pollfd){tab.fd, ev, 0};
    }

    int pr = poll(fds, (nfds_t)nfds, 20);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }

    if (fds[i_lps5].revents & POLLIN) {
      int fd = accept(l_ps5, NULL, NULL);
      if (fd >= 0) {
        if (drop_mode) {
          close(fd);
        } else {
          peer_reset(&ps5);
          set_nb(fd);
          ps5.fd = fd;
        }
      }
    }
    if (fds[i_ltab].revents & POLLIN) {
      int fd = accept(l_tab, NULL, NULL);
      if (fd >= 0) {
        if (drop_mode) {
          close(fd);
        } else {
          peer_reset(&tab);
          set_nb(fd);
          tab.fd = fd;
        }
      }
    }
    if (fds[i_lctrl].revents & POLLIN) {
      int cfd = accept(l_ctrl, NULL, NULL);
      if (cfd >= 0) {
        char cmd[128] = {0};
        ssize_t n = read(cfd, cmd, sizeof(cmd) - 1);
        if (n > 0) {
          char resp[512];
          if (!strncmp(cmd, "STATS", 5)) {
            int rn = snprintf(
                resp, sizeof(resp),
                "ps5_to_tab_pkts=%llu ps5_to_tab_bytes=%llu "
                "tab_to_ps5_pkts=%llu tab_to_ps5_bytes=%llu "
                "zlp_violations=%llu oversize=%llu disconnects=%llu "
                "connected_ps5=%d connected_tab=%d\n",
                (unsigned long long)p2t_pkts, (unsigned long long)p2t_bytes,
                (unsigned long long)t2p_pkts, (unsigned long long)t2p_bytes,
                (unsigned long long)zlp_violations,
                (unsigned long long)oversize_errors,
                (unsigned long long)disconnects, ps5.fd >= 0, tab.fd >= 0);
            if (rn > 0) {
              ssize_t wn = write(cfd, resp, (size_t)rn);
              (void)wn;
            }
          } else if (!strncmp(cmd, "DISCONNECT", 10)) {
            peer_reset(&ps5);
            peer_reset(&tab);
            drop_mode = 1;
            disconnects++;
            ssize_t wn = write(cfd, "OK\n", 3);
            (void)wn;
          } else if (!strncmp(cmd, "RECONNECT", 9)) {
            drop_mode = 0;
            ssize_t wn = write(cfd, "OK\n", 3);
            (void)wn;
          } else if (!strncmp(cmd, "QUIT", 4)) {
            ssize_t wn = write(cfd, "OK\n", 3);
            (void)wn;
            close(cfd);
            g_stop = 1;
            break;
          } else {
            ssize_t wn = write(cfd, "ERR\n", 4);
            (void)wn;
          }
        }
        close(cfd);
      }
    }

    if (i_ps5 >= 0 && ps5.fd >= 0 && (fds[i_ps5].revents & POLLOUT)) {
      if (peer_flush(&ps5) < 0) peer_reset(&ps5);
    }
    if (i_tab >= 0 && tab.fd >= 0 && (fds[i_tab].revents & POLLOUT)) {
      if (peer_flush(&tab) < 0) peer_reset(&tab);
    }

    /* Forward PS5 -> Tablet and Tablet -> PS5 */
    for (int dir = 0; dir < 2; ++dir) {
      struct peer *src = (dir == 0) ? &ps5 : &tab;
      struct peer *dst = (dir == 0) ? &tab : &ps5;
      int si = (dir == 0) ? i_ps5 : i_tab;
      if (si < 0 || src->fd < 0) continue;
      if (!(fds[si].revents & (POLLIN | POLLHUP | POLLERR))) continue;

      for (int burst = 0; burst < 16 && src->fd >= 0; ++burst) {
        if (dst->fd >= 0 && dst->count >= SIM_QUEUE_CAP) break;
        if (src->hdr_got < 4u) {
          ssize_t n = read(src->fd, src->hdr + src->hdr_got, 4u - src->hdr_got);
          if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            peer_reset(src);
            break;
          }
          if (n == 0) {
            peer_reset(src);
            break;
          }
          src->hdr_got += (size_t)n;
          if (src->hdr_got < 4u) break;
          src->need = ps5disp_getle32(src->hdr);
          src->got = 0;
          if (src->need == 0 || src->need > PS5DISP_XFER_SIZE) {
            oversize_errors++;
            peer_reset(src);
            break;
          }
        }
        if (src->got < src->need) {
          ssize_t n = read(src->fd, src->rx_buf + src->got, src->need - src->got);
          if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            peer_reset(src);
            break;
          }
          if (n == 0) {
            peer_reset(src);
            break;
          }
          src->got += (size_t)n;
          if (src->got < src->need) break;
        }

        uint32_t xlen = src->need;
        src->hdr_got = 0;
        src->need = 0;
        src->got = 0;
        if (check_zlp && xlen > 0 && xlen < PS5DISP_XFER_SIZE &&
            (xlen % 512u) == 0u) {
          zlp_violations++;
        }
        if (dir == 0) {
          p2t_pkts++;
          p2t_bytes += xlen;
        } else {
          t2p_pkts++;
          t2p_bytes += xlen;
        }
        if (dst->fd >= 0) {
          peer_enqueue(dst, src->rx_buf, xlen);
          if (peer_flush(dst) < 0) peer_reset(dst);
        }
      }
    }
  }

  peer_reset(&ps5);
  peer_reset(&tab);
  close(l_ps5);
  close(l_tab);
  close(l_ctrl);
  unlink(ps5_path);
  unlink(tab_path);
  unlink(ctrl_path);
  return 0;
}
