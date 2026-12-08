/*
 * usb_sysfs.c: every USB device and its interfaces in sysfs, with their
 * attributes and uevents, as `core.h` describes them.
 *
 * A stub until the USB core's sysfs task fills it in: it publishes nothing.
 */

#include "core.h"
#include "../lib/kerrno.h"

/** Publish the device at table entry `index`; the stub publishes nothing. */
void usb_sysfs_device_add(int index)
{
    (void)index;
}

/** Withdraw the device at table entry `index`; the stub has nothing to
 * withdraw. */
void usb_sysfs_device_remove(int index)
{
    (void)index;
}

/** The sysfs handle of an interface's directory; the stub has none and
 * returns -ENOSYS. */
int usb_sysfs_interface(int index, int ifnum)
{
    (void)index;
    (void)ifnum;
    return -ENOSYS;
}
