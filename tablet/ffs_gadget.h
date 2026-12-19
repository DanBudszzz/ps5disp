#ifndef PS5DISP_FFS_GADGET_H
#define PS5DISP_FFS_GADGET_H

#include <stddef.h>
#include <stdint.h>

#define PS5DISP_GADGET_ROOT "/config/usb_gadget/g1"
#define PS5DISP_FFS_NAME "ps5disp"
#define PS5DISP_FFS_FUNC "ffs.ps5disp"
#define PS5DISP_FFS_MOUNT "/dev/usb-ffs/ps5disp"
#define PS5DISP_HAL_SERVICE "vendor.usbgadget-hal-1-2"
#define PS5DISP_DEFAULT_UDC "a600000.dwc3"

struct ffs_gadget {
  char root[512];
  char config_dir[512];
  char udc[128];
  char orig_udc[128];
  char udc_override[128];
  char hal_service[128];
  char mountpoint[256];
  char link_name[64];
  char lock_path[1024];
  int lock_fd;
  int wakelock_held;
  int snapshot_ok;
};

/* Optional explicit UDC override (pass before ffs_gadget_snapshot). */
void ffs_gadget_set_udc_override(struct ffs_gadget *g, const char *udc);

/* Read original gadget state before touching anything. Ignores dummy_udc*. */
int ffs_gadget_snapshot(struct ffs_gadget *g, const char *root,
                        const char *hal_service);

/* Single-instance non-blocking flock guard. */
int ffs_gadget_acquire_lock(struct ffs_gadget *g);
void ffs_gadget_release_lock(struct ffs_gadget *g);

/* Stop the vendor HAL, unbind UDC, remove stale ffs.ps5disp state, acquire
 * best-effort wakelock, create function instance, mount FunctionFS, open ep0. */
int ffs_gadget_prepare(struct ffs_gadget *g);

/* Build exact FunctionFS V2 FS/HS/SS descriptors and strings in little-endian
 * byte order (also exported for independent host byte-level verification). */
size_t ffs_gadget_build_descriptors(uint8_t *buf, size_t cap);
size_t ffs_gadget_build_strings(uint8_t *buf, size_t cap);

/* Write FunctionFS V2 FS/HS/SS descriptors and strings to ep0. */
int ffs_gadget_write_descriptors(int ep0);

/* Link ffs.ps5disp at the lowest free functionN slot and bind the UDC. */
int ffs_gadget_link_and_bind(struct ffs_gadget *g);

/* Re-write g->udc to <root>/UDC if it was cleared (e.g. adbd ep0 reopen race). */
int ffs_gadget_rebind_if_empty(struct ffs_gadget *g);

/* Unbind, remove all ffs.ps5disp links, unmount, remove function dir (with
 * EBUSY retry), rebind original UDC, release wakelock, restart vendor HAL. */
void ffs_gadget_restore(struct ffs_gadget *g);

/* Run worker_fn in a forked child supervised by a crash-safe guardian that
 * holds the single-instance lock, forwards SIGINT/SIGTERM/SIGHUP to the child
 * (escalating to SIGKILL after 3s), and always restores the gadget if modified. */
typedef int (*ffs_worker_fn)(void *ctx, int notify_fd);
int ffs_gadget_run_with_guardian(struct ffs_gadget *g, ffs_worker_fn fn,
                                 void *ctx);

#endif /* PS5DISP_FFS_GADGET_H */
