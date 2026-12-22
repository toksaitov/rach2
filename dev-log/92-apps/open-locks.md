# Waits in open, stat and access

Task 6857. The kernel at 2c5c371416 was measured before any proposed change. Its ext2 path walk and system call sources agree with 58310f9c65. The first run used four virtual processors and 2 GiB of memory under KVM on WSL, with a disposable ext2 root and tmpfs. The Linux comparison used NixOS 6.18.67 with its ext4 driver on the same ext2 disk, one guest at a time. The same static musl program ran as init in both guests, warmed each path, then made 20,000 calls per thread. The open row includes close. Paths contain ten names below the file system root.

[measure.c](open-locks/measure.c) prints the counters before and after each row. [count.diff](open-locks/count.diff) is the scratch counter patch. It counts the slow path of each spinlock by address on the processor that waits, from just after the failed compare-and-exchange until it has the lock. The table is the sum of the differences of the processors' counts; the big lock is from `bkl/calls`, for openat and close, stat and access respectively. Its left figure is holds, since that file counts every hold. Each of the other lock columns gives contended acquisitions followed by their total microseconds. Other activity of the guest may also contribute to a spinlock's counts. Each run reached MEASURE DONE and powered off.

| Volume | Call | Threads | Rach2 elapsed ms | Linux elapsed ms | Name cache waits/us | Mount table waits/us | Big lock holds/us |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| ext2 | open | 1 | 42.290 | 64.675 | 0/0 | 0/0 | 2/0 |
| ext2 | open | 4 | 153.990 | 77.740 | 383015/116195 | 91054/13717 | 2/0 |
| ext2 | stat | 1 | 32.147 | 36.841 | 0/0 | 0/0 | 20000/12 |
| ext2 | stat | 4 | 166.939 | 46.774 | 0/0 | 0/0 | 80000/454881 |
| ext2 | access | 1 | 29.874 | 30.319 | 0/0 | 0/0 | 0/0 |
| ext2 | access | 4 | 136.078 | 38.628 | 637325/230577 | 105240/15056 | 0/0 |
| tmpfs | open | 1 | 74.998 | 77.376 | 0/0 | 0/0 | 40002/74 |
| tmpfs | open | 4 | 444.976 | 88.564 | 3264/558 | 7109/1159 | 160002/1081813 |
| tmpfs | stat | 1 | 45.967 | 41.001 | 0/0 | 0/0 | 20000/75 |
| tmpfs | stat | 4 | 206.432 | 41.622 | 0/0 | 0/0 | 80000/523962 |
| tmpfs | access | 1 | 34.366 | 31.917 | 0/0 | 0/0 | 20000/23 |
| tmpfs | access | 4 | 215.565 | 37.728 | 11609/1130 | 228/1017 | 80000/570329 |

The next largest spinlock wait in four-thread ext2 open was `heap_lock`, 27,642 us from 122,966 waits. In four-thread ext2 access it was `seq_lock`, 267 us from 329 waits. The Linux kernel did not supply `/proc/lock_stat`. Its figures are elapsed times only. The scratch kernel's slow-path counters add work to a contended acquisition, and the measured times are single turns under a shared host's load.

The biggest waits on tmpfs are for the big lock. The type's own locking would have to change to admit its walks without the big lock, which is outside this study. On ext2, stat's wait exceeds either name-cache wait because musl issues the native stat call (4 on x86-64), which enters `do_stat64` with the big lock, whereas newfstatat can use `stat_at_unlocked`. For cached opens and access, the cache's one spinlock costs much more than the mount table's. It moves each entry to the newest end of its age list even when the same path is walked again.
