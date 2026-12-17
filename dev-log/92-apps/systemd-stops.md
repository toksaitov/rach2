# Stops of the configured system's services

[Issue #6533](https://github.com/toksaitov/rach2/issues/6533) asked why a step of systemd stood still for 16 s in the configured system. Loop m had seen four such stops, of 10.9 to 17.6 s, in six boots ([#6532](https://github.com/toksaitov/rach2/issues/6532)): a service's start, a `systemctl daemon-reexec`, a `timedatectl`, with nothing on the console and every reader of /proc standing still.

They are the testing host's. Each of the three stops that a host-side sampler covered fell in seconds when every guest on the host slowed at once, an idle guest of another account among them, and the manager's log of Hyper-V's own share puts two of the seven stops in seconds when the hypervisor took 77 to 80.6% of all processors. Inside the guest no hold of the big lock in a stop reached 17 ms, and in the last stop the whole of user space stood still, the reader of the walk gate among it, which waits for no change of names. It is the fault #6200 found on 16 and 17 December, below WSL, and the stops do not hold the release.

## How it ran

* The kernel: 00616a6927, the same bytes as the head of `milestone/92-apps` at 1bd46aaaa, and its build with the lock-order checker, `rach2-lockdep`, taking turns. The disk: `build/nix/desktop.disk` made by `make ARCH=x86_64 nix-desktop` at 1bd46aaaa.
* The loop: loop m's `drive.sh` and `load.sh` of `task/6532` at f2b24eeac. Each boot goes to the login window, runs 60 s of services with `PrivateDevices=yes` started and stopped, hostnamed, timedated and localed started by their commands and stopped, `systemctl daemon-reexec` every fourth turn and `ls -l /proc/*/fd` beside them, and powers off. Four processors, 5 GiB, KVM, booked through `etude-launch`.
* Added to the load: after each step over 5 s, debugfs's `bkl/long`, emptied after each print from 04:51, and the mounts of PID 1, the mount namespaces and the open descriptors; and from 05:00 the walk gate's count of changes of names under way (`active` in `/sys/kernel/debug/vfs/walk_gate`), read four times a second through one descriptor opened before the load and sought to 0, so that the reader never walks a path.
* On the host, from 04:51, [systemd-stops/hostsample.py](systemd-stops/hostsample.py): once a second, KVM's counters of each vCPU through QMP's `query-stats`, which reads them without taking the vCPU out of the guest, its thread's time on a processor and in WSL's run queue, every QEMU's processor time by account, and WSL's own shares of user, kernel, idle and guest time. The account could not trace KVM itself: tracefs and debugfs are root's, and `perf_event_paranoid` is 2.
* The host: the testing host, 32 processors, WSL 2's kernel 6.18.58.1, QEMU 10.2.1, with eight or nine QEMU processes running, at 04:49 four of the account `testing` (test runs), two of loop m, one each of loops s and v, and this one. Load average 17 to 30. From 04:33 to 05:03 (UTC+6) on 2026-12-18, 16 boots.

## Results

| Wall clock (UTC+6) | Kernel | Step | Length | The host in those seconds |
| --- | --- | --- | ---: | --- |
| 04:33:17 to 04:33:36 | plain | `localectl` | 18.9 s | no sampler yet |
| 04:34:45 to 04:34:58 | lockdep | `systemd-run --wait`, `PrivateDevices=yes` | 12.9 s | no sampler yet |
| 04:40:38 to 04:40:46 | lockdep | `timedatectl` | 7.6 s | no sampler yet |
| 04:45:39 to 04:46:27 | lockdep | `timedatectl`, failed on D-Bus's timeout | 47.6 s | the hypervisor at 77 to 80% (the manager's log) |
| 04:52:49 to 04:53:07 | lockdep | stopping the three named services | 19.6 s | every guest slowed, 04:52:49 to 04:53:08; the host at 90% or more by loop s's sampler (the manager's report) |
| 04:56:18 to 04:56:54 | plain | the boot: 48 s to the login window, against 10 to 17 s | | every guest slowed; the hypervisor at 77 to 80.6% from 04:56:19 to 04:56:54 (the manager's log) |
| 05:01:58 to 05:02:21 | lockdep | `systemd-run --wait`, `PrivateDevices=yes` | 24.1 s | every guest slowed, 05:01:58 to 05:02:21 |

The first three ends come from the guest's clock in the load's sample after the step; the rest from the host's samples.

What the sampler counted for each vCPU of this guest, in the three stops it covered, against the seconds around them:

| Per vCPU, per second | Outside the stops | In the stops |
| --- | --- | --- |
| time on a host processor | 390 to 880 ms | 730 to 1,040 ms, most over 950 |
| time in WSL's run queue | 0 to 87 ms | 0 to 216 ms, mean 2 to 24 |
| exits | 1,800 to 13,300 | 250 to 1,400 |
| HLT exits | 50 to 1,800 | 0 to 18 |
| interrupts injected | 260 to 2,500 | 0 to 200 |
| time halted | 120 to 630 ms | 0 to 196 ms |

* The guest's processors ran on host processors almost all the time and did a tenth of their usual work: a tenth of the exits and of the interrupts, and almost no halts.
* In the same seconds every QEMU on the host was charged more time. The account `testing` went from 2.6 to 9.1 processor seconds a second to 10.8 to 17.3, and loop v's guest, up for ten hours and idle, from 0.1 to 2.5 to 1.3 to 7.2. In the two stops after the sampler began to read them, WSL's own idle share fell from 47 to 70% to 1 to 19%, and its share in guests rose from 20 to 38% to 74 to 96%.
* WSL itself ran on: the sampler, a WSL process, kept its 1,000 ms step through every stop. So the time was lost under the guests, in the nested run below WSL's KVM, as #6200 found.
* Inside the guest, `bkl/long`, which samples each hold of the big lock 16 ms old or older, had one record from within the stops, a hold of 16.2 ms by `date` in mmap(2); its other records came from the boots' first two seconds. The mounts of PID 1 stayed at 22, the namespaces between 10 and 15 and the open descriptors between 1,059 and 2,143, as the load counted them at its start and after each slow step. In the last stop the walk gate's count read 0 just before it, and both the gate's reader, which never walks a path, and the load's own sampler wrote nothing from the stop's first second to its end: the whole of the guest's user space stood still, not only the threads that walk paths.
* Loop m read the time of its stops as the guest's own system time, from the guest's /proc/stat (their figures, #6532). A slowed guest spends its ticks where it was, here mostly in the kernel; the ticks do not tell a slowed guest from a busy one, and the host's counters do.

## The probe

`tests/musl/nswaitmusl.c`, staged as `/musl/nswaitmusl SECONDS`, times short waits in nanosleep, poll, ppoll and epoll_wait on the console, a pseudo-terminal, a pipe and nothing, with limits of 1 to 400 ms, beside systemd's terminal query and processes that make and drop a service's namespaces, list /proc's descriptors and execute programs. It stops at a wait two seconds past its limit and prints the machine's state. On the test image of 00616a6927 in QEMU under KVM, 4 processors: 60 s gave 14,086 waits, the latest 134 ms past its limit; 130 s with the host at a load average of 40 gave 27,281, the latest 946.8 ms past, none two seconds. It is not a case, since what it would catch is the host's.

## Evidence

The logs are on the testing host in the account `toksaitov-d`, `~/rach2/build/runs/6533`: `boot-loop/host.log` (the sampler), `boot-loop/boots`, the console and the load of each slow boot, and the kernels with their symbols.
