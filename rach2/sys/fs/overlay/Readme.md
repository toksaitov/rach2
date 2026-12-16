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

## Limits

Lower directories use Linux's `redirect_dir=off` behavior for renames. A rename that must leave a whiteout takes the backing file system's RENAME_WHITEOUT operation, which tmpfs supplies. Replacing a whiteout with a directory requires the backing file system's RENAME_EXCHANGE. Ext2 supplies neither operation. Removing an upper directory that covers a lower directory is presently refused. Existing lower hard links can split when one name is copied up, as with Linux's `index=off`.

## Tests

The standalone check in `tests/system/containers/overlay/check.c` boots as process 1 from `overlay-test.krffs`. It exercises merged lookup, iteration and opacity, copy-up, attributes, a shared mapping, hard links, whiteouts and an unmount followed by a new mount. With a disposable ext2 disk attached it mounts that disk as the backing store. Otherwise it uses tmpfs.
