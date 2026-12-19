#ifndef PS5DISP_FFS_GADGET_H
#define PS5DISP_FFS_GADGET_H

#include <stddef.h>

#define PS5DISP_GADGET_ROOT "/config/usb_gadget/g1"
#define PS5DISP_FFS_NAME "ps5disp"
#define PS5DISP_FFS_FUNC "ffs.ps5disp"
#define PS5DISP_FFS_MOUNT "/dev/usb-ffs/ps5disp"
#define PS5DISP_HAL_SERVICE "vendor.usbgadget-hal-1-2"

struct ffs_gadget {
  char root[512];
  char config_dir[512];
  char udc[128];
  char hal_service[128];
  char mountpoint[256];
  int snapshot_ok;
};

/* Read original gadget state before touching anything. */
int ffs_gadget_snapshot(struct ffs_gadget *g, const char *root,
                        const char *hal_service);

/* Stop the vendor HAL, unbind UDC, remove stale ffs.ps5disp state, create the
 * function instance, mount FunctionFS and return the ep0 fd (or -1). */
int ffs_gadget_prepare(struct ffs_gadget *g);

/* Write FunctionFS V2 FS/HS/SS descriptors and strings to ep0. */
int ffs_gadget_write_descriptors(int ep0);

/* Link ffs.ps5disp as function1 next to function0 and bind the UDC. */
int ffs_gadget_link_and_bind(struct ffs_gadget *g);

/* Unbind, remove ffs.ps5disp, restore the original UDC binding and restart
 * the vendor HAL.  Safe to call more than once. */
void ffs_gadget_restore(struct ffs_gadget *g);

#endif /* PS5DISP_FFS_GADGET_H */
