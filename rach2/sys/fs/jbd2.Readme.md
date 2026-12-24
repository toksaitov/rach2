# The journal

ext3 and ext4 write each change of their metadata to a journal, a file of the volume, before they write it to its place, so that a machine that lost power finds either all of a change or none. The format is that of Linux's jbd2. `jbd2_recover.c` replays such a journal at a mount: it finds the whole transactions in the log, copies their blocks to their places and marks the log empty. `crc32c.c` is the checksum the journal and ext4's metadata carry.

## Interfaces

`jbd2_recover.h` has the format on the disk and the contract of each function. The replay knows no buffer cache and no inode in memory: its caller gives a function that reads blocks of the volume, one that writes a block, one that flushes, and the bounds of the volume, and says what the disk says of the journal's inode. The mount and the host's tests therefore run the same code.

* `jbd2_log_open` finds and judges the blocks of the journal, and `jbd2_log_block` and `jbd2_log_holds` look one up by its place in the file and on the volume.
* `jbd2_super_read` reads and judges the journal's superblock, and `jbd2_super_tail` stores where the log begins.
* `jbd2_recover` replays the log, or throws it away when the volume's flags say that it is out of date.
* `jbd2_mount_choice` says which of the two a mount does, or that it is refused.

## Design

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

* A journal with fast commits or asynchronous ones, with features it does not know or with more than one volume is refused whole, with the reason named, and nothing is written.
* A journal on another device is not looked for.

## Tests

`tests/host/jbd2_recover_hosttest.c` holds the replay against a model, against a disk that loses power or fails, and against `e2fsck`, and is the replay program that `tests/system/ext4/cuts.py` holds against `e2fsprogs` and Linux on volumes whose power was cut under Linux; `tests/fuzz/jbd2_recover_fuzz.c` gives it logs made to hurt. [The host tests' Readme](../../../tests/host/Readme.md) and [the fuzzers'](../../../tests/fuzz/Readme.md) say what each covers.
