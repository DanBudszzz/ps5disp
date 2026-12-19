#include "ps5disp_sim_wire.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

void ps5disp_sim_wire_init(struct ps5disp_sim_wire *w, int fd) {
  memset(w, 0, sizeof(*w));
  w->fd = fd;
  w->closed = (fd < 0);
}

void ps5disp_sim_wire_close(struct ps5disp_sim_wire *w) {
  if (w->fd >= 0) {
    close(w->fd);
    w->fd = -1;
  }
  w->closed = 1;
  w->rx_hdr_got = 0;
  w->rx_need = 0;
  w->rx_got = 0;
  w->tx_len = 0;
  w->tx_sent = 0;
}

int ps5disp_sim_connect(const char *sock_path) {
  if (!sock_path || !sock_path[0]) return -1;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  size_t len = strlen(sock_path);
  if (len >= sizeof(addr.sun_path)) {
    close(fd);
    errno = ENAMETOOLONG;
    return -1;
  }
  memcpy(addr.sun_path, sock_path, len + 1);

  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }

  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  return fd;
}

int ps5disp_sim_wire_recv(struct ps5disp_sim_wire *w, uint8_t *out,
                          size_t cap) {
  if (w->fd < 0 || w->closed) return -1;

  for (;;) {
    if (w->rx_hdr_got < 4u) {
      ssize_t n =
          read(w->fd, w->rx_hdr + w->rx_hdr_got, 4u - w->rx_hdr_got);
      if (n < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        w->closed = 1;
        return -1;
      }
      if (n == 0) {
        w->closed = 1;
        return -1;
      }
      w->rx_hdr_got += (size_t)n;
      if (w->rx_hdr_got < 4u) return 0;
      w->rx_need = ps5disp_getle32(w->rx_hdr);
      w->rx_got = 0;
      if (w->rx_need == 0 || w->rx_need > PS5DISP_XFER_SIZE ||
          w->rx_need > cap) {
        w->closed = 1;
        errno = EMSGSIZE;
        return -1;
      }
    }

    if (w->rx_got < w->rx_need) {
      ssize_t n =
          read(w->fd, w->rx_buf + w->rx_got, w->rx_need - w->rx_got);
      if (n < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        w->closed = 1;
        return -1;
      }
      if (n == 0) {
        w->closed = 1;
        return -1;
      }
      w->rx_got += (size_t)n;
      if (w->rx_got < w->rx_need) return 0;
    }

    uint32_t got = w->rx_need;
    memcpy(out, w->rx_buf, got);
    w->rx_hdr_got = 0;
    w->rx_need = 0;
    w->rx_got = 0;
    return (int)got;
  }
}

int ps5disp_sim_wire_want_write(const struct ps5disp_sim_wire *w) {
  return (!w->closed && w->tx_sent < w->tx_len) ? 1 : 0;
}

int ps5disp_sim_wire_flush(struct ps5disp_sim_wire *w) {
  if (w->fd < 0 || w->closed) return -1;
  while (w->tx_sent < w->tx_len) {
    ssize_t n = send(w->fd, w->tx_buf + w->tx_sent, w->tx_len - w->tx_sent,
#ifdef MSG_NOSIGNAL
                     MSG_NOSIGNAL
#else
                     0
#endif
    );
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
      w->closed = 1;
      return -1;
    }
    if (n == 0) {
      w->closed = 1;
      return -1;
    }
    w->tx_sent += (size_t)n;
  }
  w->tx_len = 0;
  w->tx_sent = 0;
  return 1;
}

int ps5disp_sim_wire_send(struct ps5disp_sim_wire *w, const void *data,
                          uint32_t len) {
  if (w->fd < 0 || w->closed) return -1;
  if (len == 0 || len > PS5DISP_XFER_SIZE) {
    errno = EINVAL;
    return -1;
  }
  if (w->tx_sent < w->tx_len) {
    int rc = ps5disp_sim_wire_flush(w);
    if (rc <= 0) return rc;
  }
  ps5disp_putle32(w->tx_buf, len);
  memcpy(w->tx_buf + 4u, data, len);
  w->tx_len = 4u + (size_t)len;
  w->tx_sent = 0;
  return ps5disp_sim_wire_flush(w);
}

static int wait_fd(int fd, short events, int timeout_ms) {
  struct pollfd pfd;
  pfd.fd = fd;
  pfd.events = events;
  pfd.revents = 0;
  for (;;) {
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (pr == 0) {
      errno = ETIMEDOUT;
      return 0;
    }
    return 1;
  }
}

static int send_all_timeout(int fd, const uint8_t *buf, size_t len,
                            int timeout_ms) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, buf + off, len - off,
#ifdef MSG_NOSIGNAL
                     MSG_NOSIGNAL
#else
                     0
#endif
    );
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        int wr = wait_fd(fd, POLLOUT, timeout_ms);
        if (wr <= 0) return -1;
        continue;
      }
      return -1;
    }
    if (n == 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

static int recv_all_timeout(int fd, uint8_t *buf, size_t len, int timeout_ms) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = read(fd, buf + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        int rr = wait_fd(fd, POLLIN, timeout_ms);
        if (rr <= 0) return -1;
        continue;
      }
      return -1;
    }
    if (n == 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

int ps5disp_sim_wire_send_blocking(int fd, const void *data, uint32_t len,
                                   int timeout_ms) {
  if (fd < 0 || len == 0 || len > PS5DISP_XFER_SIZE) return -1;
  uint8_t hdr[4];
  ps5disp_putle32(hdr, len);
  if (send_all_timeout(fd, hdr, 4u, timeout_ms) != 0) return -1;
  if (send_all_timeout(fd, (const uint8_t *)data, len, timeout_ms) != 0)
    return -1;
  return (int)len;
}

int ps5disp_sim_wire_recv_blocking(int fd, uint8_t *out, size_t cap,
                                   int timeout_ms) {
  if (fd < 0) return -1;
  uint8_t hdr[4];
  if (recv_all_timeout(fd, hdr, 4u, timeout_ms) != 0) return -1;
  uint32_t len = ps5disp_getle32(hdr);
  if (len == 0 || len > PS5DISP_XFER_SIZE || len > cap) {
    errno = EMSGSIZE;
    return -1;
  }
  if (recv_all_timeout(fd, out, len, timeout_ms) != 0) return -1;
  return (int)len;
}
