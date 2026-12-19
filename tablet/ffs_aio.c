#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ffs_aio.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "ps5disp-aio: " fmt "\n", ##__VA_ARGS__)

static long sys_io_setup(unsigned nr_events, aio_context_t *ctx_idp) {
  return syscall(__NR_io_setup, nr_events, ctx_idp);
}

static long sys_io_destroy(aio_context_t ctx_id) {
  return syscall(__NR_io_destroy, ctx_id);
}

static long sys_io_submit(aio_context_t ctx_id, long nr, struct iocb **iocbpp) {
  return syscall(__NR_io_submit, ctx_id, nr, iocbpp);
}

static long sys_io_cancel(aio_context_t ctx_id, struct iocb *iocb,
                          struct io_event *result) {
  return syscall(__NR_io_cancel, ctx_id, iocb, result);
}

static long sys_io_getevents(aio_context_t ctx_id, long min_nr, long nr,
                             struct io_event *events,
                             struct timespec *timeout) {
  return syscall(__NR_io_getevents, ctx_id, min_nr, nr, events, timeout);
}

static uint64_t pack_tag(int is_tx, int slot) {
  return ((uint64_t)(is_tx ? 1u : 0u) << 32) | (uint32_t)slot;
}

int ffs_aio_init(struct ffs_aio *a, int ep_out_fd, int ep_in_fd, int n_rx,
                 int n_tx, size_t buf_size) {
  memset(a, 0, sizeof(*a));
  a->efd = -1;
  a->ep_out_fd = ep_out_fd;
  a->ep_in_fd = ep_in_fd;
  a->buf_size = buf_size;
  if (n_rx < 0 || n_rx > FFS_AIO_MAX_SLOTS || n_tx < 0 ||
      n_tx > FFS_AIO_MAX_SLOTS || buf_size == 0)
    return -1;
  a->n_rx = n_rx;
  a->n_tx = n_tx;

  a->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (a->efd < 0) {
    LOG("eventfd failed: %s", strerror(errno));
    return -1;
  }

  unsigned total = (unsigned)(n_rx + n_tx);
  if (total < 1u) total = 1u;
  if (sys_io_setup(total, &a->ctx) != 0) {
    LOG("io_setup(%u) failed: %s", total, strerror(errno));
    close(a->efd);
    a->efd = -1;
    return -1;
  }
  a->ctx_ok = 1;

  for (int i = 0; i < n_rx; ++i) {
    void *mem = NULL;
    if (posix_memalign(&mem, 4096, buf_size) != 0 || !mem) {
      ffs_aio_destroy(a);
      return -1;
    }
    a->rx[i].buf = mem;
    a->rx[i].cap = buf_size;
    a->rx[i].is_tx = 0;
  }
  for (int i = 0; i < n_tx; ++i) {
    void *mem = NULL;
    if (posix_memalign(&mem, 4096, buf_size) != 0 || !mem) {
      ffs_aio_destroy(a);
      return -1;
    }
    a->tx[i].buf = mem;
    a->tx[i].cap = buf_size;
    a->tx[i].is_tx = 1;
  }
  return 0;
}

void ffs_aio_cancel_all(struct ffs_aio *a) {
  if (!a || !a->ctx_ok) return;
  struct io_event ev;
  for (int i = 0; i < a->n_rx; ++i) {
    if (a->rx[i].in_flight) {
      memset(&ev, 0, sizeof(ev));
      sys_io_cancel(a->ctx, &a->rx[i].cb, &ev);
    }
  }
  for (int i = 0; i < a->n_tx; ++i) {
    if (a->tx[i].in_flight) {
      memset(&ev, 0, sizeof(ev));
      sys_io_cancel(a->ctx, &a->tx[i].cb, &ev);
    }
  }
  /* Drain canceled completions non-blockingly for up to 100ms. */
  struct io_event evs[FFS_AIO_MAX_SLOTS * 2];
  struct timespec ts = {0, 0};
  for (int tries = 0; tries < 20; ++tries) {
    int left = 0;
    for (int i = 0; i < a->n_rx; ++i)
      if (a->rx[i].in_flight) left++;
    for (int i = 0; i < a->n_tx; ++i)
      if (a->tx[i].in_flight) left++;
    if (!left) break;
    long n = sys_io_getevents(a->ctx, 0, FFS_AIO_MAX_SLOTS * 2, evs, &ts);
    for (long j = 0; j < n; ++j) {
      int is_tx = (int)(evs[j].data >> 32);
      int slot = (int)(evs[j].data & 0xffffffffu);
      if (is_tx && slot >= 0 && slot < a->n_tx) a->tx[slot].in_flight = 0;
      else if (!is_tx && slot >= 0 && slot < a->n_rx) a->rx[slot].in_flight = 0;
    }
    if (n <= 0) {
      struct timespec nap = {0, 5 * 1000 * 1000};
      nanosleep(&nap, NULL);
    }
  }
  for (int i = 0; i < a->n_rx; ++i) a->rx[i].in_flight = 0;
  for (int i = 0; i < a->n_tx; ++i) a->tx[i].in_flight = 0;
  if (a->efd >= 0) {
    uint64_t val = 0;
    while (read(a->efd, &val, sizeof(val)) > 0) {
    }
  }
}

void ffs_aio_destroy(struct ffs_aio *a) {
  if (!a) return;
  if (a->ctx_ok) {
    ffs_aio_cancel_all(a);
    sys_io_destroy(a->ctx);
    a->ctx_ok = 0;
  }
  for (int i = 0; i < FFS_AIO_MAX_SLOTS; ++i) {
    free(a->rx[i].buf);
    a->rx[i].buf = NULL;
    free(a->tx[i].buf);
    a->tx[i].buf = NULL;
  }
  if (a->efd >= 0) {
    close(a->efd);
    a->efd = -1;
  }
}

int ffs_aio_rearm_rx_slot(struct ffs_aio *a, int slot) {
  if (!a || !a->ctx_ok || slot < 0 || slot >= a->n_rx) return -1;
  struct ffs_aio_slot *s = &a->rx[slot];
  if (s->in_flight) return 0;
  memset(&s->cb, 0, sizeof(s->cb));
  s->cb.aio_data = pack_tag(0, slot);
  s->cb.aio_lio_opcode = IOCB_CMD_PREAD;
  s->cb.aio_fildes = (uint32_t)a->ep_out_fd;
  s->cb.aio_buf = (uint64_t)(uintptr_t)s->buf;
  s->cb.aio_nbytes = s->cap;
  s->cb.aio_flags = IOCB_FLAG_RESFD;
  s->cb.aio_resfd = (uint32_t)a->efd;
  struct iocb *list[1] = {&s->cb};
  long rc = sys_io_submit(a->ctx, 1, list);
  if (rc != 1) {
    LOG("io_submit RX slot %d failed: rc=%ld errno=%s", slot, rc,
        strerror(errno));
    return -1;
  }
  s->in_flight = 1;
  return 0;
}

int ffs_aio_arm_rx(struct ffs_aio *a) {
  for (int i = 0; i < a->n_rx; ++i) {
    if (ffs_aio_rearm_rx_slot(a, i) != 0) return -1;
  }
  return 0;
}

int ffs_aio_find_free_tx(const struct ffs_aio *a) {
  for (int i = 0; i < a->n_tx; ++i) {
    if (!a->tx[i].in_flight) return i;
  }
  return -1;
}

int ffs_aio_submit_tx(struct ffs_aio *a, int slot, const void *data,
                      size_t len) {
  if (!a || !a->ctx_ok || slot < 0 || slot >= a->n_tx) return -1;
  struct ffs_aio_slot *s = &a->tx[slot];
  if (s->in_flight || len == 0 || len > s->cap) return -1;
  if (data && data != s->buf) memcpy(s->buf, data, len);
  memset(&s->cb, 0, sizeof(s->cb));
  s->cb.aio_data = pack_tag(1, slot);
  s->cb.aio_lio_opcode = IOCB_CMD_PWRITE;
  s->cb.aio_fildes = (uint32_t)a->ep_in_fd;
  s->cb.aio_buf = (uint64_t)(uintptr_t)s->buf;
  s->cb.aio_nbytes = len;
  s->cb.aio_flags = IOCB_FLAG_RESFD;
  s->cb.aio_resfd = (uint32_t)a->efd;
  struct iocb *list[1] = {&s->cb};
  long rc = sys_io_submit(a->ctx, 1, list);
  if (rc != 1) {
    LOG("io_submit TX slot %d failed: rc=%ld errno=%s", slot, rc,
        strerror(errno));
    return -1;
  }
  s->in_flight = 1;
  return 0;
}

int ffs_aio_reap(struct ffs_aio *a, struct ffs_aio_event *out, int max_events) {
  if (!a || !a->ctx_ok || !out || max_events <= 0) return 0;
  uint64_t efd_val = 0;
  while (read(a->efd, &efd_val, sizeof(efd_val)) > 0) {
  }
  if (max_events > FFS_AIO_MAX_SLOTS * 2) max_events = FFS_AIO_MAX_SLOTS * 2;
  struct io_event evs[FFS_AIO_MAX_SLOTS * 2];
  struct timespec ts = {0, 0};
  long n = sys_io_getevents(a->ctx, 0, max_events, evs, &ts);
  if (n <= 0) return 0;
  int got = 0;
  for (long i = 0; i < n; ++i) {
    int is_tx = (int)(evs[i].data >> 32);
    int slot = (int)(evs[i].data & 0xffffffffu);
    out[got].is_tx = is_tx;
    out[got].slot = slot;
    out[got].res = (int64_t)evs[i].res;
    out[got].rx_data = NULL;
    if (is_tx && slot >= 0 && slot < a->n_tx) {
      a->tx[slot].in_flight = 0;
    } else if (!is_tx && slot >= 0 && slot < a->n_rx) {
      a->rx[slot].in_flight = 0;
      out[got].rx_data = a->rx[slot].buf;
    }
    got++;
  }
  return got;
}

int ffs_ep0_drain(int ep0, struct ffs_ep0_state *st, int quiet) {
  int count = 0;
  for (;;) {
    struct usb_functionfs_event ev;
    memset(&ev, 0, sizeof(ev));
    ssize_t n = read(ep0, &ev, sizeof(ev));
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      if (errno == EINTR) continue;
      LOG("ep0 read error: %s", strerror(errno));
      return -1;
    }
    if (n == 0) break;
    if (n != (ssize_t)sizeof(ev)) continue;
    count++;
    switch (ev.type) {
      case FUNCTIONFS_BIND:
        st->bound = 1;
        st->unbound = 0;
        if (!quiet) LOG("ep0: bind");
        break;
      case FUNCTIONFS_UNBIND:
        st->bound = 0;
        st->enabled = 0;
        st->unbound = 1;
        st->disable_count++;
        if (!quiet) LOG("ep0: unbind");
        break;
      case FUNCTIONFS_ENABLE:
        st->enabled = 1;
        st->suspended = 0;
        st->enable_count++;
        if (!quiet) LOG("ep0: enable (host configured interface)");
        break;
      case FUNCTIONFS_DISABLE:
        st->enabled = 0;
        st->disable_count++;
        if (!quiet) LOG("ep0: disable");
        break;
      case FUNCTIONFS_SUSPEND:
        st->suspended = 1;
        if (!quiet) LOG("ep0: suspend");
        break;
      case FUNCTIONFS_RESUME:
        st->suspended = 0;
        if (!quiet) LOG("ep0: resume");
        break;
      case FUNCTIONFS_SETUP: {
        uint8_t type = ev.u.setup.bRequestType;
        if (!quiet) {
          LOG("ep0: setup type=%02x req=%02x val=%04x idx=%04x len=%04x", type,
              ev.u.setup.bRequest, ev.u.setup.wValue, ev.u.setup.wIndex,
              ev.u.setup.wLength);
        }
        char dummy = 0;
        if (type & 0x80) {
          ssize_t r = read(ep0, &dummy, 0);
          (void)r;
        } else {
          ssize_t r = write(ep0, &dummy, 0);
          (void)r;
        }
        break;
      }
      default:
        if (!quiet) LOG("ep0: unknown event %u", ev.type);
        break;
    }
  }
  return count;
}
