# Two walks that make a large memory file slow

[Issue #6511](https://github.com/toksaitov/rach2/issues/6511) asked why `machine.d3d-vkd3d.2` gave no result within its 900 s in the full run. One vkd3d-proton test of the part, `test_uav_clear_exhaustive_descriptors`, took 900 s on Rach2 and takes 114 s on Debian. Two walks in our kernel took most of that time, and the last release has them too. The first is repaired on `milestone/92-apps-rdpfix`, which brings the test to some 200 s; the second remains.

## What was measured

The test ran alone on the testing host on 2026-12-18, in a KVM guest of 8 processors and 8 GiB at nice 19, with other loops' guests beside it, once on each of our kernels and one after the other. It passed each time with Linux's 200,721 checks. Debian's time is from its reference guest on the same host that night.

| Kernel | Time | Host's load |
| --- | --- | --- |
| 6c6781d23a, the last release | 850 s | 31 to 46 |
| 524fbbc73e, the full run's | 903 s | 30 to 65 |
| Debian | 114 s | 25 to 70 |

One run of each does not tell 850 from 903.

Every 15 s a sampler read the call chain of each processor. On the full run's kernel 35 of 61 samples had a processor in the first walk and 17 in the second, with the others nearly all idle. On the last release's it was 36 and 13 of 58.

lavapipe keeps its memory in one file in memory. For each block it makes the file longer and maps the block. Read every 5 s for a minute, the file only grew, from 1.18 to 1.33 GB. The process had 90,000 regions on average and 131,000 at most.

## The first walk: a file that grows

`shmem_truncate` (`rach2/sys/mm/shmem.c`) calls `filemap_shmem_cut`, which looks at every region of every process for pages past the file's new end. It does so when the file gets shorter, and also when `keep < sh->npages`. `npages` is the reach of the file's table, which grows by whole leaves ahead of the size, so nearly every growth of a mapped file meets that condition, with no page there to unmap.

`zap_walks`, the kernel's count of these walks, read 135,096 at the end, some 200 a second, and stood still after the first 640 s of the test.

**The repair**, [#6570](https://github.com/toksaitov/rach2/issues/6570): `shmem_truncate` walks only when the file gets shorter or its table holds a page past the new end, which a read-around from the disk can put there (`holds_from`). It touches every change of a memory file's length, tmpfs among them.

With it the test ran twice on 2026-12-19, as above but on the prepare copy's GNU disk of 2026-12-18 and a host's load of 19 at the first's start: 220 s and 199 s, each with Linux's 200,721 checks, and `zap_walks` read 0 at the end of the second. `guest.default.mapmusl`, `memfdmusl` and `truncmusl` passed on i686 and x86-64.

## The second walk: a mapping that goes

`filemap_release` (`rach2/sys/mm/filemap.c`) takes a mapping off the one list of all mappings, `maps`. The list is singly linked and a new mapping goes to its front, so the release of an old one passes every newer one first. The last 280 s of the test went there.

**The change:** give `struct filemap` a link back to the pointer that names it, so that it leaves the list in one step. A field, and a few lines where a mapping joins the list and where it leaves.

With the first walk gone the test takes 199 to 220 s, against Debian's 114 s, so the second walk costs less than the 280 s its samples suggested; how much is not measured.

Linux needs neither walk. It keeps each file's regions in a tree of the file's own (`i_mmap`).

## Until then

`machine.d3d-vkd3d.2` counts each test that ends as progress, as the parts on Venus do, and its gap starts at 30 minutes. After the repair both can go back to the other parts' values.

## Proof for the repair

The same test beside Debian's, and `zap_walks` at its end. A file that gets shorter under a mapping must still lose its pages, which the `private` row of `machine.d3d` checks on tmpfs and ext2.
