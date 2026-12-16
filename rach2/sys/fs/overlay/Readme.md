# Overlay file system

An overlay joins directory trees. It reads the first visible entry in its upper directory and its ordered lower directories. A file in a lower layer gets an upper copy when an operation needs to change it. The lower trees keep their contents.

## Use

`mount -t overlay overlay -o lowerdir=/newer:/older,upperdir=/upper,workdir=/work /merged` mounts a writable view. For a read-only view with no upper directory, give `-r` and omit both `upperdir` and `workdir`. The mounting process needs CAP_SYS_ADMIN and CAP_DAC_OVERRIDE in the first user namespace.

Layers must be directories on ext2 or tmpfs. Upper and work must be separate, disjoint trees on the same writable mount, disjoint from every lower tree. Reserve the work tree for the overlay and leave the backing trees alone while the overlay is mounted. The directories and their mounts stay held until the overlay has released them.

## Interfaces

The mount type is `overlay` and statfs reports magic `0x794c7630`. The mount takes up to 32 lower directories, in lookup order, and accepts `index=off`, `redirect_dir=off`, `metacopy=off` and `xino=off`.

A character device of number 0:0 hides the same name in lower layers. A directory with `trusted.overlay.opaque=y` stops merging with lower directories. The `userxattr` option selects `user.overlay.opaque` instead. The control attributes are private in the merged view. Extended attributes of the visible file and access ACLs of the visible directory or file are otherwise exposed through the overlay.

## Design

Each live node holds the backing inodes that supply it and its parent. Directory reads give each visible name once, in order of layer precedence, including dot and dot-dot. An open handle keeps the file it opened. An upper regular file uses the kernel's shared file mapping pages, keyed by the upper inode number in the overlay mount. Its hard links share those pages. A read handle opened before a copy-up keeps reading its lower file.

Copy-up first gives each missing parent an upper directory. A regular file's copy is written in the work directory, with its owner, mode, timestamps and extended attributes applied before the inode is synced and renamed into the upper directory. The merged name reaches either the lower file or the completed copy. A failed copy removes its work entry when the backing file system accepts the cleanup. An interrupted copy can leave an entry in the work directory, outside the overlay.

A name made over a whiteout is staged in the work directory too and renamed over the whiteout. Before the rename the staged inode takes what the upper parent would have given a name made in it: the caller's group, or that of a setgid parent, with the bit for a directory, and the ACLs and mode the parent's default ACL gives, or without one the mode less the umask, as Linux's `ovl_create_over_whiteout` sets them. Every entry staged in the work directory loses the ACLs the work directory's default ACL gave it, which Linux keeps off by clearing its work directory's ACLs at the mount, so that neither a copy nor a name made over a whiteout keeps a grant of the work directory's.

Tmpfs supplies atomic whiteout renames and exchanges. On ext2 the overlay records a pending whiteout in a private parent directory attribute before removing the upper name. A missing name with that record hides its lower namesakes, in lookup and directory reads, even after remount and in a tree used as a lower layer. Once the upper change ends, the overlay gives the absent name a device whiteout and removes the attribute. If the store cannot take the device entry, the attribute remains effective and the next operation that needs the slot retries the conversion. A merged directory that holds only whiteouts is made opaque before those entries are removed.

## Limits

Lower directories use `redirect_dir=off` behavior for renames. A directory with a lower namesake returns `EXDEV` as a rename source. Existing lower hard links can split when one name is copied up, as with Linux's `index=off`. Ext2 needs space in the parent's attribute block for one pending name during a whiteout change.

## Tests

`tests/run overlay` boots [`tests/system/containers/overlay/check.c`](../../../../tests/system/containers/overlay/check.c) as process 1 of a machine of its own, the two cases of [`machine.overlay.json`](../../../../tests/cases/machine.overlay.json): `tmpfs`, whose layers are on tmpfs, and `ext2`, whose layers are on a disk. Both exercise merged lookup, iteration and opacity, copy-up, attributes, a shared mapping, hard links and whiteouts. They fill the upper file system during a copy and verify that the lower file remains visible and the copy can be retried. They rename a lower file, make and move directories over whiteouts, remove a directory of whiteouts, and check the names again after a remount. The ext2 case also mounts a tree with a pending whiteout and checks lookup, listing and replacement.

On x86-64, the case `host.nix-containers.overlay` of `tests/run nix-containers` boots the [Docker fixture disk](../../../../tests/system/containers/docker/Readme.md). Containerd extracts the same image on both snapshotters and reports each writable snapshot's disk usage. The check kills a writer while its upper copy is partial, restarts containerd, compares the complete file's digest and retries the write. A new container checks that the image still has its original files.
