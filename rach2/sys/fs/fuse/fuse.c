/* Register FUSE's device and file systems at boot. */

#include "../../component.h"
#include "../../panic.h"
#include "control.h"
#include "device.h"
#include "fusefs.h"

/** Register /dev/fuse and FUSE mount types before starting process 1. */
void fuse_start(void)
{
    if (fuse_device_register() != 0 || fuse_mount_register() != 0 || fuse_control_register() != 0) {
        k_panic("fuse: failed to register transport or mount types");
    }
}
