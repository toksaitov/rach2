# How the fifteenth system was put together

The fifteenth system is a kernel alone, over the fourteenth, 9de589278 ([fourteenth.md](fourteenth.md)). It is `later/fifteenth`, closed at b3ce548b3 on 24 December 2026 at 07:19; times are UTC+6. A branch goes in when a second reader has said yes to it.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/file-attributes-read` 8cf6b02b5: a file's mode, owner, times and size change without the big lock on ext2, and the memory of a process is unmapped, protected and moved without it | loop s, 05:55, with one repair |
| `later/newest-image-row` f0189beeb: a block that others waited for is written once, with its newest state | loop d, 06:24 |
| `later/dgram-edge` bdbba0e64: the sender of a datagram is told of room when the message is freed | loop s, 07:02 |
| `later/mappings` f0c08c49d: files are mapped, faulted, cut and unmapped without the big lock | loop s, 07:14; two repairs, below |
| `later/memory-files` ebce47b86: each file in memory and each directory of a tmpfs has locks of its own | loop s, 07:14 |

The second one changes what is written to a disk: fewer writes of the same bytes, in the same order of what a power cut may find.

## Unmapping without the big lock

Until now a page of a process could go only under the big lock, so a call that copied to a buffer checked once that its pages were there and then stored. That check says nothing any more when another thread may unmap the page behind it. The copy now ends at a fault and says how far it came, and a type that stores by plain accesses is given a buffer of the kernel's.

A cut of a file must also find every address space that maps it. Each file keeps a list of them, and a walk of the list holds one space at a time. The reader found one way past it. A walk waits at a process that is in the middle of a fork, for the parent's lock. The fork puts the child on the list at the first free place, which may lie before the place where the walk stands, with copies of the parent's entries. The walk went on and never saw the child, which kept reading pages that were cut from the file, and that the kernel could give to someone else. f0c08c49d puts the child behind its parent. Forced, a cut of a file in memory during forks of 48 MiB with a free place in the list, 10 s each on four processors (loop a, #6927 at 07:10):

| | Forks with the cut inside | Pages read past the end |
|---|---:|---:|
| x86-64, before | 8,443 | 58,954 |
| i686, before | 6,223 | 42,910 |
| x86-64, repaired | 4,339 | 0 |
| i686, repaired | 3,481 | 0 |

## A walk that climbed out

A rename on a tmpfs changes the directories first and moves the walk sequence after, as on ext2, since an unlink there may give way for long. In between, the locks of the directories keep every lookup out. `tmpfs_lookup` took the lock for a name and not for `..`. So `openat2` with `RESOLVE_BENEATH`, which may not leave its directory, could stand in a directory that a rename had just moved elsewhere, take the new parent by `..`, climb on and open a file outside, and no count told it that anything had changed. c78199ceb takes the directory's lock for `..` too, as `ext2_lookup` always has.

The moment is some 100 ns wide. With a wait of 50 us put into it, 8 s on four processors:

| | Walks | Files opened outside |
|---|---:|---:|
| before | 723,683 | 1,368 |
| repaired | 701,009 | 0 |
| before, without the wait | 1,375,424 | 0 |

The first form of that test opened nothing and proved nothing: it looked for its file in the very directory the rename had moved to, whose lock the rename still held. The walk had to climb one directory further.

## Checks

Each ran once in guests of four processors with their disks in memory, on 1f04446ee, over which the closed head changes one sentence of a Readme.

| | |
|---|---|
| Three kernels link | yes |
| 10,145 paths, asked beside renames and at rest, on x86-64, i686 and the lock checker's | 0 wrong |
| Names and mounts raced, 15 rows, on the three; names on ext2, on two | right; 0 failed |
| Timers and sleeps raced, on two | none lost, no report |
| Writes and flushes of the two counted loads | 19 and 11; 4,634 and 2,193, where the fourteenth has 22 and 11; 4,668 and 2,193 |
| `runtime` of ext2cut, seed 6315 | passes, 6,151 power cuts |
| A cut during a fork, 20 rounds, on x86-64 | 0 pages read past the end |
| `ofdprobe` | passes |
| The host tests `mm`, `mmnotify`, `corefile`, `pipe_copy`, `pin`, `lockdep`, `unix`, `ext2_reserve`, `wait_queue` | pass |

Eight host tests do not compile at the closed head, since names and arguments that they model changed with the mappings and the files in memory: `tmpfs`, `filemap`, `open`, `procfs`, `i915_gem`, `devmap`, `zapspaces` and `paging`. 6fcc356ee and dd029e58c mend them for the next version. The mended tests, taken alone over the kernel of b3ce548b3, compiled and gave this:

* `open`, `procfs`, `i915_gem`, `devmap`, `devmap64`, `zapspaces` and `paging` pass.
* `filemap` failed in 3 checks and `tmpfs` in 10, each of which expected what the kernel did under the big lock: shared anonymous memory on the list of mappings, which its own table now counts; a cut of a page past the size of a file in memory, which only a disk file's table can hold; two waits of a judgement beside a change of the access list, where the change time now has a counted change of its own; and give-ways between the leaves of a freed file, where one now follows each leaf.
* 5280ee8f8 brings these rows to the kernel as it is, and both pass. Each of four breaks of the kernel's code makes them fail: no cut at a shrink, no cut of a disk file's page past the size, an access list changed without the count, and a released mapping left on the list.

The manager tried b365e23ec, the head before those two parts, on the LENOVO alone. A later start of Steam was drawn after 7.51 to 7.59 s, as on the fourteenth, and wrote 25.3 MiB up to its window in place of 36.9 (#6899 at 07:26).

The walk of the install, from the fourteenth's system, passed: `load` 2 s, `trial` 25 s, `commit` 113 s, `back` 26 s. It fails now on a stop over 10 s and on opens that keep the kernel's memory, the two faults that the walks of the twelfth, the thirteenth and the fourteenth had let through.

## The kernel and the system

The kernels, linked from 1f04446ee: x86-64 `e221e800f2f95772c46f0862bf80911fd5a670fd65cecbf3735efed76e3e41d3`, 5,049,296 bytes, i686 `6dc9a11cebaa1a6bba11f617554a7b7af65767da920df9537a945aece635db63`. [release-system.md](../92-apps/release-system.md) has the system and its twin.

`udmabuf(4)` changed, which is not among the system's sources, so a sentence of `nix/Readme.md` gives the system a path of its own: which generation a rollback leaves as the fallback. The fourteenth's scripts had that wrong at first, and the first check of an install would have refused them.
