# A path walk through a tmpfs

Task 6881, December 23. A program in a container whose root is a tmpfs, as `bwrap` makes Steam's, took the big kernel lock for every absolute path, those of files on ext2 bound below that root too. The walk that runs without the lock stood only on ext2, so it stopped at the first step and the path was walked again under the lock. It passes through a tmpfs now. `later/tmpfs-walk`, cut from `later/renamed-directory` at 95ec8b117, has the change, and `later/steam-start` joins it with the other changes for Steam's start.

## What a call costs

[measure.c](tmpfs-walk/measure.c) times the calls of one thread as the guest's init, on a file of ext2 by its plain path and through a root laid out by the steps of `bwrap`: a tmpfs, the ext2 directory bound at `/usr` and `/run/host/usr`, and `/lib` a link in the tmpfs. The guest had four processors under KVM on WSL. Each figure is the middle of eleven turns of 50,000 calls, in microseconds a call, from the second of two pairs of boots; [rows.tsv](tmpfs-walk/rows.tsv) has both. The host's load was about 50 on 32 threads, so compare within a pair.

| Path | Call | 95ec8b117 | e55f5361c |
|---|---|---:|---:|
| the plain path, an ext2 root | `stat` | 0.81 | 0.80 |
| `/usr/lib/x86/file` | `stat` | 1.14 | 0.76 |
| | `access` | 1.13 | 0.68 |
| | `readlink` | 1.25 | 0.70 |
| | `openat` and `close` | 2.32 | 1.53 |
| a name missing there | `stat` | 0.99 | 0.58 |
| | `openat` | 1.44 | 0.58 |
| `/lib/x86/file`, through the link | `stat` | 1.33 | 0.92 |
| | `openat` and `close` | 2.43 | 1.79 |
| a link of 92 bytes to a file | `stat` | 2.29 | 1.64 |
| | `openat` and `close` | 3.42 | 2.50 |
| the same link, an ext2 root | `stat` | 2.86 | 1.65 |
| | `openat` and `close` | 4.05 | 2.27 |
| `/lib`, the link in the tmpfs | `readlink` | 0.61 | 0.38 |
| `/etc`, a directory of the tmpfs | `stat` | 0.72 | 0.94 |

* The figures have no wait for the lock in them, since one thread ran. On a machine whose other threads hold the lock the gain is the wait too.
* The last row is the price. A call that uses a file of a tmpfs needs the mount's namespace lock, which the walk without the big lock does not take, so such a path is walked twice, as every path of the container was before.
* The rows of long links are a second cause. Ext2 keeps a target of up to 59 bytes in the inode, and only such a link was followed without the big lock. Of the 31,912 links in the tree of Steam's root in the Nix store, 31,903 are longer.

## The joined kernel, and a watch on the volume

A desktop has inotify watches on its volume, and with any watch there 95ec8b117 took the big lock for every `openat`, `read` and `close` of a file on it. A guest with no watch does not show that. `later/steam-start` at 5cc322b7f holds the walk, a directory's kept path, the inotify test that takes no lock, the cached walk of O_PATH and the repair of a late `close`. The same program, with a watch on one directory of each file system when `measure.watch` is on the kernel's command line, compares it with 95ec8b117. The four guests of a round ran at the same moment, each on two threads of the host, which changed hands from round to round. Each figure is the middle of four rounds; [joined.tsv](tmpfs-walk/joined.tsv) has them all.

| Path | Call | No watch: 95ec8b117 | 5cc322b7f | Watches: 95ec8b117 | 5cc322b7f |
|---|---|---:|---:|---:|---:|
| the plain path, an ext2 root | `openat` and `close` | 0.99 | 1.00 | 2.27 | 1.13 |
| `/usr/lib/x86/file` | `stat` | 0.89 | 0.76 | 0.81 | 0.67 |
|  | `access` | 0.84 | 0.56 | 0.76 | 0.53 |
|  | `openat` and `close` | 1.87 | 1.25 | 2.62 | 1.46 |
| `/lib/x86/file`, through the link | `openat` and `close` | 1.67 | 1.42 | 2.64 | 1.48 |
| `/run/host/usr/lib/x86/file` | `stat` | 0.81 | 0.63 | 0.77 | 0.68 |
|  | `openat` and `close` | 1.52 | 1.14 | 2.52 | 1.20 |
| a link of 92 bytes to a file | `stat` | 1.40 | 1.03 | 1.39 | 1.08 |
|  | `openat` and `close` | 2.08 | 1.60 | 2.42 | 2.03 |
| `/lib`, the link in the tmpfs | `readlink` | 0.33 | 0.22 | 0.32 | 0.22 |
| `/etc`, a directory of the tmpfs | `stat` | 0.44 | 0.53 | 0.41 | 0.64 |

* The rounds of one row lie up to a factor of two apart, since other work shared the host's threads. A difference below a quarter says nothing here.
* In the desktop guest below, 20,000 turns of `open`, `read` and `close` of a file on the volume took the lock once a call on 95ec8b117. On 5cc322b7f they took it never. One `close` in each turn still took it under a tmpfs root, because the test was the only user of the bind it had made: the close that gives back a mount's last reference takes the lock to see whether the mount is detached (`reap_if_detached`). A container's programs run from its binds and keep them referenced.

## What guards each step

A tmpfs mount has a spinlock, `walk`. A directory's names, a node's count of names and its access ACL change under it, besides the big lock and the mount's namespace lock, which their writers hold as before. The holds on a node change in atomic steps.

| Step of the walk | What guards it |
|---|---|
| The lookup of a name | `walk`: the entry and its node stay while the walk takes its hold (`tmpfs_lookup_held`). A directory of more than 128 names goes to the full walk, since the lock keeps interrupts off. |
| The search check | One hold of `walk` reads the mode, both owners and the ACL (`tmpfs_permission`), and `chmod`, `chown` and a change of the ACL store what they change in one hold. |
| A link's target | It is written before the link has a name and freed with the node, which the walk holds. |
| The crossing of a mount | As on ext2: the chain of the mounts' hash under the table's lock. |
| The drop of a hold | One atomic step when another hold stays; otherwise under `walk`, and only while the node has a name. The last hold on a node with no name is given back under the big lock, which frees the node. |

Beside the walk:

* A **rename, an exchange or a removal** moves the walk sequence. The walk's answer stands only if the sequence has not moved since it began, and the full walk takes the path otherwise. So a walk never answers that a name is missing between the two halves of a rename.
* An **unlink** that takes the last name of a node the walk holds leaves the node to the walk's drop of its hold.
* A **mount** made or moved meanwhile moves the sequence as well.
* An **unmount** waits for the walks on the mount.

## Three faults of an unmount beside a walk

The load below met the first two; reading for them showed the third. All are in 95ec8b117 for a root on ext2, and 9c60e1f72 repairs them.

* **A walk through a mount being unmounted answered EBUSY** for the time the unmount waited for the walks on it. Linux's walk finds the mount or what it covers. The unmount is decided under the big lock, so a walk that holds the lock may enter the mount until then. After a second it may not, so that new walks do not hold the unmount up for ever.
* **A mount detached with a walk on it stayed** until the next mount or unmount, with its device and the directory it covered, since the walk's end reaps nothing. The lazy unmount now waits for such walks, at most a second and once for a mount, and then unmounts it. An operation that lasts longer leaves its mount to the next pass, as before.
* **The walk's end read the mount's record after its count had gone to 0,** when an unmount on another processor may have freed the record. It reads a count of waiters and wakes a queue outside the record now.

## The load

[race.c](tmpfs-walk/race.c), a guest's init, runs four processes that walk paths through such a root while another changes it, in ten rows: two directories exchanged; a link renamed over another; one name that is a link, a directory, a file and none in turn; a directory moved between two parents; a bind and a tmpfs mounted and unmounted, plainly and lazily by turns; the same bind in another mount namespace; the mode and the ACL of a directory; an ACL whose mask is wider than the owning group's entry, given and taken away; and readers that stand in a directory they have removed. Each answer must be one that some order of the calls allows, and after each row the tmpfs must have as many inodes left as before it.

* The ten rows pass on x86-64, on i686 and on the lock checker's kernel of each, which reports nothing, at d943d88a8 and again on the joined kernel, 5cc322b7f.
* The row of the mask fails in its first turn at e55f5361c, whose walk read the mode before a change of the ACL and the ACL after it, and so let the owning group in by the mask. 4620782fd repairs it.
* The row of binds, made to unmount only lazily (`race.row=bind`, `race.times=500`), fails in its first turn on the kernel with the walk but without the repair above, and passes 500 turns with it: on x86-64 with a tmpfs and with ext2 as the root, and on i686 with ext2.
* The load finds the faults it is there for. A kernel whose lookup leaves `walk` out, one whose removal does, one whose walk drops the last hold on a nameless node itself, which frees nothing, one whose change of an ACL leaves `walk` out, and one whose holds change by a plain addition each fail in the row made for it, by inodes that never come back or by a page fault in the kernel. A new node whose first hold is stored after its name is published fails only with delays put into the creator and the walker; the right code with the same delays passes.

## Steam's start

The desktop guest of the installed system, with four processors and no network, started Steam from a warm cache by turns on 95ec8b117 and on the join, 5cc322b7f, both on threads 18 to 21 of the host. Each figure is the middle of five pairs; the first pair and the third are left out.

| A warm start | 95ec8b117 | 5cc322b7f |
|---|---:|---:|
| to the drawn window, s | 11.9 | 11.0 |
| least to most, s | 11.4 to 14.3 | 8.8 to 14.6 |
| kernel time of all processors, s | 8.7 | 7.1 |
| holds of the big lock | 1,324,000 | 480,000 |
| the lock held, s | 4.0 | 2.3 |
| `openat`: holds | 343,000 | 59,000 |
| `readlink`: holds | 99,000 | 39,000 |

Then each kernel started Steam 20 times in a row, both at the same moment, with two busy threads in each guest and the host's load between 45 and 25. The compositor had the repaired wlroots of [issue #6893](https://github.com/toksaitov/rach2/issues/6893).

| 20 starts | 95ec8b117 | 5cc322b7f |
|---|---:|---:|
| windows missing | 0 | 0 |
| to the window, middle, s | 35.3 | 31.5 |
| least to most, s | 11.9 to 68.9 | 9.6 to 73.1 |
| holds of the big lock a start | 1,346,000 | 501,000 |
| the lock held, s | 9.4 | 6.6 |
| waited for, s | 6.3 | 4.4 |

* The counts of holds scatter little. The seconds follow the host's load, so they do not say what the start gains on a real machine.
* The third pair is left out because the window of its start on the join never came. The order of that start's messages was not read. The same loss then came by itself on 58310f9c6, and #6893 traced it to wlroots 0.20.2, on Linux too: it shows an X window only at a picture that comes after the window's pairing with its surface, and loses one whose only picture came before. In the 40 starts above that order came four times, three of them on 95ec8b117, and the repaired library showed all four.

## What is left of openat's holds

On the join `openat` takes the lock 0.74 times a call in a start of Steam, 59,530 holds in 80,030 calls. Two causes were looked for, the count of the holds and their length.

* **The count** is of names relative to a directory's descriptor, which go to the full walk: 48,455 of the 68,660 opens that took the lock in a start on e55f5361c, as `pressure-vessel` goes through its trees. 4b71a870e on `later/relative-names` takes the kept path of the directory for them without the lock. It saves at most 0.5 us an open, 25 ms a start, and was left out for that.
* **The length** is a cost of the guest: 629 of the 887 samples of `openat` under the lock in one start were reads of PCI configuration space, most of them the search for `boot_vga` that [steam-start.md](steam-start.md) describes. On the LENOVO they are 0.02 s of a start at most, by the samples of #6858. 5f6c36607 on `later/boot-vga` makes the search only at an open of `boot_vga`, and stays a branch.

The other samples are spread over the full walk, with no place that stands out.
