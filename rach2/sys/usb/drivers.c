/*
 * drivers.c: the class drivers the USB core offers a function that the hub,
 * HID and storage drivers did not take, in the order it offers them.
 */

#include "core.h"
#include "../media/uvc.h"

const struct usb_class_driver *const usb_class_drivers[] = {&uvc_class_driver, 0};
