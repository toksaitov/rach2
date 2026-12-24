/* What a driver's bind through /sys asks of pci.c and fs/sysfs.c, for one host
 * thread: the lock of a bind, whose second take traps as it could never end,
 * and a directory made when the test's table lacks it. No host header is
 * included, since the kernel's define the same types. */
#include "../../../rach2/sys/fs/sysfs.h"
#include "../../../rach2/sys/lib/kerrno.h"
#include "../../../rach2/sys/lib/kstring.h"
#include "../../../rach2/sys/pci.h"

static int binding;

void pci_rescan_lock(void)
{
    if (binding) {
        __builtin_trap();
    }
    binding = 1;
}

void pci_rescan_unlock(void)
{
    if (!binding) {
        __builtin_trap();
    }
    binding = 0;
}

/** The test's `sysfs_node_child` and `sysfs_add_dir` in turn. */
int sysfs_dir_at(int parent, const char *name)
{
    int h;

    if (parent <= 0) {
        return parent < 0 ? parent : -ENOENT;
    }
    h = sysfs_node_child(parent, name, (int)k_strlen(name));
    return h > 0 ? h : sysfs_add_dir(parent, name);
}
