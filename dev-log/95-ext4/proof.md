# The plan's table of proofs, held against what was run

[The plan](plan.md#the-proof) lists 19 proofs of ext4. This is each of them, clause by clause, with the run that proves it, as it stood on 25 December 2026 before the review. A clause counts as proven by a run whose output or report was read, and never by a case that exists. [Issue #7017](https://github.com/toksaitov/rach2/issues/7017) asked for it, and ran what no card had shown.

No run for this record found a fault of the driver. Two things are open, and neither can cost data:

* **The start of Steam on ext4, and what it writes.** The plan's figure is that none of six programs starts slower. [starts.md](starts.md) has the other five, Firefox, Chromium, VS Code, IDEA and Blender, with Thunar, the boot and the login, and none is slower. Steam in the guest needs a home into which it has loaded its client, and none is left on the testing host. The LENOVO's trial start can show it.
* **Each protection taken out on i686.** Only the lock order was forced with and without its protection on both architectures. The other protections were taken out one by one on x86-64 alone. On i686 the same tests pass with every protection in place.

A run is on x86-64 where nothing else is said. A case without a suite's name is one of `tests/run ext4cut`, whose loads Linux writes, or Rach2 with `rach2-` before the name; "both types" are ext3 and ext4 with the features `mke2fs` gives them. A host test is a file of `tests/host`.

## Cuts of our writes

* **At each write, the same files, the same bytes, `e2fsck -fn` clean:** on ext3 `rach2-ext3-runtime` with 6,000 cuts and 1,872 inside replays, and `packs`, `moves`, `places`, `commits`, `again` with 6,000 each, `last` and `closed` with 4,500 (#7003, up to 76cc90fea5). On ext4 `rach2-ext4-runtime` with 6,000 cuts and 1,973 inside replays, `packs` and `moves` with 6,000, `last` with 4,500, seven loads with 1,000 and 17 with 200 to 300 (#7005, d80a4020d5 to 3a7f6153ba). With blocks of 1 and 2 KiB, 28 loads of up to 400 cuts on both types and 7 on ext2, and 7 of them on i686 (#7004, 456ca373ab).
* **`e2fsck -E journal_only` replays one:** every cut of these.
* **Linux mounts one at a sample:** one cut in 50 of these.
* **Rach2 mounts one:** Rach2's replay ran at every cut, but as a program of the host, which has the code of `jbd2_recover.c` and none of the mount's. Since 8f4e519b16 a mount's replay goes through the buffer cache, and the end of the orphans was never the program's. So Rach2's kernel now mounts one cut in ten, and `e2fsck` and the judge read what it leaves. 28 loads with 300 to 500 cuts each, on both types and with blocks of 1, 2 and 4 KiB, passed; six of them on i686. They have files cut in half, files held open, freed blocks given out again, transactions of the largest size and first commits.

## What a cut may leave

`cuts.py` holds each replay against these rules by itself, and `ext3-faults` and `ext4-faults` show that it finds a replay or a disk with a fault built in.

* **The metadata is that of a whole number of transactions:** block by block, by the log of the writes, at every cut above.
* **What a sync answered for is there:** every synced file and name with its bytes, at every cut above, and in `rach2-ext3-last` and `rach2-ext4-last`, where the last of six files alone is synced.
* **Data written over old data and not synced is old or new by the block:** `ops` on both types, whose calls write over old records of synced files.
* **New data is there wherever the size and the map say so, and never another file's bytes:** all loads, whose records name their file; on a disk filled with an old file's bytes `tail`, `rest`, `writing`, `runs` and `stranger`.
* **Git:** `packs` and `commits`, with a real `git gc` and commits that make the names anew, on both types with up to 6,000 cuts.

## Cuts of Linux's writes

`ext3-runtime` and `ext4-runtime` with 6,000 cuts each, 4,116 more inside replays and 120 of each mounted by Linux, and the other loads with 300 each (#6988, 1206c58571). The replay alone had 3,200 cuts with 1,511 inside before, 180 of them with blocks of 1 KiB, and the older checksum of a commit (#6987). Rach2's kernel mounted a sample of `half`, `held`, `revoke` and `ops` of both types, `ops` with 1 KiB too, and of `ext4-ops` and `ext3-held` on i686.

## A cut during the replay

The writes of the replay are cut in turn in every case above, and the next replay ends in the same volume. `jbd2_recover_hosttest` cuts at each write and each flush of a replay in 11 formats of a journal. `ext2_journal_hosttest --replay-only` does it for the replay through the cache (8f4e519b16).

## The marks of a mount

* **A cut at each write of a mount, a first commit, a remount and an unmount:** `marks` on both types, 1,000 cuts each, and `ext2_journal_hosttest`, which stops at each of 829 moments and fails each of 260 writes and flushes (#6999, 9303423085). `rach2-ext3-mounts` and `rach2-ext4-mounts` fail each request of a mount with a replay, of an unmount and of a remount, on both architectures.
* **An abort:** `jbd2_commit_hosttest` aborts a journal at each of its writes and flushes and takes the power away at each one after it.
* **Linux finds every commit that was answered for:** at the cuts of `marks`, one in 50. After an abort nobody had looked. `rach2-ext3-fails` and `rach2-ext4-fails` now have Linux mount what each of the six failures left, as it stood after the unmount: it finds every file synced before, from 3 to 132 of them.

## A start after a cut

Cases of `tests/run nix-boot` but for the second. They had run on #7006, but for `starts_ext2`, whose last run was before the driver had a journal (#6990). All ran once more for this record on the merged branch, where the replay goes through the cache, and passed.

* **The nine starts:** `starts_ext2`, `starts_ext3` and `starts_ext4`, three each.
* **The installed system with all three volumes on ext4,** a journal to replay on the image, on `/data`, on the fallback's root, and on all three: the case `replay` of `nix-generations`, on #7006 alone.
* **The fallback on ext4 with `/data` on ext2, and back:** `starts_root4` and `starts_data4`, three cuts each.
* **An error bit and a failed replay go to `e2fsck`:** `faults_ext3` and `faults_ext4`, on `/data`, the image and the metal root, and `refused`. `faults_ext4` also forces the panic that a damaged root image could bring until 1f139a24b0.

* **A superblock torn between its two sectors,** as a disk with sectors of 512 bytes can leave it: the first new, the second, which has the checksum, old. Nobody had tried it before #7023. On copies of the made-up machine with all volumes on ext4 the superblock of `/data`, of the root image and of the fallback's root was torn, each with a journal to replay and without. The second sectors differed in the checksum alone. Our mount refuses such a volume with `ext2: refused: the superblock's checksum`, and Linux 6.18.67 with `invalid superblock checksum. Run e2fsck?`, both before the journal. None of the six starts came back by itself: `e2fsck -p` ended with status 8, and without a journal to replay nothing sent the machine to the check; `/data` or the image torn left it on the fallback or in recovery, and the fallback's root torn stopped the kernel. Since then the kernel, `init` and `bootctl` know the wrong checksum as a reason for the check, the fallback's root is mounted to read, and our `e2fsck -p` mends it. The end of `faults_ext4` tears all three at once, with journals to replay and without: both times the machine is back in its system with nobody there and every synced file.

## A disk that loses its cache

* **The writes since the last flush, in part and in another order:** every cut of the suite keeps them so.
* **Each of a checkpoint's two flushes left out:** `ext3-faults` and `ext4-faults` find both in Linux's logs. `jbd2_commit_hosttest` leaves out each of the four flushes of our commit and checkpoint and fails for each. In a log that Rach2 wrote the second one's loss shows nowhere, since our driver writes the freed part of the journal later than Linux.

## Revokes

`revoke` on both types with 1,000 cuts each, and with blocks of 1, 2 and 4 KiB (#7003 at 8de93d95ef, #7005, #7004). It frees a directory's block, a map's, which is a pointer block on ext3 and a leaf on ext4, an attribute's and a long link's, and has each made metadata again. The case is void unless the first transaction is still in the journal.

## The journal's edges

* **A full journal, its wrap and the largest transaction:** `full` and `largest` on both types and both architectures.
* **64-bit tags, each version of the checksum, a damaged block of each kind:** `jbd2_recover_hosttest` in 11 formats and `jbd2_commit_hosttest` in 9.

## Races and locks

* **The lock checker over every load:** 30 loads on ext4, 28 of them on i686 (#7005). On ext3 twelve had run; the other 15 have now, and 13 on i686. `commits` and `packs` bring the host's 64-bit git and run on x86-64 alone. No report. The mounts of the samples have run on it too, on both architectures.
* **A node's lock inside a handle,** for the 14 entries and four other ways: [lock-order.md](lock-order.md), with the right order and without, on both architectures.
* **A page fault in a write:** in `locks`, on both architectures.
* **Each other protection with and without:** the host tests of the journal, the cache, the names, the attributes, the writes, the extents and the groups each failed when a protection was taken out, in some 400 changed copies of the driver on the cards #6994 to #7005, on x86-64. For i686 the 16 host tests of the driver, the journal and the cache were built with `i686-elf-gcc` and musl and run once on the merged branch. They pass, but for one row that reads a message: on i686 it names a block past 2^32 by its low 32 bits, and the block is refused as it must be.

## Old bytes

`stranger` on a disk of old bytes, read by a second account during the writes and after each cut: 1,000 cuts on ext4, where two kernels with a fault built in were found (#7005), and 400 on ext3. `tail` and `rest` cut a truncation beside a commit and the rest of an unwritten block, on both types.

## A hostile disk

* **The fuzzers, 60 s each with right checksums:** `ext2`, `ext2_mount`, `ext2_orphan`, `ext4_extents`, `ext4_htree` and `jbd2_recover`, at the streams' meetings, on #7005, and once more on the merged branch with #7015. No fault.
* **One volume for each line of the table of checks:** `rach2-ext4-damage`, 66 volumes with checksums and 66 without, the checksums right behind each damage (#7004, 1389711aad). Four lines are rows of host tests: the checksum of the orphan file's block (`ext2_orphan_hosttest`), 0x8000 as the length of a written extent (`ext4_extents_hosttest`), names that share a hash over several blocks (`ext4_htree_hosttest`), and a removable disk that asks for a panic (`ext2_hosttest`). Attributes inside the inode are the seed `inside` of the fuzzer `ext2`.

## Errors of the disk

* **A failed write or flush** in the journal, in its superblock, in the data and in place, and a disk that is gone: the six kinds of `rach2-ext3-fails` and `rach2-ext4-fails`. Nothing is written in place after it. In a replay: `rach2-ext3-mounts` and `rach2-ext4-mounts`, on both architectures.
* **A disk pulled out:** sticks of ext3 and ext4 pulled during writes and plugged again (#7006, 60562e6a5e).

## Memory

* **Two journals one upon the other:** `upon` on both types, a volume in a file of another with memory short, and `bcache_journal_hosttest` with the cache full.
* **The disk almost full:** `ops-pressure` on both types, and on ext2 with 13,867 cuts (#7003).
* **All at once, with the cache's limit below a quarter of the journal:** nobody had run this. `rach2-ext3-tight` and `rach2-ext4-tight` do: 64 MiB of memory, two journals of 28 MiB one upon the other, the outer volume full. They passed with 400 cuts, on i686 with 100, and on the lock checker on both. A kernel that sizes a transaction by its journal alone stops there with `bcache: get: no free buffer`.

## High block numbers

`ext4-wide` and `rach2-ext4-wide`: a sparse volume of 20 TiB with files and swap files past block 2^32, which both systems read alike (#7005, 3762a57f8e). On i686 again on the merged branch.

## Volumes without a journal

`ext2cut`'s `runtime`: 6,052 cuts after the split at hour zero (b368ded17d), 6,028 at 76cc90fea5, 5,977 at 1ca29500b0, and 5,977 at 0fa94e6087, with several writes at once and the volume's own block in the cache. The other loads of that day are in [several-writes.md](several-writes.md#the-proof).

## Turns with Linux

* **Attributes and ACLs in the inode, groups never used:** the volumes of `ext3-trees`, `ext4-trees` and their `rach2-` forms, on both architectures, which one system fills and both read.
* **Directories of 65,000 and more:** `ext4-crowd` and `rach2-ext4-crowd`, 65,301 of them.
* **ext3 with and without a pulled plug:** `ext3-turns` and `ext3-pulled`, and the same for ext4 (d360c7a642), the pulled ones once more on the merged branch.
* **Mounted with a type and without:** six volumes, ext2, ext3 and ext4, the last two also with a journal to replay, and ext4 without a journal, by each of the three names, to write and to read, and by none as BusyBox's `mount` does it. Rach2 and Linux 6.12 refuse and take the same, but for two cases that Rach2 only reads: ext4 without a journal, which the plan leaves out, and ext3 mounted as ext2, whose journal that type does not write. Without a type Rach2 takes all as ext4, the first name in its `/proc/filesystems`, and Linux takes each by its own.

## The change of the volumes

The rehearsal passed whole on 6 GiB (#6989, #7009) and then at the full size of `/data`, 137 GiB with 1,474,282 names, on d360c7a642: the nine steps, the starts from ext4 among them, the way back, the steps again with 20 stops, and an upgrade. On 27 December the nine steps passed once more with the released kernel, recovery and programs, e5f180439a, with 111.7 GiB in use as on the LENOVO, and now with a whole check of the volume and of the root image after the trial start (#7272). [Its times](../../tools/lenovo/ext4move/Readme.md#results) are in the tools' Readme.

Partition 3 is no part of that change: the next release writes it whole as ext4, over ext2 and over ext4 alike, and a release over volumes of ext4 has been run (#7285). [What was run](move.md#partition-3) is in the steps of the move.

## What it costs

* **The starts:** [starts.md](starts.md), on ext2 before and after, and on ext2 and ext4 with one kernel, three rounds each (#7006, and #7023 for Chromium and Blender). The boot is faster on ext4, and Firefox, Chromium, VS Code, IDEA, Blender and Thunar start no slower. Steam is open, as said above.
* **`names-scale.c` and the mount after a cut:** [figures.md](figures.md), both goals met (#7015).
* **Small writes without the batch, and an `fsync` beside a copy:** [write-cost.md](write-cost.md) (#7003, #7012).
* **The writes of a start of Steam:** open too.

## What was found on the way

* `jbd2_tx_hosttest` had failed since 1e74b4ceb3, unseen, since nobody ran it after that commit: a row still wanted the driver to refuse the release of a block past 2^32, which a volume of ext4 has. The row was wrong and is corrected. All 19 host tests of the driver, the journal and the cache pass on the merged branch.
* The order of #7015's replay, its cache, its orphans' block and its checksum by the processor's instruction were read by a second reader, with no fault found.
