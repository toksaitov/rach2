# How ext2 makes, renames and removes names, and the order of its writes

What the driver's changes of names cost at f35a128555 and by which design, read on 23 December 2026 beside Linux 6.18.67: a chapter for each fault of design, in the order of how much rests on it, with what Linux has in its place, what suffers from it, the cure and the proof. [plan.md](plan.md) is the plan for the big lock; chapter 3 is its part on ext2's names. The programs are in `writes/`.

* **The order of writes is a fault of design, and a journal is its cure** (chapter 1). Whether it is built is not decided; nothing of it is begun. At 14:53 of the same day task 6897 advised against a journal, for the sake of Steam's start alone; this page takes the place of that advice.
* **"Cheaper names" is not one piece of work but the sum of five faults.** Only chapter 4 is a piece of its own that stays right after the cures of the others.
* **Names do not scale.** Four processes that work in directories of their own do together little more than one.
* **Done on the same day:** a directory and a buffer are shared by those who read them (chapter 2), one search finds a double and the room (chapter 4), and these calls take no big lock (chapter 3). The rest of the page describes the driver as it was before.

## Where the time goes

Two starts of Steam on the LENOVO without the programs that watch it, by task 6901: 21,700 calls, 706 ms on all processors (Linux 190). Each sample counts for the innermost function that belongs to a class.

| Part | ms | Belongs to |
|---|---:|---|
| Writes to the disk, begun and waited for in the call | 116 | chapter 1 |
| Orders between blocks, kept in memory | 60 | chapter 1 |
| The cache's buffers: found, held, copied, marked | 90 | chapter 2 |
| The path as text, and its walk | 132 | #6899, its faults 1 and 2 |
| `rmdir` asks every process | 64 | #6900, its fault 5 |
| Search of the directory's block | 90 | chapter 4; partly chapter 2 |
| The inode, the entry of the call, the rest | 144 | partly chapter 3 |
| Waits for the big lock; its own counter says 9 and 22 | 10 | chapter 3 |

So the lock is not what makes one start slow.

**What the starts do not show: names do not scale.** `writes/names-scale.c` on each kernel, the same guest, 4 processors, disk in memory, one run each. Each process works in directories of its own, 2,000 names, 1,000 for the directories; all of them list one directory of 42 names. Microseconds a call; the same figure for 1 and 4 means that four processes do four times the work.

| | ours, 1 | ours, 4 | Linux ext2, 1 | 4 | Linux ext4, 1 | 4 |
|---|---:|---:|---:|---:|---:|---:|
| create and close | 8.3 | **27** | 4.0 | 3.9 | 4.6 | 20 |
| `link` | 8.8 | **25** | 1.6 | 2.2 | 3.1 | 3.6 |
| `mkdir` | 29 | **140** | 6.4 | 5.1 | 6.8 | 12 |
| `rename` in a directory, a file with two names | **506** | 531 | 2.1 | 2.2 | 4.5 | 4.7 |
| `unlink` of one of the two | **102** | 95 | 0.5 | 0.5 | 1.4 | 1.7 |
| `unlink` of the last | **106** | 94 | 0.8 | 1.1 | 2.2 | 2.7 |
| `rmdir` | **317** | 336 | 1.4 | 2.0 | 3.4 | 4.5 |
| list one directory | 6.6 | **104** | 0.9 | 1.0 | 3.4 | 3.5 |

* Four processes that create or link do together a little more than one, and four that make directories do less than one. Four that only read one directory do a quarter of what one does.
* `rename`, `unlink` and `rmdir` wait for the disk in the call, so four gain there.
* Linux is not free of it either: four creates on its ext4 (20) and four listings of its tmpfs (15 against 1.3). Why was not traced.

`sh writes/names-scale.sh KERNEL PROGRAM [MODULES]` makes the table again in some 10 s; the head of the script says how. It is the measure for each step below and for the tasks of plan.md that touch names: four should cost what one does. `writes/names-race.sh` is the proof beside it: listings and lookups of one directory while others make, link, rename and remove names in it. `writes/names-shared.sh` has them make and remove the same few names, beside mounts and renames of the directories above. The samples of functions named below are of an earlier form of the program, with the profile of kernel time on.

## 1. The order of writes is told by each call, block by block

**Ours.** Each call says which block must be on the disk before which. What is right for one call therefore depends on what all others left in the cache: before an old name goes, `links_commit` (`ext2_dir.c:1710`) writes every directory block with a newer link of the whole volume. Eight sets of rules came about, each after a fault or a wait. The repairs are those since 1 December, sorted by their commit messages:

| Rules | Functions | Lines | Repairs | With a journal |
|---|---:|---:|---:|---|
| Orders between blocks, with older images of a block; six for each call | 45 | 1,218 | 3 | go |
| Classes: data and bitmaps before the inode | 29 | 489 | 2 | one stays: a file's data before the commit |
| One inode's part of its block | 21 | 490 | 0 | go |
| Which writes still need a flush | 12 | 275 | 2 | go; the commit flushes |
| Turns of a bitmap, frees kept back | 13 | 336 | 2 | one stays: a freed block is given out only after the commit |
| A name's path and the file's other names | 13 | 261 | 5 | go |
| A file's list for its `fsync` | 9 | 254 | 0 | go; `fsync` commits |
| Names the disk never had | 9 | 208 | 1 | go |
| **All,** of 18,028 lines in `bcache.c` and four files of ext2 | **151** | **3,531** | **15** | |

* Of the 76 commits to these files and the flusher since 1 December, 15 repair a state that a power cut could leave, four of them from today. 18 only take waits out again that the order had made. **Four of the 15 repair one of those 18.** So each shortcut costs safety first and lines afterwards.
* The tests of it are 6,100 lines of power cuts beside the host rows.

**What it cannot give, however well it is written:** a call that is on the disk whole or not at all; an earlier change kept whenever a later one is; and an `fsync` of a new file that also keeps the new directories above it.

**Linux.** One rule: what changes together goes into one transaction, and the commit record goes last (`ext4/namei.c:3257`, `jbd2/commit.c`). No call waits and none knows of another. The rules it needs instead: a call reserves its blocks first (`transaction.c:312`); a freed block waits for the commit (`ext4/mballoc.c:4016`) and is struck from the replay (`jbd2/revoke.c:326`); a full journal is emptied first (`checkpoint.c`).

**What else suffers.** The power cut: most of the 15 could lose or double a name or a block. The next change: whoever adds a call has to know all eight sets. Programs that rename or remove linked files, as Nix and Steam's container do: they wait for the disk in each call, 0.5 ms for a `rename` in the guest, with a disk of memory. BSD went our way with its soft updates and later put a small journal beside them, since recovery after a crash took too long ([McKusick and Roberson](https://rcs.uwaterloo.ca/~ali/cs854-f17/papers/sujournal.pdf); I read only an extract).

**Left for this chapter by the walk of names: what an `fsync` writes of other files.** A file that was written and closed without a sync goes to the disk with the next `fsync` of any other file, since its list of new blocks counts as lost at its last close (`node_list_lost`, `ext2.c`). Linux's ext2 leaves such a file to the write-back, some 30 s later. 5a7f91e76 had it Linux's way, because an inode now stays in memory with its name, and e0be99716 took that back: an install that changes the walk was not to change what reaches the disk. Linux's way makes an `fsync` shorter and takes away the luck of a file that nobody synced; it is decided here, with the order of writes as a whole. What it costs a start of Steam is in [steam-writes.md](steam-writes.md), chapter 2. Linux's way is built on `later/sync-own-file`, in no version, and [the same chapter](steam-writes.md#built-on-latersync-own-file) says what it saves and what a power cut then loses.

**What a user has of a journal.** After a cut the volume is as it was at one moment, at most some 5 s before, and holds all that `fsync` promised. The mount reads the journal and not the volume:

| Mount after a cut, guest, disk in memory | |
|---|---:|
| ours, the check of a volume with 202,000 files | 559 ms |
| ours, the same volume when clean | 2 ms |
| Linux, 9 MiB of journal replayed | 94 ms |

The check grows with the volume, a replay only with the journal. On the LENOVO's `/data` neither is measured, and its disk is slower than memory.

**Recommendation: yes, a journal, as a milestone of its own, in ext3's form.** `tune2fs -j` adds it to a volume and `^has_journal` takes it away. It is 2,500 to 3,500 lines and 10 to 15 hours of one loop before reader and trial; both are guesses. Three things belong to the decision:

1. **The code shrinks only at the end.** As long as volumes without a journal keep the present order, there are both, and more to test. So the last step takes the old order out, and such volumes are written in the strict way that `sync` mounts have today (`ext2_em_strict`): safe and slow. What that costs a stick is not measured.
2. **The replay goes first,** into both boot slots and recovery, before any volume gets a journal. Until then a cut would leave a volume that the older kernel refuses.
3. **What only makes the present order cheaper then falls away,** such as `task/6897-old-names`, 300 lines of a ninth set of rules, which rests unjoined. The price: some 0.3 to 0.4 s of Steam's start stay until the journal is there.

If the answer is no, that branch comes back, and nothing further is done to the order.

## 2. Who only reads locks others out as if they wrote

**Ours.**
* A directory's lock knows one holder (`ext2_node_lock`, `ext2.c:406`). A listing takes it once for each entry (`ext2_readdir`), so 42 times in the call above. A lookup that misses takes it too and, by the code, waits there while a `rename` in that directory waits for the disk.
* A block of the cache has one holder, also to be read (`bcache.c:3523`). For a block that is being written there is an exception by a copy (`:3338`), made on 22 December after a program's start had waited up to 2 s for it.
* All marks and writes of all disks go through one mutex (`wb_lock`, `:89`), all searches of the cache through one spinlock with interrupts off (`:71`). In the run above, 121 of 258 samples of `rmdir` and 24 of 114 of `mkdir` spin for the mutex, and 193 of 219 of the listing are in the directory's lock.

**Linux.** A directory's `i_rwsem` is shared for a lookup and a listing, taken once for the whole call (`readdir.c:101`, `namei.c:1832`). A block is held by a count; only a change locks it, for its own length (`ext2/dir.c:189`, `505`).

**What else suffers.** Everything that reads one directory at once: a build, a file manager, a game that looks for its files. A copy to a stick and the system's own disk share the mutex.

**Cure.** The directory's lock is shared by a listing and a lookup and held alone for a change, with one take for each batch of a listing. Then a count for the readers of a buffer. The mutex waits for the decision on chapter 1, since a journal rewrites that side of the cache.

**The first part is done** on `later/names-made`: 61b389514, 2f33ea4dd and 5d6aedeb1. Not our `rwsem` (`proc/mutex.h:73`) took the directory's place, as this page first said, but the sleeping lock got a shared mode, since a directory's lock is taken again by its holder, counts for reclaim, is handed over after 4 ms and is known to the lock checker, and all of that stays. `getdents` takes its entries from the file system in batches of 4 KiB (`iterate`) and copies them out with no lock held.

| List one directory, us, runs back to back | 1 process | 4 |
|---|---:|---:|
| ours before | 7.5 | 103 |
| ours after, two runs with 4 | 1.5 | 1.9 and 3.3 |
| Linux ext2 | 0.9 | 1.0 |

* A first form let every new reader wait behind every waiter. Under `names-race.sh` the listings then fell to a third and the lookups to a fiftieth. Two rules of Linux's rwsem cured it: a reader takes a lock that stands free in front of those that wait, and when a reader is first in the queue all readers in it are let in.
* In that load no name was lost or listed twice, on the plain kernel and on the lock checker's, and `e2fsck` found nothing. Linux makes some 530 rounds of changes in it and ours 9 to 39: that is chapters 1 and 3.
* The set-up of chapter 4 gives the same 4,483 writes and 7 flushes as before. The case `runtime` passed 6,257 power cuts.
* Not checked: i686 beyond the link, and a volume without the file types in its entries.

**The second part is done** on `later/ext2-names`, 5ddd67d72 and e8d50b5e8. A buffer has a count of those who read it in place (`bcache_share`). A change waits until they are gone, a write-out does not, as the bytes stay. Who shares a buffer may not sleep, nor wait for a buffer or for a lock whose holder may, so no order between readers and writers comes about.

* A search of a directory reads its blocks in the cache. Before, it copied each to a page of its own.
* Every read of ext2's metadata shares the buffer for its copy, one hold of `cache_spin` in place of four or five.
* A bitmap is searched where it is. Before, it was read 64 bytes at a time under the group's lock, on which four processes in four directories waited for 29 of 100 samples of a create; now 6. The copy for a block that is being written is gone, since a share does its work.

| us, two runs each, back to back on a busy machine | 1 process, before | after | 4 processes, before | after |
|---|---:|---:|---:|---:|
| create and close | 6.4 and 6.9 | 6.0 and 6.5 | 16.3 and 20.8 | 14.9 and 12.3 |
| `link` | 7.4 and 7.7 | 6.6 and 6.8 | 12.4 and 11.4 | 9.9 and 9.3 |
| `mkdir` | 35 and 32 | 30 and 29 | 184 and 168 | 169 and 153 |

* `rename`, `unlink` and `rmdir` are as before. They wait for the disk.
* The writes of 2,500 calls by one process are the same as before, one by one and in the same order, 2,381 writes and 889 flushes. The case `runtime` passed 6,263 power cuts.
* `names-race.sh` and `names-shared.sh` lost no name on the lock checker's kernel. In a new row of `bcache_lock_hosttest` three readers stand beside a writer, a sync and a shrink; without the wait for the readers it fails.
* **What four processes now wait for** is `cache_spin` itself, one spinlock for the searches of all disks: some 11 of 100 samples of a `link` once the heap is cured. Linux looks first among the 16 buffers the processor itself used last, with no lock (`lookup_bh_lru`, `fs/buffer.c:1332`), and behind them holds the one page or its device's lock. The mutex still waits for the decision on chapter 1.
* The heap's one lock, a quarter of `link`'s samples after this, has a page of its own, [heap.md](heap.md).
* Not checked: the races on i686, the suites, the LENOVO.

**The third part, `cache_spin`, is done** on `later/ext2-names`, b4ca5ded3 (23 December, 19:15). It takes the lock out of every reader's way, writes nothing to a disk and changes no order.

*Ours, before.* `cache_spin` guards the index of the buffers of all disks, their keys, holders and the order in which they were last used. A reader took it with interrupts off to find its buffer, to count itself, and to move the buffer to the end of that order. The last alone is a write to lines that all processors share. With the heap cured, four that create waited for this lock in 18 of 100 samples and four that link in 15. Readers caused 12 of the 18 and 11 of the 15, through `bcache_share` and the look before a group's lock (`bcache_ready`).

*Linux.* A reader takes no lock that others share. It looks among the 16 buffers its processor used last (`lookup_bh_lru`, `fs/buffer.c:1332`). Otherwise it finds the page under RCU, counts itself if the page is not being freed, and looks again whether it is still the right one (`filemap_get_entry`, `mm/filemap.c:1917`); only the search among a page's buffers takes a lock, the device's own (`fs/buffer.c:204`). It moves nothing: a mark says that the page was used (`folio_mark_accessed`, `mm/swap.c:481`), and reclaim reads the mark later.

*The cure,* as `filemap_get_entry`:

1. **Find:** the reader walks the index under RCU. A buffer's record is freed a grace period after it left the index, and so is an index that a larger one replaced. A walk that a change led astray finds nothing, and the caller goes the old way with the lock.
2. **Count:** one step on the buffer's count of readers. The count gets a second mark, `READERS_SHUT`: whoever stores in a buffer, gives it to another block, empties or frees it sets the mark first, in one step that only a count of zero allows. A buffer with the mark takes no reader.
3. **Look again:** the key cannot change once the reader is counted. If it is another block's by then, or its device has gone, the reader leaves.
4. **Mark:** the reader marks the buffer as used, and only when it is not marked yet. A search for a victim and the shrink clear the mark and send the buffer to the end of the order once, where before each reader sent it there.

*What stays true, and what proves it:*

| | Proof |
|---|---|
| Nobody reads a buffer while its holder stores in it, or while it is filled for another block | new rows of `bcache_lock_hosttest` put the other processor's step at the very place between a look and the count or mark after it: the buffer is taken, given to another block or freed under a reader's look, and a reader comes under a get's, a miss's and a shrink's. Without the mark, the refusal, the second look at the key or the victim's own step, each taken out alone, they fail |
| No record is read after it was freed | the row that frees the buffer, under the address sanitizer; with the record freed at once it reports the read |
| A change waits for the readers and is woken by the last | the rows of `bcache_hosttest`, unchanged |
| A block that is read often stays when room is made | a new row: the least used goes first, the marked one stays once; without the mark it fails |
| The writes are the same | the writes of 2,500 calls, one by one: all 3,255 the same, in the same order, as at 615a94ff3 |

*What it brings,* the better of two runs each, one after the other:

| us a call, 1 process and 4 | 615a94ff3 | with this | 615a94ff3 and the heap | both |
|---|---:|---:|---:|---:|
| create and close | 6.2, 10.3 | 6.0, 8.6 | 5.8, 10.5 | 6.0, 8.9 |
| `link` | 4.6, 7.1 | 4.6, 6.6 | 4.6, 7.4 | 4.6, 6.3 |

* **Waits for `cache_spin`** fell from 18 to 6 of 100 samples of create, and from 15 to 3 of `link`, by one profile each. What is left are gets and marks; no reader is among them but the look before a group's lock when it must answer no.
* `rename`, `unlink` and `rmdir` are as before. They wait for the disk.
* The other rows, tmpfs among them, are within the runs' noise. The heap alone moves nothing here, as [heap.md](heap.md) says.
* **What four that create now wait for** is the lock of a group's bitmaps, `ext2_group_lock`, 12 to 17 of 100 samples. It is a lock that sleeps, held from the look for a free inode or block to the mark in the cache. Linux's ext2 sets the bit in the buffer by one atomic step and takes the group's spinlock only for the counts (`fs/ext2/balloc.c:707`, `ialloc.c:78`). After it comes the name cache's one lock, 8 to 12. A cure of the group's lock would bring nothing, as measured below.
* The races of names and of shared buffers ran on the lock checker's kernel: no name lost, no report. Both kernels link.

**One run is not explained.** A run of the table on the joined kernel, this and the heap, was ended by its limit of 58 s; it takes 6. The console was not kept. The launcher waits for room on the machine without a word, and another loop's build began in that minute, so it may be that and no hang. 21 more runs of the same kernel ended, 5 of them with the guest's four processors on two of the host's. The likely cause, found later, is a wake-up that QEMU loses ([power-off-stop.md](power-off-stop.md)). Since then every run writes the stacks of all processors when it has not ended after 25 s.

*The suspects were then forced, once, in a throwaway kernel,* the same pair with these additions: one share in 16 stands for 30 us between its look and its count, and another between its count and its second look; a thread of the kernel empties the heap's stacks and frees clean buffers without a pause, and stands for 10 us with the stacks' locks held; three of four new buffers are refused, so that a get takes a used one for its block. The table and `names-race.sh` each ran once and ended, and no name was lost.

| Met in the run of the table | |
|---|---:|
| readers that stood in a window | 22,902 |
| buffers given to another block under a reader's look | 194 |
| readers that counted themselves and found another block's buffer | 5 |
| readers refused, the buffer being shut | 2,520 |
| readers that stood with a taker waiting for them | 1,993 |
| buffers freed | 80,001 |
| processors' stacks emptied | 315,650 |

Reading both sides found nothing either: each wait in them with interrupts off answers the other processors' requests, and nobody asks for the heap's lock with a processor's own in hand. So the run stays open: not explained, not seen again. It was a guest that had begun, since the limit ended its QEMU; when it was let in was not kept.

**On i686** the pair, this and the heap, ran `names-race`, `names-shared` and the table once each: no name lost, and four that create take 11.2 us where one takes 8.2. The volumes were not checked after.

*Not checked:* a guest short of memory beyond the host tests' rows, the suites, the LENOVO.

**The writes of the 2,500 calls changed before this,** with the names that stay in the cache (5a7f91e76): 2,360 writes and 895 flushes in place of 2,381 and 889. When a file was closed, its inode left memory, and with it the list of its new blocks. The next `fsync` of any file then wrote the whole device (`shared_lost`). Now the inode stays with its name, and the `fsync` writes its own file and what that needs. The first write that is missing is of a block overwritten in place, of a file that nobody synced. I followed that one and no other.

*What it does not cure:* a get that may change its block, a release and a dirty mark still take the lock, and the mutex over all writes stays. That side is the journal's (chapter 1).

**The lock of a group's bitmaps is left as it is** (read and measured on 23 December, 19:20; no code). Four that create wait for it in 16 of 100 samples, and yet they are no faster when none of them ever meets another there.

*Ours.* `group_take_inode` holds a lock that sleeps from the search for a free inode to the store of the group's descriptor: 9 to 12 of 100 samples of work, with some six looks into the cache. Part of that must be one step: one image of a bitmap may hold bits that were set or bits that were cleared, never both (`bit_turn`), so nobody may come between the look at the block's place in the order and the mark. Linux's ext2 has no such order. It searches with no lock, sets the bit by one atomic step and takes the group's spinlock for the counts alone (`fs/ext2/ialloc.c:486`, `523`). With a journal (chapter 1) the rule goes, and ours can do the same.

*Two kernels, made for the measurement and thrown away:*

* **A waiter spins before it is filed.** Ours files every waiter in the lock's list first, so the holder finds a list at its give and takes the list's lock, though the waiter only spins. Linux's spins first and is filed when it must sleep (`mutex_optimistic_spin`, `kernel/locking/mutex.c:429`).
* **Nobody meets.** The four processes' directories lie in four groups, each with a lock of its own. No sample of a create waits for the lock then. This is the most that any cure of it could bring.

| Four processes, us a call, every run | create and close | `link` | `mkdir` |
|---|---|---|---|
| b4ca5ded3 | 9.1, 9.0, 9.0, 9.2, 15.1, 9.2 | 6.2, 6.4, 6.5, 6.2, 13.7, 6.8 | 136, 141, 139, 141, 176, 156 |
| spins before it is filed | 8.5, 9.7 | 6.4, 12.2 | 134, 136 |
| nobody meets | 9.0, 14.3, 10.2, 9.3 | 6.9, 7.3, 7.2, 7.2 | 156, 177, 169, 178 |
| b4ca5ded3 with the heap's cure | 13.4, 8.9, 8.8 | 9.3, 6.8, 6.1 | 162, 138, 140 |
| the same, and nobody meets | 23.1, 12.4, 9.0 | 19.5, 7.1, 6.9 | 161, 170, 259 |

The first runs of the last two rows fell into a busy minute of the host, in which one process was slower by a fifth too.

* **What it means:** a share of samples that wait says where processes meet, not what they would gain. With this lock out of the way they meet at the heap's, some 18 of 100 samples, and with that cured at three others: `cache_spin` 9, the mutex over the writes 6, the name cache's lock 5, by one profile of 128 samples. What else makes 6 us of one process 9 of four I have not traced.
* **Where directories lie.** Ours puts a new directory in its parent's group, so the table's four processes share one. Linux spreads those of the root over the groups and keeps others near their parent while there is room (`find_group_orlov`, `ialloc.c:251`). To do so would change where things are written, so it is not proposed here. For four that make directories it was slower in the runs above; why was not traced.
* **What is left of names,** `rename`, `unlink`, `rmdir` and four that make directories, waits for the disk. That is chapter 1, which is not decided.

## 3. A change of a name asks the big lock who has the inode

Since milestone 84 ext2's own work on names runs under Linux's locks and no big lock (`names_begin`, `ext2.c:4215`). What is left is the table of inodes, and the calls around it. This is the part for 94-4 of plan.md.

| Call | Linux holds, outermost first (`fs/namei.c`) | Ours |
|---|---|---|
| all | a writer's count of the mount, for each processor (`4222`, `4594`, `4723`, `5309`) | ext2's own count of writers, a spinlock |
| `create`, `mkdir`, `symlink` | the directory (`4229`; an open `3891`) | the same |
| `link` | the directory, then the file (`4935`) | the same |
| `unlink`, `rmdir` | the directory (`4727`, `4598`), then what goes (`4665`, `4540`) | the same |
| `rename` | for two directories the volume's rename mutex (`3364`), both, an ancestor first (`3330-3346`), then the files (`5182-5188`) | the same |
| a new inode | the group's spinlock for the bit (`ext2/ialloc.c:486`), then its place in the table under `inode_hash_lock` (`567`) | the group's sleeping lock; **the big lock for the whole of it** (`inode_new`, `ext2_dir.c:2545`) |
| the inode a name leads to | none: the name holds it | **the big lock** (`ext2_node_for`, `ext2.c:1546`) |
| the last name or hold goes | `i_lock` and a mark that it is being freed (`inode.c:1886`), after the directory is unlocked (`namei.c:4747`) | **the big lock** (`child_unlinked`, `ext2_dir.c:2641`; `ext2_put`, `ext2.c:1692`) |
| the way back to the caller | none | **the big lock taken again** (`names_end`, `ext2.c:4232`), since the VFS forgets the name and lets the parent go under it |

**In the big lock's place ours needs:**
1. A lock for the table, and in each inode a small lock for its count and its state. The states are there already (`N_LOADING`, `N_LIVE`, `N_DYING`). "I am the last holder" must be decided under the lock that gives out new holds. This is 94-2.
2. A new inode's number must be free in the table as well as in the bitmap: a caller that meets the old one waits for its end, as `insert_inode_locked` does.
3. The last hold given back after the directories are unlocked. Then the list of inodes left for later (`em->reap`) is no longer needed by these calls.
4. From #6899: the parent, the name and the mount held by a count after the walk. Then the entry of these calls takes no big lock either.

The order: rename mutex, directories, file, batch, group, buffer, then the table's lock, then the inode's.

**What else suffers.** Creating and linking by several programs at once: in the run above, 24 of 49 samples of create and 29 of 52 of `link` are at the takes of this lock, and 16 of 114 of `mkdir`. (Code with interrupts off is sampled where they come on again, so these are read by that place.)

**Done** on `later/ext2-names`, 04d3744fd to 4f2e4340b, on the inodes of 94-2 and #6899's walk: an open that makes its file, `link`, `rename`, `symlink`, `mkdir` and `unlink` take no big lock on ext2. The table again, microseconds a call, one run each on the same busy host. Step A had the directory's shared lock alone:

| | step A, 1 | step A, 4 | now, 1 | now, 4 |
|---|---:|---:|---:|---:|
| create and close | 7.6 | 55 | 6.3 | 15 |
| `link` | 8.2 | 39 | 7.2 | 11 |
| `mkdir` | 55 | 185 | 32 | 147 |
| `rename` in a directory, a file with two names | 656 | 649 | 576 | 600 |
| `unlink` of one of the two | 195 | 131 | 112 | 113 |
| `unlink` of the last | 275 | 109 | 113 | 104 |
| `rmdir` | 783 | 401 | 339 | 349 |

* **Four that create still take 2.5 times as long as one, and four that make directories 4.7 times.** Linux's ext2 takes the same time for both. For those that create it is the cache's buffers and its locks, chapter 2's second part. For those that make directories it is the order of writes: 235 of the 339 ms that the four sleep in the table's `mkdir` are waits for the inodes' bitmap while one of them writes it out. It must go out first, since it has bits that the `unlink`s before it cleared. That is chapter 1.
* The lock stays in three places: a rename of a directory, for the places of the mounts below it; `rmdir`, for its look at each process's root; and the last name of a file, when `ext2_put` finds two holds or more beside its own and so may have a shared mapping to look at. The name cache's entry is one of the two: it is put only after the directory is unlocked.
* **A holder of the big lock no longer keeps these calls out,** and a walk under it goes again for any change that came while it slept. One thread that renames in a loop sent a `mount` in the same directory round for up to 0.38 s, 34 ms on average, where it had taken 1.2. So after four losses in a row the changes take the lock too for 20 ms (`vfs_seq_lost`): 48 ms at most, 10 to 12 on average. The rest is mostly the wait for the directory's own lock, which the renames hold while they wait for the disk; that part is read and not measured.
* The writes of 2,500 calls by one process are the same before and after, in number, place and order: 2,381 writes, 23,496 sectors, 889 flushes. The case `runtime` passed 6,203 power cuts.
* `names-shared.sh` and `names-race.sh` lost no name, on the plain kernel and on the lock checker's, and `e2fsck` found nothing. `vfsprobe` counts the takes of the lock on both architectures (`names-unlocked`).
* Not checked: the races on i686, the suites, the LENOVO.

## 4. What one step has found, the next one searches again

To make a name the directory is searched three times: by the VFS, by ext2 for the same name, and for room (`link_add`, `ext2_dir.c:3134`). Linux searches twice, and its second search finds a double and the room at once (`ext2/dir.c:486`).

**Done** in b872f93db on `later/names-made`: ext2's two searches are one. From the same image, 4,000 random steps leave the same image as before, byte by byte, with the same 4,483 writes and 7 flushes. In the table above a create with one process falls from 8.3 to 7.2 us and a `link` from 8.8 to 7.1; with four processes nothing changes, since they wait for chapter 3. The gain is in directories of one block. In larger ones the summaries of the blocks had already spared the search for the name.

The path that goes from a descriptor to text and back is #6899's.

## The steps

| Step | What | Waits for |
|---|---|---|
| A | A directory's lock with readers, one take for each batch of a listing (chapter 2) | done |
| B | One search for a double and for room (chapter 4) | done |
| C | ext2's names without the big lock (chapter 3), as 94-4 of plan.md | done |
| D | A count for a buffer's readers (chapter 2) | done |
| E | The journal: replay alone; transactions; `fsync` as a commit; the installer; the old order out (chapter 1) | not decided |

A to D change no write, no flush and no order.

| Danger | Step | Proof, minutes, in guests |
|---|---|---|
| A search meets a half-written entry, or a second writer comes in | A | make, rename and remove in one directory beside listings and lookups; every name that stays is listed once |
| A lock taken twice by its holder: today's allows it, a shared one does not | A | the lock checker's kernel; each such place listed first |
| An inode freed while another finds it, or one number in use twice | C | `unlink` of the last name beside `open` and `link` of it; freed records filled with a pattern |
| Written otherwise than today | A to D | the image, the writes and the flushes of one set-up before and after; the case `runtime` once |

## Not known

* What a volume without a journal costs once the old order is out, on a stick above all.
* How long the check of the LENOVO's `/data` takes after a cut, and what a replay there would.
* The repairs in the table of chapter 1 are sorted by their commit messages; none was read again for it.
* Every figure is of one run. Linux ran without its guards against processor faults (`mitigations=off`). Nothing of this ran on the LENOVO but the starts of Steam.
