/*
 * component.c: the step of the boot that starts each part of the kernel
 * that registers itself (component.h), after the registrations of the
 * kernel's own files.
 */

#include "component.h"
#include "mm/pressure.h"
#include "proc/ns.h"

void components_start(void)
{
    ns_start();
    mem_start();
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
