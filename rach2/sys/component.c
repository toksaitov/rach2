/*
 * component.c: the step of the boot that starts each part of the kernel
 * that registers itself (component.h).
 */

#include "component.h"

void components_start(void)
{
    cgroup_start();
    controllers_start();
    fuse_start();
    virtiofs_start();
    overlay_start();
    veth_start();
    bridge_start();
    filter_start();
    uring_start();
}
