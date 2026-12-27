# e2fsprogs

e2fsprogs is the tool set of ext2, ext3 and ext4. Rach2 builds six of its programs statically against the ported [musl](../musl/Readme.md): `e2fsck`, `resize2fs`, `mke2fs`, `tune2fs`, `dumpe2fs` and `debugfs`. BusyBox has no ext2 checker or resizer. The recovery system's init runs `e2fsck -p` on each partition of each disk with the magic of the three when the boot line has `rach2.fsck`, and on the volumes of the UUIDs `rach2.fsck=` names, which an installed system whose kernel left a volume read-only for e2fsck, or refused one whose journal is not replayed or whose superblock was cut short, arms with `bootctl fsck` ([init(8)](../../man/man8/init.8)), `growroot` runs `resize2fs` after it enlarges a root partition, `mke2fs` makes the data partition's volume for the installer, and one in a file for a loop device to mount, and `tune2fs` and `dumpe2fs`, which recovery has too, read and change a volume's settings. The [manifests](../../krffs/manifests/) say which image stages which program, and [e2fsck(8)](../../man/man8/e2fsck.8), [resize2fs(8)](../../man/man8/resize2fs.8), [mke2fs(8)](../../man/man8/mke2fs.8), [tune2fs(8)](../../man/man8/tune2fs.8) and [dumpe2fs(8)](../../man/man8/dumpe2fs.8) are their pages. `debugfs` is staged in the test runner's image helper. That helper runs the independent ext2 checks on private raw disks through etude's framed channel. Build preparation may use the host's e2fsprogs to construct the initial images.

## Sources and license

The source is the release tarball from kernel.org (`pub/linux/kernel/people/tytso/e2fsprogs/`) in this directory. [`build_e2fsprogs.sh`](build_e2fsprogs.sh) has its version in `VERSION` and its SHA-256, from the `sha256sums` file published beside the tarball, in `TARBALL_SHA256`, and refuses a tarball whose checksum differs; the root `Makefile` gives the same file as `E2FSPROGS_TARBALL`. The programs are under version 2 of the GNU General Public License; `lib/ext2fs` and `lib/e2p` are under the GNU Library General Public License version 2, `lib/uuid` under a BSD-style license, and `lib/et` and `lib/ss` under an MIT-style license, as the tarball's `NOTICE` says.

## Local changes

### Patches

The build applies the patches [`patches/series`](patches/series) lists, in its order. `i686-elf-gcc` and `x86_64-elf-gcc` define no operating-system macro, so the build script sets `MUSLGCC_DEFINES=-D__rach2__`, which the `muslgcc` wrapper adds to each compile and final link of this port and of no other, and the patches test `__rach2__`. The NixOS system has nixpkgs' build of the same version with the same series ([Repaired packages](../../nix/Readme.md#repaired-packages)), where the first three change nothing.

* `raw-device-io.patch` makes `lib/ext2fs/getsize.c` define `BLKGETSIZE` and `BLKGETSIZE64` under `__rach2__` as under `__linux__`, and makes `lib/ext2fs/unix_io.c` take its Cygwin path under `__rach2__`. That path sends a request whose offset and length are sector-aligned to the device and passes any other through a sector buffer that keeps the bytes around the partial sector. A partition node takes a write only at a sector-aligned offset and length ([disk(4)](../../man/man4/disk.4)); without the patch `e2fsck` sizes a device by reading single bytes and writes the changed bytes of a superblock alone, and the kernel refuses the write.
* `buffer-alignment.patch` drops, under `__rach2__`, the test that the caller's buffer address is aligned, so an aligned offset and length use the caller's buffer directly. The kernel copies user bytes into its own buffer before disk I/O, so the user address needs no alignment for DMA. A partial-sector write still goes through the sector buffer.
* `proc-mounts.patch` makes `lib/ext2fs/ismounted.c` read `/proc/mounts` under `__rach2__` as under `__linux__`. Without it the programs read only `/etc/mtab`, which only the GNU system has (a link to `/proc/self/mounts`), and elsewhere they cannot see that a volume is mounted.
* `write-error.patch` backports upstream's two fixes of the library's write-back cache, commits b4d184a87605 and 09ce957be71b of 2026-11-22, after 1.47.4. Without it a write the kernel refused while the cache evicted a dirty block was reported done, and to e2fsck's handler as error 0, which printed "No error information"; and `e2fsck -p`, whose handler closes the file system after the first write error, waited for ever on the cache mutex it held. Every write to a disk node of an ordinary kernel fails with `EPERM` ([disk(4)](../../man/man4/disk.4)), so a preen of an unmounted partition that finds something to fix meets both.
* `orphan-truncate.patch` makes `e2fsck` end a truncation that a stop cut short, which it does before it calls a volume with a journal clean. Without it a file mapped by more than one extent block came back at a wrong length with a part of its old blocks, or without some that it keeps; the last block kept its old bytes past the new size; the extent blocks that went were missing from the free blocks and the quota; and the file lost its block of attributes, its ACL among them. The faults are in [dev-log/upstream.md](../../dev-log/upstream.md).
* `torn-super.patch` makes `e2fsck`, with `-p` too, mend a superblock whose checksum alone is wrong. A disk of 512-byte sectors writes the superblock in two pieces, and a power cut between them leaves the new first sector, which has all that a mount changes, with the old checksum in the second. Without the patch `e2fsck -p` ends there with status 8, and the machine waits for a person; the other modes go on from a backup, which has none of the last mount's marks, and a volume of one group has no backup. The patched program takes the superblock only when it agrees with the checksummed descriptors of all groups, with the root's inode, and with the first sound backup or, where there is none, with the size of the device, which it may not pass; it then writes the checksum, replays the journal and checks the whole volume. A volume of one group that is smaller than its device is one whose grow was cut as `resize2fs` wrote the only superblock. With `-n` the program writes nothing, checks the volume with the superblock as it is, and ends with status 4, by which `growroot` learns whether anything else is wrong. Upstream's tests get one more, `f_super_torn_short`.
* `leaf-behind-size.patch` makes `e2fsck` take a file whose extent tree has whole leaves behind the file's size, all of whose blocks there are marked unwritten, as `fallocate` with `FALLOC_FL_KEEP_SIZE` leaves them, on Linux and on Rach2. Without it a full check with `-p` stops at such a file with status 4, and one with `-y` clears leaves of it, with blocks below the size. A block behind the size that is marked written is a fault as before.
* `missing-attributes.patch` makes `ea_set`, `ea_get`, `ea_rm` and `ea_list` of `debugfs` say that a volume has neither `ext_attr` nor `inline_data`, without which it can hold no attribute. Without the patch each does nothing there and prints nothing. The status stays 0, as after any other command of `debugfs` that fails.
* `read-only-check.patch` makes `e2fsck -n` end with status 4 and the warning that errors are left when the resize inode is not valid, as a `resize2fs` that was stopped can leave it, or when a group's descriptor has a wrong checksum or a mark that it may not have. Without the patch it names the fault and ends with status 0, and so does a check that a person answers with no. It also lets the check end on a volume whose descriptors name no block for a group's bitmaps, with status 12, where it started over without end, since nothing it does there with `-n` reaches the disk. Upstream's tests get one more, `f_resize_inode_no`.

### mke2fs defaults

[`mke2fs.conf`](mke2fs.conf) is copied into the tree as `misc/mke2fs.conf.custom.in`, which upstream's make compiles into `mke2fs` as its defaults in place of its own. It is upstream's file with the features and block sizes the kernel's driver writes: `ext_attr` is in no type, `dir_index` is in the features of ext3 and ext4 and not in `base_features`, since a volume of ext2 has its index dropped at a directory's first change, and the `small` and `floppy` types keep the 4096-byte block where upstream gives them 1024 bytes. A volume the tree makes for an image or an installation takes nothing from these defaults: [extprofile.sh](../../tools/image/extprofile.sh) names each type's features one by one. No image stages `/etc/mke2fs.conf`, which `mke2fs` would read in place of these defaults.

### e2fsck's configuration

[`e2fsck.conf`](e2fsck.conf) is the `/etc/e2fsck.conf` of the recovery image and the GNU root, the two systems that run `e2fsck -p` at boot. Its `[problems]` section lets `-p` mend three states that upstream leaves to a person, each of which a power cut leaves on the kernel's ext2, which keeps no journal:

* An unconnected directory and an unattached inode, which `-p` reconnects to `/lost+found`, with the `..` such a directory then needs. The driver writes a new inode before the entry that names it, so a cut between the two leaves them, and without the file a machine stays in recovery after a cut that came seconds after `nix-env` made a directory.
* A directory with two names, of which `-p` clears the entry it meets second as it reads the directories' blocks, and sets `..` to the directory of the name that stays. The driver writes a directory's new name before it removes the old one, so a cut in the middle of a rename leaves both; the kernel's check at the mount mends this itself, and the file matters for a volume that comes to recovery for another fault. Either name is a state the rename may leave.
* An attribute block whose count is above the inodes that name it, which `-p` sets to their number. The driver writes a freed inode before the lowered count of the block it shared.

Every other problem keeps upstream's flags, so `-p` still exits with status 4 on a pointer block that holds a file's bytes or a directory block that is not one, and a person runs `e2fsck -f -y`. The programs themselves are unchanged.

Its `[options]` section sets `no_optimize_extents`. `e2fsck` asks whether to optimize a tree of extents as soon as one of its levels has room for a block more than it needs, and writes into a file reserved whole, as the installed root's image is, leave such trees on Linux as here. Nothing is wrong with them, so a person's `e2fsck -f` passes over them without a question; a damaged tree is mended with the option as without it.

The installed NixOS system has nixpkgs' `e2fsck` with the patches above, which looks for the file in its own store path and finds none. Its kernel takes no write to a disk node, so there `e2fsck -fn` checks a disk, which asks nothing.

### Configuration

The configure run uses the private uuid and blkid libraries, the resizer and pthreads, and turns off message catalogs, thread-local storage, `uuidd`, `fuse2fs`, the initrd helper, `e2image`, `e4defrag`, multiple-mount protection, backtraces, tdb and rpath. Pthreads are given as `PTHREAD_CFLAGS=-D_REENTRANT`, since musl has them in libc: left to probe, configure found them only with a cross compiler that takes `-pthread`, as Ubuntu's does and an `x86_64-elf` one does not, and the same commit built a different program on each. The build fails if `lib/config.h` lacks `HAVE_PTHREAD`. With them the library guards its cache with mutexes and reads a large volume's bitmaps on several threads, as a Linux distribution's build does. Each program is linked with `RDYNAMIC` empty: that flag exports every symbol for the backtrace, which is off, and the freestanding linker does not take it.

## Building

`make e2fsprogs` builds for the architecture `ARCH` selects, i686 by default; `make e2fsprogs ARCH=x86_64` builds for x86-64. The root `make` builds it too, through the same stamp. The script takes the architecture from `RACH2_ARCH` through `mk/arch.sh`, which gives the cross prefix, `i686-elf-` or `x86_64-elf-`, the configure host `i686-linux-musl` or `x86_64-linux-musl`, and the directories. An i686 build extracts into this directory and stages under `build/vendor/e2fsprogs/`; an x86-64 build extracts under `build/x86_64/vendor-work/e2fsprogs/` and stages under `build/x86_64/vendor/e2fsprogs/`. Each has its own stamp.

`build_e2fsprogs.sh`:

1. Checks the tarball's SHA-256, deletes the extracted tree and extracts it again.
2. Applies the patches `patches/series` lists. It fails on a named patch that is absent and on a `patches/*.patch` the series does not list.
3. Copies in `mke2fs.conf`.
4. Configures with `CC` set to the `muslgcc` wrapper and the cross `ar` and `ranlib`, with the options above. The configure output goes to `configure.log` in the extracted tree, and each later step to its own `build-*.log` there; a failed step prints the last 20 lines of its log.
5. Builds the libraries, then the six programs. Under the root `make -j`, each make shares the root's jobserver and its job limit; run without one, it takes `-j` from `JOBS`, 4 by default.
6. Strips the six and stages them.

Each staged program is a stripped static `ET_EXEC`, ELF32 i386 or ELF64 x86-64. The stamp depends on the script, the tarball, `mke2fs.conf`, `muslgcc`, `mk/arch.sh`, `patches/series` and every patch, and the musl stamp. `make check-e2fsck` requires each program to be nonempty, runs `elfcheck` on it for the architecture, and refuses one larger than its limit in the root `Makefile` (`E2FSCK_LIMIT`, `RESIZE2FS_LIMIT`, `MKE2FS_LIMIT`, `TUNE2FS_LIMIT` `DUMPE2FS_LIMIT` and `DEBUGFS_LIMIT`, one set for both architectures), so that a configure that turns a library or a feature back on fails here and not in an image.

## Updating

1. Put the new release tarball in this directory and delete the old one.
2. Change `VERSION` and `TARBALL_SHA256` in `build_e2fsprogs.sh`, and `E2FSPROGS_TARBALL` in the root `Makefile`.
3. Rebase each patch and delete one upstream has made unnecessary.
4. Compare upstream's `misc/mke2fs.conf.in` with `mke2fs.conf`, and the configure options with the new `configure --help`.
5. Rebuild; if a program passes its size limit, find the cause before raising the limit.
6. Run the checks under Tests.

## Tests

`make check-e2fsck` runs with every image build that stages the programs. The suites, described in [suites.md](../../tests/system/suites.md):

* `tests/run ext2` boots the recovery system against a damaged ext2 partition and requires `e2fsck` to repair it and the next ordinary boot to mount it clean. It also has `mke2fs` make a volume in a file, which a loop device mounts writable, the host's `e2fsck` passes and the host's `dumpe2fs` reads for its features, block size and label.
* `tests/run grow` grows an ext2 root with `growroot` and `resize2fs` on the recovery system.
* `tests/run gnu`, on the GNU system, has `mke2fs` make a volume in a file, `tune2fs` label it, `resize2fs` grow it and `dumpe2fs` read it, and `fsck` check it.
