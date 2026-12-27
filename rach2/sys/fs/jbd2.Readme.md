# The journal

ext3 and ext4 write each change of their metadata to a journal, a file of the volume, before they write it to its place, so that a machine that lost power finds either all of a change or none. The format is that of Linux's jbd2. `jbd2_tx.c` and `jbd2_revoke.c` join the changes of a mounted volume into transactions. `jbd2_commit.c` writes each transaction to the log, and `jbd2_checkpoint.c` brings its blocks to their places and gives its room in the log back. `jbd2_recover.c` replays such a journal at a mount: it finds the whole transactions in the log, copies their blocks to their places and marks the log empty. `crc32c.c` is the checksum the journal and ext4's metadata carry, by the processor's CRC32 instruction where it has one.

## Interfaces

### Changing a volume

`jbd2.h` has the contract of each function, the records and the order of the locks. A call that changes metadata does this:

1. It takes the locks of its files and directories, and holds no buffer.
2. `jbd2_start` opens a handle with room for the most blocks it may change and the most it may free.
3. For each change it holds the buffer, asks leave with `jbd2_access` before the first byte changes, makes the change, and says so with `jbd2_dirty`. Both name a range inside one block of the volume.
4. `jbd2_forget` frees a metadata block, and `jbd2_untake` gives back one that the same handle took, which needs no room. `jbd2_data_add` names a range of a file that must be on the disk before the transaction commits, and `jbd2_data_due` says whether the commit under way may still have to write some of a file's, and up to which of the cache's marks: what went dirty later no commit waits for once the file has given its blocks up.
5. `jbd2_stop` closes the handle. With `sync` set it asks for the commit and waits for nothing.

A call whose work has no bound asks for more with `jbd2_extend`, which gives it at once or refuses. When it is refused, the call brings the volume to a point where it is whole, closes its handle and opens the next.

The one who mounts the volume does the rest:

* `jbd2_open` begins the journal, which a replay has left empty. It writes nothing. The volume's `needs_recovery` is on the disk before the first handle opens.
* `jbd2_commit_ask` asks for the commit of a transaction, `jbd2_commit_wait` waits for it, and `jbd2_sync` commits all that has changed.
* `jbd2_abort` stops the journal after an error.
* `jbd2_close` commits, brings every block to its place and leaves an empty log. When it returns 0, `needs_recovery` may go.

The journal calls back through `struct jbd2_ops`: for the data of files before a commit, to take out of a block's copy what must not reach the log, to learn whether the file system refuses changes, for each transaction that is on the medium, whose freed blocks may then be given out again, and for an abort.

`jbd2_tx_close`, `jbd2_tx_bytes`, `jbd2_tx_done`, `jbd2_tx_placed` and `jbd2_tx_drop` are for the commit and the checkpoint, and so is `jbd2_revoke_list`.

### The replay

`jbd2_recover.h` has the format on the disk and the contract of each function. The replay knows no buffer cache and no inode in memory: its caller gives a function that reads blocks of the volume, one that writes a block, one that flushes, and the bounds of the volume, and says what the disk says of the journal's inode. The mount and the host's tests therefore run the same code.

* `jbd2_log_open` finds and judges the blocks of the journal, and `jbd2_log_block` and `jbd2_log_holds` look one up by its place in the file and on the volume.
* `jbd2_super_read` reads and judges the journal's superblock, and `jbd2_super_tail` stores where the log begins.
* `jbd2_recover` replays the log, or throws it away when the volume's flags say that it is out of date.
* `jbd2_mount_choice` says which of the two a mount does, or that it is refused.

## Design

### Transactions

Every handle joins the running transaction, so the changes of many calls reach the disk in one commit, and those of one call together or not at all. A commit closes the running transaction: no handle joins it any more, and once its last handle has ended its blocks are written to the log. The next handle opens a new transaction, which runs beside the commit.

The unit is a block of the volume. A buffer of 4 KiB holds four blocks of 1 KiB, one perhaps a file's data and its neighbour metadata, so each block has a record of its own (`struct jbd2_block`), on a list that hangs on the buffer. A record is in three transactions at most:

| Transaction | Why it has the block |
|---|---|
| the committing one, `tx` | it writes the block to the log |
| the running one, `next_tx` until the commit ends and `tx` from then on | it has changed or freed the block |
| the oldest whose blocks are not all in their places, `place_tx` | its part of the log is needed until the block is |

From the change to the commit the cache keeps the block from its place (`bcache_journal_hold`, [vfs.Readme.md](vfs.Readme.md#a-device-with-a-journal)). `jbd2_tx_done` lets it go, unless the running transaction has changed it again: the newer bytes must then wait for their own commit, whose copy in the log takes over from the older one. The buffer stays in the cache while a record hangs on it.

### Frozen copies

A block is copied to the log some time after its transaction closed. A handle of the next transaction may want to change it before that. It does not wait: `jbd2_access` first copies the block as the committing transaction left it, and the commit logs that copy. Once the commit has the bytes no copy is needed, and `copied` says so. The commit takes them with `jbd2_tx_bytes` under the journal's spinlock and without the buffer: leave is given under the same lock, so a block without a frozen copy has no newer byte.

### Revokes

A metadata block that is freed may next be a file's data, which no log has. A replay that found an older copy of it in the log would write that over the file. `jbd2_forget` therefore revokes the block in its transaction, and calls off the writes of its older bytes before it returns, since they too would come after the file's.

* A block made and freed in one transaction needs no revoke: no log has it. After a revoke of it was taken back in that transaction an older copy may be there, and it needs one again.
* A block that a call takes and gives back when it fails (`jbd2_untake`) needs none either, whatever it was before: it was given out only once its free was committed, with the revoke. So the return asks for no room, which a transaction that closes does not give.
* A block that is metadata again in the same transaction has its revoke taken back, since the log is about to get its new bytes. A revoke in an older transaction may stay, for it hides no copy of a younger one.
* Until the free is committed, a replay does need the older copy. When its bytes were not in their place yet, the transaction that has them therefore stays in `j->placing`, and the log's tail before it, until the transaction of the free is committed.
* The driver judges the number before it asks (`ext2_tx_forget`). A damaged directory may name a block of an inode table: forgotten, it would lose what other files have changed there, in this transaction and in a replay of older ones.

`jbd2_revoke.c` keeps the revokes of a transaction in pages, with a page of list heads that finds one, since a kernel that has run for days has free pages and no long run of them.

### Room

Two rules are kept when a handle opens, so that nothing has to be waited for later:

* **A transaction fits in the log and in the cache.** It takes at most a quarter of the journal, and at most half of the buffers the journal may keep, since the committing and the running one keep theirs at once. The journal asks for its share again at each new transaction, and before it refuses a handle as too large (`bcache_journal_share`), since a third volume with a journal takes a part of it and gives that back at its unmount. The descriptors, the revoke blocks and the commit block count.
* **A commit finds its blocks of the log free.** A handle opens only when the free part of the log holds all that the running transaction may come to, and what the committing one has yet to take. A commit that had to wait for a checkpoint might wait for ever, since a block that a younger transaction has changed goes to its place only after that one's commit.

`jbd2_start` waits for both: it asks for the commit of a full transaction, or for free blocks of the log. A handle that is open may not wait for a commit, which waits for it, and so `jbd2_extend` never does.

A release of a long file changes more than one transaction holds. It runs in a handle of its own with the file noted as an orphan, and before each round asks `ext2_tx_room` for what the round may change. When the transaction has no room, that call ends the handle and opens the next in the same record. It never does so to a handle that another call has joined, since the opener's changes would be committed without the rest: it refuses, and names the fault in the kernel's log.

Each handle counts the blocks and revokes it has left. One that asks past them is refused with `-ENOSPC` and named in the kernel's log. A block changed without leave is a worse fault, since a commit may have been copying it: its bytes are dropped and the journal is aborted. A kernel built for the tests stops at either, so that the first call at fault is found.

### The commit

A journal has a thread (`thread_serve`), which commits the running transaction 5 seconds after its first handle, when somebody asks, and when it has no room left for the next handle. The order of a commit is what makes it whole or absent:

1. The transaction is closed. Once its last handle has ended the commit asks whether the file system still takes changes (`ops->stopped`), and aborts the journal if not. Then it takes its blocks of the log.
2. The data of its files goes to the disk (`ops->data`), what was dirty when the transaction closed (`closed_at`): what was written later belongs to the next one, or to another file that has got the number.
3. The revokes, the descriptors and the copies of the blocks go to the log, in any order. The file system sees each copy first ([below](#data-the-disk-refuses)).
4. A flush, then the commit block, then another flush. Without the first flush a disk may keep the commit block and lose a copy. Without the second the commit would be answered for and could still be lost.
5. `ops->committed` is called, and those who wait are woken.

The log's blocks go past the buffer cache, in runs of up to 256 KiB from pages set aside when the journal was opened, so a commit asks for no memory. A descriptor is known only when all of its blocks have been copied, since a tag carries the checksum of its copy. It goes out in the same run when that has not left yet, and by itself otherwise.

The first commit after an empty log also writes the superblock, with the start of the log, before the transaction's blocks, and the flush of step 4 covers it. If the power is lost before that flush, the log is empty or begins with a transaction that has no commit block, and either is right.

The journal's superblock decides the format: tags of 32 or 64 bits, checksums of version 2 or 3 in every record, or the older checksum in the commit block alone. `jbd2_open` turns on revokes, 64 bits on a volume that needs them, and version 3 on a volume whose metadata has checksums, as Linux does. A journal of version 1 becomes one of version 2 with the first commit.

### The checkpoint

A transaction keeps its blocks of the log until all it changed is in place. The cache writes most of them on its own, with the rest of what is dirty. The thread writes what is left when the log has less than half of its room free, or when `jbd2_start` waits for some:

1. The blocks go to their places, in rising order and several writes at once (`bcache_write_blocks`), but for those that a younger transaction has changed again and keeps. The commit is on the medium, so no order binds them.
2. A flush, once the disk has answered them all. Otherwise the log could lose its copy of a block that the disk had not kept yet.
3. The superblock, with the oldest transaction that is still needed as the start of the log.
4. Another flush, and only then the room is free. Otherwise a new commit could write over a transaction that the superblock on the medium still names, and a replay would end there, before all that came later.

The cache reports each write by `jbd2_wrote`, with the version of the bytes it wrote. A write that began before a younger commit names an older version and marks nothing. A transaction with nothing left to place, behind one that waits, gives its record back at once and leaves its part of the log to that one.

When a block that the running transaction has changed again is all that holds the room, the thread commits that transaction and tries once more.

### Where no thread runs

The kernel's works run only once the first program has started, and no longer when the scheduler is off. Whoever waits for the journal there makes the thread's turn himself (`jbd2_turn_here`). When the scheduler went off while the thread stood in the middle of a turn, or while a handle was open, nobody can end that, and the journal is aborted. A thread that sleeps between two turns holds nothing up, and a close then commits and empties the journal as ever; but its record stays in memory (`serving`), since the thread reads it when it goes on.

While it commits, the thread counts as the holder of a file's lock (`file_locks` in `process.h`). When it needs a buffer, the cache then does not write back a volume whose file is on this one, since that write would open a handle here and wait for the thread.

### An abort

A write or a flush that fails in the log or in a checkpoint aborts the journal. One of a file's data does not, as long as the file system takes it for that file's loss alone ([Data the disk refuses](#data-the-disk-refuses)).

A failed write of metadata that no commit and no checkpoint waits for, such as one by the write-back, stops the mount and not the journal. The mount refuses every change from then on, also the rest of a call that has made half of its own, so the next commit aborts the journal (`ops->stopped`) and that half is never on the medium.

After an abort:

* No handle opens, no change is given leave, and no transaction commits.
* The cache chooses no block of the volume for a write to its place any more (`bcache_halt_writes`). A write chosen before may still go there; its transaction is in the log, which the next mount replays, and the unmount waits for it.
* The log's start stays, so that the next mount replays what was committed.
* Everybody who waits wakes with the error.

`jbd2_abort` waits for nothing, since it may be called inside a handle or by the cache in the middle of a write. The thread then writes the error into the journal's superblock, where the next mount and `e2fsck` find it.

### Data the disk refuses

A commit whose files lost data to a disk that refused it goes on, as Linux's does by default (`data_err=ignore`). The commit may then name a block that has another file's old bytes. So each block on its way into the log is shown to the file system (`ops->image`), which takes such names out of the log's copy ([ext2.Readme.md](ext2.Readme.md#data-the-disk-refuses)).

A copy changed so is not what the block in the cache has:

* The block stays from its place, whoever writes, since its bytes there would name what the log does not.
* Its transaction keeps its part of the log, and a checkpoint passes the block over.
* `jbd2_kept` gives the file system each such block, to be logged once more in a handle. The commit of that logs it whole and frees both.

`fsync` and `sync` wait for that commit too, so that what was written since is not left to a copy that lacks it. When a handle needs room, and all that the log could free waits behind such blocks and nothing logs them, the journal is aborted.

### The order of the locks

A file's or directory's own lock, the handle, the locks of groups and of the superblock, a held buffer, the cache's locks, `j->lock`. A program that held a handle and wanted a file's lock could wait for one that holds the file and waits for room, which waits for the commit, which waits for the first program's handle.

The lock checker therefore knows an open handle as a lock (`jbd2_handle`), taken before `jbd2_start` waits and let go by `jbd2_stop`, and reports the wrong order at its first use. `jbd2_tx_may_wait` tells it of a wait for a commit. All journals on disks share one class, as in Linux, so a handle opened inside another volume's is reported too. A volume on a loop device has the class of its depth, since the loop's writes open handles on the volume below while its own is open.

### The log

The superblock names the first block of the log and the ID of the first transaction in it. A transaction is a run of blocks that ends with a commit block: descriptors, each a list of tags followed by a copy of the block each tag names, and revoke blocks, lists of blocks whose older copies must not be replayed. The next transaction has the next ID. The log goes round at the journal's end, over what older transactions left there, so it ends at the first block that is not a record of the ID expected.

A copy whose first word is the journal's magic would be taken for a record. It has that word as 0 in the log, and its tag says so.

### Three passes

1. **The end.** The records are read in order and the whole transactions counted. The one without a commit block is not replayed.
2. **The revokes and the targets.** The revokes are gathered in a table, sorted by block, with the last transaction that revoked each. Every tag is checked: its block is on the volume and is not the journal's. Up to here nothing is written.
3. **The copies.** Each goes to its place in the order of the log, unless its own transaction or a later one revoked the block. A block freed and given to a file would otherwise get its old metadata back.

Then come a flush, the superblock with an empty log, and a flush. The first flush keeps the superblock from reaching the disk before a block it says is in place. A replay cut at any write is therefore made again from the start, and ends in the same volume.

The next transaction gets an ID that no block of the log can hold: one past the first that was not whole, and past the one in the superblock when the log is empty. A commit block that an interrupted transaction left can then never end a new one.

No pass reads more blocks than the log has, whatever the records say, and the sort takes no longer for an order chosen to slow it.

### A wrong checksum

A block may be wrong since the disk damaged it, or since it is left over from an older use of the log, which is no fault. The replay judges as Linux's `do_one_pass` does:

| What is wrong | What follows it | Judgement |
|---|---|---|
| a descriptor or a revoke block | no commit block | the log ends before the transaction |
| | a commit block older than the one before it | the same |
| | any other commit block | an error, and nothing is written |
| a commit block | older than the one before it | the log ends before the transaction |
| | otherwise | an error, after the transactions before it are in place |
| a copy | | an error, after every other copy is in place |

A commit block of which the disk wrote only the first sector is right when its checksum is right with zeros after the fields.

After an error the journal is as it was, and the volume needs `e2fsck`, which replays the same blocks and then checks everything.

### Where it differs from Linux

* Linux writes wherever a tag points. Here a tag that leads off the volume or into the journal refuses the whole replay.
* Linux ends the log without a word at a block it cannot read while it computes the older commit checksum. Here that is an error, since whole transactions would be lost.
* Linux reads a revoked copy and fails when it cannot. Here it is not read.

### Memory

The tables are pages of 4 KiB under two levels of pages of pointers, since a kernel that has run for days has free pages and no long run of them. The caller bounds their number, for the maps of the journal's pieces and for the revokes each, so that a journal in many pieces leaves its revokes their room. One in more pieces, or with more revokes, than they hold is refused and left to `e2fsck`. The log is read 128 KiB at a time, or less when the heap has no such run.

## Limits

* `jbd2_open` refuses blocks of more than 4 KiB, a page.
* A commit writes its part of the log one request after the other, each a run of blocks, where Linux has many in flight. The file data before it, the checkpoint and a replay have several writes out at once.
* A journal with fast commits or asynchronous ones, with features it does not know or with more than one volume is refused whole, with the reason named, and nothing is written.
* A journal on another device is not looked for.

## Tests

`tests/host/jbd2_tx_hosttest.c` runs the handles and the revokes over a cache, a disk and a log of its own, and cuts the power at every write.

`tests/host/jbd2_commit_hosttest.c` runs the commit and the checkpoint over the real handles and the real replay on volumes that `mke2fs` made, and loses the power at each write and each flush.

`tests/host/jbd2_recover_hosttest.c` holds the replay against a model, against a disk that loses power or fails, and against `e2fsck`, and is the replay program that `tests/system/ext4/cuts.py` holds against `e2fsprogs` and Linux on volumes whose power was cut under Linux or under Rach2; `tests/fuzz/jbd2_recover_fuzz.c` gives it logs made to hurt. [The host tests' Readme](../../../tests/host/Readme.md) and [the fuzzers'](../../../tests/fuzz/Readme.md) say what each covers.
