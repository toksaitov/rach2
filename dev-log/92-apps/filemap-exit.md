# A process's exit and the list of every file mapping

Task #6656, found by #6655's dry run of #6628's case 5. A process's exit released each of its file mappings in one hold of the big lock (`mm_reap`), and each release found its mapping by walking the one list of every file mapping in the system from its head (`filemap_release`, rach2/sys/mm/filemap.c). The hold grew as the exiting process's mappings times the mappings made after them: in QEMU, 285 ms on x86-64 for 2000 mappings older than 20000 others. Each mapping now keeps the link that points to it, and leaves the list through it without a walk, as Linux takes a region off its file's i_mmap tree without a search. On the fixed kernel the same exits take 1 ms or less, whatever the others, and none holds the lock 16 ms.

## Results

[`filemap-exit/mapsinit.c`](filemap-exit/mapsinit.c) is #6656's forced load, a C form of its `maps.py`, as the init of a 4 MiB KRFFS root: a victim maps a 4 KiB file of an ext2 disk K times, privately, a filler maps it N times, the victim first (old) or last (new), and the victim is killed with `bkl/long` emptied just before. [`filemap-exit/run.sh`](filemap-exit/run.sh) builds it, boots it under KVM on the testing host, four processors and 2 GiB, and the guest powers off at the end. Each kernel ran once, 2026-12-20 at 12:01 UTC+6. "Old" is the milestone head a35f38cce, "fixed" is this task's change on it; the hold is the one row of `bkl/long`, and its sampled PCs resolve to filemap.c:1490, the walk, under `vm_file_reap` and `mm_reap`.

| K | N | Victim | x86-64 old: exit, hold | x86-64 fixed | i686 old: exit, hold | i686 fixed |
|---|---|---|---|---|---|---|
| 1000 | 2500 | old | 0.017 s, 17.2 ms | 0.001 s, none | 0.009 s, none | 0.000 s, none |
| 1000 | 10000 | old | 0.062 s, 61.2 ms | 0.001 s, none | 0.034 s, 32.5 ms | 0.000 s, none |
| 1000 | 20000 | old | 0.128 s, 126.7 ms | 0.001 s, none | 0.065 s, 64.8 ms | 0.000 s, none |
| 2000 | 20000 | old | 0.287 s, 285.1 ms | 0.001 s, none | 0.130 s, 127.4 ms | 0.001 s, none |
| 1000 | 10000 | new | 0.002 s, none | 0.000 s, none | 0.001 s, none | 0.000 s, none |

"None" is no hold of 16 ms or more. The old kernel's holds are linear in K times N, 6 to 7 ms a million steps of the walk on x86-64 and 3.2 ms on i686, against #6655's 7 to 8 ms under its desktop's load.

Run it from a tree that has built the KRFFS tools and the ported musl for both architectures, naming it as TREE when it is not the script's own:

```
TREE=/path/to/built/tree sh dev-log/92-apps/filemap-exit/run.sh x86_64 build/x86_64/rach2/kernel build/tmp/6656/console.log
```

## The other walks

Three questions still walk the whole list, once a call, under the big lock: `filemap_holds`, which the KRFFS root's unlink, rename and release of an orphan ask beside a walk of every process's descriptors (`fd_node_holders`), and the loop device's `filemap_disk_shared_mapped` and `filemap_memory_shared_writable` at its setup. Each costs one step a mapping, some 0.3 ms at the 40,000 mappings #6656 reckons for the owner's desktop, and none runs once for each mapping of a process. They stay walks, since each guards a file system's data and an exact walk cannot drift as a count can. `filemap_shmem_cut`, a truncation's unmap of a mapped tmpfs file's pages, walks every address space's regions (`paging_zap_where`), not this list, and only when the file is mapped and loses a page.
