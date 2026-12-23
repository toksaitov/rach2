# One walk of a path in place of two

Step 6 of [names.md](names.md): the cached walk, which takes no lock and gives up at what it cannot do, and the full walk, which then began again under the big lock, are one. `struct walk` (`rach2/sys/fs/vfs.c`) begins with reading alone, takes holds where it must sleep, and takes the big lock for the steps that need it and gives it back after them. It is on `later/one-walk`, e7bc88d46, over the seventh system 39723e030, and in no system yet. Written on 23 December 2026.

**It changes nothing in what is written to a disk, when or in what order.** The lists of writes of a small file (22 writes, 272 sectors, 11 flushes) and of a set-up (4,750, 44,704 and 2,088) are the seventh's to the last line. Its answers are the seventh's too: 0 wrong of 10,145 looks beside renames from an image root on three kernels, and the short race of names, binds, roots and unmounts, 15 rows of 15 on each.

## What it costs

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

## What comes next

The walk of `later/name-calls` has since got a loop of its own for the plain steps, compares a word of a name at a time, and reads the caller's own text. This walk needs all three before the two can be compared, and it meets that branch in 12 files. So it waits until the ninth system holds the names, and is joined there. It is offered when no row of the table is slower than in the system it would go into.
