# Which passes stand after the repair of fstat's walk and the FUSE line

[Issue #6531](https://github.com/toksaitov/rach2/issues/6531) asked which of the passes of 2026-12-17 and 18 still stand once two changes reach the branch: the repair of the crash in `fstat` (#6530) and the line that passes FUSE's ioctls from i386 programs (c6b33393b, #6528). It also asked which cases must run again. The passes were made in the full run at 524fbbc73e and in the repeats at 47fe4cbf10, 3b98bb1363 and 603f13f3d1. This answer covers m3's two commits on `task/6530`, 50c30db4f and c9eb0fc66, and was read in the code at the milestone's head f5f3c415b. The final commit of #6530 is answered in its own section below.

Neither change alters an answer that a pass depended on. What must run again is the fuse suite under the ia32 profile, #6529's forced load, the host tests and the style suite.

## The kernels the passes ran

The repeats' `rach2/` is the head's, except for one line of `rach2/sys/block/Readme.md`. The full run's `rach2/` is not. Eight kernel commits lie between 524fbbc73e and 47fe4cbf10: the x86-64 kernel stacks of 32 KiB, the buffer cache's sync, vkms, virtio-gpu, the DRM vblank counts, the mount moves under bwrap, and the ELOOP of an O_PATH /proc link. A pass of the full run counts for the repeats' kernel only where the repeats, or a reading, covered those eight.

## The repair: `procfs_synth_mount_id` and `pts_dev_is`

* Callers. `fstat_fill` calls it with no hint, for fstat, for fstatat and statx with AT_EMPTY_PATH, for a followed /proc/PID/fd link, for fdinfo's `mnt_id`, for faccessat with AT_EMPTY_PATH, and for sync_file_range and cachestat. `fstat_getattr` calls it for a held /proc directory, with the descriptor's mount as the hint. `ref_stat` calls it for a synthetic path, with the walk's mount as the hint.
* A device that is not /dev's, /proc's, /sys's or a devpts's now returns 0 at once. Such devices include pipes, sockets, eventfds, epoll, KVM, namespaces, dma-bufs and every file on a mount. Before the repair they walked the whole table without the big lock and got 0 at its end, or crashed. `pts_dev_is` accepts every value that `pts_dev` gives an instance: bit 31 set, bits 8 to 19 clear. So no device that matched before is turned away.
* A synthetic device now walks under the big lock, and the walk skips a mount that is not `VFS_ACTIVE`. The answer changes only while another processor makes or unmakes a mount of that device. Before, the answer was the id of a mount that mountinfo did not list (`procfs_mount_listed` lists only active mounts past the first three), or the crash. Now it is the listed mount's id, as on Linux. At any other moment the walk finds the same first slot.
* The lock. Every caller already holds the big lock, and for them nothing changes. These are `stat_at_text`, `ref_stat`, the procfs reads, and fstat64, whose `file_read_lock` takes the lock for any descriptor that records a mount or whose ops are not FILE_OPS_UNLOCKED. The one new take is fstat64 of a descriptor with a synthetic device, unlocked ops and no recorded mount: /dev/null, /dev/zero, /dev/full, an MSR device or a DRM node that was not opened by path. An open by path records the mount (`synth_mount_record`, `open_device_node`). That take is one short hold, and no case judges it. The old walk there read `ns_seen` past its first word without the lock, which `vfs_mount_seen_word` reserves to holders of the lock.
* The hint. An answer from the hint is the same as before. Only the lock comes first, and every caller with a hint holds it already.

## The FUSE line: `ia32_ioctl.c`, x86-64 only

An i386 program's ioctl of type 0xE5 on the x86-64 kernel used to fail with ENOTTY. It now reaches the descriptor's own ioctl, untranslated. The i686 kernel, x86-64 programs and every other type are unchanged. In the suites, only the i686 check of `machine.fuse.io` sends such requests, BACKING_OPEN and BACKING_CLOSE, and the ia32 profile runs that check on the x86-64 kernel. No case sends FUSE_DEV_IOC_CLONE. No fuzzer sends type 0xE5: drmfuzz sends types `d`, `E`, `>`, `b`, `W`, `u` and KVM's 0xAE.

## What runs again

* `ia32:fuse`, the whole suite, since the profile runs its suites whole. Its io case's passthrough is the one answer the FUSE line changes.
* `i686:default` and `x86_64:default` with `RACH2_RERUN_CASES='guest.default.devptsracemusl'`, #6529's forced load of the crash. It is the narrow proof of the repair. It runs for ten times its time to crash at 00616a692, which was 1.2 s on x86-64.
* `i686:host` and `x86_64:host`, the case `host.host.tests`. procfs_hosttest and ia32_ioctl_hosttest changed, and they compile procfs.c and ia32_ioctl.c.
* `style`, since seven source files changed. `release.sh -p` at the new head runs it and the host tests.

Out of care only:

* `guest.default.statxmusl`, both architectures. It reads statx's STATX_MNT_ID for /dev/null and the root by path, by an O_PATH descriptor and from fdinfo, all through the changed function.
* `guest.default.nsmusl`, both architectures, for fdinfo's `mnt_id` in namespaces.
* One start of the new system under systemd, where the crash came once in nine starts. It gives only a count; the forced load is the proof.

Every other pass stands. The changed code runs in every case, but it answers differently only while a mount of the same device is being made, and the old kernel crashed at that moment.

The tree does not hold these cases' last times. The full run's record in the preparation copy holds them.

## The kernels, byte for byte

Both kernels were built at f5f3c415b, then with the two diffs applied, then with the diffs taken back out. The third build's 670 i686 files and 722 x86-64 files, the linked kernels among them, equal the first build's byte for byte. The build is therefore deterministic, and every difference below is the change's.

* Three objects differ in their code: procfs.o, pty.o, and ia32_ioctl.o on x86-64. Seven more include `pty.h` and differ only in their debug sections, because its two new lines move line numbers: devfs.o, vfs.o, syscall.o, syscall_fs.o, syscall_proc.o, virtio_console.o and kernel.o. panic.o differs only in the build's revision string, which changes with every commit.
* With addresses and relocation offsets left out, three functions differ:
  * `procfs_synth_mount_id`, 159 to 273 bytes on i686 and 155 to 245 on x86-64.
  * The new `pts_dev_is`.
  * `compat_sys_ioctl`, whose only change is the bound of the table search, `cmp $0x1d` to `cmp $0x1e`. The table's new row is in `.rodata`.
* `pty_kernel_take` on both architectures and `sysfs_block_loop` on x86-64 change size, but only in the alignment NOPs inside their loops, since their places in the section moved. Every other function of the three objects is the same instruction for instruction. Each differing `.rodata` word of i686's procfs.o (336) and pty.o (59) is a relocated jump-table entry.
* The linked kernels' text grows by 224 bytes on i686 and by 128 on x86-64. Data and bss are unchanged.
