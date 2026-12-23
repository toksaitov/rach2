# One walk of a path in place of two

Step 6 of [names.md](names.md): the cached walk, which takes no lock and gives up at what it cannot do, and the full walk, which then began again under the big lock, are one. `struct walk` (`rach2/sys/fs/vfs.c`) begins with reading alone, takes holds where it must sleep, and takes the big lock for the steps that need it and gives it back after them. It was written on `later/one-walk`, e7bc88d46, over the seventh system 39723e030, and is now `later/one-walk-ninth`, 644ea53d7, over the closed ninth f8c7f7197. It is in no system yet. Written on 23 and 24 December 2026.

**It changes nothing in what is written to a disk, when or in what order.** The lists of writes of a small file (22 writes, 272 sectors, 11 flushes) and of a set-up (4,750, 44,704 and 2,088) are the seventh's to the last line. Its answers are the seventh's too: 0 wrong of 10,145 looks beside renames from an image root on three kernels, and the short race of names, binds, roots and unmounts, 15 rows of 15 on each.

## What it cost over the seventh

Nanoseconds a call, one thread, x86-64. A figure is the mean of three placements of the kernel, each the least of three runs.

| | ext2 root: seventh | one walk | | RAM image's root: seventh | one walk | |
|---|---:|---:|---:|---:|---:|---:|
| `open` and `close` | 558 | 557 | -0.3% | 1,771 | 1,823 | +3.0% |
| `stat` | 227 | 228 | +0.5% | 1,016 | 1,057 | +4.0% |
| `fstatat` | 182 | 180 | -1.2% | 1,280 | 1,306 | +2.1% |
| `stat` of a deep path | 324 | 325 | +0.4% | 1,593 | 1,646 | +3.4% |
| `stat` through a link | 312 | 321 | +2.9% | 540 | 505 | -6.5% |
| `stat` in tmpfs | 268 | 275 | +2.5% | 351 | 323 | -8.0% |
| `stat` in `/proc` | 1,233 | 1,268 | +2.9% | 1,367 | 1,423 | +4.1% |
| `stat` of a missing name | 165 | 167 | +1.7% | 688 | 673 | -2.2% |
| `access` | 203 | 206 | +1.5% | 1,028 | 1,028 | 0.0% |

`one-walk/walk-times.c` makes the calls and `one-walk/compare.py` the table.

* **On a disk's root the plain calls cost what they did.** On a RAM image's root, whose names are read under the big lock and the root's namespace lock, `open` and `stat` are 3 to 4% slower, though a `stat` there runs 20,631 instructions against 21,259. Where the time goes is not known.
* **The placement of a kernel's functions moves these times by some 3%.** One link in place of another turned the sign of a row. So one kernel beside another proves nothing below that, and each is built three times, with its functions at 16, 32 and 64 bytes.

## What had made it slow

The first form took 283 ns for a `stat` on ext2 against 241. The first table said the opposite: its kernel "before" was not the seventh but 429f6d2d0, from before the step of tmpfs, whose gain it showed as this one's. **A table names the commit of both its kernels, and the one before is the one the work is cut from.**

| What cost | Its cure |
|---|---|
| The name of each step was copied from one record to another. | It stays in the walk's record (ddb6e4dc3). |
| An absolute path in a mount namespace whose number is above 31 took the big lock. | Every namespace walks without it (418411b5d). |
| A `stat` on a RAM image's root walked twice: the walk gave up at the end, where the attributes are read under the namespace lock. 1,671 ns. | The one walk ends there with that lock (87e22fb28). 1,043 ns. |
| Each step under the big lock asked every name the walk had read whether it had changed. | A step asks by the one sequence, and the answer in full (87e22fb28, e7bc88d46). |

## Over the ninth

The ninth's walk without the lock has a loop of its own for the plain steps, compares a name a word at a time and reads the caller's own text. The one walk has all three now: `walk_plain` takes every step on a directory whose names the name cache or a tmpfs keeps, the last name, a known absence and the way into a mount among them. A path that meets a table of `/sys` or `/dev` goes on in the same walk (`walk_tables`), and one walk under the big lock is left for the types that need it.

Nanoseconds a call, one thread, x86-64, the mean of three placements, four rounds, on a busy host that moves a row by some 5%:

| | ext2 root: ninth | one walk | | RAM image's root: ninth | one walk | |
|---|---:|---:|---:|---:|---:|---:|
| `open` and `close` | 603 | 618 | +2.5% | 1,938 | 1,977 | +2.0% |
| `stat` | 253 | 243 | -4.1% | 1,171 | 1,146 | -2.2% |
| `fstatat` | 192 | 172 | -10.4% | 1,399 | 1,413 | +1.1% |
| `stat` of a deep path | 307 | 298 | -2.8% | 1,843 | 1,752 | -5.0% |
| `stat` through a link | 376 | 375 | 0.0% | 605 | 540 | -10.6% |
| `stat` in tmpfs | 279 | 308 | +10.7% | 320 | 349 | +9.0% |
| `stat` in `/proc` | 1,442 | 1,440 | -0.1% | 1,551 | 1,544 | -0.5% |
| `stat` of a missing name | 172 | 157 | -8.7% | 788 | 697 | -11.6% |
| `access` | 217 | 206 | -5.3% | 1,164 | 1,117 | -4.0% |

**The row of tmpfs is slower, and no single place costs it.** What every walk has, its beginning and its end, takes some 20 ns more than in the ninth. Names on ext2 earn that back and names on a tmpfs do not.

* A `stat` of the working directory runs fewer instructions, 4,490 against 4,805, and 5 locked ones against 9.
* The kernel's own profile of a `stat` of `/t/d/f`, on a RAM image's root, gave 351 ns for the ninth and 397 for the one walk. Three repeats at the walk's beginning were half of that: the root was read twice, the path of a `stat` was asked twice whether it is a page, and a text that nobody records was gone through letter by letter. Without them it is 375. The rest is spread over the walk's functions, 1 to 5 ns in each.

**One kind of answer differs from the ninth's, and it is Linux's now:** a path that goes on past a file of `/sys` or `/dev` with `..`, as `/dev/null/..`, is ENOTDIR. The ninth went on by the text. `one-walk/answers.c` asks 15 calls about each of 39,156 paths, on a tmpfs, an ext2 volume, `/sys`, `/dev` and `/proc`, as root and as a user, and no other answer differs. It found one fault of the first join: `/dev/none/x` was ENOTDIR and is ENOENT again.
