# The memory list's acceptance

The runner of the memory list's acceptance on the installed Lenovo, task 6615 of the apps milestone: from the Mac or the testing host, `accept.sh` probes the machine from outside the whole time, by ping, by SSH and by the remote desktop, runs five cases on the machine one after another through `target.sh`, and prints a table of their verdicts. Each case is judged by what the kernel counts and logs, never by the clock: the owner's workload with more memory beside it, a stall with swap to spare, exhaustion three times in one boot, the data that swap holds, and the big lock's holds in reclaim and swap. The list's trial runs it on the manager's go, once the list's tasks are merged; it is not part of the product.

## Use

From the repository's root on the Mac or the testing host, with the Lenovo's lock taken as the machine skill says:

    sh tools/lenovo/memaccept/accept.sh run HOST

HOST is the Lenovo's address on the LAN from the Mac, or its Tailscale name, `RACH2_MACHINE_ADDRESS`, from a team account on the testing host; the chat's tunnel on port 3391 and tailscale serve on port 8000 are not used. The run takes about an hour: case 1 alone is 30 minutes. It writes its records to `build/runs/memaccept-TIME` of the main checkout, ends with the table, which `summary.txt` there keeps, and exits 0 when every case passed, 1 when one failed or could not run, 3 when the owner connected to the machine and 4 when a program asked for a sign-in, a password or a licence. Case 4's last part reads the boot after the run: once the machine has rebooted, the command the table's last line gives adds that verdict:

    sh tools/lenovo/memaccept/accept.sh after OUT HOST

| Option | Meaning | Default |
|---|---|---|
| `-c CASES` | the cases to run, in this order | `1,2,3,4,5` |
| `-w SECONDS` | case 1's length | 1800 |
| `-l TMPFS,CYCLER` | case 1's tmpfs and cycler, in MiB | `2048,4096` |
| `-n ROUNDS` | case 3's rounds | 3 |
| `-s SHARE` | the percent of case 2's stall that is files, less when the volume lacks room | 50 |
| `-u OWNER` | the account whose programs case 1 runs and whose sessions stop the run; `-` for none | the account numbered 1000 |
| `-U PROJECT`, `-D SOLUTION`, `-L PROJECT` | Unity's project, Rider's solution and CLion's project | `~OWNER/Ball`; what Rider and CLion open by themselves |
| `-A ACCOUNT` | the remote desktop's account, which the run makes when the machine has none and removes at its end | `test` |
| `-R FILE` | the password the run's listener enrols ACCOUNT with | a random one |
| `-P RDP-PROBE` | the remote desktop's client | built by `nix-build tools/lenovo/memaccept` |
| `-F SECONDS` | the longest wait for a new picture | 5 |
| `-x PROBES` | probes left out, as `ping,rdp` | none |
| `-d BASE` | the directory under which the run makes its own, `memaccept-TIME` | `/data/trial` |
| `-p PORT`, `-k KEY` | root's SSH port and key on HOST | 22, `tools/flow/machine_key.sh`'s |
| `-o OUT` | the run's records | `build/runs/memaccept-TIME` |

Nobody types anything during the run. It asks for no password, licence or key, opens the owner's projects only to read them as the programs do, creates nothing on disk outside its directory under BASE but what the programs it runs write in their accounts' homes, never writes `/var/lib/rdp`, and stops at once when the owner connects to the machine, at the machine or remotely, when the machine's own keyboard, touchpad or mouse sends an event, or when a program shows a window that asks for a sign-in, a password, a licence or terms. Its directory is removed on every exit path; `OUT/target` keeps a copy.

Off the Lenovo, `guest.sh` gives cases 2 to 5 a QEMU guest of the tree's kernel, or of the kernel `KERNEL` names, and os-real's image, with a 1 GiB ext2 volume at `/data` and a swap partition, here of 1 GiB in a guest of 1 GiB; `reboot` boots the guest again on the same disk for case 4's last part, and `check` powers it off and checks the volume with `e2fsck -fn`:

    make ARCH=x86_64 os-real-image
    sh tools/lenovo/memaccept/guest.sh up build/tmp/guest 1024 1024
    sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -c 2,3,4,5 \
        -k krffs/rach2_demo_ed25519 -p 2222 -o build/tmp/memaccept 127.0.0.1
    sh tools/lenovo/memaccept/guest.sh reboot build/tmp/guest
    sh tools/lenovo/memaccept/accept.sh after -p 2222 \
        -k krffs/rach2_demo_ed25519 build/tmp/memaccept 127.0.0.1
    sh tools/lenovo/memaccept/guest.sh check build/tmp/guest
    sh tools/lenovo/memaccept/guest.sh down build/tmp/guest

`ARCH=i686` before `guest.sh` boots the i686 build, and `CPU` gives QEMU's `-cpu` under KVM in place of the host's processor, as `CPU=host,invtsc=on,avx512f=off,pku=off` gives the guest the Lenovo's floating-point state, AVX without AVX-512. QEMU's user network passes no ping and os-real has no remote desktop, hence `-x ping,rdp`; it has no desktop either, so case 1 runs there only with `-u -`, its loads alone. Those loads are made for the Lenovo's 16 GiB: in a guest of a few GiB, 6 GiB of them is a working set that does not fit, case 2's stall, so `-l` sizes them to the guest. Cases 2 to 4 take about 4 minutes under KVM: case 2 about 2, case 3's three rounds about 90 s and case 4 under a minute.

On a Linux beside Rach2, such as the Lenovo's Debian, the same run gives the reference for Rach2's figures. That system has no owner's account and no remote desktop, so it runs with `-u -` and `-x rdp`, and `-d` puts the run's directory on its own volume. With `-u -`, case 1 runs its loads alone, the tmpfs and the cycler, from the start for SECONDS, and every new session at a seat, and every new remote one of an account other than root, counts as the owner's. Setup names the kernel, `rach2` or `linux`. Linux's kills are read from its own lines, but case 2's reason `stall` and case 5's `mem_lock` are Rach2's alone, so on Linux those cases fail by design and their figures are the reference. Case 4's last part there is `e2fsck -fn` of the volume once no system has it mounted, as the table's last line says.

Off the Lenovo, `debian.sh` gives the same a Debian 13 guest: an overlay of the graphics tests' prepared image, which `sh tests/graphics/debian-ref/debian-ref.sh prepare` makes, with Debian's kernel and settings, and a second disk as its swap partition, here of 4 GiB in a guest of 4 GiB:

    sh tools/lenovo/memaccept/debian.sh up build/tmp/debian 4096 4096
    sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -u - -d /var/tmp -w 120 \
        -k build/tmp/debian/key -p 2223 -o build/tmp/memaccept-debian 127.0.0.1
    sh tools/lenovo/memaccept/debian.sh down build/tmp/debian

## Results

The proof off the Lenovo ran on 19 December 2026 on the testing host under WSL, in guests under KVM with 1 GiB of memory, four processors and a 1 GiB swap partition. The guest booted the milestone head's kernel at 918bc9d19, built with two log lines added in `ext2_writeback_error` and the batch drain to trace the fault below, and ran the scripts at 2144b23db. Case 4's next boot was read after `guest.sh reboot`, and case 5 ran again on task 6613's kernel at a27e1cb86, which has the lock's measurement.

| Case | Verdict | Figures |
|---|---|---|
| 2 stall | FAIL: the head has no stall rule with swap on | 1447 MiB in four workers, a third of it files, since the guest's `/data` is 1 GiB, beside 1023 MiB of free swap: no kill in 90 s. The load that makes progress, 1206 MiB with 52% hot: no death in 60 s, at least 3356 touches by each worker in every 5 s |
| 3 exhaust | PASS on the machine; FAIL from the Mac, 20 of 95 SSH probes failed | the runaway alone killed in each round, at 768, 1792 and 768 MiB, each kill logged and counted |
| 4 data | FAIL: `/data` went read-only | 76,800 pages of the five kinds checked three times, none bad; swapoff left no area, no zswap page and SwapTotal 0; the area came back at the kernel's priority. The next boot's check found one lost block |
| 5 lock | FAIL on the head: `/data` was read-only after case 4, so nothing ran, and the head has no `mem_lock`; FAIL on task 6613's kernel | on task 6613's kernel after case 2: swap 171,797 holds, the longest 25,917 us at `writer`; reclaim 89,999 holds, the longest 9,735 us |

The cases ran again on both architectures at the milestone head bfca5084f, which has task 6617's fix of the fault below and task 6611's stall rule, in the same guests, with the scripts at 0e64f3279 and case 2 again with its load that makes progress as Design gives it. Each guest's `/data` held a 64 MiB file of patterns written before the run.

| Case | x86_64 | i686 |
|---|---|---|
| 2 stall | FAIL: one worker killed, alone, with reason stall, but 4.3 s after the touches began, the rule's 20 s having begun in the fill. The load that makes progress: no death, at least 100 pages written by each worker in every 5 s | FAIL: the same at 3.8 s. The load that makes progress: no death, at least 32 pages |
| 3 exhaust | PASS on the machine: the runaway alone killed in each round, at 768, 1792 and 768 MiB, with reasons no progress, out of memory and no progress; FAIL from the Mac, 32 SSH probes failed | PASS on the machine: the runaway alone killed, with reason stall, at 1024, 768 and 1024 MiB; FAIL from the Mac, 17 SSH probes failed |
| 4 data | PASS: 76,800 pages of five kinds checked three times, none bad; swapoff left no area, no zswap page and SwapTotal 0. The next boot: PASS | FAIL: no verdict. When the stall rule killed the holder, dropbear ended the case's session, and the case stopped itself within 5 s. The next boot: PASS |
| 5 lock | FAIL: the head has no `mem_lock` | FAIL: the same |

On both, `/data` took writes to the end, the 64 MiB file read back whole after the run and after a reboot, and `e2fsck -fn` found the volume clean.

Cases 2 to 4 ran again on both architectures at task 6625's kernel: the milestone head 3651b4cb3 with task 6613's branch and the changes to swap's writes, reclaim, the reserve and the stall rule that the list below gives. The guests were fresh ones of the same kind, the scripts were those of the head, and `/data` held no file of patterns. Each run then had its next boot, `e2fsck -fn` and `dumpe2fs -h` of the stopped guest's `/data`.

| Case | x86_64 | i686 |
|---|---|---|
| 2 stall | PASS: the worker at `oom_score_adj` 500 alone killed, with reason stall, 36.0 s after the touches began. The load that makes progress: no death, at least 6177 pages written by each worker in every 5 s | PASS: the same at 29.4 s. The load that makes progress: no death, at least 6205 pages |
| 3 exhaust | PASS: the runaway alone killed in each round, at 1792, 1280 and 1280 MiB. Round 1 had reason no progress with swap full, and rounds 2 and 3 reason stall with 464 and 561 MB swapped | PASS: the runaway alone killed at 1792, 1280 and 1792 MiB. Rounds 1 and 3 had reason no progress with swap full, and round 2 reason stall with 432 MB swapped |
| 4 data | PASS: 76,800 pages of five kinds checked three times, none bad; swapoff left no area, no zswap page and SwapTotal 0. The next boot: PASS | PASS: the same; the stall rule ended the holder at `oom_score_adj` 1000 in its third fill. The next boot: PASS |
| SSH probes | 0 of 125 failed, the longest 0.94 s | 0 of 127 failed, the longest 0.98 s |

On both, `e2fsck -fn` found `/data` clean after the next boot, and `dumpe2fs -h` read its state as clean with no error recorded.

Cases 2 to 4 then ran twice on each architecture at the milestone head fc13754a3, which holds task 6613's merged work, with task 6625's changes on it. Each guest's disk was in `/dev/shm`, since the host's own disk was stalled 12 to 16% of the time. Each run then had its next boot, `e2fsck -fn` and `dumpe2fs -h`; `dumpe2fs` takes no `?offset=`, so it read a sparse copy of the partition.

| Case | x86_64 | i686 |
|---|---|---|
| 2 stall | PASS twice: the worker at `oom_score_adj` 500 alone killed, with reason stall, 31.4 and 31.2 s after the touches began. The load that makes progress: no death, at least 6286 pages by each worker in every 5 s | PASS twice: the same at 31.8 and 26.4 s, at least 6340 pages |
| 3 exhaust | PASS twice: the runaway alone killed in all six rounds, at 1280 to 1792 MiB, with reasons no progress and out of memory with swap full, or stall with 474 to 699 MiB swapped | PASS twice: the same in all six rounds, at 1280 to 1792 MiB, the stall kills with 500 and 641 MiB swapped |
| 4 data | PASS twice: 76,800 pages checked three times, none bad. The next boot: PASS | PASS twice: the same. The next boot: PASS |
| SSH probes | 0 of 201 failed, the longest 0.59 s | 0 of 206 failed, the longest 0.94 s |

On both, `e2fsck -fn` found `/data` clean after each next boot, and `dumpe2fs -h` read its state as clean with no error count.

Every case ran on 20 December under KVM on the testing host against `debian.sh`'s guest of 4 GiB with a 4 GiB swap disk: Debian 13's kernel 6.12.115+deb13.1, the Lenovo's Debian's, with Debian's settings, swappiness 60, page-cluster 3, watermark_scale_factor 10, zswap off and no killer in user space, and the scripts of task 6630 under `-u - -d /var/tmp -w 120`. These are Linux's figures, not a proof of Rach2.

| Case | Debian 13 |
|---|---|
| 1 workload, the loads alone | PASS: no kill, the tmpfs read back whole, 10 sweeps of the cycler, at most 2.5 GiB in swap; PSI full 22.9 s of 135 s |
| 2 stall | FAIL, as Linux has no stall rule: no kill in 90 s of 5881 MiB, half of it files, beside 4 GiB of free swap; PSI full 19.5 s of 154 s. The load that makes progress: no death |
| 3 exhaust | PASS on the machine: the runaway alone killed in each round, at 7680 MiB, by `Out of memory: Killed process`; FAIL from the host: 2 of 24 SSH probes timed out in the banner exchange, at 10 s |
| 4 data | PASS: 313,600 pages checked three times, none bad; swapoff left no area and SwapTotal 0 |
| 5 lock | FAIL, as Linux has no `mem_lock`: since the boot, PSI full 65.8 s of 416 s |

A login of `gfx` over SSH during a second run's case 1 counted as the owner's: the case stopped, the run exited 3, and `clean` removed its directory. The swap disk read `LABEL="swap" TYPE="swap"` after `swapoff`. Without a display device the guest reset in GRUB's graphical terminal before its kernel started, hence `debian.sh`'s VGA device.

What the cases found in the kernel:

* Case 4 ran the guest out of frames with 780 MB of swap free and no OOM kill; the holder at `oom_score_adj` 1000 lived. The buffer cache then refused ext2 a buffer for a bitmap block. A refused read set the volume's error bit (`ext2: bitmap block 196608 cannot be read`), and the batch drain passed the refusal to `ext2_writeback_error` as -EIO, which made the mount read-only with no log line. Task 6615's comments on GitHub hold the trace and the steps that repeat it; case 4 in this guest repeated it in both of its runs. Task 6617 fixed it: at 59c7406a0 and bfca5084f neither architecture's `/data` went read-only.
* Before the stall rule, at 918bc9d19 and 59c7406a0, a guest out of frames could kill nothing: on i686, case 3's first round left init and the run's processes retrying their faults for over 20 minutes, with a writer to `/data` asleep in `bcache_wait_unheld` under `ext2_volume_fetch`; on x86_64, case 4 did the same for 455 s. At bfca5084f the stall rule ended each such case. Task 6617's comments on GitHub hold the traces.
* When the guest ran out of frames, dropbear's `select` failed with an error other than EINTR, with no refusal of the kernel heap logged, and dropbear ended the session: case 4's on x86_64 at 59c7406a0 and on i686 at bfca5084f. A system call's copy of user memory whose page finds no frame ends short with EFAULT (`user_fault_done` in `mm/paging.c` goes to `arch_user_copy_fixup`), where a fault in user mode waits in `mem_oom_fault`.
* Case 3's SSH probes failed because the runaway, which root starts, held the free count at half the reserve, where TCP then dropped every SYN, and a probe waited 6 to 12 s for its connection. Run as uid 1000, the same runaway let every probe in within 1.3 s. A privileged process's faults now stop at the reserve when its space is the one the stall rule would end of those that asked for frames in the last seconds, and at half the reserve otherwise, as any process's, with a turn at the frames kept just above its limit for each thread refused one ([the memory Readme](../../../rach2/sys/mm/Readme.md#the-frame-allocator)), and TCP drops a SYN only in the last quarter. The pages a system call takes, exec's and the file cache's, still come from the whole reserve. A first try that refused those too left dropbear's child unable to start the shell in 4 of 33 probes.
* The swap writer flushed QEMU's IDE disk after each run of slots, which held it to some 150 pages a second. With it, case 3's second runaway went 15 minutes without a kill. Swap's writes now owe no flush (`BLOCK_REQ_VOLATILE`), as Linux's carry neither a preflush nor FUA.
* kswapd ended its turn at the first batch that gave nothing, and a page touched once goes only at its second look. With the faster writer, 5 of 6 rounds of case 3 killed the runaway in 2 s with nothing in swap. kswapd now looks at the lists twice before it counts a failure, and the no-progress verdict waits for that failure.
* The stall rule chose its victim seconds after case 4's holder had ended, with two thirds of memory free, and killed the case's shell on both architectures. It now chooses none while the free count is at the high watermark or above.

The remote desktop's probe ran on 20 December from the testing host against the Linux reference in QEMU, `sh nix/reference/run.sh start nix/memory/reference.nix`, whose `rdpd` is the installed unit with its Xfce desktops, with a 2 GiB ext2 image at `/data` and cases 3 and 5 under `-x ping -u desktop -A test`. The run's listener started as `memaccept-rdpd` at -1000, the first connection drew `test`'s desktop through the tunnel, `clock` showed its clock there, and a probe connection had all its pictures, status 0. `clean` left no process, session, mount or file of the run, and `/var/lib/rdp` held its certificate and key alone. Cases 3 and 5 fail on Linux, which logs its kills in its own words and has no `mem_lock`. These runs found that `clock` never ran: it looked for `xfce4-session`, which NixOS runs as `.xfce4-session-wrapped`, and started its terminal as an account named by the terminal, since `set --` had replaced its `$1`; with no clock, a still desktop gives no new picture and every connection would have counted as dropped.

## Design

* `accept.sh` runs on the Mac or the testing host and calls `target.sh` once for each case over SSH, so that a case's verdict reaches the Mac on its standard output even when the machine's disk takes no more writes. `target.sh` is copied with `memload.c`, which its setup builds with the machine's compiler, and the runners of case 1's programs: `nix/apps/rider/desktop.sh`, `nix/apps/rider/xtest.py` and `nix/apps/unity/editor.sh`.
* The probes run beside every case. Ping sends five a second, and a gap is the time between two replies, taken from ping's own clock. SSH opens a new connection every 2 s and runs `true`, timed from the connect to the command's end. The remote desktop shows a clock of seconds in a terminal of the account's Xfce session, which `target.sh clock` starts there, and connects anew every minute through `rdp-probe`; a connection that shows no first picture within 30 s, or then, 54 times, no new picture within `-F` seconds of 0.9 s after the last, counts as dropped. A dropped connection keeps the client's log, the commands it ran and FreeRDP's lines, in `rdp-START.out`, START its first epoch second, and its last line says whether a picture did not come in time or the connection ended first. A clock that changes every second makes every picture new, and its one picture each second takes a connection to about its 55th second, whatever else the desktop draws. With no clock every connection would be dropped, so `accept.sh` looks for it after each case, names a clock that ended in the case's row with the terminal's status from `clock.log` and the last lines its shell wrote to `clock.err`, and has `target.sh clock` start a new one. A probe counts in the case in whose time it ended, so that a connection that the next case's load ends fails that case and not the one it began in.
* The remote desktop's connections go to a listener of the run's own, which `target.sh enrol` starts on the machine: the installed `rdpd`'s program, options and environment, read from its process, on 127.0.0.1 port 3390, with its credentials, pid file and log in the run's directory, its sockets in `/run/memaccept-rdp` and UDP off, at `oom_score_adj` -1000 as the list sets `rdpd`. It runs as the transient service `memaccept-rdpd`, as the installed listener is a service: one started in the SSH session would put its desktops in that session, and `pam_systemd` would give them no login session for `clean` to end. ACCOUNT is enrolled there alone, so the installed listener and its credentials in `/var/lib/rdp`, the owner's, are never touched; `clean` stops the listener and ends the sessions its connections made. `accept.sh` reaches it through an SSH tunnel from a port of its own host's 127.0.0.1, made again a second after it ends: a connection that a lost tunnel drops counts as dropped, as the remote desktop is then out of reach. The ping and SSH probes go to HOST directly.
* Every program the run starts writes 0 to its `oom_score_adj` first, since the shell that sshd starts inherits its -1000: a protected sshd must not protect the load.
* The kernel's log is the record of kills. Each case copies `/dev/kmsg` to its own file from its start (`memload kmsg`, whose pages are locked, since a read into a buffer the kernel cannot bring back fails with EFAULT and drops its record) and writes markers into the log, `memaccept: case N: begin` and the load's `memaccept: load: touching`, so that a case reads its events and the kernel's on one clock. Before it reads the kills of a load or a round, it writes a closing marker and waits until its copy holds it, and with it every record the kernel logged before. A kill is a line with `killed pid N`, or Linux's `Killed process N`, and the process's name in parentheses; a bad-access kill, `fault: killing pid`, fails every case, since a refused allocation must never end a process that way.
* Case 1 runs Unity's editor by `editor.sh`, Rider and CLion by `desktop.sh -r` and Steam by `desktop.sh`, each in the owner's account on a headless desktop drawn on the GPU, and checks for windows that ask for what nobody types every 30 s. From the half on it adds a tmpfs of 2 GiB, filled, and a cycler of 4 GiB, or the sizes `-l` gives, that sweeps its pages in order, the order that defeats an LRU. It passes when every program lasts to the end, the kernel kills nothing, swap is used and the tmpfs reads back whole, and the probes keep to their bounds: no ping gap over 1 s, every SSH probe within 3 s, no remote desktop connection dropped.
* Case 2's stall is memload's load: four workers at `oom_score_adj` 500, the work a desktop gives up first, that together take 1.5 times memory, at most memory and half the free swap, half of it a file each writes and maps read-only from the run's directory, less when the volume has under twice that free, and the rest anonymous, and then read and write a random page of each by turns. The working set does not fit, swap has room to spare, and the kernel must end one worker, alone, with the reason `stall`, 20 to 40 s after the touches begin. The load that makes progress is four workers at 500 that write 1.25 times memory, each page once and evenly over 60 s, and read none of it back, as the progress row of `tests/musl/stallkillmusl.c` does: reclaim writes it out as it comes, and the stall rule, which needs the working set read back, must leave it alone. It must run with no kill and every worker writing pages in every 5 s. A load that touches hot pages at random within memory is no such load in the guest: its working set is read back while reclaim takes the cold pages, and the kernel counts it a stall. It follows the shape of the stall load of `tests/kvm` ([its Readme](../../../tests/kvm/Readme.md)), programs that map their files and hold a heap beside a disposable holder, but not its program, which reads its parts from the boot line, runs from fixed paths and drives QEMU's devices.
* Case 3 starts a runaway at `oom_score_adj` 0 that takes 16 MiB of random bytes at a time until the kernel ends it, ROUNDS times in one boot, with a watchdog that ends a round after 300 s without progress. Each round passes when the runaway dies of SIGKILL, every kill the kernel logs names it, `oom_kill` counts it, and sshd, rdpd, journald and tailscaled keep their processes. The case fails on the Mac when an SSH probe over its time failed.
* A 32-bit process maps about 3 GiB, so on i686 memload spreads a cycler or a holder of more than 1 GiB over processes of 1 GiB each, its parts, which a controller starts, and the runaway grows in parts of 1 GiB, one after another, each named in a line `runaway: part N: pid P` of its output, so that it can take all memory and swap. When a part dies, the controller kills the others and exits with the status a shell gives a command that ended so, 128 and the signal for a signal, as one process holding the whole would have died: case 3 counts a kill of any part as the runaway's and reads 137 for it, and case 4's holder ends when the kernel kills one of its parts. On x86-64 each is one process, unless `MEMLOAD_PART_MIB` gives the parts' size in MiB, which lets a 64-bit host try them.
* Case 4 writes pages of five kinds, anonymous, shared anonymous, memfd, tmpfs and System V, a sixteenth of memory each, in a checker at -1000, and pushes them to swap with a balloon at 1000 that takes 0.9 of memory. Each page holds a pattern its number and version give, a quarter of them one word repeated, a quarter text and half random, so that zswap stores some, refuses others and swap writes them to the disk. Twice the pages are pushed out and checked, and written again; then `swapoff` takes every area away, which must leave no area, no zswap entry and every page intact, and `swapon` puts the areas back with their priorities, as the case's exit does when it is stopped between the two. The volume at `/data` must mount with no fault at the next boot, which `after` reads from that boot's log: the trial does not check an unmounted `/data` from its own boot.
* Case 5 reads `/sys/kernel/debug/mem_lock`, whose rows `reclaim` and `swap` give the longest hold of the big lock that included reclaim or swap since the boot, and needs each to have been measured and to be at most 16 ms. The holds read 0 without a calibrated invariant TSC, which `guest.sh` gives its guest under KVM.
* Each case's figures end with what the kernel counted over the case, `kernel: over N s`, from two readings, at its begin and at its verdict: memory's some and full stall time from `/proc/pressure/memory`, and `/proc/vmstat`'s scans and steals by kswapd and by direct reclaim, direct reclaim's stalls (Linux's `allocstall_*` summed), refaults, pages swapped in and out, zswap's, and OOM kills. Case 5's are those since the boot, and setup prints the same. Rach2 and Linux keep these counts by the same names, so the two systems' cases read side by side; a count a kernel lacks is left out.
* A case that finds the run's file system read-only fails and says so, and one that finds it so at its start runs nothing, since it could keep no record.
* A case looks every 5 s for a new session of the owner and for its SSH session, the parent it started under, and stops on either within those 5 s, since its waits end at the watcher's signal; on a lost parent it ends the run's memload processes too. `clean` ends a case that still runs before it removes the directory. Without this, a case whose connection dropped went on after the run, holding memory and switching swap off and on.

## Building

`target.sh setup` builds memload on the machine with `cc`, `gcc` or `tcc`, statically when the dynamic link fails, as TinyCC's on os-real does. `default.nix` builds `rdp-probe` from `tests/system/rdp/tcp` against the pinned nixpkgs' FreeRDP; `accept.sh` runs `nix-build tools/lenovo/memaccept -o build/memaccept-rdp` in the main checkout when `-P` is not given.

## Limits

* Case 5 needs task 6613's `/sys/kernel/debug/mem_lock`, and fails without it.
* The ping and remote desktop probes have not run against the Lenovo. The remote desktop probe ran through the run's listener and its tunnel against the Linux reference, as Results says; the Mac's ping, which takes `--apple-time`, has not run at all.
* In the guest, os-real's init supervises no service and its dropbear, which runs as `dropbearmulti` from the login shell, is not protected: SSH probes fail while the guest thrashes, and case 3 watches no service there.
* `after` reads Rach2's ext2 alone. Linux logs no check of a volume at its mount that it could read, so on Linux case 4's last part is `e2fsck -fn` by hand.

## Tests

The proof of a change is the guest's run of cases 2 to 5 under Use, which needs no Lenovo; of a change to the remote desktop's probe, a run against the Linux reference, as Results gives it; and of a change to what Linux runs, a run of every case against `debian.sh`'s guest.
