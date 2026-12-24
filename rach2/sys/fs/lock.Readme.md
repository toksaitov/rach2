# Advisory locks

`lock.c` keeps the advisory file locks of the three kinds Linux has, POSIX record locks, open file description (OFD) locks and `flock(2)` locks, and `lock.h` is its interface. A lock stops another lock and never a read or a write. The module exists because programs written for Linux share files by these locks and depend on their conflicts, their waits and the closes that drop them.

## Interfaces

The system calls are `fcntl(2)`'s lock commands, `F_GETLK`, `F_SETLK` and `F_SETLKW`, their 64-bit forms and the three `F_OFD_` commands (`fcntl_lock` in `../syscall_fs.c`), and `flock(2)` (`sys_flock`). [fcntl(2)](../../../man/man2/fcntl.2) and [flock(2)](../../../man/man2/flock.2) give the contract: the owners, the conflicts, which closes drop which locks, the errors, and the structures on each architecture. [proc(5)](../../../man/man5/proc.5) gives `/proc/locks`.

The rest of the kernel calls `lock_record` and `lock_flock` for those calls; `lock_close` at the close of a descriptor of the calling thread's table (`fd_close_locks` in `../syscall_fs.c`, for `close`, `dup2` over an open descriptor, the close-on-exec sweep and the release of a table by its last sharer, and not for an `O_PATH` descriptor or the copy of an entry a mapping or a message in flight keeps); `lock_ofd_gone` at a description's last reference (`fd_ofd_unref` in `fd.c`); `lock_any`, which a close tests first; and `lock_count` and `lock_rows` for `/proc/locks`.

## Design

### Locks and owners

The locks are one list from the heap, `locks`, newest first. A lock (`struct file_lock`) has its key, its kind (`LK_POSIX`, `LK_OFD` or `LK_FLOCK`), its owner, the thread group id of the process that took it, its type, and its first and last byte, the last being `LOCK_EOF` for a lock to the end of the file however far the file grows. The owner is a pointer used as a number: the descriptor table, `current_proc->fds`, for a POSIX lock, so the threads of a process and the processes `clone` makes with `CLONE_FILES` are one owner, as a Linux `files_struct` is; and the description for the other two kinds. Two locks conflict when they have one key, are of different owners or kinds, overlap, and one is a write lock; `flock` locks meet only `flock` locks.

### The key

A lock's file is a `struct lock_key`: the mount, and a number that tells the file from every other while a description of it is open. `fd_lock_key` in `../syscall_fs.c` makes it from the description alone, so a close finds it without reading the volume, even on a mount whose device is gone. The mount is the base mount (`vfs_mount_base`), so a file has the same locks through a bind.

On KRFFS, the boot root and a volume, and on FAT32 and exFAT, the number is the description's node (`vnode`), the type's record of the held file, which stays at one address while a write moves the file on the medium. Their inode numbers do not stay with the file: on the KRFFS root a rename changes a file's number and two files can share one, on a volume a move changes it ([krffs.Readme.md](krffs.Readme.md)), and on the FAT types it is the directory entry's. On every other type the number is the inode number the description recorded at the open (`ino`). A descriptor that is not on a file of a mounted type, a pipe, a socket, a device or a terminal, is keyed by the object it is open on, with no mount, so two opens of one device share its locks. The third field, `shown`, is the recorded inode number; it takes no part in matching and is what `/proc/locks` prints, so `lslocks` finds the file as `stat` gives it.

### Setting and waiting

`record_apply` sets or removes a record lock. `lock_record` takes two records from the heap before it takes `flc_lock` and before any wait, one for the new lock and one for the tail of a lock of the owner the request falls inside, whether or not the change will use them, as Linux's `posix_lock_inode` does (fs/locks.c:1170-1176), so `ENOLCK` leaves the locks as they were; the removal of every lock of the whole file takes none, since it neither adds nor splits a lock. `record_apply` takes from them what it uses, and what is left is freed once `flc_lock` is let go. It cuts back, splits or removes the owner's locks over the range, puts the new one first, and joins to it the owner's locks of its type that touch it (`merge`), so `F_GETLK` reports one range where one was taken.

Every wait sleeps on one queue, `lock_wq`, which every change that can end a wait wakes, and each waiter then tests its own condition again. A record wait keeps a `struct lock_wait` on its stack, with its owner and the owner of the lock it waits for. Before each sleep `record_ready` finds the conflicting lock as it is now, records its owner, and follows the chain of waits from there (`deadlock`); a chain that comes back to the waiter's owner within `DEADLOCK_HOPS`, ten, closes a cycle, and the wait fails with `EDEADLK`. Of an owner waiting in two threads the chain follows the first wait it finds, as Linux's does. Because the test runs at every wake, a waiter behind two read locks waits for the second when the first goes, and a cycle is found by whichever wait closes it.

`lock_flock` looks for the description's own lock first: one of the type asked for is kept, and one of the other type is let go before the wait. The look is made again after every wake, so threads that share a description and wait together end with one lock. The new lock's record is taken from the heap first, before the description's locks are looked at, as Linux's `flock_lock_inode` takes it (fs/locks.c:1091-1095), and an unlock takes none; the record is freed unused when the description keeps the lock it has or the call fails.

A set-lock command may gain its lock after another thread sharing the table closed the descriptor. That close dropped the table's locks on the file and left the descriptor closing ([Readme.md](Readme.md)); `fcntl_lock` finds `FD_FLAG_CLOSING` set, makes the key again, since a KRFFS file may have moved during the wait, drops the table's locks on the file and answers `EBADF`.

### Locking

The list and the waits are under one spinlock, `flc_lock`, in the place of Linux's per-file `flc_lock` and its `blocked_lock_lock` over the waits (fs/locks.c:170, 967), and `fcntl`'s lock commands, `flock` and `close` run without the big lock, as Linux's take none ([../proc/Readme.md](../proc/Readme.md)). The lock is taken with interrupts off, since a wait's condition runs with them off, and nothing is taken under it: the records a change needs come from the heap before it is taken, two for a record lock and one for a `flock` lock, as Linux's `posix_lock_inode` and `flock_lock_inode` make theirs (fs/locks.c:1091-1095, 1170-1176), and the records a change lets go are freed and the waiters woken after it is let go. A wait files its records and lets the lock go before it sleeps, its condition takes the lock to look, and after each wake the conflict is looked for again under the hold in which the lock is set, since another lock may come between. A wait without the big lock sleeps until its thread's signal-work flag is set, and the wait takes the big lock, with `flc_lock` let go, to learn whether a signal ends it (`wq_wait_event`). The caller takes the big lock only for an `fcntl` range from the end of a file whose attributes need it, and for `F_GETLK`'s translation of the owner's pid into the caller's PID namespace, which reads the process table, after `flc_lock` is let go.

A close and a lock command of another thread sharing the table are ordered as on Linux: the close marks the descriptor closing under the table's lock before it drops the table's locks, and the command reads the mark under the table's lock after it sets its lock (`fd_lock_still_open`, as `fcntl_setlk` looks the descriptor up again, fs/locks.c:2468-2482), so either the close finds the lock or the command finds the close. `lock_any`, which a close and a description's end read without the lock, as Linux's `locks_remove_posix` and `locks_remove_file` look at the file's lists (fs/locks.c:2617-2631, 2698-2706), is safe by that order and by the count a description's end reaches. The list is one for the system, so a close searches it only when its table has ever asked for a record lock, and a description's end only when a lock was asked for through it (`lock_mark`), as Linux passes by a file whose own list is empty; the mark is set before the lock, so the same order covers it.

## Limits

* There are no mandatory locks (`flock`'s `LOCK_MAND` is accepted and ignored) and no leases (`F_SETLEASE` and `F_GETLEASE` answer `EINVAL`).
* The deadlock search follows ten waits and covers POSIX locks only, so two processes that take exclusive `flock` or OFD locks on two files in opposite orders can wait for each other for good, as on Linux.
* A `flock` conversion is not atomic.
* One spinlock covers the locks of every file, where Linux has one for each file's locks.
* Every lock operation walks the whole list, and so does a close while any lock exists; with none, a close costs one test.
* `/proc/locks` lists the locks held and not the waits.

## Tests

* `tests/run host` runs `lock_hosttest`, which includes `lock.c` with the wait queue, the heap and the spinlock stood in by the host: conflicts, `F_GETLK`, splits, joins, locks to the end of the file, the closes that drop a table's locks, shared tables as one owner, OFD and `flock` locks, conversions and cycles. The heap, the wakes and the sleeps must be called with `flc_lock` free, and four host threads take `flock` and OFD locks of one file at once, which only the lock keeps apart: no two hold an exclusive lock together, none is left, and AddressSanitizer finds no record freed twice. `open_hosttest` checks the key `fd_lock_key` makes for a file on KRFFS and on another type.
* `tests/run default` runs `musl/lockmusl`: the three kinds between processes, waits and `EDEADLK`, a wait whose descriptor another thread closes, a table shared under `CLONE_FILES`, names that hash alike, locks across a rename and a move, and `/proc/locks`.
