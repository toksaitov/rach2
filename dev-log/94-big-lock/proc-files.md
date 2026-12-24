# /proc, /sys and the cgroups' files without the big lock

The rest of 94-3.2 of [the plan](plan.md), with what 94-6.2 has of `/proc` (#6931). Written on 24 December 2026 and read beside Linux 6.18.67. The code is on `later/proc-files`, aff4213b9, over `later/memory-files` 8e7b0905f, and has the seventeenth system and the mounts of #6930 merged in. A second reader, loop s, has read it up to c4c1ebdbe, with two repairs. A kernel with its first pieces has run on the LENOVO on trial, and nothing is installed.

* **A look-up, a `stat`, an open, a read, a listing and a `readlink` in `/proc`, `/sys` and a cgroup run without the big lock**, but for the files [below](#what-still-takes-it). Of 1,437 files and directories in a guest, all took it before; 238 do now.
* **A start of IDEA reads none of those 238.** Of the 54 kinds of access the trace of one shows, all took the lock before. Five do now, and IDEA makes none of the five.
* **Sixteen races were forced**, on x86-64, i686 and the lock checker's kernel. Each goes wrong without its protection and none does with it.
* `setitimer`, `getitimer`, `alarm`, `sched_getaffinity`, and `openat2` without a `RESOLVE_` flag run without it too.
* **On the LENOVO** the lock was held about half as long in one later start of Steam and of Firefox, and a third less in one of VS Code ([below](#on-the-lenovo)). A start of IDEA with it has not been read yet.

## The list

What the manager read on the LENOVO, ms the lock was held in one later start:

| | All | `openat` | `read` | `getdents64` | `readlink` | Waited |
|---|---:|---:|---:|---:|---:|---:|
| Steam, the fifteenth system | 386 | 102 | 41 | 19 | 40 | 96 |
| VS Code, the sixteenth | 343 | 113 | 56 | 3 | 7 | 17 |
| Firefox | 128 | 64 | 31 | 5 | 1 | 22 |
| IDEA | 96 | 16 | 22 | 2 | 2 | 4 |
| Chromium | 78 | 19 | 26 | 2 | 2 | 6 |
| Blender | 38 | 7 | 13 | 1 | 0.3 | 4 |

Steam's 102 ms were 8,543 holds in 85,010 calls. Its `setitimer` held the lock 12 ms in 5,858.

Which files these are the counters do not say. So IDEA 2026.3.1 was traced on Linux for the first 45 s of a start. The time is that of one open with its reads to the end, or of one call, on the kernel before this work, in a quiet guest with [files.c](proc-files/files.c):

| File | Calls in the trace | us under the lock, each |
|---|---|---:|
| `/proc/PID/stat` | 831 opens, 1,638 reads | 3.2 |
| `/proc/PID/cmdline` | 220 opens, 435 reads | 2.0 |
| `/proc/PID/exe` | 231 `readlink` | 1.6 |
| `/proc/PID` | 220 `stat` | not measured |
| `cpu.max` of the group and those above it | 60 opens | 1.7 |
| `/proc/self/maps` | 29 opens, 123 reads | 3.4, and more with more regions |
| `/sys/devices/system/cpu/possible` | 29 opens | 0.7 |
| links below `/sys/dev/char` and `/sys/devices` | 336 `readlink` | not measured |
| `/proc/self/fd` | 18 listings | 2.5 |
| `/proc/mounts`, `mountinfo` | 22 opens | 3.1 to 3.4 |
| `/proc/filesystems` | 17 opens | 1.4 |
| `random/boot_id` | 11 opens | 2.0 |
| `/proc/stat` | 6 opens, 21 reads | 55 |
| `/proc/cpuinfo` | 1 open | 124 |

The longest holds were of files no start reads often: a PCI function's `config`, 1.65 ms, the clock's `time`, `date` and `since_epoch`, 0.21 ms, `/proc/cpuinfo`, and the listings of `/proc/sys/vm` and `/proc/irq`, 47 and 41 us. While one of them ran, every other processor's call that needed the lock waited.

## On the LENOVO

The manager's reading of `bkl/calls` in one later start of each program, before this work and on a kernel with the pieces before 5788b51ed, in ms held. Both kernels differ in more than this work, so not all of the gain is its own.

| | All | `openat` | `read` | `getdents64` | Waited |
|---|---:|---:|---:|---:|---:|
| Steam | 386 to 178 | 102 to 39 | 41 to 18 | 19 to 14 | 96 to 24 |
| VS Code | 343 to 216 | 113 to 55 | 56 to 26 | 3 to under 2 | 17 to 3 |
| Firefox | 128 to 60 | 64 to 11 | 31 to 16 | 5 to 4 | 22 to 6 |

That kernel still took the lock in 1,983 of 18,040 calls of `openat` in VS Code and in 3,925 of 85,120 in Steam, 10 to 28 us each. The counters do not say of which files. In a trace of VS Code's first 45 s on Linux, of 11,820 opens, three kinds take the lock in a guest at aff4213b9 with an ext2 root, where fifty of each kind were made. They are some 1,080 opens, so they explain about half of the 1,983, and what the rest are is not known. None of the three is a file of `/proc` or `/sys`, or one made on ext2:

| Opens | In the trace | Under the big lock |
|---|---:|---|
| A new file in `/dev/shm` | 1,014 | each |
| The directory `/dev/dri` | 58 | each |
| A node in `/dev/dri` | 8 | each, for a name that the guest did not have |
| A new file on ext2, or an old one cut by `O_TRUNC` | 282 | none |
| A file of ext2, a directory or a missing name, for the first time or again | some 8,400 | none |

A new file of a tmpfs mounted at `/t` takes none. In `/dev/shm` it does since the walk to the name's directory (`name_walk_try`, `syscall_fs.c`) does not say that it may pass through the table of `/dev` (`VFS_WALK_TABLES`), and so gives up there. `unlink` of a name in `/dev/shm` takes the lock for the same reason. With the flag, and the big lock kept for a name whose directory is itself one of `/dev`, `/proc` or `/sys`, both take none in the same guest. That repair is not in `later/proc-files`: it goes to #6934, whose calls it is about, with its races still to be forced.

It also had 297 long calls of `read` in VS Code, 87 us each. What they read is not known. No file of `/proc`, `/sys` or a cgroup that the trace reads takes the lock at aff4213b9.

## What each read rests on

| What | Linux | Ours |
|---|---|---|
| the text of an open file | the `seq_file`'s mutex | the record's mutex, `proc_file` |
| a process, found by its number | RCU, then a count | the same |
| what of a process its owner alone may see | `exec_update_lock` | the same (`proc_exec_read_lock`, by loop m) |
| its terminal, its group's numbers, its memory policy | `siglock`, RCU, `task_lock` | RCU, `pid_nums`, the record's lock |
| `maps`, `smaps`, `numa_maps` | `mmap_lock` or RCU | the regions' lock |
| `mounts`, `mountinfo` | `namespace_sem` | the lock of the tree of mounts |
| the host's name | `uts_sem` | `uts`, a spinlock |
| the entries drivers add to `/sys` | `kernfs_rwsem`, and an `active` count a removal waits for | `sysfs`, a spinlock, and a count a removal waits for |
| the PCI functions | the bus's `klist` and a reference | `pci_list`, a spinlock, and a copy |
| the input devices' records | `input_mutex` | `sync_lock`, a mutex |
| a cgroup by its name | RCU, a count, `kernfs_rename_lock` | RCU, a count, a count of renames |
| the threads of a cgroup | `css_set_lock` | the process list's lock |
| the sockets, routes and addresses of `/proc/net` | the tables' locks and RCU | the network's lock, for one copy at a time |
| interval timers | `siglock` | the timers' own locks |

**A removal waits for a read of `/sys`.** A driver frees its record after `sysfs_remove`, so that call returns only once every read under way has. A connector's file waits for the commit lock, and an unplug holds that lock while it removes the file, as the i915's hand-over does: each waited for the other for ever. The file gives its wait up once the device is unplugged and answers `ENODEV`.

**`cgroup.procs` needs no lock of the groups.** A thread moves under the process list's lock, and gives its group back only after it has left the list. So whoever walks the list finds the group of each thread there.

## The races, forced

[hold.py](proc-files/hold.py) puts a wait into the window of each read and a word that takes the protection out. [races.c](proc-files/races.c) and [net.c](proc-files/net.c) hold a reader there, make the change beside it, and look at the answer. All ran at aff4213b9, and the three kernels gave the same verdicts.

| What is read | What changes beside it | Without the protection |
|---|---|---|
| a device's file in `/sys` | the removal of its entry and record | reads a freed record |
| a connector's file | an unplug with the commit lock held | both wait for ever |
| `/proc/PID/stat` | the end of its terminal | reads a freed terminal |
| `/proc/PID/status` | the end of the process | reads a freed process |
| `/proc/PID/fdinfo/N` | the end of the process | `EACCES`, for a process that is gone |
| one open file | a second read of it | reads a freed text |
| the host's name | `sethostname` | half of each name |
| a PCI function's `device` | its slot leaves the list | reads a slot that is gone |
| a cgroup by its name | `rmdir` | reads a freed group |
| a cgroup by its name | `rename` | finds a name it never had |
| `numa_maps` | `set_mempolicy` | reads a freed policy |
| `/proc/bus/input/devices` | the keyboard's port goes | reads a record that is gone |
| `/proc/PID/maps` | `munmap` | reads a freed region |
| `mountinfo` | `umount` | reads a freed mount |
| `setitimer` | `setitimer` in another thread | one setting is lost |
| `/proc/net/if_inet6` | the end of an interface | reads an interface that is gone |

A guest has no i915, so a virtio and a Bochs card stand in for the hand-over, unplugged in the order of `handoff_release`.

## Faults found

* **Every open of a file a driver added to `/sys` named itself with `/uevent` behind its path** in `/proc/self/fd`, and a long path was cut at 64 bytes. The path is whole now.
* **`uname` gave the end of an old, longer host name** after a shorter one. The field is cleared when it is set.
* **An open of `fdinfo` beside the end of its process** could answer `EACCES`. An earlier run of the load met it once in a million files. The question whether the process is there now comes after the judgement, and the answer is `ENOENT`.
* **A listing of `/sys` could end early**, and the lock checker reported `sync_lock` at the boot. Loop s found and repaired both, c6dbec317 and 0abd592b4.

## The checks

At aff4213b9 where nothing else is said, each once, in guests under KVM.

* **Holds.** `files.c`, twenty turns of an open, a read to the end, a `stat` and a listing of each file: on x86-64, 1,437 of 1,437 files took the lock before and 238 of 1,437 now; on i686 1,402 of 1,402 and 238.
* **IDEA's files.** [start.c](proc-files/start.c), the 54 kinds on an ext2 root with the cgroups at `/sys/fs/cgroup`, as the installed system has them: 54 took the lock before and 5 do now, on x86-64 and i686. In one earlier run of five, two of twenty opens of `smaps` took it too. Why is not known.
* **Names that cross mounts.** `start.c` also asks for `..` out of a cgroup and out of `/sys/fs/cgroup`, a bind of `/proc`, and a process whose root is a directory with a `/proc` of its own. All lead where they should.
* **Texts.** [texts.c](proc-files/texts.c), 1,466 lines on x86-64 and 1,431 on i686: what each file's `stat`, `fstat`, link, names and first bytes say. Digits and random ids aside, they are the same before and after but for the link names above and, on i686, the size of the memory, which follows the kernel's own.
* **Load.** [load.c](proc-files/load.c), 24 s on each of the three kernels: 2.4 million files read by three processes, beside some 67,000 processes, groups, mounts, device entries, PCI slots and keyboard ports made and ended. No panic, no report of the lock checker, and the heap did not grow with them. `net.c` read `/proc/net` for 8 s on each beside 2,437 pairs of interfaces and 5.1 million sockets in all: no wrong line.

Not checked:

* No suite has run. The host tests `procfs`, `open`, `synthfs`, `ns_limits` and `printk` did not compile with these commits, for want of stand-ins, and loop s has taken them.
* What came after the first pieces, 5788b51ed and aff4213b9, has not run on the LENOVO, and no real i915 was handed over.
* The time a start takes was not compared, only the lock in it.

## What still takes it

* **The disks**: `diskstats`, `partitions`, `swaps`, `/proc/disk`, and their names and files in `/sys`. Their table has no other lock. It belongs to the block layer's step.
* **The interfaces**: `/sys/class/net/IF` and `/proc/sys/net/*/conf/IF`. A look-up there gives a record that nothing holds, where Linux has `dev_hold`. `/proc/net/dev` asks the cards' drivers; `arp`, `stat/arp_cache` and `wireless` read tables of the same step, 94-7. Done since on `later/net-devices` ([net-devices.md](net-devices.md)).
* `locks`, `vmstat`, `devices`, `loop`, `usb`, `audio`, `asound`, `sysvipc`, a process's `fdinfo`, the files of a vector in `/proc/irq`, a PCI function's `resourceN` and the listing of its directory, a cgroup's three pressure files, the clock's `wakealarm`, the attributes of a PS/2 port, and any driver's attribute that is not marked `SYSFS_SHOW_FREE`.
* **A link of `/proc` followed to its object**: a process's `exe`, `cwd` and `root`, and a descriptor's. The walk would have to step to a held object in mid-path without the lock. A `readlink` of one is free. IDEA follows none.
* **Every write, and every open to write.**
* **`mounts`, `mountinfo`, `maps` and `numa_maps` while a KRFFS is mounted**, whose nodes move under the lock. An installed system mounts none.
* In `/dev`, a device that a driver registered, `/dev/dri` among them, goes with #6934.

## Running the programs

`TREE` is a built tree, for its musl and its KRFFS tools, and `W` the directory for kernels and outputs.

```
build.sh TREE new
build.sh TREE hold hold.py
guest.sh start new
guest.sh files new
guest.sh texts new
guest.sh races hold
guest.sh load hold
guest.sh net hold
```

`build.sh` makes the x86-64, the i686 and the lock checker's kernel of a tree, and with `hold.py` puts the windows in for the build. `guest.sh` runs a program as the init of a guest on each. A guest ends in under a minute.
