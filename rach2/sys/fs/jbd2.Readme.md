# The journal

ext3 and ext4 write each change of their metadata to a journal, a file of the volume, before they write it to its place, so that a machine that lost power finds either all of a change or none. The format is that of Linux's jbd2. `jbd2_tx.c` and `jbd2_revoke.c` join the changes of a mounted volume into transactions. `jbd2_recover.c` replays such a journal at a mount: it finds the whole transactions in the log, copies their blocks to their places and marks the log empty. `crc32c.c` is the checksum the journal and ext4's metadata carry.

## Interfaces

### Changing a volume

`jbd2.h` has the contract of each function, the records and the order of the locks. A call that changes metadata does this:

1. It takes the locks of its files and directories, and holds no buffer.
2. `jbd2_start` opens a handle with room for the most blocks it may change and the most it may free.
3. For each change it holds the buffer, asks leave with `jbd2_access` before the first byte changes, makes the change, and says so with `jbd2_dirty`. Both name a range inside one block of the volume.
4. `jbd2_forget` frees a metadata block. `jbd2_data_add` names a range of a file that must be on the disk before the transaction commits.
5. `jbd2_stop` closes the handle. With `sync` set it asks for the commit and waits for nothing.

A call whose work has no bound asks for more with `jbd2_extend`, which gives it at once or refuses. When it is refused, the call brings the volume to a point where it is whole, closes its handle and opens the next.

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
* A block that is metadata again in the same transaction has its revoke taken back, since the log is about to get its new bytes. A revoke in an older transaction may stay, for it hides no copy of a younger one.
* Until the free is committed, a replay does need the older copy. When its bytes were not in their place yet, the transaction that has them therefore stays in `j->placing`, and the log's tail before it, until the transaction of the free is committed.

`jbd2_revoke.c` keeps the revokes of a transaction in pages, with a page of list heads that finds one, since a kernel that has run for days has free pages and no long run of them.

### Room

Two rules are kept when a handle opens, so that nothing has to be waited for later:

* **A transaction fits in the log and in the cache.** It takes at most a quarter of the journal, and at most half of the buffers the journal may keep, since the committing and the running one keep theirs at once. The journal asks for its share again at each new transaction (`bcache_journal_share`), since a third volume with a journal takes a part of it. The descriptors, the revoke blocks and the commit block count.
* **A commit finds its blocks of the log free.** A handle opens only when the free part of the log holds all that the running transaction may come to, and what the committing one has yet to take. A commit that had to wait for a checkpoint might wait for ever, since a block that a younger transaction has changed goes to its place only after that one's commit.

`jbd2_start` waits for both: it asks for the commit of a full transaction, or for free blocks of the log. A handle that is open may not wait for a commit, which waits for it, and so `jbd2_extend` never does.

A release of a long file changes more than one transaction holds. It runs in a handle of its own with the file noted as an orphan, and before each round asks `ext2_tx_room` for what the round may change. When the transaction has no room, that call ends the handle and opens the next in the same record. It never does so to a handle that another call has joined, since the opener's changes would be committed without the rest: it refuses, and names the fault in the kernel's log.

Each handle counts the blocks and revokes it has left. One that asks past them is refused with `-ENOSPC` and named in the kernel's log. A block changed without leave is a worse fault, since a commit may have been copying it: its bytes are dropped and the journal is aborted. A kernel built for the tests stops at either, so that the first call at fault is found.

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

The tables are pages of 4 KiB under two levels of pages of pointers, since a kernel that has run for days has free pages and no long run of them. The caller bounds their number. A journal in more pieces, or with more revokes, than they hold is refused and left to `e2fsck`. The log is read 128 KiB at a time, or less when the heap has no such run.

## Limits

* No journal is opened for writing yet: `jbd2_open` answers `-EOPNOTSUPP`, and the cache does the same when it is given a journal.
* A journal with fast commits or asynchronous ones, with features it does not know or with more than one volume is refused whole, with the reason named, and nothing is written.
* A journal on another device is not looked for.

## Tests

`tests/host/jbd2_tx_hosttest.c` runs the handles and the revokes over a cache, a disk and a log of its own, and cuts the power at every write.

`tests/host/jbd2_recover_hosttest.c` holds the replay against a model, against a disk that loses power or fails, and against `e2fsck`, and is the replay program that `tests/system/ext4/cuts.py` holds against `e2fsprogs` and Linux on volumes whose power was cut under Linux; `tests/fuzz/jbd2_recover_fuzz.c` gives it logs made to hurt. [The host tests' Readme](../../../tests/host/Readme.md) and [the fuzzers'](../../../tests/fuzz/Readme.md) say what each covers.
