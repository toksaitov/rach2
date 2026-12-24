# What a call on a name costs beside Linux

The calls of a start of Steam that take a name, `open`, `stat`, `access` and `readlink`, and `close`, measured on 23 December 2026 from 39723e030 on, beside Linux 6.18. [names.md](names.md) has the design of the walk, [steam-start.md](steam-start.md) the whole start. The changes are on `later/name-calls` 52374e462, `later/heap-names` 9726de34d, both in the ninth system, and `later/unlocked-closes` a36c34f97, which is in none yet.

## Where the time went

By the samples of two starts on the LENOVO, 1,328 ms of kernel time in these calls a start, and by loads in a guest:

* **The bytes of the names, about 0.45 s.** The kernel read, scanned, hashed, compared and copied a name one byte at a time, up to six times a call. A name of the store has 45 bytes. It takes a machine word at a time now, as Linux does.
* **Names of `/sys` and `/dev`, 0.21 s.** They were in no name cache, and each walk took the big lock.
* **Waits for the big lock, about 0.13 s.**
* **The parent of an opened directory, 0.05 s,** walked a second time for inotify.
* **A name cache that was too small.** A start asks for some 35,000 names in turn; a guest with 6 GiB kept 24,448 and read 45,000 again at each start. It keeps one for each 64 KiB of memory now.

## What the changes gave

In a guest, ns for one call, warm:

| | Before | After | Linux |
|---|---:|---:|---:|
| `stat`, 2 names of 9 bytes | 229 | 176 | 220 |
| `stat`, 8 names of 45 bytes | 995 | 337 | 368 |
| `access`, 8 of 45 | 961 | 319 | 314 |
| `readlink`, 8 of 45 | 941 | 317 | 319 |
| `open` and `close`, 2 of 9 | 585 | 516 | 356 |
| `open` and `close`, 8 of 45 | 1,382 | 749 | 502 |
| `open` and `close` of a PCI device's `vendor` | 103,755 | 1,377 | 788 |

An `open` with its `close` by several processes at once, each on a processor of its own, the middle of 60 rounds:

| | 1 process | 4, own directories | 4, one directory |
|---|---:|---:|---:|
| a0165bb2c, the walk alone | 605 | 1,462 | 3,936 |
| d4801e162, with lists and counts for each processor | 568 | 923 | 937 |
| 9f03c6624, with free blocks of the heap for each processor | 590 | 616 | 707 |
| Linux | 454 | 429 | 529 |

`later/unlocked-closes` brings the closes that take the big lock from 8,586 to 408 a start.

## What is left

Some 17,000 walks a start still go the full way under the big lock, 60 ms in a guest, nearly all of them in `/proc`: 7,266 opens, 5,370 `readlink`, 2,550 `stat`. The cached walk does not enter `/proc`.

## The programs

Each runs as process 1 of a guest and powers it off. `timers-graphics/build.sh OUT SOURCE` builds one, and `writes/names-scale.sh` shows how such a guest is started. `copy.c` and `c32.c` need no library: the cross-compiler builds them with `-nostdlib -ffreestanding`.

For the time of a call:

* `deep.c`: by the number of a path's names and by their length.
* `many.c`: over many names in turn, from the plain root and from a container's.
* `name-calls.c`: the kinds of name in `/proc`, `/sys` and `/dev` that a start asks for, each with its number in a start.
* `four.c`: one, two and four processes at once.
* `c32.c`: a 32-bit and a 64-bit program of one source.

For the answers, which two kernels must give alike:

* `trees.c`: random paths through a tree of every kind of file, then the same names while others rename them.
* `answers.c`: every name below `/sys` and `/dev`, by links, `..`, binds and descriptors. `tables.c`: names there that come and go.
* `gone.c` and `moves.c`: the names of open descriptors whose files are removed or move.
* `locks.c`: when a close lets go of a file's locks. `mnts.c`: when a mount is busy, and that it leaves.
* `dirs.c`: what inotify says of the opens of directories. `copy.c`: a string at each place of a word and at a page's end.
* `ends.c`: closes on tmpfs, `/proc`, `/sys` and `/dev` by four processes at once. `m3r.c`: removed roots, remounts and the listing of `/proc`, for `later/name-changes`.

For a rare fault, forced in a throwaway checkout, `TREE`, that is built after:

* `force-put.py TREE`: the last hold of a node of `/sys` or `/dev` put beside a walk that takes one, under `synput.c`. With `old` the put is the one of two steps, which fails.
* `force-heap.py TREE`: an interrupt and an emptying in each window of the heap's free blocks.
* `force-stop.py TREE`: the power-off beside a processor in the heap's purge.

The scripts change sources by their text and stop when a text has changed since.
