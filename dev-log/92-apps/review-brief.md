# Codex's review of milestone 92: the brief

Card #6711 brought this brief to `5b28b7811`, the head of `milestone/92-apps-rdpfix` on 2026-12-21 at 05:10 (UTC+6), from `git log`, `git diff`, the cards of GitHub milestone 30 and the records of `dev-log/92-apps/`; card #6670 made its first version at `2e44297c7`. It judges no code. It gives the range to review, its parts by subsystem with their size, the claims each part makes and the record that proves them, the questions to answer first, and what the end's list leaves for later and why. Every release hold of the end's first batch is merged at this head but #6707's tests, which [Not merged at this head](#not-merged-at-this-head) describes.

## The range

* Master's head is `a00579df2`. `git merge-base origin/master origin/milestone/92-apps-rdpfix` is `e822c8906`. From there to `5b28b7811` are 662 commits: 661 of work and `c5a8fbb12`, the merge of master on 19 December. They change 706 files, adding 89,301 lines and removing 3,292.
* Master holds 14 commits the branch lacks, from b6e67f053 on 19 December to a00579df2 on 21 December. They change only process files: `AGENTS.md`, `.agents/skills/{machine,testing}/SKILL.md`, `.claude/output-styles/engineer.md`, `tools/Readme.md` and `tools/flow/{board,lenovo_lock,machine_key,machines,nixcheck,release}.sh`. `git merge-tree` merges master into the head without a conflict. The branch changes one process file itself: 26c30bc55 rewrites a comment of `tools/flow/release.sh` to say that root of the new system takes the team's keys.
* The release of 19 December owes a review of `225f84568c..e9fa873865` ([owed.md](owed.md)): 38 commits, 98 files, +5,144 -583. `owed.md` counts 37, those that went to master with the release at 10:04; the 38th, f1b57725c, went at 08:43 and changes only `tools/flow/machines`. It also owes `4c5fbb5dd` (#6581), the installed desktop's volume, brightness and power keys, on master at 10:29. A diff from `origin/master` leaves out both. [Owed from the release of 19 December](#owed-from-the-release-of-19-december) lists them by area.
* The fix-up of 14 December, `f298c762c6..e8df5a1c38` ([../fixups/2026-12-14-demo.md](../fixups/2026-12-14-demo.md)), needs no earlier base. The end review of 16 December read it, as `plan-final-2026-12-16.md` ("A shorter end") asked, and found faults in its files: the boot's progress line drawn over the debug shell (`klog_boot_progress_end`, #6362 and #6364), and #6373's findings 27 to 29 and 40 on the login window's keyring wait, the session's stop, the Wi-Fi window's errors and the desktop's Readme. Master took their fixes on 17 December: 6c91cd64e, 275b04c39, d1562a1b0, 0550359e4 and 564c63059. The milestone skill asks the last milestone's plan to name such a fix-up as reviewed; no plan names this one yet.
* The review therefore takes @BASE@ `225f84568c`, @HEAD@ the head, @TITLE@ `milestone "92 apps"`, and @PLAN@ `dev-log/92-apps/plan-final-2026-12-16.md`, with `plan-rewrite-2026-12-13.md` for the detail it names, `owed.md` and `end-batch.md`. At this head `225f84568c..HEAD` holds 709 commits, 763 files, +94,946 -3,990: the owed 38, master's 9 from there to `e822c8906` (owed.md's two records, 4c5fbb5dd and six process commits), and the branch's 662. A rebase onto master before the review adds master's 14 process commits.
* Read the milestone's own diff as `git diff e822c8906 HEAD`. A diff of `origin/master` against the head also shows master's 14 commits, as removals.
* One commit, d54d3b54b (#6584), changes 68 files, +3,096 -388, across memory, the file systems, the drivers and the scheduler. It is the base of most later memory work; read it whole once.

## Not merged at this head

* #6707, `task/6707`: 3 commits, 8 files of tests, +96 -60, no kernel or system code. 618547556 writes `mempressure`'s swap header on the host, since the kernel refuses a raw write of the partition, and replaces its zram case with one through zswap's pool; ec188d64e puts `stall`, `mempressure` and `ahcisafe` in `tools/ci/kvm-suites`, so that a full run takes them under KVM; 22c05918b gives the stall and mempressure guests as much swap as memory, as the LENOVO has. Its comment of 04:58 reports that mempressure's partition and file cases then hang: an SSH session in which neither dropbear nor dbclient sends the next message, every byte sent and acknowledged. Not yet traced. If its fix changes the kernel, read that with the review's last part.
* No other branch on origin holds code the head lacks. `task/6628`'s and `task/6698-system`'s commits are on the milestone under new hashes, and `task/6632`'s `install.py` merged as 64ff35af3 to 1b7521554 (#6709).
* Steps on the LENOVO with no code of their own: #6628, the memory acceptance, and #6710, U25, U28 and U33 again on the installed head. #6703's trial of queued AHCI commands passed on the LENOVO on 21 December from 05:11 (UTC+6), with 1687f4b54 installed ([ncq-trial.md](ncq-trial.md); the record is on #6663): 8 commands at once, 32,000 writes and a 4 GiB soak read back byte for byte, 0 queued errors, and `e2fsck -fn` of entries 6 and 3 from recovery with status 0.

## Questions to answer first

The letters name the [areas](#the-areas). File systems and the block layer come first, then memory, then the installer's writes and recovery, then security.

### 1. The block layer: AHCI's queued commands (B)

The plan: the release boots the LENOVO with queued commands, without the `rach2.noncq` that the updates of 21 December used, unless this review or the full run finds a fault in them. `tools/flow/machines` gives the LENOVO no such word.

The AHCI driver queues up to eight commands on a disk whose IDENTIFY reports native command queuing (#6663: acb3be0fd, d473b83f9, b3cec616a, accd64163, 05c385282; contract in `rach2/sys/block/Readme.md`; record [ncq.md](ncq.md)). It claims:

* A read, and a write that owes no flush, go as READ or WRITE FPDMA QUEUED in the lowest free tag. A request that shares a sector with a queued write, or a write that shares one with a queued read, waits. A flush, and a write that ends with one, wait until the queued commands end and then run alone, so that a flush covers every write answered before it.
* On a fatal error the driver reads the device's queued-command log, page 10h. The tag it names ends with EIO and the others run again alone. With no log, or one that names no command in flight, COMRESET ends every command the device holds, and each ends with EIO.
* A polled command finishes the queued ones first, within five seconds. `rach2.noncq`, a controller without CAP.SNCQ, a device without NCQ, a depth of 1, a model in libata's no-NCQ list and a controller without 64-bit addressing on x86-64 keep one command at a time (`ahci_ncq_depth`).

Questions:

* Can a flush, or a write that owes one, start while a queued command is in flight, or can a request that overlaps a queued transfer's sectors start beside it? Read `ahci_submit`, `ahci_flush_submit`, `ahci_start_next` and `ahci_overlaps`.
* After a failure, is each command in flight answered once, with EIO for every one whose data may not be on the medium? The first version acknowledged a write the disk had failed (ncq.md, "The change"). Read `ahci_queued_failed`, `ahci_queued_reset`, `ahci_queued_lost`, `ahci_finish_queued` and `ahci_drain_queued`.
* Can a tag be owned twice, or a slot's command table be rewritten while the device may still read it? d473b83f9 gave the header its 32 bytes after QEMU read slot N's command from slot 2N's table.
* Does the read-only policy let anything through beyond READ FPDMA QUEUED and READ LOG EXT (accd64163)?
* Only the host test's model (`tests/host/ahci_hosttest.c`, 20a478be8) has run the path where the log names a command: QEMU has no READ LOG EXT, so ahcisafe's `abort` ran the reset path. A real disk meets the log path first.
* Recovery boots its own kernel from a menu line without the release's words, so it queues commands whatever the root's line says (ncq-trial.md, "The trial boot and its way back"). The installer's writes of the kernel and the GNU root from recovery therefore take the queued path, even on a LENOVO whose system boots with `rach2.noncq`.

The proof: ahcisafe (#6664, `tests/system/ahcisafe/`, `host.ahcisafe.json`), writers of numbered blocks read back after an aborted write, a held write, a reset and a power cut, passed on both architectures (ncq.md, "Proof in QEMU" and "At the milestone head"); soaks with the disk's writes held to the LENOVO's rate in [stall-runaway.md](stall-runaway.md) ("The head with queued commands", and its i686 section); and #6703's check for a live machine, `ncq-trial/ncqcheck.py` (d260b5146), not yet run on the LENOVO.

Swap's writes on a disk of one command at a time (#6665; 85e040b41, 984af2c9a, 259344b6f; [runaway-stop.md](runaway-stop.md), "Reads behind the swap writer"): a volatile write goes in requests of at most 128 KiB while the disk has had a read in the last 100 ms, and only to a disk the AHCI driver marks `BLOCK_ONE_AT_A_TIME`. Check that `BLOCK_REQ_VOLATILE` still marks swap's writes alone, since such a write owes no flush (e3eb31cfe).

The block layer's earlier changes, each a wait in place of a failure: one request kept back for a transfer of a page or less, so that a write or a flush under memory pressure waits instead of failing with EIO and marking the device failed (8e97d0a9a, d1c600510, 59c7406a0; #6619); a freed slot handed to the longest waiter, which alone is woken (150d1bbd0, a35f38cce; #6644). A lost wake leaves I/O waiting for good.

### 2. File systems (C)

* ext2 under memory pressure (#6617, #6619, #6623): 6a7b9eb8f, 07e397a4e and 7a49d845e wait for a buffer the cache refuses, which was read as a failed read or a fault of the volume, or failed as a write, and made ext2 read-only. 48243eaa7 (#6627) has the check of an unclean volume at mount wait for memory, until SIGKILL ends it with EINTR, instead of mounting the volume read-only unchecked. 981f6b06f: `fat_walk_bytes` wrapped for a count near 2^32 and sized the check's walk bitmap at one page for a walk that wrote past it.
* ee50bf3f5 (#6626) has a sync and a reserve of the buffer cache give up the big lock for their length; read what else the big lock had kept from them. 8b32e9f86 stops a look along a block's way at the most blocks it returns. Record: [writeback-holds.md](writeback-holds.md).
* 73de93850: `bmap`, the device block of a file's block, for swap files. A swap file's blocks must stay where bmap found them while its area is on.
* In the owed range: 0d69d640f and a21d23183 write ext2's table block in part for one inode, and 2a42f0d43 leaves a move between directories in the cache with the file's count held one above its names until the medium has the old name's removal. Their cases are ext2cut's saves-copy (491ab9b4e) and its moves (fbec3869a).
* 35126c341 (#6708): openat2 now opens what its checked walk found by looking the file's name up again in the entry's directory, so that the descriptor keeps the entry and bubblewrap's bind through `/proc/self/fd` of a file on tmpfs works. Can the second lookup reach a different file than the checked walk found, when the name is renamed or replaced between them, and so escape `RESOLVE_IN_ROOT`, `RESOLVE_BENEATH` or `RESOLVE_NO_MAGICLINKS`? `rach2/sys/syscall_fs.c`, `openat2_real` and the replay; the proof is mountprobe's new rows (e13aa1d8e) and the card's last comment.
* 696bb691b takes tmpfs's `huge=never`, which NixOS's `boot.tmp.useTmpfs` passes; other values of `huge=` are EINVAL.
* 2efd71a96 (#6704, in `rach2/sys/mm/filemap.c`): a fault's read-around starts every run of its 32-page window with a completion before it waits for any, and clears the bytes of the file's last page past its end. Can a page be mapped before its read ends, a failed run's pages be left marked up to date, or a completion end twice or never? `around_end`, `around_put`, `around_ended`. Record: [noncq-logins.md](noncq-logins.md).

### 3. Memory (A)

Swap is new in this range. A page that goes to swap must come back whole to every mapping that names it, and to no other, and no frame may be freed while an entry or a TLB still maps it.

* Swap's pages. f5b0683aa (#6659): a page read back from swap was mapped writable while another mapping held its frame, so a child's write after a fork reached its parent's page; record [swapin-shared-frame.md](swapin-shared-frame.md). The slot counts and swapoff: d03df7b2a settles a slot's count once; a69e986b5 numbers swapoff's passes across calls; 2a8f3f357 frees the slot of a page reclaim could not unmap; 6be6562da and 1c7a1983c make a swapoff without room fail with ENOMEM and keep every page; 6eeba532c, 31b5e42e1, 9cbaee5b8 and 42c28e860 let swapoff give up the big lock between pages and leaf tables, so its walk must hold after each give-way.
* The writer's runs: ce1abf493 lets one write cross up to 8 spare slots between two pages, writing zeroes there, a slot being spare when it is free, named by no entry, or held by the zswap pool, which writes its page back first; 0deeabb74 lets one write span 256 slots. Record: [swap-runs.md](swap-runs.md).
* Shared memory, tmpfs and memfd pages in swap: ad0840ae5, ab015c345, 45d777dc3. The zswap pool, f6292de47, and its LZ4 decompressor, 1aa19f892, which must refuse a corrupt block without reading or writing outside its buffers. Encryption: ac552a5d1 (AES-256, XTS-AES-256, AES-NI, self-tests), aa1261970 (each area's key, made at swapon, kept in memory and wiped at swapoff; the tweak is the sector), 959849857 (the key schedule wiped through a volatile pointer).
* Write-back of shared file mappings: 426a8df74 (#6666) write-protects a shared file's pages for write-back through the file's list of the spaces that stored to it; a space missing from the list keeps a writable entry, and its later stores escape the next write-back. 980af13f9, 57c4cdc43 and a87ba72eb let the big lock go within the pass; 9ef4768b6 drops a written range of the file cache by looking its pages up; bd0e30cbd keeps a mapped page dirty after a refused write-back. Records: [writeback-spaces.md](writeback-spaces.md), [writeback-holds.md](writeback-holds.md).
* Unmapping and freeing: 9e297e8d9 (#6635) gathers reclaim's unmaps in a batch whose one flush waits for the other processors with the big lock let go, and frees the frames and settles their swap only after it; c25e8b1e7 (#6636) zaps a range in batches of 8 MiB of entries, each flushed and freed outside the lock; 6d1457a47 zeroes a frame through the processor's own mapping. bf0dfc103 (#6587) adds the reverse map. f4b0ecf28 and 2696f2b89 (#6648) zap a device object through its list of spaces; a space missing from it keeps a mapping of a freed object. Records: [reclaim-flush.md](reclaim-flush.md), [zap-holds.md](zap-holds.md).
* The reverse map's blocks (#6706): 3f97d57eb gives a block of records back to the heap once its last record in use is freed (`block_free`, `rec_free`). Can a record of a freed block still be reached from a frame's chain or a walk that gave up the big lock? Proof on the card: the memory suite and bigmem on both architectures.
* Reclaim's balance (#6667): 4a7c83fd9 divides each batch between the file side, the caches among it, and the anonymous lists as Linux's `get_scan_count` does, with each kind's cost, `file_is_tiny` and `cache_trim_mode`; 2faca1d67 divides the file side's share by size; 47ca46fac keeps a cache page's working-set mark. Without them reclaim emptied the page and buffer caches under an anonymous runaway and sshd could not start a session. Record: stall-runaway.md, "Task 6667's balance".
* Reclaim without progress (#6665): a4b3f3634 counts a direct reclaim that gave back no more frames than the working set read back as no progress; cd27bf528 scans the anonymous lists only while swap has a free slot (`lru_anon_reclaimable`); 957ee9eb6 chooses a victim at once when the free count and every page reclaim could give back (`reclaimable_frames`) are below the min watermark. Record: runaway-stop.md.
* Holds of the big lock in the walks of the lists (#6673): cefb6c7e2 and 708aa3916 let kswapd, a fault and a system call give the lock to a processor that claimed it every 32 pages they look at. Is every pointer and page state the walk keeps checked again after each give-way? Record: stall-runaway.md, "Task 6673's holds in the walk of the lists".
* The reserve (#6665, #6676): 4b5155c77 stops root's faults at the reserve as any process's and gives a refused thread a turn at the frames kept just above it; fa6abfb75, 84f2d8634 and 4c0fcfee4 keep the whole reserve only from the space that ranks first by the stall rule's measure, among those that asked for a frame in the last 8 s, and its lower half from every other, never ranking pid 1, a kernel thread or a process at oom_score_adj -500 or below (`rank_first`, `rank_spared`, `reserve_floor`, `reserve_entitled`). Can the ranking refuse a frame to a path that must not fail: the swap writer, the flusher, the block layer's kept request, an exit's reap? Can a thread wait at the reserve for good? Records: [ping-silence.md](ping-silence.md), "The reserve kept from the runaway alone", and runaway-stop.md. 5cead7d5a and 2067a8e92 run a system call, or a copy's pre-fault, again after a frame was refused at the reserve; that is right only where nothing the call did before the refusal is seen twice.
* The stall rule (#6611 and later, #6693): ad7c121fa ends a workload when memory's full pressure stood at 50% for 20 s with free memory under the low mark and the working set read back. 109f3deee judges progress each second, as pages sent out at 16 times those read back from swap and a 2560th of memory at least (`stall_progress`); 60f15cb17 ends a victim at once when 90% of swap is used while memory is short, systemd-oomd's `SwapUsedLimit`, logged with the reason `swap` and counted as `oom_kill_swap` (`swap_note`); 735349b4e chooses that victim only among the spaces that hold over a twentieth of swap. Can a machine with memory to spare lose a process to either rule, or a protected service be chosen? Records: [stall-rule.md](stall-rule.md), [stall-start.md](stall-start.md), [noncq.md](noncq.md).
* The timer's hold-off (#6668, area F): f8b384c16 and 55264817f hold a processor's timer off, at most 100 ms, after three timer interrupts in a row end past its next expiry, and serve nothing at the interrupt raised before the hold-off (`apic_hr_leave`, `rach2/sys/arch/x86/apictimer.c`). Can an expiry be lost, or a sleeper woken later than the hold allows? Record: stall-runaway.md, "Case 1's hold of 8 s".

### 4. The installer's writes and recovery

The range changes neither `utils/rach2-install`, `utils/rach2-recover`, `utils/bootctl.c`, recovery's image nor `nix/boot/`; its one change to `tools/flow/release.sh` is 26c30bc55's comment. What it changes around them:

* The installer's writes from recovery take the AHCI queue (question 1, last item).
* The LENOVO's table. `dev-log/92-apps/lenovo-swap/swappart.sh` (4f4beb907, 13c3e1a57) shrank entry 3, the Rach2 root, to 48 GiB and made entry 7, a 16 GiB swap area labelled `swap`, from Debian on 20 December. It stops before writing the table when `e2fsck -fn` finds a fault in the shrunk root. It ran once; the record is [lenovo-swap.md](lenovo-swap.md). `nix/memory` (709a41bbc) takes swap by `LABEL=swap`, and 3f13dee89 gives disks and partitions udev's links by UUID, label and GPT name; a machine without the partition boots 90 s late (662754de4). Does anything the install or recovery runs name a partition by its number where the carve changed it?
* `install.py` (64ff35af3 to 1b7521554, #6632) rehearses the release's install in QEMU over the carved table and checks each round with `tools/lenovo/installcheck`, which lists the owner's home, Tailscale's and the remote desktop's state, the partitions, menu entries, profile packages and commands before an install and compares them after (#6633, #6694). Three rounds passed (lenovo-swap.md, "The install, rehearsed"). The release on the LENOVO relies on installcheck's lines; read whether each can fail.
* 172935cee (#6681) adds the activation script `rach2-gone-accounts` to `nix/system/owner.nix`. At each boot and switch it runs `rm -rf --one-file-system` on `/home/desktop` and `/home/test` once `/etc/passwd` lacks the account, skipping a symbolic link. Can it remove anything of the owner's: a home the owner made under one of those names, or a `/home` mounted from `/data`?
* Tests that make an account on the owner's machine and remove it with its home: 613ba1d45 (the native cases' `test`), c7fec96c3 (memaccept's remote desktop account) and 5c2110961 (the camera case's `rach2-camera`). Does each remove only the account it made, on every exit path, and never one that was there before?
* 48243eaa7, in question 2, changes what a boot after a power cut sees: the kernel's check of an unclean volume waits for memory instead of mounting it read-only unchecked.

### 5. Security

* 7ab610e77 and 7644433c1 (#6700): rdpd keeps the password a client delegates after its authentication only when it is the RDP password the client proved, passes it to rdp-login, which gives it to the login keyring through PAM when it is also the account's own (`rdpd.8`, e2b76dce1; the installed-rdp case `keyring`, f1a591a31). Where does the password live in each process, for how long, and by what channel? Can a client make rdpd keep a password it did not prove?
* 26c30bc55 gives root of the installed system the team's five keys, each taken only from Tailscale's addresses (`nix/system/owner.nix`, `nix/system/team_authorized_keys`).
* a5179e819 mounts the GNU root's partition read only at `/run/rach2-gnu` and runs its programs in the desktop's session in bubblewrap; 2e2e4e7c3, 5b91f170f and 108c9ad28 put the GNU root's `git-upload-pack`, `git-receive-pack` and `git-upload-archive`, which another machine's git runs over SSH, and the agents layer's commands on the system's path.
* 35126c341, openat2's second lookup (question 2).
* 172935cee, the removal of homes (question 4).
* b64a219ca (#6701) holds the account in a background session while the login window starts its manager and keyring.
* f280e7615 has FreeRDP's NTLM server need only NTLM and Unicode in a NEGOTIATE_MESSAGE (`vendor/freerdp/ntlm-negotiate-flags.patch`).
* 89778a99f lets TCP listeners of one owner share a port by SO_REUSEPORT; fb5f6d2d5 (#6688) keeps TCP_DEFER_ACCEPT and reads it back as Linux rounds it.
* 226c753f2 gives `/proc/PID/root` from the reader's root.
* `tools/inspect/setid.allow` adds the manifests of the memory-pressure, stall-load, cgroup2 reclaim and ahcisafe images.
* Scripts that write a disk of the LENOVO or run as root there: `lenovo-swap/swappart.sh`; `tools/lenovo/memaccept/target.sh`, with swapoff, swapon and a run directory on `/data/trial`; `tools/lenovo/debian-ref/bootpart.sh` (624dce423); `ncq-trial/step.sh` and `ncqcheck.py`, which arm one trial boot in the boot partition's menu slot and write under `/data/trial/6703` alone. `AGENTS.md`'s rule on the owner's files on `/data`, `/var/lib/tailscale` and `/var/lib/rdp` holds for each.

## The areas

A commit counts in every area whose files it changes. Readmes and manual pages count in J, records and their scripts in K. The figures are from `e822c8906` to `5b28b7811`.

| | Area | Files | Added | Removed | Commits |
|---|---|---:|---:|---:|---:|
| A | Kernel memory: reclaim, swap, zswap, the OOM killer, paging | 41 | 14,470 | 716 | 131 |
| B | The block layer and AHCI | 9 | 1,638 | 193 | 19 |
| C | File systems | 38 | 1,596 | 455 | 30 |
| D | Drivers: i915, RTL8168, USB | 21 | 1,591 | 404 | 15 |
| E | The network stack | 6 | 287 | 55 | 10 |
| F | Signals, processes, the scheduler, the timer and the big lock | 42 | 1,322 | 164 | 45 |
| G | The NixOS system, `nix/` | 51 | 4,439 | 96 | 65 |
| H | The remote desktop and the vendored projects | 16 | 754 | 127 | 15 |
| I | Tools and tests | 166 | 31,268 | 756 | 205 |
| J | Manual pages and Readmes | 95 | 2,530 | 313 | 288 |
| K | `dev-log/` | 221 | 29,406 | 13 | 199 |

The GNU layer, `vendor/gnu/`, changes only in a line of `vendor/gnu/apps/Readme.md`.

### A. Kernel memory: reclaim, swap, zswap, the OOM killer, paging

Files: new `rach2/sys/mm/{lru,rmap,swap,swapfile,zswap,commit,psi}.{c,h}`; `pressure`, `paging`, `filemap`, `filecache`, `shmem`, `vm`, `kheap`, `mm` and `pagecache` in `rach2/sys/mm/`; `rach2/sys/proc/controllers/memory.c`; new `rach2/sys/lib/{lz4,aes}.{c,h}` and `rach2/sys/arch/x86/aesni.c`; `rach2/sys/arch/{i686,x86_64}/mmu.c`; `rach2/sys/ipc/sysv.{c,h}`.

Cards: #6584, #6587, #6588, #6589, #6593, #6596, #6599, #6600, #6601, #6608, #6610, #6611, #6612, #6613, #6616, #6623, #6624, #6626, #6635, #6636, #6641, #6646, #6648, #6652, #6653, #6656, #6657, #6659, #6660, #6665, #6666, #6667, #6673, #6676, #6693, #6704, #6706.

Why: the Lenovo stopped answering at 13:09 (UTC+6) on 19 December while the owner ran Unity and CLion on it by remote desktop (#6584). The owner approved the memory list at 18:23 that day: Linux's page lists and reverse map, swap on a partition behind zswap, encrypted, background reclaim with watermarks, pressure figures, a kill on a sustained stall, and no hold of the big lock over 16 ms in reclaim or swap. The memory acceptance on the Lenovo (#6628) and its runs in QEMU then found the faults the later cards fix: holds of the big lock that stopped SSH and ping, and in case 3 on the LENOVO a silence of up to 266 s while a runaway filled swap (#6665, #6672), traced to reclaim emptying the caches first, the reserve taken by the runaway, reads waiting behind the swap writer on a disk of one command at a time, and the stall rule's late start.

* The page lists and the reverse map (#6587, #6596): bf0dfc103 adds `rmap.c` and `lru.c`; 9ca7cfeb8 takes shared ext2 mappings' pages too and remembers evictions; 05a41cc03 sizes that history by memory; 85df03464, 52eb7f3b9, 3d702f5d1 and 9709ff3ba correct the lists' counts and ageing. 3f97d57eb (#6706) gives an emptied block of records back to the heap.
* Committed memory (#6593): ab752066d adds `commit.c`, Committed_AS and CommitLimit in `/proc/meminfo`, and refuses a charge by `vm.overcommit_memory` 0, 1 or 2 at mmap, brk, mprotect, mremap, a stack's growth, fork, exec and shared anonymous memory.
* Swap (#6588, #6599, #6600, #6601): b897c7dd0 adds `swap.c` and `swapfile.c`; e8d397d4b splits reclaim by `vm.swappiness` and counts swap in CommitLimit and the OOM badness; d03df7b2a, 05b1311fa, a69e986b5, 2a8f3f357, 6be6562da, 1c7a1983c, 0a9330be8, ab3b3b6d0 and b983eeb6b are the faults the swap probes found.
* Shared memory in swap (#6612): ad0840ae5, ab015c345, 45d777dc3.
* zswap (#6589): 1aa19f892, f6292de47, 0f62776a4.
* Encrypted swap (#6610): ac552a5d1, aa1261970, 4c6520546, 959849857 and fddb4c7d3. The AES code also adds `fpu_has_sse` to `fpu.c` and the AES-NI test to `cpu.c` (F).
* Background reclaim, pressure and the OOM killer (#6584): d54d3b54b adds kswapd0 in bounded batches, `psi.c` for the machine and each cgroup, memory.high and memory.low, a kill only on a sustained stall, and MemAvailable without the high watermark. 38ee5ebab logs swap's counts before a kill. 3c5f07042 ends a stale row of fruitless reclaims.
* The sustained-stall rule (#6611, #6618, #6624, #6646, #6657, #6658, #6693): ad7c121fa, then 5defa526e, 3e38f36c9, c8c1b8a2f, f9fd2f3d6, 85568a160, c83d3b54e, ace284257, c90cc364e, 9dbb61e60, 037bf86cd and 03233e49c, each named by its case in its subject; 109f3deee, 60f15cb17 and 735349b4e (#6693). 259086d67 holds a stopped session's work; read it with its neighbours.
* The balance of a batch (#6667): 4a7c83fd9, 2faca1d67, 47ca46fac, 7d9051748.
* Reclaim without progress (#6665): a4b3f3634, cd27bf528, 957ee9eb6.
* memory.high and memory.low (#6608, #6616): 2ff7db114, a25be4753, 8488e4aa3, 6669da55e, a72489138, d7aaf40bf, 919939a3a; 482cfc72f, c84fedf55 and 4d826fa01 name the scopes.
* The reserve and refused allocations (#6613, #6641, #6653, #6665, #6676): 1ebcf50d0, 005eff0c9, 5f3a38f7d, 5cead7d5a, 2067a8e92; 1ea1faec5 and 8a1eb52a9, which 4b5155c77 replaces for root's faults; fa6abfb75, 84f2d8634 and 4c0fcfee4, the ranking.
* Holds of the big lock (#6613, #6626, #6631, #6635, #6636, #6656, #6660, #6666, #6673): 66e86d81b, 2a2af6bb4, a64b92a4f, 0038c1b2a, fbe6364d3 and b4ae9acec in reclaim; ed65132b9 in the swap writer's temporary mappings; 9e297e8d9, 6d1457a47 and 36bde11ea in unmapping and zeroing; c25e8b1e7 in the zap; 22aeae5bf in an exit's walk of the file mappings; 6eeba532c, 31b5e42e1, 9cbaee5b8 and 42c28e860 in swapoff; 426a8df74, 980af13f9 and 57c4cdc43 in write-back's walk; a87ba72eb and 9ef4768b6 in a mapped file's write-back pass; cefb6c7e2 and 708aa3916 in the walks of the lists; 4a41d0695 names an unmap's waits.
* The swap writer's requests (#6652, #6657, #6665): ce1abf493 and c90e39798 let a write cross spare slots; 0deeabb74 lets it span 1 MiB; 85e040b41 and 984af2c9a shorten it on a disk of one command at a time (B).
* The fault's read-around (#6704): 2efd71a96.
* Device objects (#6648): f4b0ecf28, 2696f2b89 and 7e72e3dca.
* Swap-in after fork (#6659): f5b0683aa. A refused write-back (#6623): bd0e30cbd. 621e8344b drops the statements that there is no swap.

### B. The block layer and AHCI

Files: `rach2/sys/block/{ahci,block,diskcmd,diskinfo,request,lag}.c`, `block.h`, `diskcmd.h` and new `lagctl.c`.

Cards: #6584, #6600, #6613, #6619, #6625, #6644, #6647, #6651, #6663, #6664, #6665.

* Native command queuing (#6663): acb3be0fd, d473b83f9, b3cec616a, accd64163, 05c385282. See question 1. Records: [ncq.md](ncq.md), [ncq-trial.md](ncq-trial.md).
* Swap's writes on a disk of one command at a time (#6665): 85e040b41, 984af2c9a, 259344b6f.
* The reserved request (#6619): 8e97d0a9a, d1c600510, 59c7406a0.
* Swap's writes without a flush (#6625): e3eb31cfe adds `BLOCK_REQ_VOLATILE`, since a flush of QEMU's IDE disk after each run held the swap writer to 150 pages a second.
* The pool's wait line (#6647, #6651): 438fd3afc logs a wait for a slot at most once in five seconds.
* Fair slots (#6644): 150d1bbd0 and a35f38cce. Record: [ssh-holds.md](ssh-holds.md).
* The lag device's control (#6600): 73ac55339 adds debugfs's `block/lag`, for swapiomusl.
* d54d3b54b, 1ebcf50d0 and 2a2af6bb4 change `request.c`'s allocation under the reserve.

### C. File systems

Files: `rach2/sys/fs/{bcache,ext2,ext2_batch,ext2_check,ext2_file}.c`, `ext2_internal.h`, `fatcommon.{c,h}`, `procfs.{c,h}`, `synthfs.{c,h}`, `tmpfs.{c,h}`, `sleeplock.{c,h}`, new `nodelock.c`, `writeback.{c,h}`, `vfs.{c,h}`, `cgroup2/`, `fuse/cache.c`, `devfs.c`, `cpuinfo.h`; one line each in `debugfs.c`, `exfat.c`, `fat32.c`, `krffsmount.c`, `nsfs.c`, `rach2/sys/pstore/inode.c` and `rach2/sys/ipc/mqueue.c` for the new `bmap` operation; `rach2/sys/io/inotify.c`; one line of `rach2/sys/io/uring/uring.c`; `rach2/sys/syscall_fs.c`.

Cards: #6584, #6588, #6590, #6597, #6612, #6613, #6616, #6617, #6619, #6623, #6626, #6627, #6661, #6693, #6708.

* ext2 under memory pressure (#6617, #6619, #6623, #6627): 6a7b9eb8f, 07e397a4e, 7a49d845e, 48243eaa7, 981f6b06f. See question 2.
* The buffer cache's holds of the big lock (#6626): 8b32e9f86 and ee50bf3f5.
* Swap files (#6588): 73de93850 adds `bmap`; 19df35ccf adds `sleep_lock_try` and `vfs_node_trylock`, which wait for nothing and which lockdep does not record, for reclaim to take a file's pages under the file's lock.
* `/proc` and the sysctls: 210b647fb (swap's counts, `vm.swappiness` writable), ae2fddd00 (the reverse map's counts), 7cf35aa42 (`vm/page-cluster`, kept at 0), d54d3b54b (the pressure files), 226c753f2 (`/proc/PID/root` from the reader's root), e2bbe175e (`/dev` shown as devtmpfs), 60f15cb17 (`oom_kill_swap`).
* openat2's replay and tmpfs (#6708): 35126c341, 696bb691b.
* tmpfs and memfd in swap (#6612): ab015c345.
* inotify (#6661): adf1b5ea9 finds a watch through a hashed chain and closes an instance at the cost of its own watches, since `inotify_close` held the big lock 1.35 s on the Lenovo.
* d54d3b54b adds `bcache_scan`, reclaim's bounded batch of the buffer cache, and `bcache_changes`, by which reclaim passes the cache over until a buffer may have become one it can give back.

### D. Drivers: i915, RTL8168, USB

Files: `rach2/sys/network/driver/rtl8168.{c,h}`; `rach2/sys/usb/{usb,xhci,hub}.c` and `.h`; `rach2/sys/drm/i915/{i915.h,i915_gem.c,i915_gem_mman.c,i915_gem_shrinker.c,i915_vma.c}`; `rach2/sys/drm/{drm.h,drm_gem.c,bochs.c,virtio_gpu.c,virtio_gpu_blob.c}`; one initializer each in `rach2/sys/{dmabuf/udmabuf.c,media/v4l2.c,vfio/pci.c,kvm/vcpu.c}` for the new member of `vm_device_ops`. Nothing here changed since `2e44297c7`.

Cards: #6584, #6613, #6620, #6621, #6638, #6648.

* The RTL8168 (#6620): fbe41e250 moves the ring's service out of the interrupt and the big lock to a bounded poll in the thread krtl8168, as Linux's NAPI does. Record: [rtl8168-poll.md](rtl8168-poll.md).
* xHCI and USB (#6621): 70b937071, c053a8d41, 9caa4e1b6, 4f260209f and 8b10ad161. Record: [xhci-thread.md](xhci-thread.md).
* The mouse behind the Lenovo's hub (#6638): d906d4480, 13bd5042e and 9146da77f. Record: [mouse-hub.md](mouse-hub.md).
* i915 (#6584, #6613, #6648): d54d3b54b and 1ebcf50d0 put the shrinker under reclaim's rules; eeb12e2c1 revokes every kind of map of an object in one walk of the spaces on its list; daa48a2d7 and f09d2c51d have the shrinker give way every 2 ms or 8 objects.
* `drm_gem.c`, `bochs.c` and the one-line initializers: the device object's list of spaces, f4b0ecf28 (A).

### E. The network stack

Files: `rach2/sys/network/tcp/tcp.{c,h}`, `rach2/sys/network/socket/socket.{c,h}`, `rach2/sys/network/net.h`, `rach2/sys/syscall_net.c`.

Cards: #6584, #6594, #6613, #6637, #6665, #6676, #6688.

* FIONREAD, TIOCOUTQ, SIOCOUTQNSD and SIOCATMARK on Internet and packet sockets (#6594): 857428f83. Record: [rider-backend.md](rider-backend.md).
* SYNs at the reserve: b385f9140 takes a SYN from the reserve's first half and drops one only at half of it; 1ea1faec5 and 8a1eb52a9 drop one only in its last quarter. a328e7f68 and 3caa22525 change only `tcp.c`'s comment, to the reserve's ranking.
* SO_REUSEPORT (#6637): 89778a99f and bdb3a9276.
* TCP_DEFER_ACCEPT (#6688): fb5f6d2d5, since the Thrift server in JCEF's cef_server gave up when the option was refused.
* fbe41e250 changes `net.h` for the RTL8168's poll (D).

### F. Signals, processes, the scheduler, the timer and the big lock

Files: `rach2/sys/proc/{smp,sched,waketime,vdso,process_vm}.c` and their headers, `rach2/sys/proc/{process,percpu}.h`, `rach2/sys/proc/cgroup/`; `rach2/sys/arch/x86/{apictimer,fpu,cpu,cpuinfo,isr,itco,leave,pmu}.c`, `apictimer.h`, `fpu.h`, `rach2/sys/arch/arch.h`, the four `cpu.h`, both `sysnr.h` and the three `systab.c`; `rach2/sys/{syscall,syscall_proc}.c`, `syscall_internal.h`, `platform.h`, `component.{c,h}`, `rach2/sys/lib/spinlock.c`; `rach2/kernel.c`, `rach2/sources.mk`.

Cards: #6584, #6588, #6597, #6607, #6611, #6613, #6616, #6624, #6631, #6640, #6641, #6665, #6668.

* Measuring the big lock (#6613, #6616, #6631): `smp.c` samples each hold past 16 ms from the tick and bounds its running time by the cycle counter, and debugfs's `mem_lock` and `bkl/long` report them: 1b08632de, d0491802f, 71c9f3a95, cbb6dc685, 9e07fd843, b495f6bf6, 44ad014ca, 1248e58c0, 1cb3d79c0, 54273b6fb and f6cfa1744. a171c635d times a wait for the lock by the processor's counter. The stall suite's verdicts read these counts, so a wrong bound passes a hold it should fail.
* The timer's hold-off (#6668): f8b384c16 and 55264817f. Record: stall-runaway.md, "Case 1's hold of 8 s".
* Pressure in the scheduler (#6624): df32adda7 counts PSI's states at every wake and switch; 85568a160 (#6611) counts a thread a throttle's wake made ready as stalled until it runs.
* memory.high's penalty on the way back to user mode (#6584): d54d3b54b's `leave_memhigh` in `leave.c`.
* sigreturn (#6640): 1da2457ed restores a signal frame's floating-point state into the thread's own area. Record: [sigreturn-heap.md](sigreturn-heap.md).
* `/proc/cpuinfo` (#6597, #6607): acf827e5c gives Linux's `cpu MHz` and `bogomips` from the TSC's rate.
* The iTCO watchdog (#6584): af016fb2d reads SMI_EN back after the clear and logs a clear the firmware's TCO_LOCK refused.
* System calls: ab752066d charges committed memory at fork and exec; 5cead7d5a's rerun after ENOMEM is in `syscall.c`; swapon and swapoff take their numbers on both ABIs (b897c7dd0). 4b5155c77 adds the reserve's rank to `process.h`.
* `kernel.c` wakes kswapd0 from the tick (`mem_tick`), starts kusbd and krtl8168, and registers `block/lag`.

### G. The NixOS system, `nix/`

Files: `nix/desktop/` with `panel-keeper`, `login.py`, `rach2-xfce` and seven patches of Xfce and labwc, two of them new since `2e44297c7` (`labwc-absolute.patch`, `panel-tray-activation.patch`); `nix/memory/`; `nix/system/{default,rach2,lenovo,owner}.nix` and `team_authorized_keys`; `nix/rdp-server/`, `nix/rdp-sessions/`, `nix/wifi/`, `nix/compat/`; `nix/apps/` with the runners of Unity, Rider, CLion, Steam and Java, and new `git`, `gnu`, `gnu-programs`, `htop`, `obs`, `tools` and `zoom`.

Cards: #6582, #6585, #6586, #6590, #6592, #6594, #6595, #6597, #6605, #6606, #6607, #6609, #6614, #6615, #6622, #6677 to #6687, #6695, #6697, #6699, #6700, #6701, #6709.

* The desktop (#6586, #6590, #6592, #6595): cb750d8af and f078fc102 restart Xfce's panel; fff5d7252 escapes window titles as markup; ea87cdc0e and d32107cf3 bind the screenshot keys; 553a12e29 adds `rach2.desktop.oomScoreAdjust`. Since `2e44297c7`: a31fe3226 (#6686) has the panel's tray give a program an xdg-activation token, so that Telegram's window comes back from its tray; a6bd6701c (#6679) sends relative motion for labwc's absolute pointers, so that Blender's grab, turn and scale follow the pointer over the remote desktop; 084dc457f (#6678) leaves `SDL_VIDEODRIVER` unset at the machine.
* The memory settings (#6590): 709a41bbc adds `nix/memory/`; 662754de4 says that a machine without the partition boots 90 s late; 3f13dee89 gives disks and partitions udev's links.
* The accounts and the login (#6681, #6701): 172935cee leaves `desktop` and `test` out of the owner's machine and removes their homes (question 4); b64a219ca, 5e6243c80 and 4dae72600 hold the account in a background session while the login window starts its manager and keyring.
* The remote desktop's session (#6582, #6677, #6700): f091edfff draws each private desktop on the render node rdpd codes on; cf50b66f7 gives the remote session the account's `~/.config` and `~/.cache`, and 9ae3bc4ea drops the runners' `-r`; 7644433c1 opens the keyring over RDP (H).
* The GNU root's programs on the installed system (#6680, #6682, #6683, #6687): a5179e819 mounts the GNU root's partition read only at `/run/rach2-gnu` and runs its programs in bubblewrap; 13dbfcd7b, f9ca261e6 and 0ee5451e9 give OBS Studio and Zoom, with the portal's chooser; 9518d36a1 and dba3be76e choose the program's directory; e4eaba019 and 291ab123c give git and htop; 6d22b7d58 runs the demo system's programs and games from the GNU root; 6275a301a and c342dc620 give their pages and commands lines.
* The owner's tools (#6684, #6695, #6697, #6699): 4adaac860 gives Unity Hub's projects `-force-vulkan` at each login; 21dacf715 gives the JetBrains IDEs' sandbox `libudev.so.1`; f3582724c gives .NET SDKs 11.0 and 10.0 in one root; 3a6fc7d43 links each FHS root's `/etc/localtime` to the system's zone; 292e8696d adds GNU make; 2e2e4e7c3, 5b91f170f and 108c9ad28 add the GNU root's command-line tools that the owner's path lacked.
* The team's keys (#6622): 26c30bc55.
* Unity, Rider, CLion, Steam and Java (#6585, #6586, #6594, #6597, #6605, #6606, #6607, #6609, #6614): the runners and their proofs, as their subjects say; f213c0fad (#6709) has `desktop.sh -p` run xfce4-screenshooter on a copy of the account's settings.

### H. The remote desktop and the vendored projects

Files: `rdp/vaapi/encoder.c` and new `rdp/vaapi/qprate.{c,h}`, `rdp/graphics/gfx.c`, `rdp/capture/capture.h`, `rdp/server/{conn.h,connection.c,rdpd.c}`, `rdp/session/{desktop.c,proto.h}`, `rdp/multisession/{become.c,become.h,login.c}`, `rdp/Makefile`; `vendor/freerdp/build_freerdp.sh` and new `ntlm-negotiate-flags.patch`.

Cards: #6582, #6583, #6586, #6598, #6604, #6642, #6700.

* The picture's rate and sharpness on the HD 4400 (#6583, #6604): 9fecdc867, 81cca621e, 16d8c419d, 93156c36f, 450a781f4, f4165b975, 20f7b8cb4 and cd2084262. Record: [rdp-results.md](rdp-results.md).
* 691bf8971 (#6586) names XRGB or ARGB on the wire whatever the frame's byte order.
* f091edfff (#6582) passes `RDP_RENDER_NODE` to the session.
* 5d06e66ef (#6642) types characters on a keymap that is the main one with the character on an empty key.
* FreeRDP's NTLM server (#6598): f280e7615. `upstream.md` records the fault.
* The delegated password (#6700): 7ab610e77 and 7644433c1; question 5.

### I. Tools and tests

Files: 166. New guest probes in `tests/musl/` and `tests/`; the stall suite; the memory-pressure suite; the cgroup2 reclaim cases; the ahcisafe suite; `tests/system/rdp/`, its `clients/` among them, which the installed-rdp cases run; `tests/system/ext2cut/`; `tests/system/installed-desktop/`; `tests/graphics/lenovo/tilecheck.c`; 60 files of `tests/host/`, the host tests and their stubs; `tests/system/suites.mk`; new `tools/lenovo/memaccept/` and `tools/lenovo/installcheck/`; `tools/lenovo/debian-ref/`; `tools/inspect/setid.allow`, `tools/verify/{sizes.reasons,dbcheck.sh}`; the root `Makefile`, `mk/nix-system.mk`; `krffs/manifests/` and `krffs/gen_demo_{key,password}.sh`.

Cards: almost every card of the range adds or changes a test; those named here own one.

* Probes of memory: lrumusl (cce5a1404, #6587), commitprobe (81e7d7198, #6593), swapmusl (487cb64dc, fc6ae549b), swapoffmusl (8cf5461a7, #6601), swapvmamusl (4780194d8, #6599), swapiomusl (a5891c636, #6600), shmswapmusl (7721e2dd5, #6612), zswapmusl (d4642764d, #6589), swapcryptmusl (62e1864b7, #6610), psimusl (20f555e18, #6618), stallkillmusl (84664549e, #6611), wsetmusl (#6596), inotifyclosemusl (8d2bf5d03, #6661), memprobe's zap (c52d1b79f, #6636). memprobe judges the frames' return by MemAvailable since 9d8bd3bfa, and oom-two-users' worker fills memory alone until the kernel counts a kill since 757f69ec1 (#6706). Several are manual checks outside the suites, as their subjects say.
* Probes of the network and mounts: tcpwholemusl (6e22fa868, #6594), sockoptmusl's SO_REUSEPORT and TCP_DEFER_ACCEPT rows (de5ad5626, 89d608d3b), mountprobe's binds through `/proc/self/fd` (e13aa1d8e, #6708).
* Suites: the stall load and suite (9d1ff4f2a, d8c1290fc, c1ed6e3c0, 8f5edc0ef and their later fixes); six working sets during exhaustion (131435bc4, #6591); the cgroup2 reclaim cases (c9ee7f8bc, #6608); ahcisafe (3815e10b5, 468670957, #6664); the rdp suite's ntlm-case and round_trip_spikes (6a9b14a5a, 63a3c6748); installed-rdp's blender (f4e06e4f1) and keyring (f1a591a31) cases, and the sessions case's settings (00800f17e).
* The AHCI host test's model of queued commands (20a478be8) and the timer host test's hold-off (41e27609b).
* ext2cut refuses io_uring to the QEMU it starts (0f7543642, aa0a8e319, e26db97fa, #6461).
* loopdevprobe takes its deferred LOOP_CLR_FD on a native machine without finding the holder (3be25d5a4, #6675). Record: [loopclr.md](loopclr.md).
* The memory acceptance on the Lenovo, `tools/lenovo/memaccept/` (#6615, #6628, #6630, #6634, #6654 and others). These run as root on the owner's machine.
* `tools/lenovo/installcheck/` (#6633, #6694): see question 4.
* The native cases' and the camera's accounts (613ba1d45, 5c2110961, 06aac8bea) and memaccept's (c7fec96c3): see question 4. gen_demo_key.sh and gen_demo_password.sh lock with a file made under noclobber (23bf5d3c1), since the testing host's mkdir lets two runs make one directory.

### J. Manual pages and Readmes

Pages: new `swapon.2`; `brk.2`, `cachestat.2`, `execve.2`, `fork.2`, `ioctl.2`, `bind.2`, `listen.2`, `setsockopt.2`, `mount.2`, `process_madvise.2`, `process_mrelease.2`, `shmget.2`, `sync.2`, `syscalls.2`, `uname.2`; `proc.5`, `debugfs.5`, `cgroup2.5`, `sysfs.5`, `tmpfs.5`; `disk.7`, `memory.7`, `tcp.7`, `limits.7`; `rdpd.8`, `rdp-cred.8`, `watchdog.4`; new `git.1` and `htop.1`, and `obs.1`, `zoom.1`, `rider.1`, `unityhub.1`, `busybox-util-linux.1`, `busybox-klibc-utils.1`; `man/aliases`, `man/programs.md`. Readmes and other documents: the top Readme and `rach2/Readme.md`; `rach2/sys/mm/`, `block/`, `usb/`, `network/`, `proc/`, `proc/controllers/`, `arch/x86/`, `drm/i915/`, `io/`, `ipc/`, `signal` and `watchdog`; the file systems' `ext2`, `vfs`, `synthfs`, `tmpfs` and `debugfs`; `rach2/{cmdline,ia32,syscalls}.md`; `nix/`, `nix/memory/`, `nix/wifi/` and those of `nix/apps/`'s modules; `rdp/`, `rdp/measure/`, `vendor/freerdp/`, `vendor/gnu/apps/`, `krffs/`, `mk/`; `tests/kvm/`, `tests/host/`, `tests/cases/`, `tests/native/`, `tests/graphics/`, `tests/fixtures/user-test/`, `tests/system/rdp/`'s two, `tests/system/suites.md`; `tools/` and the three of `tools/lenovo/`.

* #6629 checked the pages and Readmes at the heads f0f3c9f5c and 3f477ab15 and changed documents alone, to ff51ccf24. The cards after it changed their own pages and Readmes.
* Check `proc(5)` against `procfs.c` for meminfo's, vmstat's and the pressure files' fields, `oom_kill_swap` among them; `swapon(2)` against `swapfile.c`; `debugfs(5)` against `mem_lock` and `bkl/long`; `memory(7)` and `rach2/sys/mm/Readme.md` against the reserve's ranking and the two kill rules; the block layer's Readme against `ahci.c`'s queued path; `rdpd(8)` against the delegated password's path.

### K. `dev-log/`

221 files, all under `dev-log/92-apps/` but for `dev-log/upstream.md` and `dev-log/78-intel/78-20/candidate.sh`, which stages a trial on a root-image system (2d3c7aefc). The records name their cards:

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
| `stall-runaway.md`, `swap-runs.md` | #6657, #6658, #6667, #6668, #6669, #6671, #6673 |
| `first-pass.md` | #6674 |
| `ping-silence.md`, `runaway-stop.md` | #6672, #6676, #6665 |
| `stall-start.md` | #6693 |
| `noncq.md`, `noncq-logins.md` | #6702, #6704 |
| `ncq.md`, `ncq-trial.md` | #6663, #6703 |
| `host-stand.md` | #6692 |
| `swapin-shared-frame.md` | #6659 |
| `call-wait.md`, `prefault-wait.md` | #6641, #6653 |
| `sigreturn-heap.md` | #6640 |
| `ssh-holds.md` | #6644 |
| `case5-qemu.md` | #6655 |
| `memaccept-trial.md`, `memaccept-i686.md`, `memaccept-debian.md` | #6628, #6634, #6654, #6630 |
| `lenovo-swap.md`, `lenovo-install.md` | #6590, #6630, #6632, #6662 |
| `loopclr.md` | #6675 |
| `rtl8168-poll.md` | #6620 |
| `xhci-thread.md`, `mouse-hub.md` | #6621, #6638 |
| `rider-backend.md` | #6594 |
| `unity-segv.md` | #6643 |
| `owner-apps.md`, `crysis-owner.md` | #6680, #6682 to #6685 |
| `install-proof.md`, `menu-starts.md` | #6689, #6696 |
| `user-test.md` | #6639, #6690 |
| `end-batch.md` | #6705, #6709 |
| `end-list.md`, `rdp-results.md`, `upstream.md` | changed, not new |

The scripts and programs beside them, in the directories of the same names, are the loads and steps the records ran. Those that boot or write the LENOVO are `lenovo-swap/swappart.sh` and `datacheck.py`, `memaccept-trial/{trial,settings}.sh`, `writeback-holds/trial.sh`, `xhci-thread/measure.sh`, `mouse-hub/camrun.sh`, `ncq-trial/step.sh` and `ncqcheck.py`; `crysis-owner/proof.sh`, `install-proof/desk.sh`, `portal2-sdl/run.sh` and `user-test-lenovo/` run programs there as the owner, on copies, with the owner's home read only. `lenovo-swap/install.py` runs in QEMU only.

## Left for later in end-batch.md, and why

[end-batch.md](end-batch.md) puts every open card, known fault and pending request of the milestone in the end's first batch. What it leaves out of the release is of two kinds, as `AGENTS.md` sorts them: a difference from Linux that is no crash, no data loss, no security fault and nothing a release case or a program the project targets needs goes to a list for later; and a fault seen once and not again waits until it is seen again. A finding on one of these is new only when it shows more than the list says: lost data, a crash, a security fault or a failed release case.

* Differences from Linux in the kernel: reclaim's three (#6599); tmpfs keeping its pages while file pages are read back (#6654); krtl8168 at ordinary priority where Linux would use SCHED_FIFO 50 (#6620); hung-task reports naming threads parked for a core dump (#6605); PT_GNU_STACK ignored and no READ_IMPLIES_EXEC (#6597); a FUSE unmount of 74 to 149 ms against Linux's under 3 ms (#6549); zswap without a shrinker, cgroup limits or compaction (#6589); what the memory research left out, Multi-Gen LRU, KSM, compaction, NUMA balancing, more codecs, hibernation and remote swap (#6584); a rename over an existing file that still writes at once (#6571).
* Beside end-batch.md, [ncq.md](ncq.md)'s "Left" for the queued commands: the swap writer keeps one request in flight; the queue is at most 8 deep where SATA allows 32; a failure the device's log does not name fails every command in flight with EIO, where libata retries those it does not blame.
* Seen once and not again: an i686 writer 6 minutes in D state in `bcache_wait_unheld` before its fix (#6617); a period lost from Mousepad's line at `1687f4b54` (#6639); xfsettingsd killed at a run's teardown ([install-proof.md](install-proof.md)); the accounts case's hang (#6541); d3d11's death (#6511); and the doubts carried from [end-list.md](end-list.md).
* The testing host's own stands: holds of the big lock over 16 ms in reclaim on the testing host, each after as long a stretch without a tick (#6613), and SSH probes over 3 s inside Hyper-V's stands of every guest ([host-stand.md](host-stand.md)). They are the host's, as the testing skill tells them apart.
* Programs and the NixOS system, no kernel fault: Rider's narrow New Solution dialog, Zoom's output slider, OBS's skipped frames at its start, wlan0's DORMANT state, VS Code's slow git through the GNU root (#6690); LibreOffice's light look, Mousepad's slow first start, the remote desktop's designed refusals ([menu-starts.md](menu-starts.md)); the GNU root's programs in bwrap seeing other accounts as nobody, Unity Hub's fixed store path ([owner-apps.md](owner-apps.md)); 397 names left out of the commands list (#6698); mpv's SIGSEGV from FFmpeg's v4l2 demuxer, and the 66 entries of [upstream.md](upstream.md), each worked around or harmless here.
* Kept out of the release on purpose: `later/firefox-crash-dump`, whose cbb725252 lets the maker of a user namespace trace the processes in it and needs a review of its own (#6407); `task/6490`'s port of `vendor/hostap`'s patch, which waits for the GNU root's next rebuild.
* Waiting for the owner, with no code: the remote desktop from the owner's clients (#6690, #6598), Unity in the owner's session (#6614, #6586), the remote Xfce settings left in `~/.config/rdp-xfce` (#6682), `rach2-steam-launcher` in the owner's profile (#6678, #6689), Portal 2 online (#6678), and Windows's remote desktop as a reference (#6071).

## Owed from the release of 19 December

`225f84568c..e9fa873865`, 38 commits, 98 files, +5,144 -583, which master took without a review, and `4c5fbb5dd` on master after them.

* File systems, to read first: 0d69d640f and a21d23183 write ext2's table block in part for one inode, so that a save beside a large copy writes none of the copy's blocks; 2a42f0d43 leaves a move between directories in the cache with the file's count held one above its names until the medium has the old name's removal, so that a move no longer waits for three flushes; 74d217edf. `rach2/sys/fs/{bcache.c,bcache.h,ext2.c,ext2_dir.c,ext2_file.c,ext2_internal.h}`. Their cases are ext2cut's saves-copy (491ab9b4e) and its moves (fbec3869a); records 1ffcf126d and a0de612ad.
* Memory: ddaf83a1c keeps a killed program's space on the OOM killer's list until its pages are back and frees its private pages at once when only a reader of its memory holds it; 6a0c37a5c removes its file mappings at the reap, so that a memfd only its mapping keeps gives its pages back; 04fbdf0f0 walks every process's regions at a memory file's change of length only when it shrinks. `pressure.c`, `mm.c`, `paging.c`, `shmem.c`, `controllers/memory.c`.
* Processes and locks: b08b812ec has a thread take a signal pending for its process only once a post or its own state marks it; 093c114ea bounds a spinlock waiter's turn under a hypervisor; eec353303 skips the real-time lists while no real-time thread is queued; e7fc16e66 kicks every other started processor when the scheduler is turned on.
* Network: 80258e57e, 5ede7437c, a63941c6a (IPv4 multicast by `lo`, by IP_MULTICAST_IF and with TTL 0), 2680d1761 and 65b15974a (IPv6 neighbour failures and their errors' card), 360027a90 (an IPv6 Packet Too Big to a connected UDP socket), 3f87cf5a4 (TCPSynRetrans).
* Drivers: b3bd982a4 reserves the virtio GPU's plane command room before a commit; ebfa6497f counts a vkms composer pass late by any frame's CRC.
* Tests: loopdevprobe waits for udevd's holds (1c185cc78), lenovoacpi unblanks the console (e9fa87386), the limits case's memfd victim (eadc0778b, 6ead70f17), and host-test rows for the network and virtio GPU repairs.
* f1b57725c drops `lenovo beside` from `tools/flow/machines`.
* `4c5fbb5dd` (#6581): the volume, brightness and power keys of the installed desktop, through labwc's bindings to pactl and brightnessctl, with the power key left to logind.
