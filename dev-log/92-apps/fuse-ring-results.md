# FUSE ring transport

The `machine.fuse.uring` case passed on i686, on x86-64 and with the i686 daemon on the x86-64 kernel. The December 16 runs used QEMU TCG on the Mac with two guest processors and 128 MiB of guest memory, at `188b9745da`. `RACH2_CASES=machine.fuse.uring tests/run fuse` selects this case alone. Set `ARCH='i686 x86_64'` for the native pair, or `ARCH=i686 RACH2_KERNEL=ia32` for the 32-bit daemon on the 64-bit kernel.

Each transport handled 128 writes and 128 reads of 4 KiB on CPU 0, then the same count at 128 KiB on CPU 1. The daemon kept the file in memory and requested direct I/O. It checked every operation's transport and the client compared every read with the preceding write. INIT and both interrupts went through `/dev/fuse`. Ring delivery carried all the measured READs and WRITEs on their respective processor queues. Command validation, cancellation and unmapping a registered buffer also passed. Both transports returned EINTR after the daemon answered an interrupted request, ECONNABORTED at teardown with a delivered request, and ENOTCONN on a later read.

Throughput is the combined read and write size divided by the client loop's elapsed time, including data generation and comparison. Latency is the 99th percentile of the timed write and read pairs. Wake counts come from `/proc/self/sched`. Processor time comes from `getrusage` and advances in 4 ms ticks. A zero records an interval with no charged tick.

| Guest and daemon ABI | Transport | Request size | MiB/s | Pair p99, us | Client CPU, ms | Client wakes |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| i686 | Device | 4 KiB | 22.1 | 654 | 4 | 256 |
| i686 | Ring | 4 KiB | 25.6 | 417 | 0 | 256 |
| i686 | Device | 128 KiB | 179.7 | 1268 | 28 | 256 |
| i686 | Ring | 128 KiB | 176.7 | 1064 | 28 | 256 |
| x86-64 | Device | 4 KiB | 30.3 | 348 | 0 | 256 |
| x86-64 | Ring | 4 KiB | 34.1 | 345 | 4 | 256 |
| x86-64 | Device | 128 KiB | 177.7 | 788 | 32 | 256 |
| x86-64 | Ring | 128 KiB | 187.1 | 706 | 56 | 256 |
| i686 daemon on x86-64 | Device | 4 KiB | 36.4 | 292 | 0 | 256 |
| i686 daemon on x86-64 | Ring | 4 KiB | 39.9 | 248 | 0 | 256 |
| i686 daemon on x86-64 | Device | 128 KiB | 221.3 | 1211 | 12 | 256 |
| i686 daemon on x86-64 | Ring | 128 KiB | 238.9 | 541 | 12 | 256 |

| Guest and daemon ABI | Device daemon CPU, ms | Ring daemon CPU, ms | Device daemon wakes | Ring daemon wakes |
| --- | ---: | ---: | ---: | ---: |
| i686 | 4 | 12 | 517 | 516 |
| x86-64 | 4 | 0 | 517 | 517 |
| i686 daemon on x86-64 | 4 | 0 | 517 | 516 |

The verified counts and the copy sites account for the payload bytes. Both WRITE paths copy the client's bytes into `write_part`'s buffer, then the request, then the daemon's buffer. A device READ reply copies the daemon's payload into the device's gathered reply, the request's reply buffer, and the client. The ring moves the payload from the registered pages straight to the request's reply buffer and then to the client. This gives 99 MiB of kernel payload copies per device workload and 82.5 MiB per ring workload. The test daemon copies each WRITE into its file on both paths and stages each ring READ reply in its registered payload buffer. Including those daemon copies gives 115.5 MiB on each path. Header and queue traffic are outside these payload totals.

The ring shortened the pair latency at both sizes in these runs. The 128 KiB throughput rose on the two x86-64 boots and fell slightly on i686. Client wake counts matched for every pair of rows. These are single-client emulator observations. The CPU counters are too coarse to establish a CPU saving from this sample.
