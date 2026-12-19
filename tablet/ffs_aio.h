#ifndef PS5DISP_FFS_AIO_H
#define PS5DISP_FFS_AIO_H

#include <linux/aio_abi.h>
#include <linux/usb/functionfs.h>
#include <stddef.h>
#include <stdint.h>

#define FFS_AIO_MAX_SLOTS 8

struct ffs_aio_slot {
  struct iocb cb;
  uint8_t *buf;
  size_t cap;
  int in_flight;
  int is_tx;
};

struct ffs_aio {
  aio_context_t ctx;
  int ctx_ok;
  int efd;
  int ep_out_fd; /* host->tablet (ep1, O_RDONLY, PREAD) */
  int ep_in_fd;  /* tablet->host (ep2, O_WRONLY, PWRITE) */
  int n_rx;
  int n_tx;
  size_t buf_size;
  struct ffs_aio_slot rx[FFS_AIO_MAX_SLOTS];
  struct ffs_aio_slot tx[FFS_AIO_MAX_SLOTS];
};

struct ffs_aio_event {
  int is_tx;
  int slot;
  int64_t res; /* bytes transferred or negative errno */
  const uint8_t *rx_data;
};

int ffs_aio_init(struct ffs_aio *a, int ep_out_fd, int ep_in_fd, int n_rx,
                 int n_tx, size_t buf_size);
void ffs_aio_destroy(struct ffs_aio *a);

/* Arm all idle RX slots (call after FUNCTIONFS_ENABLE). */
int ffs_aio_arm_rx(struct ffs_aio *a);

/* Re-arm one specific RX slot after processing its buffer. */
int ffs_aio_rearm_rx_slot(struct ffs_aio *a, int slot);

/* Find a free TX slot index (0..n_tx-1) or -1 if all busy. */
int ffs_aio_find_free_tx(const struct ffs_aio *a);

/* Submit len bytes from slot's buffer or copy from data if non-NULL. */
int ffs_aio_submit_tx(struct ffs_aio *a, int slot, const void *data,
                      size_t len);

/* Drain eventfd and reap up to max_events completed AIO operations. */
int ffs_aio_reap(struct ffs_aio *a, struct ffs_aio_event *out, int max_events);

/* Cancel all in-flight RX and TX requests (call on DISABLE/UNBIND/shutdown). */
void ffs_aio_cancel_all(struct ffs_aio *a);

/* Shared ep0 event drainer. Call after setting ep0 O_NONBLOCK. */
struct ffs_ep0_state {
  int enabled;
  int bound;
  int suspended;
  int unbound;
  int enable_count;
  int disable_count;
};

/* Returns number of events processed, or -1 on fatal ep0 error. */
int ffs_ep0_drain(int ep0, struct ffs_ep0_state *st, int quiet);

#endif /* PS5DISP_FFS_AIO_H */
