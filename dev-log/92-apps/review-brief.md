# Codex's review of milestone 92: the brief

Card #6670 made this brief at `2e44297c7`, the head of `milestone/92-apps-rdpfix` on 2026-12-20 at 16:50 (UTC+6), from `git log`, `git diff` and the cards of GitHub milestone 30. It judges no code. It says where the range's work lies, what each area changed and why, and what to read first. A later head adds what [Not merged at this head](#not-merged-at-this-head) lists.

## The range

* `git merge-base origin/master origin/milestone/92-apps-rdpfix` is `e822c8906`. From there to `2e44297c7` are 466 commits: 465 of work and `c5a8fbb12`, the merge of master on 19 December. They change 525 files, adding 72,303 lines and removing 2,680.
* Read the diff from the merge base, `git diff origin/master...HEAD` or `git diff e822c8906 HEAD`. A diff of `origin/master` against the head also shows master's seven commits below, as removals.
* Master holds seven commits the branch lacks, all process fixes: b6e67f053, aa696701a, 2cd517790, 03291ddbe, fccb52cd0, 86bb6a34f and 876481879. They change `AGENTS.md`, `.agents/skills/machine/SKILL.md`, `tools/Readme.md` and `tools/flow/{board,lenovo_lock,machine_key,release}.sh`, none of them code the branch changes, and `git merge-tree` merges master into the head without a conflict. The branch changes one process file itself: 26c30bc55 rewrites a comment of `tools/flow/release.sh` to say that root of the new system takes the team's keys.
* The release of 19 December owes a review of `225f84568c..e9fa873865`, 37 commits that master took without one (`owed.md`). A diff from `origin/master` leaves them out. It also leaves out `4c5fbb5dd` (#6581), the installed desktop's volume, brightness and power keys in `nix/desktop/default.nix`, which went to master at 10:29 that day. With @BASE@ `225f84568c` the review takes in both, and with them master's two records and six process commits of that day. [Owed from the release of 19 December](#owed-from-the-release-of-19-december) lists them by area.
* `owed.md` does not list the fix-up of 2026-12-14. The plan had the review of 16 and 17 December take it in (`plan-final-2026-12-16.md`, "A shorter end").
* One commit, d54d3b54b (#6584), changes 68 files, +3,096 -388, across memory, the file systems, the drivers and the scheduler. It is the base of most later memory work; read it whole once.

## Not merged at this head

Open cards whose branches on origin held code at the time of writing:

* #6663, `task/6663`: native command queuing on an AHCI disk, up to eight reads and writes that owe no flush at once, and the failure of a queued command, ended with EIO when the device's log names it and by a port reset otherwise. `rach2/sys/block/ahci.{c,h}`, the AHCI host test and the block Readme; 14 files, +1,477 -122. This is the AHCI queue among the data-safety changes: read it first once it merges. Its test is #6664's `ahcisafe` suite, already merged (area I), and #6669 soaks it.
* #6665, `task/6665`: root's faults stop at the reserve as any process's, and the file lists give only their share of a batch while swap takes pages. `rach2/sys/mm/pressure.c` and its documents; 15 files.
* #6667, `task/6667`: each batch of reclaim divided between file pages, the caches and the anonymous lists by Linux's get_scan_count. 9 files.
* #6668, `task/6668`: the timer held off after three timer interrupts in a row that end past its next expiry. 6 files.
* #6628 and #6632 add records, the rehearsal's `dev-log/92-apps/lenovo-swap/install.py` and changes to `tools/lenovo/memaccept/`, and no kernel code.

## Read first

Data safety and the file systems, in this order. The letters name the [areas](#the-areas).

1. The AHCI queue. Not in the range at this head; see #6663 above.
2. Swap's pages (A, B). Swap is new in this range. A page that goes to swap must come back whole to every mapping that names it, and to no other.
   * f5b0683aa (#6659): a page read back from swap was mapped writable while another mapping held its frame, so a child's write after a fork reached its parent's page. It is mapped writable now only when no other mapping holds the frame. Record: `swapin-shared-frame.md`.
   * The slot counts and swapoff. d03df7b2a settles a slot's count once, where a second settle wrapped the area's count. a69e986b5 numbers swapoff's passes across calls. 2a8f3f357 frees the slot of a page reclaim could not unmap. 6be6562da and 1c7a1983c make a swapoff without room fail with ENOMEM and keep every page. 6eeba532c, 31b5e42e1, 9cbaee5b8 and 42c28e860 let swapoff give the big lock up between pages and leaf tables, so its walk must hold after each give-way.
   * The writer's runs. ce1abf493 lets one write cross up to 8 spare slots between two pages, writing zeroes there; a slot is spare when it is free, named by no entry, or held by the zswap pool, which writes its page back to the slot before letting it go. 0deeabb74 lets one write span 256 slots. ab3b3b6d0 and b983eeb6b change how the writer counts and waits.
   * e3eb31cfe: swap's writes carry `BLOCK_REQ_VOLATILE`, go without a flush, and go through `write_cached` on a fault-safe disk. Nothing but swap may carry the flag.
   * Shared memory, tmpfs and memfd pages in swap: ad0840ae5, ab015c345, 45d777dc3. The zswap pool, f6292de47, and its LZ4 decompressor, 1aa19f892, which its subject calls safe: it must refuse a corrupt block without reading or writing outside its buffers.
   * Encryption: ac552a5d1 (AES-256, XTS-AES-256, AES-NI, self-tests), aa1261970 (each area's key, made at swapon, kept in memory and wiped at swapoff; the tweak is the sector), 959849857 (the key schedule wiped through a volatile pointer).
3. The write-back of shared file mappings (A).
   * 426a8df74 (#6666) write-protects a shared file's pages for write-back through the file's list of the spaces that stored to it, in place of every process. A space missing from the list keeps a writable entry, and its later stores escape the next write-back. 980af13f9, 57c4cdc43 and a87ba72eb let the big lock go within the pass. Records: `writeback-spaces.md`, `writeback-holds.md`.
   * 9ef4768b6 drops a written range of the file cache by looking its pages up when the range is shorter than the file's list.
   * bd0e30cbd keeps a mapped page dirty after a refused write-back and records no ENOMEM for later syncs. 2d31cd9e0 documents the ENOMEM in brk(2) and sync(2).
   * 9ca7cfeb8 (#6588, #6596) reclaims the clean pages of ext2 files' private and shared mappings and has the flusher write the dirty ones reclaim meets.
4. ext2 and the buffer cache (C).
   * 6a7b9eb8f, 07e397a4e and 7a49d845e (#6617, #6619, #6623): a buffer the cache refuses under memory pressure is waited for. It was read as a failed read or a fault of the volume, or failed as a write, and made ext2 read-only.
   * 48243eaa7 (#6627): the check of an unclean volume at mount waits for memory, until SIGKILL ends it with EINTR, instead of mounting the volume read-only unchecked. 981f6b06f: `fat_walk_bytes` wrapped for a count near 2^32, an ext2 volume's block count, and sized the check's walk bitmap at one page for a walk that wrote past it.
   * ee50bf3f5 (#6626): a sync and a reserve of the buffer cache give up the big lock for their length. Read what else the big lock had kept from them. 8b32e9f86 stops a look along a block's way at the most blocks it returns.
   * 73de93850: `bmap`, the device block of a file's block, for swap files. A swap file's blocks must stay where bmap found them while its area is on.
5. The block layer (B).
   * 8e97d0a9a, d1c600510 and 59c7406a0 (#6619): one request is kept back for a transfer of a page or less, so that a write or a flush waits when memory is short instead of failing with EIO, which marked the device failed. The pool first took it at its set-up, before the heap is up, and never had one; 59c7406a0 takes it at the first request.
   * 150d1bbd0 and a35f38cce (#6644): a freed slot goes to the caller that waited longest, which alone is woken. A lost wake leaves I/O waiting for good.
6. Unmapping, shootdowns and freeing (A, D).
   * 9e297e8d9 (#6635) gathers reclaim's unmaps in a batch whose one flush waits for the other processors with the big lock let go, and frees the frames and settles their swap only after it. c25e8b1e7 (#6636) zaps a range for munmap and madvise in batches of 8 MiB of entries, each flushed and freed outside the lock. 6d1457a47 zeroes a frame through the processor's own mapping. A frame freed while some processor's TLB still maps it is lost data.
   * bf0dfc103 (#6587) adds the reverse map from frames to the user entries that map them, and reclaim unmaps a page from every entry it lists. 3d702f5d1 records fault-around's pages in it; 52eb7f3b9 starts a fork's child's entries old.
   * f4b0ecf28 and 2696f2b89 (#6648) keep a device object's list of the spaces that may map it and zap through that list alone; eeb12e2c1 revokes an i915 object's maps through it. A space missing from the list keeps a mapping of a freed object.
7. In the owed range: 0d69d640f and a21d23183 write ext2's table block in part for one inode, and 2a42f0d43 leaves a move between directories in the cache with the file's count held one above its names until the medium has the old name's removal.
8. Scripts that write a disk of the Lenovo. `dev-log/92-apps/lenovo-swap/swappart.sh` shrank the root to 48 GiB and wrote the partition table from Debian (4f4beb907, 13c3e1a57; `lenovo-swap.md`). `tools/lenovo/memaccept/target.sh` runs its cases as root on the installed system, with swapoff, swapon and a run directory on `/data/trial`. `tools/lenovo/debian-ref/bootpart.sh` stages Debian's boot from the NixOS root (624dce423). `AGENTS.md`'s rule on the owner's files on `/data`, `/var/lib/tailscale` and `/var/lib/rdp` holds for each.

Security, beside the list:

* 26c30bc55 gives root of the installed system the team's five keys, each taken only from Tailscale's addresses (`nix/system/owner.nix`, `nix/system/team_authorized_keys`).
* f280e7615 has FreeRDP's NTLM server need only NTLM and Unicode in a NEGOTIATE_MESSAGE (`vendor/freerdp/ntlm-negotiate-flags.patch`).
* 89778a99f lets TCP listeners of one owner share a port by SO_REUSEPORT.
* 226c753f2 gives `/proc/PID/root` from the reader's root.
* 5cead7d5a and 2067a8e92 run a system call, or a copy's pre-fault, again after a frame was refused at the reserve. That is right only where nothing the call did before the refusal is seen twice.
* `tools/inspect/setid.allow` adds the manifests of the memory-pressure, stall-load, cgroup2 reclaim and ahcisafe images.

## The areas

A commit counts in every area whose files it changes. Readmes and manual pages count in J, records and their scripts in K.

| | Area | Files | Added | Removed | Commits |
|---|---|---:|---:|---:|---:|
| A | Kernel memory: reclaim, swap, zswap, the OOM killer, paging | 41 | 13,418 | 634 | 111 |
| B | The block layer and AHCI | 4 | 899 | 111 | 11 |
| C | File systems | 38 | 1,520 | 422 | 27 |
| D | Drivers: i915, RTL8168, USB | 21 | 1,591 | 404 | 15 |
| E | The network stack | 6 | 221 | 45 | 7 |
| F | Signals, processes, the scheduler and the big lock | 40 | 1,210 | 154 | 42 |
| G | The NixOS system, `nix/` | 28 | 3,282 | 39 | 34 |
| H | The remote desktop and the vendored projects | 12 | 494 | 86 | 13 |
| I | Tools and tests | 141 | 28,139 | 512 | 167 |
| J | Manual pages and Readmes | 74 | 1,851 | 261 | 214 |
| K | `dev-log/` | 120 | 19,678 | 12 | 101 |

The GNU layer, `vendor/gnu/`, has no change in the range.

### A. Kernel memory: reclaim, swap, zswap, the OOM killer, paging

Files: new `rach2/sys/mm/{lru,rmap,swap,swapfile,zswap,commit,psi}.{c,h}`; `pressure`, `paging`, `filemap`, `filecache`, `shmem`, `vm`, `kheap`, `mm` and `pagecache` in `rach2/sys/mm/`; `rach2/sys/proc/controllers/memory.c`; new `rach2/sys/lib/{lz4,aes}.{c,h}` and `rach2/sys/arch/x86/aesni.c`; `rach2/sys/arch/{i686,x86_64}/mmu.c`; `rach2/sys/ipc/sysv.{c,h}`.

Cards: #6584, #6587, #6588, #6589, #6593, #6596, #6599, #6600, #6601, #6608, #6610, #6611, #6612, #6613, #6616, #6623, #6624, #6626, #6635, #6636, #6641, #6646, #6648, #6652, #6653, #6656, #6657, #6659, #6660, #6666.

Why: the Lenovo stopped answering at 13:09 (UTC+6) on 19 December while the owner ran Unity and CLion on it by remote desktop (#6584). The owner approved the memory list at 18:23 that day: Linux's page lists and reverse map, swap on a partition behind zswap, encrypted, background reclaim with watermarks, pressure figures, a kill on a sustained stall, and no hold of the big lock over 16 ms in reclaim or swap. The memory acceptance on the Lenovo (#6628) and its runs in QEMU then found the faults the later cards fix, most of them holds of the big lock that stopped SSH and ping.

* The page lists and the reverse map (#6587, #6596): bf0dfc103 adds `rmap.c` and `lru.c`, Linux's active and inactive lists aged by the accessed bits, with reclaim taking clean private file pages from every entry that maps them. 9ca7cfeb8 takes shared ext2 mappings' pages too and remembers evictions, so that a page that comes back soon joins an active list. 05a41cc03 sizes that history by memory. 85df03464, 52eb7f3b9, 3d702f5d1 and 9709ff3ba correct the lists' counts and ageing.
* Committed memory (#6593): ab752066d adds `commit.c`, Committed_AS and CommitLimit in `/proc/meminfo`, and refuses a charge by `vm.overcommit_memory` 0, 1 or 2 at mmap, brk, mprotect, mremap, a stack's growth, fork, exec and shared anonymous memory.
* Swap (#6588, #6599, #6600, #6601): b897c7dd0 adds `swap.c` and `swapfile.c`, private anonymous pages swapped to a partition or a file of Linux's format, with swap entries in the page tables, a swap cache, a writer of clustered slots, swap-in on fault, and swapon and swapoff. e8d397d4b splits reclaim by `vm.swappiness` and counts swap in CommitLimit and the OOM badness. d03df7b2a, 05b1311fa, a69e986b5, 2a8f3f357, 6be6562da, 1c7a1983c, 0a9330be8, ab3b3b6d0 and b983eeb6b are the faults the swap probes found.
* Shared memory in swap (#6612): ad0840ae5 sends the pages of shared memory tables through the swap cache and brings them back on a read, a write or a fault; ab015c345 marks tmpfs files and memfds swap-backed unless mounted `noswap`; 45d777dc3 counts them and keeps an SHM_LOCK segment out of swap.
* zswap (#6589): 1aa19f892 adds an LZ4 compressor and safe decompressor; f6292de47 adds `zswap.c`, a pool of at most 20% of memory in front of the disk; 0f62776a4 takes `accept_threshold_percent` as Linux does.
* Encrypted swap (#6610): ac552a5d1, aa1261970, 4c6520546, 959849857 and fddb4c7d3. The AES code also adds `fpu_has_sse` to `fpu.c` and the AES-NI test to `cpu.c` (F).
* Background reclaim, pressure and the OOM killer (#6584): d54d3b54b adds kswapd0 in bounded batches, `psi.c` for the machine and each cgroup, memory.high and memory.low, a kill only on a sustained stall, and MemAvailable without the high watermark. 38ee5ebab logs swap's counts before a kill. 3c5f07042 ends a stale row of fruitless reclaims.
* The sustained-stall rule (#6611, #6618, #6624, #6646, #6657, #6658): ad7c121fa ends a workload when memory's full pressure stood at 50% for 20 s with free memory under the low mark and the working set read back. 5defa526e, 3e38f36c9, c8c1b8a2f, f9fd2f3d6, 85568a160, c83d3b54e, ace284257, c90cc364e, 9dbb61e60, 037bf86cd and 03233e49c are the corrections the stall load, psimusl, stallkillmusl and the Lenovo's cases forced, each named by its case in its subject. 259086d67 holds a stopped session's work; read it with its neighbours.
* memory.high and memory.low (#6608, #6616): 2ff7db114 reclaims a group past memory.high from its own frames in Linux's charge batches; a25be4753 does it in slices of 2 ms of the big lock; 8488e4aa3, 6669da55e and a72489138 keep memory.low's frames until a round gives nothing, as Linux's kswapd never takes them; d7aaf40bf scans the file cache for memory.high without the big lock; 919939a3a adds `mem_reclaim_room`. 482cfc72f, c84fedf55 and 4d826fa01 name the scopes.
* The reserve and refused allocations (#6613, #6641, #6653): 1ebcf50d0 caps the reserve and the retry's reclaim and lets refused faults sleep; 005eff0c9 retries refused user copies; 1ea1faec5 and 8a1eb52a9 refuse a privileged process the reserve's second half for faults from user mode only; 5f3a38f7d answers a shared file page's failed fault under the min watermark as out of memory; 5cead7d5a reruns a system call that failed with ENOMEM at the reserve after reclaim; 2067a8e92 does the same for a copy's pre-fault, where GTK's memfd_create failed with EFAULT.
* Holds of the big lock (#6613, #6626, #6631, #6635, #6636, #6656, #6660, #6666): 66e86d81b, 2a2af6bb4, a64b92a4f, 0038c1b2a, fbe6364d3 and b4ae9acec in reclaim; ed65132b9 in the swap writer's temporary mappings; 9e297e8d9, 6d1457a47 and 36bde11ea in unmapping and zeroing; c25e8b1e7 in the zap; 22aeae5bf in an exit's walk of the file mappings; 6eeba532c, 31b5e42e1, 9cbaee5b8 and 42c28e860 in swapoff; 426a8df74, 980af13f9 and 57c4cdc43 in write-back's walk; a87ba72eb and 9ef4768b6 in a mapped file's write-back pass; 4a41d0695 names an unmap's waits. Each subject gives the hold that was measured and where.
* The swap writer's requests (#6652, #6657): ce1abf493 and c90e39798 let a write cross spare slots; 0deeabb74 lets it span 1 MiB.
* Device objects (#6648): f4b0ecf28, 2696f2b89 and 7e72e3dca keep the list of spaces that may map an object and zap through it, as Linux's unmap_mapping_range does.
* Swap-in after fork (#6659): f5b0683aa.
* A refused write-back (#6623): bd0e30cbd.
* 621e8344b drops the statements that there is no swap.

### B. The block layer and AHCI

Files: `rach2/sys/block/{request.c,block.h,lag.c}` and new `rach2/sys/block/lagctl.c`. The AHCI driver has no change at this head; see #6663 above.

Cards: #6584, #6600, #6613, #6619, #6625, #6644, #6647, #6651, #6664.

* The reserved request (#6619): 8e97d0a9a, d1c600510, 59c7406a0. A write or a flush that found no request under memory pressure failed with EIO, marked the device failed and made ext2 read-only with no log.
* Swap's writes without a flush (#6625): e3eb31cfe adds `BLOCK_REQ_VOLATILE`, since a flush of QEMU's IDE disk after each run held the swap writer to 150 pages a second.
* The pool's wait line (#6647, #6651): 438fd3afc logs a wait for a slot at most once in five seconds, after case 2 of the memory acceptance wrote 320,637 lines.
* Fair slots (#6644): 150d1bbd0 and a35f38cce give a freed slot to the longest waiter, since a herd of 400 readers woken on every answer held the SSH probe's path for 4 s on the Lenovo.
* The lag device's control (#6600): 73ac55339 adds debugfs's `block/lag`, which changes the lag, holds the answers, fails every Nth write and fails one process's reads, for swapiomusl.
* d54d3b54b, 1ebcf50d0 and 2a2af6bb4 change `request.c`'s allocation under the reserve.

### C. File systems

Files: `rach2/sys/fs/{bcache,ext2,ext2_batch,ext2_check,ext2_file}.c`, `ext2_internal.h`, `fatcommon.{c,h}`, `procfs.{c,h}`, `synthfs.{c,h}`, `tmpfs.{c,h}`, `sleeplock.{c,h}`, new `nodelock.c`, `writeback.{c,h}`, `vfs.{c,h}`, `cgroup2/`, `fuse/cache.c`, `devfs.c`, `cpuinfo.h`; one line each in `debugfs.c`, `exfat.c`, `fat32.c`, `krffsmount.c`, `nsfs.c`, `rach2/sys/pstore/inode.c` and `rach2/sys/ipc/mqueue.c` for the new `bmap` operation; `rach2/sys/io/inotify.c`; one line of `rach2/sys/io/uring/uring.c`; `rach2/sys/syscall_fs.c`.

Cards: #6584, #6588, #6590, #6597, #6612, #6613, #6616, #6617, #6619, #6623, #6626, #6627, #6661.

* ext2 under memory pressure (#6617, #6619, #6623, #6627): 6a7b9eb8f, 07e397a4e, 7a49d845e, 48243eaa7, 981f6b06f. See [Read first](#read-first), item 4.
* The buffer cache's holds of the big lock (#6626): 8b32e9f86 and ee50bf3f5, since writeback's walks held it up to 640 ms on the Lenovo and the network stack stalled. Record: `writeback-holds.md`.
* Swap files (#6588): 73de93850 adds `bmap`; 19df35ccf adds `sleep_lock_try` and `vfs_node_trylock`, which wait for nothing and which lockdep does not record, for reclaim to take a file's pages under the file's lock.
* `/proc` and the sysctls: 210b647fb shows `/proc/swaps` and swap's counts in meminfo, vmstat, status, smaps and sysinfo, and makes `vm.swappiness` writable (#6588); ae2fddd00 gives the reverse map's counts (#6587); 7cf35aa42 adds `vm/page-cluster`, kept at 0 (#6590); d54d3b54b adds the pressure files (#6584); 226c753f2 reads `/proc/PID/root` from the reader's root, so that a process in a container reads its own root as `/` (#6597); e2bbe175e shows `/dev` as devtmpfs, since systemd joined no device unit without it and a swap partition named by its label never went on (#6590).
* tmpfs and memfd in swap (#6612): ab015c345.
* inotify (#6661): adf1b5ea9 finds a watch through a hashed chain and closes an instance at the cost of its own watches, since `inotify_close` held the big lock 1.35 s on the Lenovo.
* d54d3b54b adds `bcache_scan`, reclaim's bounded batch of the buffer cache, and `bcache_changes`, by which reclaim passes the cache over until a buffer may have become one it can give back.

### D. Drivers: i915, RTL8168, USB

Files: `rach2/sys/network/driver/rtl8168.{c,h}`; `rach2/sys/usb/{usb,xhci,hub}.c` and `.h`; `rach2/sys/drm/i915/{i915.h,i915_gem.c,i915_gem_mman.c,i915_gem_shrinker.c,i915_vma.c}`; `rach2/sys/drm/{drm.h,drm_gem.c,bochs.c,virtio_gpu.c,virtio_gpu_blob.c}`; one initializer each in `rach2/sys/{dmabuf/udmabuf.c,media/v4l2.c,vfio/pci.c,kvm/vcpu.c}` for the new member of `vm_device_ops`.

Cards: #6584, #6613, #6620, #6621, #6638, #6648.

* The RTL8168 (#6620): fbe41e250 moves the ring's service out of the interrupt and the big lock to a bounded poll in the thread krtl8168, as Linux's NAPI does. Record: `rtl8168-poll.md`.
* xHCI and USB (#6621): 70b937071 gives each controller a lock that every call of `xhci.h` takes and splits the interrupt's acknowledgement from its drain; c053a8d41 has the handler wake kusbd, which drains the event rings without the big lock and steps the devices in one short hold; 9caa4e1b6 leaves a drain to kusbd for 10 ms; 4f260209f and 8b10ad161 add debugfs's `usb/pump`. Record: `xhci-thread.md`.
* The mouse behind the Lenovo's hub (#6638): d906d4480 recovers an endpoint by the state its context holds and gives Split Transaction Error its code 36. 13bd5042e kept a hub's device on a connection change that still read connected; 9146da77f takes that back after the trial showed real disconnects, and keeps only the log of the port's status words. Record: `mouse-hub.md`.
* i915 (#6584, #6613, #6648): d54d3b54b and 1ebcf50d0 put the shrinker under reclaim's rules; eeb12e2c1 revokes every kind of map of an object in one walk of the spaces on its list; daa48a2d7 and f09d2c51d have the shrinker give way every 2 ms or 8 objects.
* `drm_gem.c`, `bochs.c` and the one-line initializers: the device object's list of spaces, f4b0ecf28 (A).

### E. The network stack

Files: `rach2/sys/network/tcp/tcp.{c,h}`, `rach2/sys/network/socket/socket.{c,h}`, `rach2/sys/network/net.h`, `rach2/sys/syscall_net.c`.

Cards: #6584, #6594, #6613, #6637.

* FIONREAD, TIOCOUTQ, SIOCOUTQNSD and SIOCATMARK on Internet and packet sockets (#6594): 857428f83, since Java's `available()` and .NET's `Socket.Available` failed with ENOTTY and broke Rider's backend connection. Record: `rider-backend.md`.
* SYNs at the reserve (#6584, #6613): b385f9140 takes a SYN from the reserve's first half and drops one only at half of it; 1ea1faec5 and 8a1eb52a9 drop one only in its last quarter. Both keep SSH answering while reclaim holds free memory near the reserve.
* SO_REUSEPORT (#6637): 89778a99f and bdb3a9276 let TCP listeners of one owner share a port, each SYN going to one of them by a keyed hash of its addresses and ports, since `nc -l` and other listeners set it.
* fbe41e250 changes `net.h` for the RTL8168's poll (D).

### F. Signals, processes, the scheduler and the big lock

Files: `rach2/sys/proc/{smp,sched,waketime,vdso,process_vm}.c` and their headers, `rach2/sys/proc/{process,percpu}.h`, `rach2/sys/proc/cgroup/`; `rach2/sys/arch/x86/{fpu,cpu,cpuinfo,isr,itco,leave,pmu}.c`, `fpu.h`, `rach2/sys/arch/arch.h`, the four `cpu.h`, both `sysnr.h` and the three `systab.c`; `rach2/sys/{syscall,syscall_proc}.c`, `syscall_internal.h`, `platform.h`, `component.{c,h}`, `rach2/sys/lib/spinlock.c`; `rach2/kernel.c`, `rach2/sources.mk`.

Cards: #6584, #6588, #6597, #6607, #6611, #6613, #6616, #6624, #6631, #6640, #6641.

* Measuring the big lock (#6613, #6616, #6631): `smp.c` samples each hold past 16 ms from the tick and bounds its running time by the cycle counter, less its spin for spinlocks, and debugfs's `mem_lock` and `bkl/long` report them: 1b08632de, d0491802f, 71c9f3a95, cbb6dc685, 9e07fd843, b495f6bf6, 44ad014ca, 1248e58c0, 1cb3d79c0, 54273b6fb and f6cfa1744. a171c635d times a wait for the lock by the processor's counter, since a clock's read held one take 13.6 ms under nested KVM. The stall suite's verdicts read these counts, so a wrong bound passes a hold it should fail.
* Pressure in the scheduler (#6624): df32adda7 counts PSI's states at every wake and switch, since a stalled thread's sleep on a processor whose tick had stopped went uncounted. 85568a160 (#6611) changes `waketime.c` to count a thread a throttle's wake made ready as stalled until it runs.
* memory.high's penalty on the way back to user mode (#6584): d54d3b54b's `leave_memhigh` in `leave.c` takes the big lock and runs `mem_high_return` with interrupts on.
* sigreturn (#6640): 1da2457ed restores a signal frame's floating-point state into the thread's own area, since a heap that refused a frame at the reserve ended the process with SIGSEGV on sigreturn. Record: `sigreturn-heap.md`.
* `/proc/cpuinfo` (#6597, #6607): acf827e5c gives Linux's `cpu MHz` and `bogomips` from the TSC's rate, since Portal 2's libtier0 exited at its start without them.
* The iTCO watchdog (#6584): af016fb2d reads SMI_EN back after the clear and logs a clear the firmware's TCO_LOCK refused.
* System calls: ab752066d charges committed memory at fork and exec in `syscall_proc.c` (A); 5cead7d5a's rerun after ENOMEM is in `syscall.c` (A); swapon and swapoff take their numbers on both ABIs (b897c7dd0).
* `kernel.c` wakes kswapd0 from the tick (`mem_tick`), starts kusbd and krtl8168, and registers `block/lag`.

### G. The NixOS system, `nix/`

Files: `nix/desktop/default.nix` with new `panel-keeper` and five patches of Xfce and labwc; new `nix/memory/`; `nix/system/{rach2,lenovo,owner}.nix` and new `team_authorized_keys`; `nix/rdp-server/`; the runners and checks under `nix/apps/{unity,rider,clion,steam,java}/`.

Cards: #6582, #6585, #6586, #6590, #6592, #6594, #6595, #6597, #6605, #6606, #6607, #6609, #6614, #6615, #6622.

* The desktop: cb750d8af and f078fc102 start Xfce's panel again when it dies in a Wayland session, through a keeper (#6592); fff5d7252 escapes window titles the panel set as markup, since Unity's title failed to parse (#6586); ea87cdc0e and d32107cf3 bind the screenshot keys for full keyboards, laptops and Macs (#6595); 553a12e29 adds `rach2.desktop.oomScoreAdjust`, protecting each session's compositor, Xwayland and session manager, with patches that reset it for the programs they start (#6590).
* The memory settings (#6590): 709a41bbc adds `nix/memory/`, swap on the partition labelled `swap` behind zswap, Linux's reclaim settings, no oomd or earlyoom, and journald, rdpd, tailscaled, logind and the system bus protected; 662754de4 says that a machine without the partition boots 90 s late. 3f13dee89 gives disks and partitions udev's links by UUID, label and GPT name.
* The team's keys (#6622): 26c30bc55. See Security under [Read first](#read-first).
* The remote desktop on the GPU (#6582): f091edfff draws each private desktop on the render node rdpd codes on, so that a program that draws with Vulkan there, such as Telegram, shows its window.
* Unity (#6586, #6605, #6609, #6614): d001b3742, f781294a0, 02814a962, 8aea71f07, f9b06b8f3, 2ffd155c4, d5b3096e4, 918bc9d19 and 4e6ec9cb9 add and fix `editor.sh`, the runner of the editor on a desktop of its own; 0b4e945d4 links `/usr/share/fonts`, without which the editor ended on a null font asset; 3745e2b1b starts the editor on Vulkan by default, since its Scene view draws in bands under OpenGL on the HD 4400, Unity's own fault (`unity/Readme.md`).
* Rider (#6606): 7207154db, 1ebd17841, 5fa55ac33 and 770f21d68 add `desktop.sh` and `xtest.py`, which drive New Solution by keyboard and pointer.
* CLion (#6585): fac028db9 and fff9d02c9 add `prove-debugger.sh`, which reads a program's locals through CLion's bundled GDB.
* Steam (#6597, #6607): 2b5f5bc96, eb40ee05a, 9aa516309 and d44ca7dad add `headless.sh`, which starts a native game as an account on a desktop that no screen shows.
* Java (#6594): 22b3c2377 has the installed desktop's Java proof read a loopback stream through `available()`.

### H. The remote desktop and the vendored projects

Files: `rdp/vaapi/encoder.c` and new `rdp/vaapi/qprate.{c,h}`, `rdp/graphics/gfx.c`, `rdp/capture/capture.h`, `rdp/server/conn.h`, `rdp/session/desktop.c`, `rdp/multisession/become.{c,h}`, `rdp/Makefile`; `vendor/freerdp/build_freerdp.sh` and new `ntlm-negotiate-flags.patch`.

Cards: #6582, #6583, #6586, #6598, #6604, #6642.

* The picture's rate and sharpness on the HD 4400 (#6583, #6604): 9fecdc867 has VA-API code at quantizers it chooses, through a region of interest; 81cca621e raises the lowest rate to 1.5 Mbit/s and lowers it only after half a second of congestion; 16d8c419d spaces a slow line's readings; 93156c36f, 450a781f4, f4165b975 and 20f7b8cb4 share the rate in motion and hold the sharpening pass; cd2084262 keeps the encoder's own quantizers for desktops larger than 1920x1080 and a constant bit rate for smaller ones, since the branch's server had lost a third of the release's scroll rate. Records: `rdp-results.md` and the end list.
* 691bf8971 (#6586) names XRGB or ARGB on the wire whatever the frame's byte order, since FreeRDP refused a desktop drawn on GLES at its first picture.
* f091edfff (#6582) passes `RDP_RENDER_NODE` to the session (`become.c`).
* 5d06e66ef (#6642) types characters on a keymap that is the main one with the character on an empty key, since GTK lost Home, End, Insert and the page keys sent between two characters.
* FreeRDP's NTLM server (#6598): f280e7615 signs in a client that does not ask for the server's name, as Jump Desktop does. `upstream.md` records the fault.

### I. Tools and tests

Files: 141. New guest probes in `tests/musl/` and `tests/`; the stall suite (`tests/kvm/stall-load.c`, `stall-load-init.sh`, `tests/cases/machine.stall.json`, `tests/cases/machine/stall_{scenario,peer}.c`); the memory-pressure suite (`tests/kvm/memory-pressure.c`, `machine.mempressure.json`); the cgroup2 reclaim cases (`tests/system/limits/reclaim.c`); the ahcisafe suite (`tests/system/ahcisafe/`, `host.ahcisafe.json`); `tests/system/rdp/`; `tests/system/ext2cut/`; `tests/graphics/lenovo/tilecheck.c`; 56 host tests and their stubs in `tests/host/compat/`; `tests/system/suites.mk`; new `tools/lenovo/memaccept/` and `tools/lenovo/installcheck/`; `tools/lenovo/debian-ref/`; `tools/inspect/setid.allow`, `tools/verify/{sizes.reasons,dbcheck.sh}`; the root `Makefile`; `krffs/manifests/`.

Cards: almost every card of the range adds or changes a test; those named here own one.

* Probes of memory: lrumusl (cce5a1404, #6587), commitprobe (81e7d7198, #6593), swapmusl (487cb64dc, fc6ae549b), swapoffmusl (8cf5461a7, #6601), swapvmamusl (4780194d8, #6599), swapiomusl (a5891c636, #6600), shmswapmusl (7721e2dd5, #6612), zswapmusl (d4642764d, #6589), swapcryptmusl (62e1864b7, #6610), psimusl (20f555e18, #6618), stallkillmusl (84664549e, #6611), wsetmusl (#6596), inotifyclosemusl (8d2bf5d03, #6661), memprobe's zap (c52d1b79f, #6636). Several are manual checks outside the suites, as their subjects say.
* Probes of the network: tcpwholemusl (6e22fa868, #6594), sockoptmusl's SO_REUSEPORT rows (de5ad5626, #6637).
* Suites: the stall load and suite (9d1ff4f2a, d8c1290fc, c1ed6e3c0, 8f5edc0ef and their later fixes, #6602, #6613, #6616, #6621); six working sets during exhaustion (131435bc4, #6591); the cgroup2 reclaim cases (c9ee7f8bc, #6608); ahcisafe, writers of numbered blocks read back after an aborted write, a held write, a reset and a power cut (3815e10b5, 468670957, #6664); the rdp suite's ntlm-case and round_trip_spikes (6a9b14a5a, 63a3c6748, #6598, #6583).
* ext2cut refuses io_uring to the QEMU it starts, since QEMU 10.2 loses a guest's power off on its io_uring loop (0f7543642, aa0a8e319, e26db97fa, #6461).
* The memory acceptance on the Lenovo, `tools/lenovo/memaccept/` (#6615, #6628, #6630, #6634, #6654 and others): `memload.c`, `target.sh` on the machine, `accept.sh` from the Mac, `guest.sh` for QEMU, `debian.sh` for the Debian reference. These run as root on the owner's machine.
* `tools/lenovo/installcheck/` (#6633): lists the owner's home, Tailscale's and the remote desktop's state and the partitions before a fresh install and compares them after.
* tilecheck (eb32645f6, #6609) reads a pattern back through the kernel's and the driver's detiling on a render node.
* fa338af73 makes the test image 20 MiB; 14f6c92fd keeps mkhash's prerequisite independent of the last architecture built.

### J. Manual pages and Readmes

Pages: new `swapon.2`; `brk.2`, `cachestat.2`, `execve.2`, `fork.2`, `ioctl.2`, `bind.2`, `listen.2`, `setsockopt.2`, `mount.2`, `process_madvise.2`, `process_mrelease.2`, `shmget.2`, `sync.2`, `syscalls.2`, `uname.2`; `proc.5`, `debugfs.5`, `cgroup2.5`, `sysfs.5`, `tmpfs.5`; `memory.7`, `tcp.7`, `limits.7`; `rdpd.8`, `watchdog.4`, `unityhub.1`, `busybox-util-linux.1`, `busybox-klibc-utils.1`; `man/aliases`. Readmes: `rach2/sys/mm/`, `block/`, `usb/`, `network/`, `proc/`, `proc/controllers/`, `arch/x86/`, `drm/i915/`, `io/`, `ipc/`, the file systems' `ext2`, `vfs`, `synthfs`, `tmpfs` and `debugfs`, `rach2/{cmdline,ia32,syscalls}.md`, `nix/`, `rdp/`, `tests/kvm/`, `tests/host/`, `tests/system/suites.md`, and the two new tools.

* #6629 checked the pages and Readmes against the heads f0f3c9f5c and 3f477ab15 of that night and changed documents alone, to ff51ccf24. The cards after it changed their own pages and Readmes.
* Check `proc(5)` against `procfs.c` for meminfo's, vmstat's and the pressure files' fields, `swapon(2)` against `swapfile.c` for its errors and limits, and `debugfs(5)` against `mem_lock` and `bkl/long`.

### K. `dev-log/`

120 files, all under `dev-log/92-apps/` but for `dev-log/upstream.md` and `dev-log/78-intel/78-20/candidate.sh`, which stages a trial on a root-image system (2d3c7aefc). The records name their cards:

| Record | Cards |
|---|---|
| `reclaim-lock.md`, `reclaim-lock/runs.md` | #6613, #6631 |
| `reclaim-flush.md` | #6635 |
| `zap-holds.md` | #6636 |
| `writeback-holds.md` | #6626 |
| `writeback-spaces.md` | #6666 |
| `filemap-exit.md` | #6656 |
| `stall-load.md`, `stall-rule.md`, `stall-low-high.md` | #6603, #6611, #6616 |
| `psi-idle-tick.md` | #6624 |
| `stall-hang.md`, `stall-i686.md`, `pool-waits.md` | #6646, #6647, #6649 |
| `stall-runaway.md`, `swap-runs.md` | #6657, #6658 |
| `swapin-shared-frame.md` | #6659 |
| `call-wait.md`, `prefault-wait.md` | #6641, #6653 |
| `sigreturn-heap.md` | #6640 |
| `ssh-holds.md` | #6644 |
| `case5-qemu.md` | #6655 |
| `memaccept-trial.md`, `memaccept-i686.md`, `memaccept-debian.md` | #6628, #6634, #6654, #6630 |
| `lenovo-swap.md`, `lenovo-install.md` | #6590, #6630, #6662 |
| `rtl8168-poll.md` | #6620 |
| `xhci-thread.md`, `mouse-hub.md` | #6621, #6638 |
| `rider-backend.md` | #6594 |
| `unity-segv.md` | #6643 |
| `end-list.md`, `rdp-results.md`, `upstream.md` | changed, not new |

The scripts and programs beside them, in the directories of the same names, are the loads and steps the records ran. Those that boot or write the Lenovo are `lenovo-swap/swappart.sh` and `datacheck.py`, `memaccept-trial/{trial,settings}.sh`, `writeback-holds/trial.sh`, `xhci-thread/measure.sh` and `mouse-hub/camrun.sh`.

## Owed from the release of 19 December

`225f84568c..e9fa873865`, 37 commits, 98 files, +5,144 -583, which master took without a review, and `4c5fbb5dd` on master after them.

* File systems, to read first: 0d69d640f and a21d23183 write ext2's table block in part for one inode, so that a save beside a large copy writes none of the copy's blocks; 2a42f0d43 leaves a move between directories in the cache with the file's count held one above its names until the medium has the old name's removal, so that a move no longer waits for three flushes; 74d217edf. `rach2/sys/fs/{bcache.c,bcache.h,ext2.c,ext2_dir.c,ext2_file.c,ext2_internal.h}`. Their cases are ext2cut's saves-copy (491ab9b4e) and its moves (fbec3869a); records 1ffcf126d and a0de612ad.
* Memory: ddaf83a1c keeps a killed program's space on the OOM killer's list until its pages are back and frees its private pages at once when only a reader of its memory holds it; 6a0c37a5c removes its file mappings at the reap, so that a memfd only its mapping keeps gives its pages back; 04fbdf0f0 walks every process's regions at a memory file's change of length only when it shrinks. `pressure.c`, `mm.c`, `paging.c`, `shmem.c`, `controllers/memory.c`.
* Processes and locks: b08b812ec has a thread take a signal pending for its process only once a post or its own state marks it; 093c114ea bounds a spinlock waiter's turn under a hypervisor; eec353303 skips the real-time lists while no real-time thread is queued; e7fc16e66 kicks every other started processor when the scheduler is turned on.
* Network: 80258e57e, 5ede7437c, a63941c6a (IPv4 multicast by `lo`, by IP_MULTICAST_IF and with TTL 0), 2680d1761 and 65b15974a (IPv6 neighbour failures and their errors' card), 360027a90 (an IPv6 Packet Too Big to a connected UDP socket), 3f87cf5a4 (TCPSynRetrans).
* Drivers: b3bd982a4 reserves the virtio GPU's plane command room before a commit; ebfa6497f counts a vkms composer pass late by any frame's CRC.
* Tests: loopdevprobe waits for udevd's holds (1c185cc78), lenovoacpi unblanks the console (e9fa87386), the limits case's memfd victim (eadc0778b, 6ead70f17), and host-test rows for the network and virtio GPU repairs.
* f1b57725c drops `lenovo beside` from `tools/flow/machines`.
* `4c5fbb5dd` (#6581): the volume, brightness and power keys of the installed desktop, through labwc's bindings to pactl and brightnessctl, with the power key left to logind.
