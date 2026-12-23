/*
 * component.c: the step of the boot that starts each part of the kernel
 * that registers itself (component.h), after the registrations of the
 * kernel's own files.
 */

#include "component.h"
#include "fs/cgroup2/cgroup2.h"
#include "fs/sysfs_dev.h"
#include "fs/vfs.h"
#include "mm/commit.h"
#include "mm/mm.h"
#include "mm/pressure.h"
#include "mm/zswap.h"
#include "proc/ns.h"

void components_start(void)
{
    ns_start();
    mm_start();
    mem_start();
    commit_start();
    zswap_start();
    mountapi_start();
    sysfs_dev_start();
    cgroup_start();
    controllers_start();
    device_bpf_start();
    cgroup2_mount_boot();
    fuse_start();
    virtiofs_start();
    overlay_start();
    veth_start();
    bridge_start();
    filter_start();
    uring_start();
}
