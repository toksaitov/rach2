# The proof of the joined kernel for faster program starts

Task 6859 proves d37cbf3af, the head of `fixup/2026-12-23-speed`, on 23 December 2026: the records of open files' names by directory, the fork that gives way, the copy-on-write batches, the cached walk without the big lock, the TCP poll without it, and the repair of the rename's lock order. All of it runs in QEMU under KVM in WSL on the testing PC. Times are the owner's, UTC+6.

The PC reset itself at 07:41, in the first minute of the first run on this head. The objects written last before it were deleted and built again, and the kernels came out as they were:

| Kernel | SHA-256 |
|---|---|
| x86-64 | `848a52a68ac06e8961bcdebf0a4ce8eb1939607252c1b1c701a4500b81e893cc` |
| i686 | `29921f9ccd7ece7f0758689116c20b0d1b87c0e6a03fc757ecbbcb6c565c2f74` |
| x86-64, lock checker | `f0dd6a3a030cf78b35b0552d9cd469d452fb4acdfa51687547b94959bbd0d854` |
| i686, lock checker | `5bae63ee6b1a975a0f5fc77014580b2c82e2a31a282204eca63e79998cd12ab1` |

## Passed on this head

| Part | Ended | Result |
|---|---|---|
| Named cases of `default`: fork, copy on write, mremap, names, rename, namespaces, mounts | 07:48 | 60 of 60 on each architecture |
| Named cases of `fdlock`, `ext2`, `ext2stop`, `mount`, `overlay`, `fuse`, `loopdev`, `krffsmount`, `uring`, `renlockmusl` among them | 07:53 | 35 of 35 on each architecture |
| Named cases of `cgroup2`, `memory`, `mempressure`, `smp`, `maprace`, `stress` | 07:55 | 16 of 16 on each architecture |
| `memprobe-8192` of `bigmem` on x86-64, and `bindhold` and `exclusion` of `textbusy` | 07:56 | 3 of 3 |
