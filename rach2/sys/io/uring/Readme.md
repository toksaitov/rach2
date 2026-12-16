# io_uring

An io_uring descriptor carries a submission queue, a completion queue and an array of submissions shared with its users. Both x86 ABIs use the same ring layout and the same system call numbers. The [setup](../../../../man/man2/io_uring_setup.2), [enter](../../../../man/man2/io_uring_enter.2) and [register](../../../../man/man2/io_uring_register.2) pages give the user contracts.

## Interfaces

Use the offsets and sizes returned by setup to map the queues and the submission entries. Publish the submission tail with release ordering and read the completion tail with acquire ordering. The kernel puts the original 64-bit user tag and the result of each accepted request in the completion queue. A negative result is an errno. The submitting program coordinates producers and consumers of a shared ring, including across fork and descriptor transfer. The descriptor polls readable while completions can be read and writable while the submission queue has room.

The three calls use Linux numbers 425 through 427 on i386 and x86-64. The fixed-width layouts are in `abi.h`. Registered iovecs use the caller's pointer and size widths. No system call or submission stores a raw user pointer for later use by the worker.

## Design

The file description holds the queue and entry areas. Each shared mapping also holds its area, so a mapping survives close and fork without retaining the registered objects or asynchronous requests. The last area reference returns the pages. A single budget of 8192 pages covers mappings, registered pins and the memory used in flight by fixed-buffer transfers. Buffer registration also uses the memory manager's pin accounting against the caller's `RLIMIT_MEMLOCK`.

The big lock covers the ring and its private indices. The kernel never takes a size or mask from the writable mapping. It bounds a submission tail to one queue's worth, counts and skips an out-of-range SQ array index, and accepts a new completion head only if it advances within published completions. Copying the SQE precedes publishing the new SQ head. An accepted operation holds a completion slot even while an I/O call sleeps. The CQ has no overflow allocation. A full CQ stops consumption and gives `EBUSY` when no submission was consumed. An entry refused before it runs (`sqe_check`), for a field its operation does not take, as the operation's prep judges it on Linux, or an operation not served, completes with its error and ends the batch, counted among those consumed, unless the ring was set up with `SUBMIT_ALL`, as in Linux's io_submit_sqes.

Regular-file operations reuse the same paths as the read, write and sync calls. A fixed file entry keeps the open file description, including its offset and its file-system hold across unlink and close. A file table being removed stays alive until any operations using it have finished. A fixed-buffer transfer keeps a reference to each affected frame before calling ordinary file I/O through a bounded kernel buffer. That keeps an in-flight transfer valid if another thread removes the table or unmaps the memory. Unmap and address-space exit revoke the original pin, so subsequent transfers through the entry return `EFAULT`.

The asynchronous worker serves one-shot poll requests and relative monotonic timeouts. A poll's wake callback schedules a scan and the worker rechecks the actual readiness. At most 1024 pending records are allocated across the system. Cancellation, expiry and readiness take the request off the list under the same lock before publishing a result. Exec and thread exit cancel that thread's pending requests even on a shared ring. The last close removes the ring's remaining requests and releases its registered objects. A registered eventfd receives one increment per completion unless the CQ eventfd-disable bit is set.

## Limits

* Setup supports ordinary shared queues, `CQSIZE`, `CLAMP`, `SUBMIT_ALL` and `SQE128`. The submission depth is at most 32768 and the completion depth at most 65536.
* NOP, regular-file reads and writes, their vector and fixed-buffer forms, file sync, one-shot poll and its removal, relative timeouts, timeout removal, and cancellation by user tag are served. Poll targets are regular files, pipes, Internet sockets and eventfds. Timeouts use no completion-count condition.
* There is no SQ polling, I/O polling, linked submission, multishot poll, resource update or asynchronous file I/O worker. An unsupported opcode completes with `EOPNOTSUPP`. The probe reports the operations available on the running kernel.
* An entry's buffer, iovec or timeout's timespec is read as the entry runs, so that a bad one fails the entry and ends no batch, where Linux 6.10 and later read them in the prep and end the batch there.
* Registered file slots hold regular files, FUSE device files or holes. Fixed-buffer I/O has a 1 MiB per-buffer limit and refuses direct I/O. `URING_CMD` uses 128-byte entries and serves [FUSE registration and replies](../../fs/fuse/Readme.md#interfaces).

## Tests

`tests/run uring` boots [`tests/system/uring/check.c`](../../../../tests/system/uring/check.c) as process 1 of a machine of its own, the case of [`machine.uring.json`](../../../../tests/cases/machine.uring.json), on i686 and on x86-64; `RACH2_KERNEL=ia32` runs the 32-bit program on the x86-64 kernel. It checks shared mappings and inherited descriptors, invalid entries, completion backpressure, ordinary and registered I/O, poll, cancellation, exit and allocation limits, with a line for each part, and powers off.
