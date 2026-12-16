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

## The installed listener in QEMU, 2026-12-16

On Rach2 under KVM on the testing host, four virtual processors and 8 GiB, the NixOS listener started with the local greeter up. `tests/system/rdp/clients/check.py` used `rdp-probe` on FreeRDP 3.34.2. The server refused a wrong password, a locked account, an expired account and an account with a `nologin` shell before starting a session. The restored account typed Russian and Kyrgyz text, copied it into the client and played a tone. After `SIGKILL` to the connection process, the existing and a fresh SSH connection both worked. A new RDP connection found the same text in the same session. Clients asking for Progressive or 32-bit bitmaps saw the same mark in their pictures. After booting the same disk again with a fresh root in memory, the original password and certificate worked without enrolling the user again.

The separate timing run at `650af5198` used `rdp-measure` on FreeRDP 3.34.0, TCP, 1366x768, AVC444v2 and OpenH264. It typed 100 letters per row with `rdp-measure -q 40 -n 100 type`. A private bridge joined the client to a second virtio network device through a TAP interface, without a TCP relay between them. The impaired run put netem on the client's link and the TAP, each with 30 ms delay, 5 Mbit/s and 1% loss. The two directions dropped 3 and 5 packets at the 30 fps ceiling and 4 and 3 packets at the 60 fps ceiling.

| Frame ceiling | Line | Letters answered | Median ms | p95 | p99 | Most |
|---:|---|---:|---:|---:|---:|---:|
| 30 | unshaped | 100 of 100 | 50.7 | 58.7 | 95.9 | 267.7 |
| 30 | 60 ms, 5 Mbit/s, 1% loss each way | 100 of 100 | 112.1 | 261.8 | 772.4 | 1349.8 |
| 60 | unshaped | 100 of 100 | 53.5 | 77.9 | 232.5 | 247.2 |
| 60 | 60 ms, 5 Mbit/s, 1% loss each way | 100 of 100 | 111.8 | 168.0 | 196.8 | 205.9 |

Each row is one run. The unshaped and impaired lines at each ceiling used the same memory desktop. These runs measure typing and client decode. Motion, GPU encoding, Tailscale and the Windows comparison are still open. The versions read on the client machines were Windows Remote Desktop Connection 10.0.26100.8875 and Windows App for Mac 11.4.5 (3151). Neither connection was run.

The TCP relay also passed 25 letters on the 60 ms line after `line.sh -t` was fixed to open its socket relative to scratch. Its median was 121.8 ms and its p95 was 141.4 ms. Those losses met the relay's connection, so the row is separate from the table.
