# The write-back walk over every address space

[Issue #6666](https://github.com/toksaitov/rach2/issues/6666): in case 2 of loop s's run 1 on [#6658](https://github.com/toksaitov/rach2/issues/6658), at the milestone head 9a4e3922d, the writeback thread held the big lock 8,728,746 us, and the guest answered no ping for 8.74 s. The hold's stack was `dshare_span_match` < `walk_where` < `paging_wrprotect_where` < `dshare_write_word` < `dshare_pass` < `dshare_sync` < `filemap_sync_all` < `flusher_main`. This is why the walk was long, the fix, and the forced load that shows both.

## Why the walk was long

* Before the write of each word of 32 dirty pages of a file that shared mappings map, `dshare_write_word` took write access from every entry that mapped them (`paging_wrprotect_where`). The walk went over every thread's record on the process list and called the match on every region of every address space, whether or not the space mapped the file. Its cost was the whole system's count of regions, paid once for every 32 dirty pages.
* The profile of the 8.73 s hold had 549 ticks in `dshare_span_match` called from `walk_where`, 77 at `walk_where`'s load of the next record and 28 in `up_write` of a space's lock; 36 were in the ext2 writes under `dshare_write_bytes`. The hold was the walk, word after word.
* A pass held the lock across its words. A word's writes let the lock go only when they sleep, and they do not when their buffers are in the cache. Between words the pass gave the lock up only to a processor already spinning for it (`sched_service_point`, `bkl_yield`). Nothing bounded a hold by time.
* The forced load below took the same stack on the kernel of 9a4e3922d (its x86-64 kernel's SHA-256 begins 1dace2c65539, as loop s's did): the flusher held the lock 6.0 s in all to write 512 MiB of a shared mapping, about 1.5 ms a word, with 100 spaces of 513 regions each. Holds reached 1.72 s, and ping went 1.74 s without a reply, when the flusher's pass and fsync's pass over the same file met.

## The fix

The commits are named as they are on the milestone branch.

* 426a8df74: a disk file's record keeps the list of the address spaces that may hold writable entries of its pages (`struct dshare`'s `spaces`, the region file's `wb_spaces`), as Linux's write-back cleans a folio through its reverse map (`folio_mkclean`) and does not walk every process. A store's fault adds its space before `mkwrite` marks a page (`spaces_join` in `shared_fault` and `shared_mkwrite`), and a fork adds the child (`paging_spaces_fork`), so a space that may hold a writable entry is on the list. `paging_wrprotect_spaces` walks only the list, takes each space's lock to write as before and moves its count of zaps, and drops a space with no region of the file. A space that maps the file and never stores to it, as case 2's workers map their files, is never walked.
* The pass lets the big lock go between words once it has held it 2 ms (`bkl_mem_break` in `dshare_pass`), as the kernel's other long walks do (`pressure.c`, `i915_gem_shrinker.c`), whether or not another processor has claimed it.
* 980af13f9: a walk of spaces that starts over after a wait for a space's lock, which takes it without sleeping when the holder let go by then, lets the big lock go first once it has held it 2 ms (`walk_again`), in the truncation and device walks too.
* 57c4cdc43: the pass also lets the lock go between a word's page writes after 2 ms (`dshare_write_word`): on the fixed kernel the walk no longer costs, and one word's 32 writes through ext2's batch took 20.9 ms in the flusher and 31.5 ms in sync(2) (`ext2_writeback_fit`, `writeback_fetch`). The file's lock is held throughout, so a truncation and every new mark wait, as they do across the sleeps those writes already make.

The paging host test's race rows run the real walk of the list from a hook of the page-table lock: a store's fault joins the list before its mark, `install_entry` and `shared_mkwrite` refuse after a walk between the mark and the entry, a space that maps the file and never stored to it is left alone, and a space with no region of the file leaves the list. With the join in `shared_fault` taken out, five rows fail.

## The forced load

[`writeback-spaces/run.sh`](writeback-spaces/run.sh) boots a root of one static program under KVM with four processors and 2 GiB, on a fresh ext2 disk of 512 MiB, with a tap in a network namespace of the user's, and pings the guest every 50 ms from the boot to its power-off. [`wsinit.c`](writeback-spaces/wsinit.c) forks 100 processes, each mapping 256 pages of a 1 MiB file shared and read-only through a descriptor open for writing, as case 2's fill maps its files, each its own region between pages of an anonymous area. It then dirties a 128 MiB shared mapping of another file and traces the big lock's holds: every thread's through an fsync, the writeback thread's through four rounds in which the flusher writes the mapping and it is dirtied again, and every thread's through a sync(2). Last, it unmounts and mounts the volume and reads the file back. Each is built with `muslgcc -std=c99 -O2 -static` for the architecture and staged as `/sbin/init` of a 4 MiB KRFFS root.

Old is the task's base, df2c4db0e, whose kernel source is 9a4e3922d's (SHA-256 1dace2c65539 for x86-64, 0cfde15d9c18 for i686). New is 57c4cdc43, the fix with the bound between page writes (4dd502bacec4 and a6f1fe6ceaf6). Times are the longest hold in each window, in ms, and ping's longest time without a reply, in s.

| Kernel | fsync, every thread | Flusher's rounds, the writeback thread | sync(2), every thread | The writeback thread's holds in its rounds | Ping's longest gap | Pages read back bad |
|---|---:|---:|---:|---|---:|---:|
| x86-64 old, first run | 8.4 | 12.5 | 10.7 | 1,211, 1.50 s (one round) | 0.083 | 0 of 32,768 |
| x86-64 old | 1,716.7, the writeback thread | 35.0 | 18.8 | 4,579, 6.04 s | 1.737 | 0 |
| x86-64 new, no bound between pages | 20.9, the writeback thread | 7.2 | 31.5 | 4,847, 1.08 s | 0.072 | 0 |
| x86-64 new | 0.51 | 2.6 | 0.57 | 4,767, 0.94 s | 0.065 | 0 |
| i686 old | 8.5 | 36.1 | 6.2 | 4,975, 6.04 s | 0.080 | 0 |
| i686 old, second run | 8.4 | 8.0 | 11.5 | 4,865, 6.79 s | 0.694 | 0 |
| i686 new | 2.6 | 0.64 | 0.58 | 4,828, 1.35 s | 0.162 | 0 |
| i686 new, second run | 39.1, fsync's thread | 4.1 | 0.56 | 4,802, 1.49 s | 1.015 | 0 |

* The x86-64 first run's wsinit dirtied the mapping once and waited 15 s for the flusher; the rounds came after it.
* In the old runs every sampled hold of 16 ms or more in the write-back was in the walk: `dshare_span_match` and `vm_next` under `walk_where`, from `filemap_sync_all` and from fsync's `sync_entry`. In the 1.72 s run, the writeback thread's and fsync's holds of 0.64 to 1.72 s alternated for the 19.8 s of the fsync.
* The new kernels had no hold of 16 ms or more in a pass. The 39.1 ms hold was fsync's thread in ext2's fetch of a block (`writeback_fetch`, `ext2_volume_fetch`, `bcache_wait_unheld`), sampled as interrupts came back on with no tick for its whole age. In the i686 new first run the writeback thread was sampled at 27 to 79 ms in the first fill, waiting for the file's lock in `wq_wait`, also with no tick for its whole age.
* The mapped-file case of the ext2 suite, `machine.ext2.probe-mapmusl`, passed on both architectures at the new kernel: mapmusl's rows on an ext2 root, among them a store through a shared mapping written back by msync and sync(2).

## Left

* On i686, two runs went 0.69 s (old) and 1.02 s (new) without a ping reply while 128 MiB was written back, and neither had a hold of the big lock of 16 ms or more in that window: in the new run it came in the sync(2), whose longest hold was 0.56 ms. An almost idle i686 guest's longest gap was 0.12 s, and no x86-64 run's passed 0.083 s but the old kernel's 1.74 s. The 39.1 ms sample above shows a processor kept from interrupts in ext2's fetch of a block; the cause of the gaps is not traced here, and they are not the walk.
* Case 4 of the memory list's acceptance checks anonymous, shared anonymous, memfd, tmpfs and SysV pages (`map_kinds` in `memload.c`), none of them a disk file's shared mapping, the only kind whose write-back this changes, so it was not run for this change.

## Use

From a worktree whose kernels are built, with the roots in `build/tmp/6666`:

```
for A in x86_64 i686; do
  ARCH=$A RACH2_ARCH=$A vendor/musl/muslgcc -std=c99 -O2 -static -o build/tmp/6666/wsinit-$A dev-log/92-apps/writeback-spaces/wsinit.c
  printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\n' $PWD/build/tmp/6666/wsinit-$A > build/tmp/6666/root-$A.manifest
  dd if=/dev/zero of=build/tmp/6666/root-$A.img bs=1M count=4
  build/krffs/mkfs.krffs build/tmp/6666/root-$A.img
  build/krffs/stageimage.krffs build/tmp/6666/root-$A.manifest build/tmp/6666/root-$A.img
done
/usr/local/libexec/rach2/etude-launch legacy sh dev-log/92-apps/writeback-spaces/run.sh build/x86_64/rach2/kernel x86_64 build/tmp/6666/new-x86_64 ws.spaces=100 ws.regions=256 ws.mib=128
/usr/local/libexec/rach2/etude-launch legacy sh dev-log/92-apps/writeback-spaces/run.sh build/rach2/kernel i686 build/tmp/6666/new-i686 ws.spaces=100 ws.regions=256 ws.mib=128
```

The trace's buffer is one piece of 20 MiB of the kernel's heap of 256 MiB, which wsinit takes before the load; 200 spaces of 256 regions left too little of the heap for it.
