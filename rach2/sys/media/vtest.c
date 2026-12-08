/*
 * vtest.c: the kernel's test video device, enabled by `rach2.vtest=1`, as
 * `v4l2.h` describes it.
 *
 * A stub until the V4L2 core's task fills it in: it makes no device.
 */

#include "v4l2.h"

/** Make the test device on a boot that asks for it; the stub does nothing. */
void vtest_init(void)
{}
