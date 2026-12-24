# How names are looked up: the faults of design and their cure

The walk of a path, the cache of names and what stands behind them at f35a12855, read on 23 December 2026 beside Linux 6.18.67: a chapter for each fault of design with what Linux has in its place, what it costs, what suffers from it and the cure, and then the steps. [plan.md](plan.md) is the plan for the big lock, whose task 94-1 this is; [writes.md](writes.md) has the other half of ext2's names, how they are changed and written. A file and line of ours is of f35a12855.

* **Steps 1 and 2 of six are done,** on `later/names-unlocked` at ddec914f1: a walk writes to nothing until its last name, and four processors look up names in nearly the time of one. "What steps 1 and 2 gave", below, has the figures.
* **Nothing here changes what is written to a disk or when.** Step 4 could, and says how it does not.

## How often a name is not in the cache

* The LENOVO counted 589,060 hits and 10,641 misses in the 32 s after its boot: 2 in 100 miss. One start of Steam removes 10,204 names and makes 11,292 by its calls. **Each name made costs two misses where Linux has one:** one when it is made, one when it is first used or removed, since a name is forgotten when it is made. That is fault 2.
* **One call on a name in four takes the big lock:** 162,000 takes in 640,000 calls of a start. In a guest, takes for each call: 1 for every open under `/proc`, `/sys`, `/dev` and of a file on a tmpfs, 1 for `getcwd` and for `O_TRUNC`, 1 for the first use of any name, 2 for `linkat`, 3 for `unlinkat`, 4 for `mkdirat` and `symlinkat`, and 0 for a name of ext2 that is in the cache. Of the 61,600 takes by `openat` some 33,000 are the opens in `/proc` of the program that watches the start, by task 6901's pair of starts.

## Fault 1: a walk writes to what it only reads

**Ours.** The walk "without the big lock" takes for each part of a path a lock or a count that all processors share: the bucket's spinlock with interrupts off (`dcache.c:509`), the hold on the inode and its return (`vfs.c:2666`, `2594`), the count of the mount (`vfs.c:587`), the lock of the mount table where something is mounted (`vfs.c:3077`), and at each end the lock of the walk sequence (`walkseq.c:111`, `122`). It holds every directory it came through until the end (`vfs.c:3108`).

**Linux.** It writes nothing until the last name. `path_openat` starts under RCU (`fs/namei.c:4164`), `__d_lookup_rcu` reads the chain and compares the name's own sequence (`fs/dcache.c:2283`), `__follow_mount_rcu` reads the mounts against `mount_lock` (`namei.c:1581`). Only the last name gets a count, and only if it still lives (`namei.c:768`, `lib/lockref.c:143`).

**Measured,** microseconds a call, a path 8 deep, the same guest with 4 processors on the testing host; the threads ask for different files of one directory:

| | ours, 1 thread | ours, 4 | Linux 6.18.67, 1 | Linux, 4 |
|---|---:|---:|---:|---:|
| `access` | 0.65 | **2.27** | 1.19 | 1.22 |
| `stat` | 0.69 | **2.35** | 1.33 | 1.36 |
| `open` and `close` | 1.18 | **2.94** | 2.30 | 2.36 |
| `open` and `close` of `/proc/self/stat` | 2.45 | **11.22** | 2.78 | 2.85 |

Linux runs there with its guards against processor faults; without them `access` takes 0.31 and 0.32. **Four of our processors together look up hardly more names than one.** Our own profile of the 4 threads puts 17 to 23% in the bucket's lock and, for `access`, about half in the other locks and counts named above.

**What else suffers:** every load with several processes at once: a build, a game that loads files from several threads, a desktop session that starts. The locks also hold interrupts off. And there are two walks (`resolve_cached` and the full one) that must give the same answer by two sets of rules; Linux has one walk with two modes.

## Fault 2: a name is a copy in a cache, not a thing of its own

**Ours.** An entry can only be right or be thrown away. `create`, `link`, `mkdir`, `symlink`, `unlink` and `rename` forget the name (`vfs.c:5350`, `5428`, `5456`, `5738`). One number for the whole machine then keeps out every answer that was being looked up (`generation`, `dcache.c:100`), and one sequence for the whole machine sends every walk under way to the big lock (`walkseq.c:20`). Only ext2 keeps names at all. The Readme gives the reason (`vfs.Readme.md:97`, commit 9266e54ed): ext2 must find no hold of the cache on an inode it is to free.

**Linux.** The name is the object. A new name gets its inode in place (`d_instantiate`, `fs/ext2/namei.c:44`, `220`), a removed one stays as "not there" when nobody uses it (`d_delete`, `dcache.c:2492`), a rename moves it (`dcache.c:2837`). Each has its own sequence. `rename_lock` moves for renames alone, `mount_lock` for mounts alone.

**Measured:** the first open of a name just made takes 3.2 us in the guest, the second 1.3. Beside a thread that changes names without a pause, 7 to 15 in 100 of our calls on cached ext2 names go to the big lock. In Steam's start changes are far rarer, so well under 1 in 100 is expected there; not counted.

**What else suffers:** whatever makes many small files and uses them: Nix, `git`, a compiler, the unpacking of an archive.

## Fault 3: a miss, and every file that lives in memory, goes through the big lock

**Ours.** An open that the cache does not finish takes the big lock for the whole of it (`syscall_fs.c:7399`), the text of a `/proc` file included, and so does its close (`syscall_fs.c:8136`). `/proc/` and `/dev/` are sent there by their names alone (`syscall_fs.c:7136`).

**Linux.** A miss takes the lock of that one directory, shared (`lookup_slow`, `namei.c:1826`), and two askers of one name wait for one lookup (`d_alloc_parallel`, `dcache.c:2572`). `/proc`'s fixed tree has a read lock (`fs/proc/generic.c:251`). tmpfs keeps all its names in the same cache (`mm/shmem.c:5365`).

**Measured:** the last row of the table above. In a start the calls on names hold the big lock for 1.29 s of the 3.38 s that all calls hold it, and wait 0.47 s for it. Much of that waiting is the watcher's doing.

**What else suffers:** everything that needs the lock meanwhile: sound, the network, page faults. A program that reads `/proc` in a loop, as `top` does, slows all others.

## Fault 4, small: a descriptor takes its table's lock six times

One `open` and `close` take it six times (`fd.c:1455`, `1895`, `1908`, `1935`, `2008`, `2016`). Linux takes it twice (`fs/file.c:577`, `855`) and installs under RCU (`file.c:660`). It shows in programs with many threads. It is not part of the walk; plan.md's task 94-6 has it.

## Which lock or count covers which field

| Field | Linux 6.18 | Ours |
|---|---|---|
| a name's place in the hash | the bucket's bit lock to change, RCU to read | `dcache_lock` and one of 16 locks to change, one of the 16 to read |
| a name's text and parent | `d_lock`, `d_seq` and `rename_lock` to change; `d_seq` to read | never changes, the entry is thrown away; an open file's record: big lock and `names_lock` |
| the inode of a name | `d_lock` and `d_seq` | as its place in the hash |
| the use of a name | `d_lockref`, a count with its lock in one word | none; each entry holds its directory and its inode |
| the names in a directory | the directory's `i_rwsem`: shared to look up, alone to change | ext2: the directory's lock, inside the big lock; `/proc`, `/sys`, `/dev`: the big lock |
| an inode's life | `i_count`; its memory goes after a grace period (`inode.c:399`) | `refs`; the last one under the big lock, its memory at once |
| mode and owner | changed under `i_rwsem`, read without a lock | changed under the inode's lock, read without a lock |
| what is mounted where | `mount_lock` to change, its sequence to read | `mount_table_lock` for both |
| a mount's use | a count for each processor (`namespace.c:260`); an unmount waits a grace period | one shared count, taken for each directory of a path |
| root and working directory | `fs->seq` | the record's spinlock, and the big lock to change |

## The steps

Each can be installed alone. RCU is there already with Linux's rules for readers (`lib/rcu.h`). The seconds are of the watched start, where the calls on names take 4.53 s on ours and 1.45 on Linux.

| Step | What changes | What shows that it worked |
|---|---|---|
| 1 | The memory of names, inodes and mounts is freed after a grace period. Blocks and inodes on the disk are freed when they are today. | nothing gets faster; the next steps rest on it |
| 2 | The walk only reads: chains under RCU, a sequence in each name, one count at the end. The mount is entered at the end, and an unmount waits a grace period before it reads the count. | the four-thread table: 4 threads cost what 1 does. The walk's own part of a start, 1.02 s, comes near Linux's 0.40; a guess |
| 3 | The one sequence is split: mounts, renames, and each name's own. | no call goes to the lock because of a change elsewhere |
| 4 | A name is changed and not forgotten: made, "not there" after a removal, moved by a rename. | one miss for each name made; 0.1 to 0.2 s, a guess |
| 5 | A miss takes the directory's lock, shared, and no big lock: ext2 first, then tmpfs, `/proc`, `/sys`, `/dev`. It needs ext2's inodes of 94-2 and a directory's lock that readers share, of #6897. | 0 takes for a call on a name; its 0.47 s of waiting goes |
| 6 | The second walk is deleted: one walk, with a mode that reads and a mode that holds. | the same answers from half the rules |

Step 6 has a page of its own, [one-walk.md](one-walk.md).

**Step 4 and the disk.** A name that is kept holds its inode. Today the last close of a new file stores an inode that has an unstored change (`ext2.c:286`); with the hold that would wait for the write-back, as on Linux. So the step stores it at the last close as today, and only then keeps the name. If that cannot be done cleanly, the step stops and the question goes to the manager.

## What could break, and the proof

| Danger | Step | Proof, in minutes, in guests |
|---|---|---|
| a walk reads memory that was freed | 1, 2 | freed records filled with a pattern; names raced against renames, mounts, `chroot` and removals (`race.c`) on ext2, tmpfs and a bind |
| a removed or moved name is still found, or one that is there is not | 2, 3, 4 | the same races, each answer judged; the 3,823 answers of `relcases.c` as before |
| an unmount goes on under a walk | 1, 2 | mounts and unmounts beside walks; every inode and mount free at the end |
| a file is searched with rights just taken away | 2 | `chmod` and `chown` beside walks: no answer after the call returned by the old rights |
| a deadlock or a sleep inside a walk | all | the lock checker's kernel without a report |
| i686 reads a 64-bit sequence in halves | 2, 3 | 32-bit sequences in the names; the races on i686 too |
| an inode is written later than today | 4 | the count of writes and flushes of one set-up, before and after; the power cuts of `runtime` |

## What steps 1 and 2 gave

Microseconds a call, the guest and the threads of fault 1's table, 4 processors. Before is one run of f35a12855, after are two of step 2; other work kept the host busy in all of them.

| | before, 1 thread | before, 4 | after, 1 | after, 4 |
|---|---:|---:|---:|---:|
| `access` | 0.65 | 2.27 | 0.40, 0.41 | 0.45, 0.58 |
| `stat` | 0.69 | 2.35 | 0.94, 0.45 | 0.49, 0.54 |
| `access` of a name that is not there | 0.60 | 2.19 | 0.34, 0.56 | 0.37, 0.63 |
| `getcwd` | 0.13 | 0.79 | 0.08, 0.08 | 0.10, 0.09 |
| `open` and `close` | 1.18 | 2.94 | 0.94, 0.99 | 2.17, 2.51 |
| `open` and `close` of `/proc/self/stat` | 2.45 | 11.22 | 2.47, 2.59 | 11.62, 11.66 |

* `open` still slows down as threads are added: each open file has a record of its name, made under one lock for the machine, and holds its directory. Step 4 cures that. `/proc` waits for step 5.
* One shared count is left in the walk, the mount's, taken once at its end. A count for each processor takes its place next.
* What a start of Steam gains is not measured.

The commits are 365b80a61 (step 1), 3fb4ab6e2 and ddec914f1 (step 2). The lock checker learned to report a sleep inside such a walk; it reports one planted for it and none in the races. The races were names beside renames, binds, removals and a changing root, long links with the caches dropped under the walkers, ACLs, and mounts and unmounts under them, on x86-64, on i686 and under the checker. ext2 keeps no ACLs in this tree and has no mount option for them, so that row ran on x86-64 on a kernel with them turned on for the test, plain and under the checker.

## What stays of earlier work

* The larger cache (3256affc2) stays until the names have a bound of their own. Linux lets its names grow with memory and takes them back when it is short; the fixed bound of 65,536 is of the old design.
* Names relative to a directory without the big lock (b77347410) and `getcwd` without it (0060db5eb) stay right as rules: Linux starts such a walk at the descriptor's directory too.

The profile of the starts names no process, so nothing of the watching program is taken out of the sums: at least 0.63 s of the 4.53 are its own, most of it in fault 3. The figures of the guests have no watcher in them; they are of another processor than the LENOVO's and show the shape and not its seconds.
