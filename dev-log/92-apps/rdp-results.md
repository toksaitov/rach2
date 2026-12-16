# 92 everyday apps: what the remote desktop measured

The figures of Rach2's RDP server, each with its machine, line, client and command. [rdp/measure](../../rdp/measure/Readme.md) says what each figure means.

## The Linux reference, 2026-12-16

Text typed over a line of 60 ms, 5 Mbit/s and 1% loss is answered, and the picture goes on with no freeze of a second. At the commit measured here it did not always recover: the server's default codec lost letters for good once its rate had fallen. That is fixed, and measured in the next section (#6283).

* Machine: the NixOS guest of `nix/reference/run.sh`, Linux 6.18.67 under KVM on the testing host, 8 processors, 8 GiB.
* Server: `rdpd` as root, its connections as `nobody`, at `82f8d59c99`, with the memory desktop and OpenH264 in software. It sends 30 frames a second at most.
* Client: `rdp-measure` on FreeRDP 3.34.0, over TCP, 1366x768. The server chose AVC444v2, except where a row says AVC420.
* Line: `line.sh` as root, so that netem delays, slows and loses the packets of the server's own TCP. Each way has half the delay and the whole loss.

Each run types its letters one by one, each once the last was answered and the picture had stood still for 40 ms: `line.sh -d 60 -r 5000 -l 1 rdp-measure -q 40 -n 1000 type -- ...`. Each has a session of its own, except the first run over 1% loss, which went on in a session that had 200 letters. A letter counts as unanswered when nothing shows it within 10 s. In every run the answer was sharp in its first correct picture.

| Line | Letters answered | Median ms | p95 | p99 | Most | Over 250 ms | Over a second |
|---|---|---:|---:|---:|---:|---:|---:|
| none, the loopback | 1000 of 1000 | 44.1 | 49.5 | 64.0 | 74.4 | 0 | 0 |
| 60 ms, 5 Mbit/s | 1000 of 1000 | 107.7 | 122.9 | 134.2 | 156.6 | 0 | 0 |
| the same, 1% loss, first run | 959 of 1000 | 108.9 | 156.4 | 383.7 | 450.2 | 12 | 0 |
| the same, 1% loss, second run | 1000 of 1000 | 107.4 | 167.6 | 370.1 | 623.8 | 20 | 0 |
| the same, 5% loss | 72 of 120 | 105.7 | 383.9 | 454.7 | 454.7 | 6 | 0 |
| the same, 5% loss, AVC420 | 120 of 120 | 73.0 | 339.9 | 406.2 | 507.0 | 7 | 0 |

The times are those of the answered letters alone.

* The line adds 63 ms to the median, which is its own 60 ms and little more. One loss costs the letter it meets some 300 ms, and the median does not move.
* The server adapts. Over 1% loss its H.264 rate went from 12.1 Mbit/s, where it stands on a clean line, to as little as 2.6, and over 5% to 0.5, and it rose again between losses.
* At the end of the first run over 1% loss and of the one over 5%, letters were missing from the client's picture and old carets stood in it. After the 5% run a new connection to the session showed the page whole. After the runs with every letter answered, the picture was the new connection's.
* With the tree's own client, `rdp-probe`, over 1% loss, three bursts of 60 clicks and two changes of the desktop's size between them were all shown within 2.1 s of the client's start. This ran once.
* At 1366x768 AVC444v2 draws a coloured strip 12 pixels wide at the right edge, on any line (#6282). That was the edge of wrong colours all over the screen, at every width that is not a multiple of 32, and is fixed ([upstream.md](upstream.md#freerdps-avc444v2-encoder-puts-v-in-the-wrong-columns-at-a-width-that-is-not-a-multiple-of-32)).

Not measured here: scrolling, dragging and video, which the memory desktop has none of.

## Letters that a skipped picture lost, 2026-12-16

With the fix of #6283 every letter typed over the same line reaches the client's screen with AVC444v2. OpenH264 had skipped pictures to hold its rate, and the server counted them as sent ([upstream.md](upstream.md#freerdps-openh264-encoder-passes-off-a-skipped-picture-as-a-coded-one)).

* Machine: the testing host's WSL itself, Linux 6.18.58, and not the NixOS guest above: `rdpd` as an ordinary user in a network namespace of its own, with `line.sh` there, so that the loss again meets the server's own TCP.
* Client, line and commands: as above, 1366x768. After each run a new connection with the same codec was compared with the last picture of the first.

| Server | Line | Letters answered | Median ms | p95 | p99 | Most |
|---|---|---|---:|---:|---:|---:|
| before the fix | 5% loss | 98 of 120 | 104.7 | 413.2 | 806.9 | 806.9 |
| fixed, six runs | 5% loss | 720 of 720 | 108.9 to 172.1 | 194.1 to 479.2 | 393.7 to 508.1 | 511.6 |
| fixed | 1% loss | 1000 of 1000 | 112.6 | 123.8 | 235.0 | 414.2 |
| fixed, AVC420 | 5% loss | 120 of 120 | 74.0 | 357.6 | 508.7 | 636.4 |

* After each of the fixed AVC444v2 runs the new connection showed the same picture.
* In the NixOS guest of the section above, at `26dc35b54c`, the 5% line then showed 1440 of 1440 letters in twelve runs, and each new connection the same picture (#6290). The medians were 108.8 to 119.7 ms. One letter waited 4.4 s and one 1.6 s; the cause was not traced. The server before the fix, in the same guest, showed 72 of 85 before its client's connection ended.
* A seventh run over 5% loss typed nothing: its client's connection never reached `rdpd`.
* AVC444v2 now never skips a picture, so over a full line the acknowledgements alone hold its frames back. The memory desktop has no motion to measure that with.
