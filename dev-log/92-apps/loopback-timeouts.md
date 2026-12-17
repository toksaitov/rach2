# Retransmission timeouts over the loopback

[Issue #6413](https://github.com/toksaitov/rach2/issues/6413) asked for a program that forces over the loopback the late segment that [issue #6412](https://github.com/toksaitov/rach2/issues/6412) suspected behind the remote desktop's late letters, on Rach2 and on Linux, to become the case its repair is proved by. #6412 then found that no letter was late on the screen and that no segment was sent twice there. What was left was the timeouts Rach2 counted over a loopback that loses nothing, in QEMU under KVM on the testing host, and whether they come from the kernel or from the host, which stops its guests for 1 to 11 s at times (#6200).

They come from the host. Each of Rach2's 89 timeouts in 64 connections was counted while its guest stood still, and Linux, run at the same time on the same host, counted timeouts and tail loss probes in the same stalls. Every segment either system sent again had reached its peer whole before. No case was added, since it would fail only when the host stops its guests.

## The program

`tests/musl/tcplatemusl.c` drives loopback connections of 60 s, one after the other, with a remote desktop's traffic between two processes: a key of 16 bytes every 100 to 200 ms, answered at once, and an acknowledgement of 16 bytes for each picture, beside pictures of 10 to 60 KiB 30 times a second for two seconds and a pause of one. Its options change one thing each. Each end reads its own `TCP_INFO` at most every 10 ms and prints each timeout and each segment sent again as it is counted, with the window of the run's time it fell in. `-g 50` keeps a clock on each processor, a process bound to it that sleeps 20 ms at a time and prints each wake 50 ms or more late, which shows a guest or a processor that stood still. The same source builds against Rach2's musl, staged as `/musl/tcplatemusl`, and static against glibc for Linux.

## How it ran

* Rach2: the x86-64 kernel and test image of `milestone/92-apps` at 342a11896, the eight variants as the cases of [loopback/guest.tcploop.json](loopback/guest.tcploop.json), run as one suite, `RACH2_QEMU_ACCEL=kvm ARCH=x86_64 tests/run tcploop`, with the line `tcploop|qemu|full||512` in `tests/registry`; neither is in the tree. etude started the eight guests at once, each of 4 processors (`-cpu max`) and 512 MiB.
* Linux: [loopback/linux.sh](loopback/linux.sh) started the same eight variants on eight guests of NixOS's Linux 6.18.67, `/nix/store/798x9p35aircplvplk25qfjyp03sn896-linux-6.18.67/bzImage`, under KVM, each of 4 processors (`-cpu max`) and 512 MiB, with an initramfs of the program and [loopback/lginit.c](loopback/lginit.c) as init, as soon as Rach2's guests had started, so that the sixteen shared the host.
* The host: the testing host, 32 processors, WSL 2's kernel 6.18.58.1, QEMU 10.2.1, other loops' guests running beside, a load average of 14 to 18. Two rounds, 08:08 to 08:13 and 08:15 to 08:20 (UTC+6) on 2026-12-17.

| Variant | Arguments beside `-c 4 -g 50` | What changes |
| --- | --- | --- |
| desktop | none | |
| large | `-b 56:64` | pictures of 56 to 64 KiB |
| small | `-b 1:8` | pictures of 1 to 8 KiB |
| nagle | `-n 0` | `TCP_NODELAY` off at both ends |
| noacks | `-A 0` | the client acknowledges no picture |
| quiet | `-p 0` | no pictures |
| probing | `-m 1` | `tcp_mtu_probing` 1 |
| slowreader | `-d 40` | the client reads a picture no sooner than 40 ms after the one before |

## Results

The outputs are in `loopback/`, without the line printed for each late answer, and [loopback/summ.py](loopback/summ.py) made the tables from them. A count is beside a stall when a clock woke 50 ms or more late within 0.3 s before the window in which its end counted it, or inside it. "Received whole before" is DelayedACKLost, the segments a receiver took a second time; "tail loss probes" is Linux's TCPLossProbes.

| Round | System | Connections | Timeouts | Beside a stall | Segments sent again | Beside a stall | Received whole before | Tail loss probes | Clock wakes 150 ms or more late |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | Rach2 | 32 | 38 | 38 | 71 | 71 | 71 | | 887 |
| 1 | Linux | 32 | 4 | 4 | 74 | 33 | 74 | 73 | 332 |
| 2 | Rach2 | 32 | 51 | 51 | 83 | 83 | 83 | | 780 |
| 2 | Linux | 32 | 4 | 4 | 88 | 21 | 88 | 87 | 211 |

### Round 1, Rach2

| Variant | Connections | Timeouts | Beside a stall | Segments sent again | Beside a stall | Late wakes over 50 ms | Over 150 ms | Latest, ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| desktop | 4 | 4 | 4 | 29 | 29 | 175 | 107 | 4691 |
| large | 4 | 6 | 6 | 14 | 14 | 195 | 124 | 4183 |
| nagle | 4 | 5 | 5 | 5 | 5 | 203 | 116 | 4784 |
| noacks | 4 | 7 | 7 | 7 | 7 | 170 | 109 | 5502 |
| probing | 4 | 4 | 4 | 4 | 4 | 170 | 93 | 6603 |
| quiet | 4 | 5 | 5 | 5 | 5 | 189 | 111 | 6902 |
| slowreader | 4 | 2 | 2 | 2 | 2 | 154 | 86 | 6367 |
| small | 4 | 5 | 5 | 5 | 5 | 225 | 141 | 3883 |
| all | 32 | 38 | 38 | 71 | 71 | 1481 | 887 | 6902 |

### Round 1, Linux

| Variant | Connections | Timeouts | Beside a stall | Segments sent again | Beside a stall | Late wakes over 50 ms | Over 150 ms | Latest, ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| desktop | 4 | 0 | 0 | 4 | 4 | 124 | 33 | 1767 |
| large | 4 | 2 | 2 | 9 | 7 | 114 | 46 | 3693 |
| nagle | 4 | 1 | 1 | 3 | 3 | 131 | 59 | 2314 |
| noacks | 4 | 1 | 1 | 4 | 4 | 100 | 36 | 2773 |
| probing | 4 | 0 | 0 | 6 | 4 | 132 | 41 | 1984 |
| quiet | 4 | 0 | 0 | 3 | 3 | 114 | 41 | 4091 |
| slowreader | 4 | 0 | 0 | 42 | 5 | 136 | 52 | 2066 |
| small | 4 | 0 | 0 | 3 | 3 | 98 | 24 | 3137 |
| all | 32 | 4 | 4 | 74 | 33 | 949 | 332 | 4091 |

### Round 2, Rach2

| Variant | Connections | Timeouts | Beside a stall | Segments sent again | Beside a stall | Late wakes over 50 ms | Over 150 ms | Latest, ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| desktop | 4 | 7 | 7 | 7 | 7 | 121 | 97 | 5720 |
| large | 4 | 8 | 8 | 8 | 8 | 159 | 107 | 2971 |
| nagle | 4 | 8 | 8 | 8 | 8 | 123 | 93 | 3808 |
| noacks | 4 | 5 | 5 | 30 | 30 | 142 | 109 | 3240 |
| probing | 4 | 8 | 8 | 15 | 15 | 146 | 106 | 2790 |
| quiet | 4 | 7 | 7 | 7 | 7 | 121 | 94 | 3770 |
| slowreader | 4 | 5 | 5 | 5 | 5 | 114 | 89 | 3062 |
| small | 4 | 3 | 3 | 3 | 3 | 107 | 85 | 3870 |
| all | 32 | 51 | 51 | 83 | 83 | 1033 | 780 | 5720 |

### Round 2, Linux

| Variant | Connections | Timeouts | Beside a stall | Segments sent again | Beside a stall | Late wakes over 50 ms | Over 150 ms | Latest, ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| desktop | 4 | 0 | 0 | 5 | 3 | 53 | 23 | 1222 |
| large | 4 | 0 | 0 | 1 | 1 | 63 | 22 | 1483 |
| nagle | 4 | 0 | 0 | 3 | 3 | 62 | 32 | 1181 |
| noacks | 4 | 2 | 2 | 5 | 4 | 43 | 23 | 2245 |
| probing | 4 | 1 | 1 | 3 | 3 | 55 | 25 | 681 |
| quiet | 4 | 1 | 1 | 2 | 2 | 51 | 22 | 1518 |
| slowreader | 4 | 0 | 0 | 69 | 5 | 73 | 36 | 4275 |
| small | 4 | 0 | 0 | 0 | 0 | 51 | 28 | 3114 |
| all | 32 | 4 | 4 | 88 | 21 | 451 | 211 | 4275 |

## What the figures show

* Every one of Rach2's 89 timeouts and 154 segments sent again was counted beside a stall, none without one, and each segment had reached its peer whole before.
* Linux counted its 8 timeouts beside stalls too, and sent 160 tail loss probes. Of its 162 segments sent again, 108 came with no stall: 101 in slowreader, where a reader that falls behind leaves the server's data unacknowledged past the probe's time, and 7 in six other connections, none at a timeout.
* The stalls came in bursts at the same times on both systems' clocks, offset by the 5 to 15 s between their starts, and lasted up to 6.9 s on Rach2's clocks and 4.3 s on Linux's.
* Rach2 counts more timeouts than Linux for two reasons the counts show. Linux's first timer after a send is the tail loss probe's, so a stall makes it send a probe, which counts no timeout; Rach2 has no tail loss probe, and a stall reaches its retransmission timer, which also sets the window to one segment. And Rach2's clocks woke 150 ms or more late 1,667 times in the stalls, Linux's 543. For each such wake both sent about as much again: Rach2 154 segments, 0.09 a wake, and Linux 54 beside a stall, 0.10.

Runs of an earlier version of the program, with no clocks, agree: Rach2 under TCG, 19 connections and no timeout; Rach2 under KVM with four guests at a time, 16 connections and one timeout, whose segment its peer had taken whole before; Linux on the testing host itself, 14 connections and no timeout of the connections' own. i686 did not run under KVM, and its run under TCG was stopped.
