/*
 * uvc.c: the USB Video Class driver, as `uvc.h` describes it.
 *
 * A stub until the UVC driver's task fills it in: it matches no function.
 */

#include "uvc.h"
#include "../lib/kerrno.h"

/** Whether the driver takes `function`; the stub takes none. */
static int uvc_match(const struct usb_function *function)
{
    (void)function;
    return 0;
}

/** Attach to a function; the stub, which matches none, refuses with
 * -ENOSYS. */
static int uvc_attach(struct usb_function *function)
{
    (void)function;
    return -ENOSYS;
}

/** A transfer on the function ended; the stub does nothing. */
static void uvc_completion(struct usb_function *function, const struct usb_completion *done)
{
    (void)function;
    (void)done;
}

/** The function is going; the stub does nothing. */
static void uvc_gone(struct usb_function *function)
{
    (void)function;
}

/** The function's last transfer is retired; the stub does nothing. */
static void uvc_detach(struct usb_function *function)
{
    (void)function;
}

const struct usb_class_driver uvc_class_driver = {"uvcvideo",     uvc_match, uvc_attach,
                                                  uvc_completion, uvc_gone,  uvc_detach};
