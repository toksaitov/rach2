# Which passes stand after the repair of fstat's walk and the FUSE line

[Issue #6531](https://github.com/toksaitov/rach2/issues/6531) asked which of the passes of 2026-12-17 and 18 still stand once two changes reach the branch: the repair of the crash in `fstat` (#6530) and the line that passes FUSE's ioctls from i386 programs (c6b33393b, #6528). It also asked which cases must run again. The passes were made in the full run at 524fbbc73e and in the repeats at 47fe4cbf10, 3b98bb1363 and 603f13f3d1. This answer covers m3's two commits on `task/6530`, 50c30db4f and c9eb0fc66, and was read in the code at the milestone's head f5f3c415b. The final commit of #6530, 7057f2eff, is answered in its own section below, which gives the final list.

Neither change alters an answer that a pass depended on, and neither does the final commit. What must run again is the fuse suite under the ia32 profile, #6529's forced load, the host tests and the style suite.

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

## The final commit of #6530: 7057f2eff

7057f2eff changes no answer that a pass depended on, and it adds no lock and no wait. It closes the walk of ustat, which #6529's load now forces, and it adds one case run only out of care. This section was read in the code at 7057f2eff, over m3's two commits, and it gives the final list.

* What it does. `devpts_mount` stores `pts_dev(id)` in the record's `source_dev`. It does so in the constructor, right after it gives the root the instance `id`, under the big lock and before the mount is active. Nothing else writes a devpts root's `id`: `synth_remount` changes the instance's options, not its id. So for every devpts mount that has been made, `source_dev` is the device of its root's instance for the record's whole life. `procfs_mount_dev` loses its devpts branch, and `synth_mount_of` compares `source_dev` with the device. Neither reads behind a root now.
* No other mount gets the number. A new record starts zeroed (`mount_record`, `mount_clear`). `install` fills the eight permanent slots again without clearing them, but no devpts mount takes one of those. A bind record does not copy `source_dev`, and every reader asks of the base.
* The readers of `source_dev` are `vfs_fill_stat64`, `procfs_mount_dev`, `synth_mount_of`, and FUSE's control mount, which reads its own record's.

What changes on each path:

* `synth_mount_of`. `procfs_synth_mount_id` calls it for the hint and for each active mount of the walk, all under the big lock since m3's commit. It used to read `pts_dev(vfs_synth_view(m)->pts)`, which also went through `vfs_mount_base` to the base's root. Now it reads `vfs_mount_base(m)->source_dev`: the same base and the same number for every active mount the walk passes and for every hint, a mount the caller holds. No answer changes.
* `procfs_mount_dev`. For a devpts mount it returns `source_dev` first. Before, it went past the KRFFS test and `devfs_numbers(m->source)` to the devpts branch. Its answer differs in three cases only:
  * A devpts mount whose source names a node of /dev that devfs knows. Before, it got that node's numbers; now it gets its instance's, which the synthetic stat of its files already gave. Every devpts mount in the tree names its source `devpts`: synthmntmusl, the wifi image's init, the runc check's config. No case meets this.
  * A devpts mount being made, before its constructor runs. It has no `source_dev` yet and now gets 16 plus its slot, as any other mount. Before, the read was of a NULL root: the crash.
  * A devpts mount being unmounted after `synth_put` freed its root. It now gets its instance's number; before, it read freed memory.
* Its callers. ustat's `ksys_ustat_counts` walks every base mount in any state, under the big lock; this is the walk the commit closes. mountinfo's and mounts' `ap_mount_ids` list only active mounts. /proc/PID/maps and /proc/locks ask it of the base mount of an open file, which the file holds. `vfs_fill_stat64` no longer asks it of a devpts mount, below. No lock changes on any of these paths.
* `vfs_fill_stat64`. Its code is unchanged. For a node of a devpts mount that stat reaches by the VFS path, not the synthetic one, it now takes `source_dev` at once. Before, it found the mount's index under `mount_table_lock` (`vfs_mount_index`) and asked `procfs_mount_dev`. The number is the same, and the path takes one spinlock fewer.
* `devpts_mount`. One call of `pts_dev` and one store, in the constructor, under the big lock and the mount's namespace lock that `mount_construct` holds.
* `procfs_hosttest` drops its stubs of `pts_dev` and `vfs_synth_view`, which procfs.c no longer calls. `open_hosttest` and `corefile_hosttest` compile all of vfs.c, whose `devpts_mount` now calls `pts_dev`, and both already define it.

The forced load. #6529's probe at 110ac0bfc has its statters call ustat on a device no mount has (a83560bb3) and on every device mountinfo lists (2b229175b), while its mounters make and unmake devpts mounts. That puts ustat's walk across devpts mounts being made and unmade, which is the path this commit changes. The manager asked for that load on 7057f2eff for ten minutes on each architecture.

## The final list

Run again, at the head that carries #6530 and the FUSE line:

* `ia32:fuse`, the whole suite, since the profile runs its suites whole. Its io case's passthrough is the one answer the FUSE line changes.
* `i686:default` and `x86_64:default` with `RACH2_RERUN_CASES='guest.default.devptsracemusl'`, #6529's case, at 110ac0bfc or later. It is the forced load for both walks, fstat's and ustat's, and the narrow proof of the repair. The release's record has no pass of it, since the case is new.
* `i686:host` and `x86_64:host`, the case `host.host.tests`. procfs_hosttest and ia32_ioctl_hosttest changed. They compile procfs.c and ia32_ioctl.c, and two more compile vfs.c.
* `style`, since nine source files and `rach2/ia32.md` changed. `release.sh -p` at the new head runs it and the host tests.

Out of care only:

* `guest.default.statxmusl`, both architectures. It reads statx's STATX_MNT_ID for /dev/null and the root by path, by an O_PATH descriptor and from fdinfo, all through `procfs_synth_mount_id`.
* `guest.default.nsmusl`, both architectures, for fdinfo's `mnt_id` in namespaces.
* `guest.default.synthmntmusl`, both architectures. It mounts two devpts instances and reads their slaves' devices and their mountinfo lines, whose numbers now come from `source_dev`.
* One start of the new system under systemd, where the crash came once in nine starts. It gives only a count; the forced load is the proof.

Every other pass stands. The changed code runs in every case, but it answers differently only while a mount of the same device is being made or unmade, and the old kernel crashed at that moment.

The tree holds no times of these cases. The full run's record in the preparation copy holds them. The guest cases above carry a first bound of 300 s each, and `host.host.tests` one of 5400 s; these are bounds, not times.

## The final commit's kernels, byte for byte

Both kernels were built at f5f3c415b with m3's two diffs and the FUSE line, the first comparison's build with the change. Then they were built with 7057f2eff's diff added, and again with it taken back out. The third build's 1332 i686 files and 1434 x86-64 files equal the first build's byte for byte: the 668 and 720 objects, their dependency files, and the linked kernels with their debug images. No commit was made between the builds, so panic.o's revision string does not move.

* Two objects differ in their code: procfs.o and vfs.o. Sixty-seven more on i686 and 69 on x86-64 differ only in their debug sections. Each includes vfs.h, whose comment on `source_dev` grew by four lines, or procfs.h, whose comment grew by two.
* With branch addresses, relocation offsets and the addends that i686 keeps in place left out, three functions differ:
  * `procfs_mount_dev`, 215 to 167 bytes on i686 and 226 to 183 on x86-64. It no longer calls `vfs_synth_view` or `pts_dev`.
  * `synth_mount_of`, 148 to 142 and 119 to 112. It calls `vfs_mount_base` and reads one word, where it called `vfs_synth_view` and `pts_dev`.
  * `devpts_mount`, 131 to 147 and 123 to 139. It calls `pts_dev` and stores the result.
* More functions differ only in their alignment padding, since their places in the section moved. On i686 these are `ap_maps_line`, `ap_stat`, `procfs_gen_text`, `procfs_sysctl_text`, `sysctl_may` and `mount_entry_name`; the padding of `ap_stat` and `procfs_gen_text` includes the jump that gas puts over a long run of NOPs. On x86-64 they are `ap_maps_line`, `procfs_close` and `mount_entry_name`. Every other function of the two objects is the same instruction for instruction.
* On i686, each `.rodata` word that differs, 685 in procfs.o and 2 in vfs.o, is a jump-table entry relocated against `.text`. On x86-64 `.rodata` is equal.
* Against the first comparison's build, the linked kernels' text shrinks by 128 bytes on i686 and by 64 on x86-64. Against the head it grows by 96 and by 64. Data and bss are unchanged.
