# Absolute opens under a tmpfs root

Task 6879, continued on December 23 after the [first study](one-call.md). The base for these measurements is `95ec8b1176` of `later/renamed-directory`. The integration branch `later/one-call` has `c2208b3bf7`, which retains one pending descriptor for an absolute open, and `9f68cf510c`, which counts the namespace locks a thread holds. The same changes on the task's assigned branch are `ca99257068` and `96b352961b`. The earlier relative-descriptor repair remains on the task branch alone. It cannot take its cached walk in a container with a tmpfs root, and task 6882 follows [that case](relative-names.md).

## The stages of an open

The four-processor WSL guest ran one static musl thread on QEMU/KVM with 2 GiB and `rach2.cycleaccount`, on a disposable ext2 image. The three forms of the same probe are in [measure.c](one-call/measure.c). `PROFILE_ABSOLUTE` times one existing file at depth ten on each volume. `CONTAINER_ROOT` makes a new mount namespace, mounts a tmpfs as the root, binds the ext2 tree below it and chroots. `BWRAP_PATH` instead runs the cached NixOS Bubblewrap 0.13.1 executable with a new PID namespace, a tmpfs root, the ext2 bind, a read-only /nix bind, /dev and /proc. Its static child makes the other tree directly on the tmpfs and exits. Init waits for it and powers off the guest. For the last form the disposable disk holds the executable's Nix closure, queried with `nix-store --query --requisites`, and 128 MiB of ext2. For example, build the x86-64 probe with `RACH2_ARCH=x86_64 vendor/musl/muslgcc -O2 -static -DPROFILE_ABSOLUTE -DBWRAP_PATH='"/nix/store/PATH/bin/bwrap"' dev-log/92-apps/one-call/measure.c -o build/tmp/one-call-init`, substituting the closure's path. The first Bubblewrap boot failed to mount its initial tmpfs because the small root lacked /tmp. With that directory present all later boots reached `BWRAP MEASURE DONE` and `MEASURE DONE`.

[absolute-profile.diff](one-call/absolute-profile.diff) and [bwrap-profile.diff](one-call/bwrap-profile.diff) instrument the scratch kernel on the base. The latter selects the child named `measure` rather than init. Neither change is in the kernel repair. [absolute-stages.tsv](one-call/absolute-stages.tsv) gives the sums in microseconds for 11968 opens in each turn. The columns below are the middle of five means in nanoseconds, with the warm turn omitted and the counter reads included. The rows include nested intervals and their medians need not sum. The host's pauses in the runs varied which intervals received the elapsed time.

| Interval | ext2 root, ext2 | ext2 root, tmpfs | Bubblewrap, ext2 bind | Bubblewrap, tmpfs root |
| --- | ---: | ---: | ---: | ---: |
| Whole open handler | 2357 | 3594 | 2488 | 3299 |
| User text | 30 | 35 | 33 | 40 |
| Unlocked attempt | 2260 | 494 | 292 | 323 |
| Descriptor reservation(s) | 99 | 203 | 190 | 212 |
| Path walk(s), with held-name capture and locks | 1594 | 1619 | 1581 | 1394 |
| Final file check | 37 | 66 | 62 | 67 |
| Install description and descriptor | 134 | 182 | 182 | 182 |
| Of which copy opening path | 43 | 50 | 49 | 53 |
| Of which type's open operation | 13 | 19 | 17 | 10 |
| Enter big lock, including wait | 0 | 1206 | 62 | 1081 |
| Open notices | 0 | 24 | 20 | 23 |
| Close handler | 262 | 369 | 1438 | 377 |

With the tmpfs root, the bound ext2 file also falls back to the full walk. No large additional cost in installing a description appears. The manager's Lenovo reading found that the installed kernel's open took the big lock for ext2, whereas the joined kernel already opens cached ext2 paths without it. The Linux column of the manager's first Lenovo table used an overlay instead of ext2, so it is unsuitable as an ext2 reference. The manager also measured 0.47 s of `vfs_ns_held_other` in Steam's start on the Lenovo. This kernel's measurement below concerns that function itself.

The absolute path already supplied to the call is copied by `ofd_record_path`. Its held `vfs_name` follows the selected entry through moves, and procfs normally reconstructs that entry's present path on demand. The saved text remains necessary if the entry and its parent's name have both gone, and for types without a reverse path. The inotify parent lookup is already conditional on a watch on the file's file system. Both mechanisms remain as they were.

## The repairs

An absolute cached open that gives up after reserving a descriptor now passes the pending slot to `open_file`. The full walk consumes or frees it on the same paths as a slot it reserved itself. The descriptor still becomes visible only on installation. No path checks or file-system operations are skipped. Six paired depth-ten turns without a tmpfs root, with the same 95ec8b1176 base and a scratch change implementing the reservation, put tmpfs open with close at 3.000 us before and 2.718 us after (the middle of the six per-boot medians). [absolute-paired-rows.tsv](one-call/absolute-paired-rows.tsv) gives the individual results.

The second change counts distinct namespace locks in the thread at the sleeping lock's first take and last give. Nested holds of one lock count once. A bind shares its base's lock, and a mount constructor's direct take of its own lock is counted by the same mechanism. With a process running, `vfs_ns_held_by_caller` tests the thread's counts and `vfs_ns_held_other` needs at most the ownership of one namespace lock, the supplied mount's base. Before the first process runs both use the old mount-table scan.

[container-pressure.c](one-call/container-pressure.c) mounted 32 other tmpfs volumes below a tmpfs process root with an ext2 bind. It looked up 12288 absent names on each type, so the name cache had to give old entries back, repeated a lookup and unmounted the 32 volumes. [ns-profile.diff](one-call/ns-profile.diff) measured the former scan and the counted result in the same scratch kernel and stopped if they differed. The 4096 complete timed queries agreed. The mean, with the cycle readings included, was 120.4 ns for the scan and 9.0 ns for the counted answer. [namespace-stages.tsv](one-call/namespace-stages.tsv) has the four groups. The kernel reached `PENDING DONE` and powered off. A timing of the whole Lenovo start is needed to measure the gain there.

A cache hit must keep its entry and node alive until it takes the node's own hold. The walk sequence alone does not do so because trimming the cache can evict and free an entry without a namespace change. Removing the bucket lock would require a reader lifetime and deferred reclamation mechanism. A scratch [change](one-call/step-hash.diff) mixed the directory address in one word instead of hashing each byte, and counted ordinary hits before restoring interrupts. Its quiet-cache results did not establish a gain, so it was left out. [step-paired-rows.tsv](one-call/step-paired-rows.tsv) gives the three ordered turns on the base, the reservation, the namespace count and the scratch cache change. The same three turns with the tmpfs root made by `CONTAINER_ROOT` appear in [container-rows.tsv](one-call/container-rows.tsv).

## Open, stat and access in Bubblewrap

`PROFILE_STEPS` measures the three operations at depths 2, 5 and 10, for a present and an absent name. The following is the middle of three paired per-boot medians, in microseconds, with cycle accounting on, on `95ec8b1176` and `9f68cf510c`. Each cell is before / after. All six guests reached both completion marks and powered off. [bwrap-rows.tsv](one-call/bwrap-rows.tsv) gives the individual turns.

| Volume | Depth | Open+close, hit | Open, miss | Stat, hit | Stat, miss | Access, hit | Access, miss |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| ext2 bind | 2 | 2.132 / 1.635 | 1.284 / 0.994 | 0.993 / 0.956 | 0.814 / 0.680 | 0.912 / 0.907 | 0.748 / 0.763 |
| ext2 bind | 5 | 2.450 / 1.480 | 1.676 / 1.121 | 1.354 / 1.334 | 1.064 / 1.219 | 1.366 / 1.246 | 1.297 / 1.219 |
| ext2 bind | 10 | 2.950 / 2.958 | 2.065 / 2.102 | 1.841 / 1.840 | 1.684 / 1.413 | 1.829 / 1.938 | 1.865 / 1.973 |
| tmpfs | 2 | 1.753 / 1.757 | 1.103 / 0.869 | 0.886 / 0.778 | 0.721 / 0.641 | 0.852 / 0.760 | 0.439 / 0.670 |
| tmpfs | 5 | 2.227 / 1.783 | 1.356 / 1.200 | 1.046 / 1.069 | 0.895 / 0.986 | 0.893 / 1.091 | 1.110 / 1.014 |
| tmpfs | 10 | 2.487 / 2.438 | 1.870 / 1.677 | 1.516 / 1.599 | 1.504 / 1.426 | 1.670 / 1.617 | 1.500 / 1.512 |

The difference is clearest in opens whose first walk failed. Several rows are too close to distinguish from host variation. The quiet cache does not reproduce the share of the name cache's deferred puts seen during Steam's start. The same cache limits, name lifetime and checks remain in use.

## Proof

Both kernels linked on each of the task and integration branches. The two new narrow probes, [reservation.c](one-call/reservation.c) and [container-pressure.c](one-call/container-pressure.c), ran as init on separate disposable ext2 images on four vCPUs of both architectures in QEMU on WSL. Reservation made 4000 rounds of missing, invalid directory and symbolic-link opens, filled the descriptor table, checked EMFILE before file creation, and checked the lowest freed slot and procfs's name after a rename. The cache-pressure probe reached `PENDING DONE`. The earlier relative descriptor race and `open-locks/race.c` were repeated on both architectures of each branch. Every run ended with its success mark and poweroff. Here are the numbers of opens from the original race:

| Kernel | Architecture | Rename | Unlink | Mount and unmount | Namespace |
| --- | --- | ---: | ---: | ---: | ---: |
| 96b352961b | i686 | 5629 | 138886 | 51575 | 3136 |
| 96b352961b | x86-64 | 126826 | 373182 | 87003 | 6044 |
| 9f68cf510c | i686 | 39759 | 121971 | 35543 | 1131 |
| 9f68cf510c | x86-64 | 108639 | 273935 | 54496 | 8063 |

No suite, review or install ran. The Lenovo measurements belong to the manager. The actual application start was not timed by this task. The team joins the integration branch into the later Steam study.
