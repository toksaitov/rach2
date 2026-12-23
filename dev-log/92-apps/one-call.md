# The cost of one file call

Task 6879. The first kernel was the joined one, `72c024d678` of `later/moved-out`. The reference was NixOS's Linux 6.18.67 with its default mitigations. The two guests ran one at a time under KVM on WSL, with four processors, 2 GiB of memory and `-cpu host`. They took separate disposable overlays of one ext2 disk image, which Linux mounted through ext4. Each ran the same static musl program as init, without a desktop or another user thread. The first table was sent on the issue before the work on the repair began.

## Calls

[measure.c](one-call/measure.c) warms each name, then measures the middle of five turns of 11968 operations. A hit and a missing name already asked for are separate rows. The open row includes the close, and the openat row names the basename from a directory descriptor opened before the timed interval. Close alone closes batches of 64 descriptors opened outside the interval. The clock and loop overheads are included in both kernels' figures. The first two guest boots had cycle accounting off and Linux's default accounting respectively. The third turned `rach2.cycleaccount` on. All three reached `MEASURE DONE` and powered off. [rows.tsv](one-call/rows.tsv) gives all three figures, in microseconds.

The ext2, tmpfs and overlay paths have 2, 5 and 10 components. The files of the synthetic file systems have the depths their interfaces supply: proc's version, self/exe and self/task/1/status, and sys's kernel directory, CPU online and CPU0's cache index 0 size. Each has an absent sibling. A path deeper than those interfaces supply has no corresponding row. The CPU cache's text is generated at open on Rach2 and at read on Linux, so their opens by themselves do different amounts of work.

Some of the rows with cycle accounting off, in microseconds:

| Operation | Volume and depth | Rach2 | Linux |
| --- | --- | ---: | ---: |
| gettid | | 0.065 | 0.299 |
| Open and close, hit | ext2 10 | 1.821 | 2.944 |
| Open, miss | ext2 10 | 1.200 | 2.000 |
| Openat and close, hit | ext2 2 | 2.275 | 2.282 |
| Openat and close, hit | ext2 5 | 3.944 | 2.327 |
| Openat and close, hit | ext2 10 | 7.018 | 2.945 |
| Openat, miss | ext2 10 | 5.416 | 1.475 |
| Stat, hit | ext2 10 | 0.713 | 2.167 |
| Access, hit | ext2 10 | 0.676 | 1.922 |
| Fstat | ext2 10 | 0.121 | 0.738 |
| Close | ext2 10 | 0.269 | 0.769 |
| Stat, hit | overlay 10 | 6.283 | 3.081 |
| Open and close, hit | sys 8 | 65.992 | 5.468 |

The entry of a call by itself is short. [entry.c](one-call/entry.c) makes a million native gettid calls in each of five turns, with the counters of `bkl/calls` restricted to the one thread. The whole user loop on Rach2 had a median interval of 62.814 ns per call with the cycle account off and 69.377 ns with it on. Linux's was 382.624 ns. With the account on, `smp_call_end` had counted 97822 us in the five million timed calls, or 19.564 ns per call from the C entry's reading of the TSC to the handler's return. The rest of the user loop's time includes the assembly entry and return, the count in `smp_call_end`, `isr_leave`, the user's instructions and any interruptions. The Linux reference had no corresponding file for this count. The interval from `bkl/calls` does not count the whole entry and exit separately. No fixed syscall entry deficit appeared in these guests.

## A relative open on ext2

The earlier study in [start-faults.md](start-faults.md), under "The steps counted", broke the absolute cached open into its walk, name-cache and mount locks, search permissions, descriptor and name record. A new scratch kernel measures the stages of a relative open instead. [profile.diff](one-call/profile.diff) is its change to `72c024d678`; the program is `measure.c` built with `PROFILE_RELATIVE`. Cycle accounting was on. The counters include their own readings of the TSC and cover 71808 calls of each kind, including the warm turn. The durations are means, in nanoseconds per open.

| Interval | Hit | Miss |
| --- | ---: | ---: |
| `open_from_user` | 3822 | 3603 |
| Copy user's text | 14 | 15 |
| Try unlocked path | 40 | 38 |
| `join_path_at` | 3127 | 3112 |
| of which `fd_dir_path` and its setup | 3045 | 3035 |
| `open_named` and `open_done` | 550 | 360 |

`join_fd_dir` takes the descriptor's directory, then asks `fd_dir_path` to produce its absolute name before keeping it as the start of the forward walk. `vfs_node_path` calls `ext2_path` to read each parent and its name for this purpose. The walk already has the directory's node from its descriptor. The backward walk pays for the reported name and the prefix that the full resolver skips. The expense is present for a cached missing name as well as a file found. The existing unlocked path builder sends names relative to a descriptor to the full open.

`open_unlocked_at` now starts an ordinary read-only basename lookup at a held, non-root ext2 directory descriptor on the ext2 root, using the same cached resolver and its search checks as the absolute open. A cached missing name answers immediately. A regular file found there still makes its full name; the walk's sequence must agree once that name is made. Other cases use the full path. The descriptor's hold lasts through the call. The path of the file found is still required by `open_record_parent` for inotify and by the description's recorded-name fallback in procfs when its selected entry's parent can no longer be named. Eliminating that reconstruction requires changes to the name records and their users.

Three alternating turns with the same base kernel and the scratch repair, at depth ten, with cycle accounting on, in microseconds:

| Turn | Hit before | Hit after | Miss before | Miss after |
| --- | ---: | ---: | ---: | ---: |
| 1 | 6.887 | 6.689 | 6.152 | 0.459 |
| 2 | 6.987 | 6.802 | 6.208 | 0.460 |
| 3 | 6.635 | 6.645 | 6.380 | 0.457 |
| Median | 6.887 | 6.689 | 6.208 | 0.459 |

The missing-name median fell by 92.6 percent. The found-file median still contains the reverse path. The repair is commit `08ebfd26e` on the task's branch, whose base is `ef51fa9d22` of `later/volume-study`. Three more turns of the same fixture at that commit, with cycle accounting on, were 6.437, 6.316, 6.243 us for a hit and 0.439, 0.443, 0.409 us for a miss. The task's base differs from the joined kernel, so these last figures alone are not the paired measurement of the gain.

## Proof and limits

Both architecture builds of `08ebfd26e` linked. The existing [open-locks/race.c](open-locks/race.c) ran directly as init on a fresh ext2 disk in each of two four-processor guests. On x86-64 the rename, unlink, mount and namespace races completed 74070, 218509, 116815 and 7108 opens respectively; on i686, 70824, 161054, 43622 and 3729. Both ended `RACE DONE`. [relative-race.c](one-call/relative-race.c) ran on both kernels too. The directory's name exchanged 300 times, a bind covered it, procfs reported its opened name and an inotify watch got the parent's event, and an unprivileged child with no search permission received EACCES for both a found and a missing file. It checked 4520 open/miss pairs on x86-64 and 2820 on i686. Both ended `RELATIVE RACE DONE`. All these guests powered off. No suite or review ran.

The manager's finding on task 6858 assigned Steam's multi-threaded walks through its tmpfs container to task 6881. The single-thread ext2 call is the repair here. The application-specific mix of filesystem paths and misses was not traced with strace in this run. Deep overlay walks and CPU cache text generation remain measured candidates; the program-specific counts needed to justify either change have not been obtained. The Lenovo's timing run is the manager's separate step. No install took place here.

[The follow-up](one-call-followup.md) measures the remaining work in an absolute open, including under Bubblewrap's tmpfs root, and records the next two repairs and their proof.
