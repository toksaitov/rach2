# Overlay file system

An overlay joins directory trees. It reads the first visible entry in its upper directory and its ordered lower directories. A file in a lower layer gets an upper copy when an operation needs to change it. The lower trees keep their contents.

## Use

`mount -t overlay overlay -o lowerdir=/newer:/older,upperdir=/upper,workdir=/work /merged` mounts a writable view. For a read-only view with no upper directory, give `-r` and omit both `upperdir` and `workdir`. The mounting process needs CAP_SYS_ADMIN and CAP_DAC_OVERRIDE in the first user namespace.

Layers must be directories on ext2 or tmpfs. Upper and work must be separate, disjoint trees on the same writable mount, disjoint from every lower tree. Reserve the work tree for the overlay and leave the backing trees alone while the overlay is mounted. The directories and their mounts stay held until the overlay has released them.

## Interfaces

The mount type is `overlay` and statfs reports magic `0x794c7630`. The mount takes up to 32 lower directories, in lookup order, and accepts `index=off`, `redirect_dir=off`, `metacopy=off` and `xino=off`.

A character device of number 0:0 hides the same name in lower layers. A directory with `trusted.overlay.opaque=y` stops merging with lower directories. The `userxattr` option selects `user.overlay.opaque` instead. The control attributes are private in the merged view. Extended attributes of the visible file and access ACLs of the visible directory or file are otherwise exposed through the overlay.

## Design

A name in use has a node (`struct ovl_node`), which holds its parent and the backing inodes that supply it. A table finds the node by its directory and name under a spinlock of the mount's (`nodes.c`), so the layers are asked only for a name that no node has. One count keeps the node: its users' holds, the name cache's and its children's. A walk reads a node with no lock, in an RCU read section or with a hold, since a backing inode once set stays until the node goes, and the first visible layer changes once, to the upper one after the upper inode is set.

The type sets `name_cache` ([the VFS](../vfs.Readme.md#types-and-operations)), as those of its layers do, so a path on an overlay is walked from the name cache. The cache keeps a name that is in none of the layers as well, so a program that looks for a library in ten directories asks the layers once.

A change of names, of attributes or of a file's bytes runs under the overlay's namespace lock. One of names holds `fs->tree` to write while the layers' names stand between two states, and a lookup that asks the layers and a listing hold it to read, so neither sees half a change. The layers' own locks come inside both, but for the write lock of an upper inode, which a write or a truncation takes first (`ovl_lock_write`), as on the layer itself: the inode's other names in the overlay share it, so that two programs which append through two of them never write over one another. A sync takes no lock of the overlay's.

A copy-up runs under a lock of the file's own (`copying`), as under Linux's `ovl_inode_lock`, so that of two programs that open one lower file for writing one copies it and the other waits for that copy, which SIGKILL ends, while a copy of another file goes on beside it. An open takes no other lock for it, so the copy of a long file holds up no change elsewhere in the overlay; a change that needs a copy, such as a `chmod`, a `rename` or a `link` of a lower file, holds the namespace lock through it. The copy gets its name under `fs->tree`, and none when the name was removed meanwhile.

Ext2 stores an inode at its last close, and a node that keeps an inode in memory must not put that off. So ext2 passes over the holds of overlay nodes, as over those of the name cache (`ext2_kept`, [ext2](../ext2.Readme.md#stores-of-an-inode)), and whoever changes an upper inode has a hold of its own meanwhile: a call until it ends (`ovl_copy_up`, `ovl_upper_hold`), a handle open for writing until its release. When the last of those goes, the inode is stored.

An open handle keeps the file it opened, by a description of the backing inode that no table has (`overlay_behind`), as Linux's `ovl_file` has a second struct file. The file page cache reads and keeps a file of an ext2 layer under that description, so a page of a lower file is in memory once, whichever overlays show it and whether it is read, run or mapped. A mapping takes the pages of the file behind too, and the overlay's mount and descriptor alone say what the mapping may do. An upper file on ext2 has a mapping record of its own, found by the overlay's mount and the upper inode's number, since the overlay's writes, truncations and syncs look for the mapped pages there; its hard links share it. A read handle opened before a copy-up keeps reading its lower file, and a mapping made before it keeps the lower file's pages. An `fsync` is the layer's own, and tells a write-back error of the layer's file system once to each open, whose place in that record the description behind keeps from the open on.

A listing gives each visible name once, from the first layer that has it, `.` and `..` first (`listing.c`). It goes through the layers from the upper one down and keeps the names it has met in those above the last (`struct ovl_met`), the hidden ones among them, so a name is looked for in memory and not in each layer above. A copy-up or a removal since the listing began therefore neither repeats a name nor leaves one out. A directory that one layer alone has keeps no names.

Copy-up first gives each missing parent an upper directory. A regular file's copy is written in the work directory, with its owner, mode, timestamps and extended attributes applied before the inode is synced and renamed into the upper directory; a write-back error of the upper file system since the copy began fails it, and an older one does not. The merged name reaches either the lower file or the completed copy. A failed copy removes its work entry when the backing file system accepts the cleanup. An interrupted copy can leave an entry in the work directory, outside the overlay.

A name made over a whiteout is staged in the work directory too and renamed over the whiteout. Before the rename the staged inode takes what the upper parent would have given a name made in it: the caller's group, or that of a setgid parent, with the bit for a directory, and the ACLs and mode the parent's default ACL gives, or without one the mode less the umask, as Linux's `ovl_create_over_whiteout` sets them. Every entry staged in the work directory loses the ACLs the work directory's default ACL gave it, which Linux keeps off by clearing its work directory's ACLs at the mount, so that neither a copy nor a name made over a whiteout keeps a grant of the work directory's.

Tmpfs, and the ext2 driver on a volume with a journal, supply atomic whiteout renames and exchanges; a mount says whether it does (`vfs_renames_flags`). On ext2 without a journal the overlay records a pending whiteout in a private parent directory attribute before removing the upper name. A missing name with that record hides its lower namesakes, in lookup and directory reads, even after remount and in a tree used as a lower layer. Once the upper change ends, the overlay gives the absent name a device whiteout and removes the attribute. If the store cannot take the device entry, the attribute remains effective and the next operation that needs the slot retries the conversion. The record is read on a volume with a journal too, whose files may be copies of an ext2 volume's. A merged directory that holds only whiteouts is made opaque before those entries are removed.

## Limits

* Lower directories use `redirect_dir=off` behavior for renames. A directory with a lower namesake returns `EXDEV` as a rename source.
* Existing lower hard links can split when one name is copied up, as with Linux's `index=off`.
* Ext2 without a journal needs space in the parent's attribute block for one pending name during a whiteout change.
* A change made in a layer behind a mounted overlay is not seen while a node or the name cache has the name. Linux leaves the result of such a change undefined.
* The changes of one overlay run one at a time, where Linux's run at once in two directories: a write waits while a `chmod` of a lower file copies it.
* A read through a handle opened before a copy-up gives the lower file, where Linux's gives the upper one from then on.
* Every listing of a merged directory reads the names of its layers again, where Linux keeps the merged names with the directory while it does not change.
* A removal whose upper tree is on ext2 without a journal waits for the flushes that put the record of its whiteout, the removal and the whiteout on the device in that order.

## Tests

`tests/run overlay` boots [`tests/system/containers/overlay/check.c`](../../../../tests/system/containers/overlay/check.c) as process 1 of a machine of its own, the three cases of [`machine.overlay.json`](../../../../tests/cases/machine.overlay.json): `tmpfs`, whose layers are on tmpfs, and `ext2` and `ext3`, whose layers are on a disk without a journal and with one. All exercise merged lookup, iteration and opacity, copy-up, attributes, a shared mapping, hard links and whiteouts. They remove each name of a merged directory as a listing with room for a few names gives it, and the directory after it. They map a lower file, whose mappings keep its pages through a copy-up while one made after shows the copy, and run a program of a lower layer. They fill the upper file system during a copy and verify that the lower file remains visible and the copy can be retried. They rename a lower file, make and move directories over whiteouts, remove a directory of whiteouts, and check the names again after a remount. The two on a disk also mount a tree with a pending whiteout and check lookup, listing and replacement.

On x86-64, the case `host.nix-containers.overlay` of `tests/run nix-containers` boots the [Docker fixture disk](../../../../tests/system/containers/docker/Readme.md). Containerd extracts the same image on both snapshotters and reports each writable snapshot's disk usage. The check kills a writer while its upper copy is partial, restarts containerd, compares the complete file's digest and retries the write. A new container checks that the image still has its original files.
