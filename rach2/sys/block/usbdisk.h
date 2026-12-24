/*
 * usbdisk.h: a USB stick's logical unit, once the class driver has brought
 * it up, made into a disk of the registry, and reclaimed once it has gone and
 * nothing holds it.
 *
 * The class driver reports a stick from the USB stack's step, which only
 * notes it here. The thread `usb-storage` does the rest, since it sleeps for
 * the sectors of the partition table and for the buffer cache's write lock.
 * Registering a disk and reclaiming a stick that has gone touch what a
 * process in a system call may be changing; the counts they read are exact
 * under the big lock, because a system call is not preempted and a sleeping
 * process has recorded what it holds.
 *
 * A stick is a disk of the registry, `/dev/diskN`, with `N` the lowest disk
 * number free when it arrives, and its partitions are `/dev/diskNpM`. A
 * stick that has gone keeps its number until the last hold on it is released,
 * so that nothing plugged in afterwards is given a name something else still
 * has open. Each logical unit made a disk has a record here, and the record's
 * number, which the calls below take, is neither the disk's number nor the
 * class driver's slot.
 */
#ifndef _USBDISK_H_
#define _USBDISK_H_

#include "../lib/kint.h"

/** How many records there are: logical units made disks at once. */
#define USBDISK_MAX 8

/**
 * Logical unit `lun` of the stick in the class driver's slot `slot` is up:
 * take a record for it and wake `usb-storage` to register it. Called from
 * the stack's step and never sleeps; a unit that finds every record taken is
 * logged and left.
 */
void usbdisk_arrived(int slot, int lun);

/**
 * The stick in the class driver's slot `slot` has gone: mark each record of
 * its units closing and the unit's own device gone, so that every call on a
 * mount of it answers `-EIO` from here on (`vfs_mount_gone`), and wake
 * `usb-storage`, which tells the caches; or, when it has no record, give the
 * slot back to the class driver at once. Called from the stack's step and
 * never sleeps.
 */
void usbdisk_left(int slot);

/**
 * One pass over the sticks: bid farewell to each that has gone, which hides
 * its nodes and tells the loop devices and the buffer cache, reclaim each
 * that nothing holds, and register each that has arrived, read its table and
 * publish it.
 *
 * `usb-storage` makes the passes. `usb_init` makes one before the first
 * thread runs, and the kernel's own shell while the scheduler is off, where
 * no writer holds a lock to be waited for and a table is read by polling. A
 * pass that finds another under way does nothing. Under the big lock, with
 * interrupts on.
 *
 * @return how many sticks have gone and are still held, for the caller to
 *         look again.
 */
int usbdisk_service(void);

/** Start the thread `usb-storage`, once init has its pid. Does nothing when
 * it runs. */
void usbdisk_thread_start(void);

/**
 * How many holds are left on the stick of record `n`: the descriptions open
 * on its nodes, and on the whole device and on each view its mounts and
 * what is open on them, its requests in flight or quarantined, and the
 * cache buffers held on it. Zero is a stick that can be reclaimed, and the
 * answer for a free record or one with no disk yet.
 */
int usbdisk_holds(int n);

/** How many records have been reclaimed since boot, for `/proc/usb`. */
uint32_t usbdisk_teardowns(void);

/**
 * Write into `out`, of `size` bytes, one line of `/proc/usb` for the stick of
 * record `n`: the node name, what it says it is, its size in sectors, its
 * partitions, its state, its flushes, and its holds while it closes. Returns
 * the length, or 0 when there is no stick with that record, the class
 * driver's slot is free, or `size` is under 64. Needs no big lock.
 */
int usbdisk_describe(int n, char *out, int size);

/** How many records are free. */
int usbdisk_free(void);

#endif /* _USBDISK_H_ */
