# A copy's pre-fault refused a frame at the reserve

[Issue #6653](https://github.com/toksaitov/rach2/issues/6653): #6628's trial of the memory list on the LENOVO, at a5ba6ea03, had memaccept's case 3 refuse the remote desktop's terminal, xfce4-terminal of the account `test`, its user pages at the reserve. GTK's `memfd_create("gdk-wayland")` failed with EFAULT, and the terminal then ended on its own null pointer, which case 3 counts as a bad-access kill. The name lies in libgdk's read-only data, a page of a file that reclaim had dropped. Linux's would wait for the page.

## The cause

`memfd_create` copies its name with `strncpy_from_user`, which brings each page in before it reads it, as `strnlen_user`, `get_user_u32`, `cmpxchg_user_u32` and every `vm_prefault_range` do: the futex calls, the sockets, a pipe's splice, ext2's and the VFS's writes, KVM's faults and `user_buffer_ok`. The page's resolution was refused its frame at the reserve (`alloc_user_frame`, under the read of the file's page), answered 0, and the helper answered EFAULT. A copy through `arch_user_copy` waited already: its fault in kernel mode, refused a frame, waits for reclaim (`fault_oom`) and the copy goes on. #6641's wait at the dispatcher (`syscall_refused_wait`) runs again only a call that fails with ENOMEM.

## The change

* `prefault_locked`, under every pre-fault, clears the thread's `frame_refused` before each page's resolution. When a page fails with it set and the caller holds the regions' lock once to read, it lets the lock go, waits in `mem_call_wait` under the big lock as a refused call does, takes the lock again and brings the whole range in again. It answers 0, and the caller EFAULT, only once the wait ends without the frames: the process is a victim or on its way out, or SIGKILL is pending.
* The wait is in the pre-fault and not at the dispatcher, as Linux's allocator waits in reclaim under a fault and `get_user_pages`. A call may fail with EFAULT after work it cannot undo, which a second run of the whole call would repeat.

## Proof

Each load ran on two kernels built from the same tree: the milestone head 7615a67c2 without the change, and the change, 2067a8e92, with it, built before it was rebased onto f87d5e81d, whose commits since 7615a67c2 change only records under `dev-log`. The guests ran under KVM on the testing host, with #6628's settings: zswap lz4 at 20%, swappiness 100, page-cluster 0, watermark_scale_factor 125. The scripts are in [prefault-wait](prefault-wait). `proof.sh` boots memaccept's os-real guest, starts four `namer`s as the account `test`, each on a file of its own on `/data` whose first bytes are `gdk-wayland` and its NUL, and runs five rounds of case 3. Each round of a namer drops the file's page from the file cache (`POSIX_FADV_DONTNEED`), maps the file private and read-only, calls `memfd_create` with the name in the mapped page, and unmaps it. The unmap of the file's last mapping frees the file's pages in memory, so the call's pre-fault reads the page into a new frame each round.

| Guest | Without the change | With it |
|---|---|---|
| os-real x86_64, 4 GiB, 4 GiB swap | 16 of 32,159 calls failed with EFAULT, 4 in each namer, from 25 s to 289 s of the guest's clock, in every round, 6 of them in the second of a kill | none of 32,021 failed |
| os-real i686, 1 GiB, 1 GiB swap | 18 of 22,305 calls failed with EFAULT, 4 or 5 in each namer, from 22 s to 85 s, in every round | none of 21,823 failed |

The kills were the same on both kernels: in each round the runaway alone died, at 7680 MiB on x86_64 and 1792 MiB on i686, with the reason no progress or out of memory, either kernel giving each. Every namer ended on the run's SIGTERM with status 0, and the namers ran as many rounds with the change as without it, within 0.5% on x86_64 and 2.2% on i686. The two kernels' guests ran at once. One SSH probe of case 3 failed on each kernel on x86_64, 1 of 142 without the change and 1 of 140 with it, and none on i686, of 37 and 36.

Two earlier forms of the load, each run once on x86_64 without the change and three rounds of case 3, showed less. A namer that mapped its file once and dropped the page with `MADV_DONTNEED` and `POSIX_FADV_DONTNEED` never reached the refusal: a private mapping of an ext2 file shares the file's pages in memory, which keep the page while any mapping of the file is left. One namer that also wrote its counts each round failed once in 1657 rounds without the change, since the round's other allocations waited at the reserve before its `memfd_create`.
