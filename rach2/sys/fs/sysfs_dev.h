/*
 * sysfs_dev.h: the devices udev finds in /sys beside the ones drivers
 * publish themselves, the uevents of those that come and go, and the word of
 * a value there that the kernel changed.
 */
#ifndef _SYSFS_DEV_H_
#define _SYSFS_DEV_H_

/*
 * kueventd keeps /sys in step with the kernel's tables of devices, as Linux's
 * driver core keeps it as each device is added and removed. It makes a pass
 * each time a table says that it changed (`sysfs_dev_kick`), and sleeps between
 * them. Each pass compares the tables with what the last pass published and
 * sends a uevent for each difference, "remove" for what went and "add" for what
 * came, a disk's partitions after the disk and before it on the way out:
 *
 *   * the character devices of /dev that Linux puts in the classes tty,
 *     mem, misc and sound, each a directory below
 *     /sys/devices/virtual/CLASS with `dev`, `uevent` and a `subsystem`
 *     link, linked from /sys/class/CLASS and /sys/dev/char, unless its
 *     driver made its own;
 *   * the disks, partitions and loop devices, linked from /sys/class/block,
 *     "change" when a disk's size changes;
 *   * the network interfaces, "move" when one is renamed;
 *   * the radio switches, the backlights and the clock.
 *
 * Each fixed directory of these, which synthfs.c classifies, is given the
 * `subsystem` link it lacks, and a backlight and the clock their `uevent`,
 * by which udev's enumerator and libudev tell the subsystem of a device.
 * The passes run in kueventd alone, which waits for the memory of a uevent for
 * as long as there is none.
 */

/** Make the first pass and start kueventd. Once, at boot, after the drivers
 * have registered their devices. */
void sysfs_dev_start(void);

/** Have kueventd make a pass and wait for its end, as a system call that
 * attached or detached a device does before it returns, so that its caller's
 * next `udevadm settle` waits for the uevent. A pass under way is waited for
 * first. A SIGKILL ends the wait and not the pass, so that a device whose
 * attacher is killed is told of all the same. Before kueventd runs, the pass is
 * made in the caller. Process context, no spinlock held. */
void sysfs_dev_sync(void);

/** Have kueventd make a pass, since a device came, went, or changed its name
 * or size. Whoever changes one of the tables above calls it after the change,
 * for nothing else brings a pass. Any context, under no lock of row 11 of the
 * order or later (proc/Readme.md). */
void sysfs_dev_kick(void);

/** Tell the inotify watches of the /sys file `attr` (`sysfs_attr`) of the
 * directory `node` and `key`, and before them those of the directory, that the
 * kernel changed the file's value, as Linux's sysfs_notify does. For the
 * attributes Linux calls it on, and no other. Any context, no spinlock held;
 * with no watch it does nothing. */
void sysfs_notify(int node, int key, int attr);

#endif /* _SYSFS_DEV_H_ */
