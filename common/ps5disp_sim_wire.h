#ifndef PS5DISP_SIM_WIRE_H
#define PS5DISP_SIM_WIRE_H

#include "ps5disp_proto.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Length-prefixed AF_UNIX SOCK_STREAM framing used by --sim-usb on the host:
 *   [uint32_t le xfer_len][xfer_len bytes]
 * where xfer_len <= PS5DISP_XFER_SIZE.
 */
#define PS5DISP_SIM_TX_QUEUE_CAP 64u

struct ps5disp_sim_wire {
  int fd;
  uint8_t rx_hdr[4];
  size_t rx_hdr_got;
  uint32_t rx_need;
  size_t rx_got;
  uint8_t rx_buf[PS5DISP_XFER_SIZE];

  uint8_t tx_buf[PS5DISP_XFER_SIZE + 4u];
  size_t tx_len;
  size_t tx_sent;
  int closed;
};

void ps5disp_sim_wire_init(struct ps5disp_sim_wire *w, int fd);
void ps5disp_sim_wire_close(struct ps5disp_sim_wire *w);
int ps5disp_sim_connect(const char *sock_path);

/* Returns >0 frame len in out, 0 if need more data, -1 on EOF/error. */
int ps5disp_sim_wire_recv(struct ps5disp_sim_wire *w, uint8_t *out, size_t cap);

/* Returns 1 if a frame is still partially queued for TX. */
int ps5disp_sim_wire_want_write(const struct ps5disp_sim_wire *w);

/* Queue a transfer frame for TX (fails with 0 if previous TX still pending).
 * Returns 1 if fully sent, 0 if busy/partial, -1 on error. */
int ps5disp_sim_wire_send(struct ps5disp_sim_wire *w, const void *data,
                          uint32_t len);

/* Flush any pending partial TX. Returns 1 if drained, 0 if still pending, -1 on error. */
int ps5disp_sim_wire_flush(struct ps5disp_sim_wire *w);

/* Blocking send/recv helpers for simple benchmark tools. */
int ps5disp_sim_wire_send_blocking(int fd, const void *data, uint32_t len,
                                   int timeout_ms);
int ps5disp_sim_wire_recv_blocking(int fd, uint8_t *out, size_t cap,
                                   int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* PS5DISP_SIM_WIRE_H */
