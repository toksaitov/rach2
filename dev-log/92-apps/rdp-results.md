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

## The private Xfce desktop in QEMU, 2026-12-16

At `efee0c226c`, `tests/system/rdp/clients/check.py ... xfce` booted Rach2 under KVM on four virtual processors with 8 GiB. FreeRDP 3.34.2 drew the private desktop while the local greeter was up. The Xfce panel started. Wrong, locked, expired and nologin accounts were refused before a session started. Mousepad took physical scan codes and Russian and Kyrgyz Unicode input, and its clipboard worked in both directions. The probe received nonzero PCM from the private playback sink. It reconnected to the unsaved text after the connection process was killed, and an old and a new SSH connection worked. Progressive and 32-bit bitmaps drew frames, and the headless output resized to 1280x720. VA-API found the virtual GPU's driver, whose initialization failed. The journal named the software encoder that supplied AVC444v2.

The measurements used `rdp-measure` on FreeRDP 3.34.0 with AVC444v2, software x264, 1366x768 and a 30 fps ceiling. The client reached the guest's loopback RDP port over an SSH forward. On the impaired line `line.sh -d 60 -r 5000 -l 1 -j 5 -t HOST:PORT` put 60 ms round trip, 5 Mbit/s, 1% loss and 5 ms jitter each way on the relay's TCP. The loss on that line did not meet the server's TCP. Each row is one run.

| Line | Foot letters answered | Median ms | p95 ms | Distinct video frames | Frames/s | Gaps 250 ms to 1 s | Gaps over 1 s |
|---|---:|---:|---:|---:|---:|---:|---:|
| Unshaped | 12 of 12 | 18.2 | 149.9 | 72 | 7.3 | 0 | 1 |
| Relay with impairment | 12 of 12 | 86.1 | 358.9 | 169 | 17.1 | 2 | 0 |

Typing used `-n 12 -q 100 -r 0,0,1100,660 type` in a full-screen Foot with the terminal cursor hidden and 20-point monospace type. For motion, mpv looped the synthetic 1280x720 clip at size and `video -t 10` read the frame markers. The clean run had one gap of 5.88 s whose cause was not traced. The impaired run's longest gap was 397 ms. Neither run showed a torn picture.

At `16360093c9`, the server sent silent PCM from the idle sink. The client counted 1,416 kbit/s during unshaped typing and 1,556 on the impaired line, where its median was 626.7 ms. At `efee0c226c` those runs took 11 and 10 kbit/s respectively. The audio case still received the tone.

The same Foot typing workload ran through an SSH forward on the isolated Tailscale fixture with the kernel built at `2b0ae2c746`. The guest's ping identified DERP in the relayed case. In the direct case it found the UDP endpoint and the fixture stopped DERP before the client connected. Each run answered 12 of 12 letters. The direct median and p95 were 19.3 and 30.7 ms. Over DERP they were 47.1 and 50.9 ms. These figures include the SSH forward and the Tailscale path.

In a separate boot for each path, the direct video run read 184 distinct frames in 9.9 seconds of motion, or 18.4 frames/s, with a longest interval of 111 ms. The DERP run read 29 distinct frames in 1.8 seconds of observed motion, or 15.2 frames/s within that interval, in its ten-second watch. Its longest interval between those frames was 310 ms. Neither run showed a torn picture.

The matched Windows runs await sign-in. The targets require Windows' figures for the same client and workloads. GPU encoding, the Microsoft client matrix, scrolling and dragging remain to be tried.

## UDP against TCP over the same line, 2026-12-16

The two carry text equally fast while nothing is lost. Over 5% loss each way the slowest letters wait less by UDP: the p95 was lower in each of three rounds, and the median was the same.

* Machine: the testing host's WSL itself, `rdpd` in a network namespace with `line.sh` there, so that the loss meets the server's own TCP and its own datagrams.
* Server: at `4cb4cb0d73`, the memory desktop with AVC444v2, `-U on`.
* Client: `rdp-measure` linked with the FreeRDP 3.34.2 of the server's package, since the one its own build pins has no UDP; 1366x768, `/multitransport:udp` for UDP and `-multitransport` for TCP.
* Line: 60 ms round trip and 5 Mbit/s, with the loss given here in each direction: `line.sh -d 60 -r 5000 -l LOSS`.

The first two rounds typed 100 letters a run, the third 90 on a new desktop. Every letter was answered. Each cell has the three rounds in order.

| Loss | Transport | Median ms | p95 | p99 | Most |
|---:|---|---|---|---|---|
| 0% | TCP | 108, 110, 110 | 115, 117, 118 | 131, 138, 128 | 183, 142, 128 |
| 0% | UDP | 111, 111, 110 | 125, 120, 117 | 131, 142, 129 | 136, 158, 129 |
| 1% | TCP | 112, 113, 109 | 161, 214, 123 | 182, 299, 170 | 192, 512, 170 |
| 1% | UDP | 108, 113, 112 | 114, 174, 171 | 181, 254, 257 | 190, 257, 257 |
| 5% | TCP | 111, 116, 111 | 385, 317, 469 | 467, 680, 738 | 581, 690, 738 |
| 5% | UDP | 112, 114, 111 | 253, 265, 291 | 340, 315, 759 | 480, 565, 759 |

By the server's own count, over 5% loss 96, 76 and 106 frames in a thousand came late by TCP and 96, 48 and 63 by UDP. At 1% the rounds differ more than the transports do.

These connections were never still for long. The server of this section did not hear the client's answers to its questions through the tunnel and ended a connection by UDP after six seconds without a change on the screen; `b6ae6d2b14` fixes that, and the case `udp_idle` checks it.

## UDP on the installed system and through Tailscale, 2026-12-16

UDP works on the installed system, for input as for pictures, and through a tailnet, directly and by a DERP relay. On a path with no added delay it is no faster than TCP there.

* Server: Rach2 under KVM on the testing host at `b6ae6d2b14`, with `rach2.rdp.udp = "on"` and `openFirewall`. The client was FreeRDP 3.34.2.
* With the private Xfce desktop, `rdp-probe` typed into Mousepad, copied the text and clicked. The log named the tunnel for the pictures, their answers, the keyboard and the pointer. A client with `-multitransport` then used TCP alone.
* The tailnet was the private one of the tests, with the client's end as a program on the host that passes TCP and UDP on to the guest. The guest's ping found the direct path in one case and the relay in the other. The guest's `tailscale0` had an MTU of 1280 bytes.
* Each run typed 80 letters on the memory desktop with `rdp-measure -q 100 -n 80 type`, 1366x768, AVC444v2, TCP and UDP in turn. Every letter was answered. Each cell has the three runs in order.

| Path | Transport | Median ms | p95 | Most |
|---|---|---|---|---|
| direct | TCP | 23.8, 23.4, 24.4 | 25.0, 24.6, 37.2 | 30.2, 28.5, 50.3 |
| direct | UDP | 24.2, 24.9, 23.8 | 26.4, 28.8, 31.0 | 224.0, 30.8, 224.0 |
| DERP | TCP | 22.2, 23.6, 24.5 | 24.4, 27.0, 26.0 | 99.3, 40.1, 28.6 |
| DERP | UDP | 23.6, 24.8, 24.0 | 27.8, 27.7, 25.3 | 72.1, 31.5, 27.7 |

* The largest datagram was 1232 bytes each way in all six runs by UDP, which is what an MTU of 1280 leaves on IPv6, and `rdp-udp` dropped none.
* One letter in each of two direct runs by UDP waited 224 ms. The cause was not traced.
* Both ends were on one machine, so these runs say nothing of a relay that is far away.
* No Microsoft client has tried the tunnel. UDP stays off by default until one has.

## Two users at once, 2026-12-16

At `3792f69a1e`, `tests/system/rdp/clients/sessions.py` passed on the installed system in QEMU with the private Xfce desktop: two accounts, each with a client of its own, both connected, and the local greeter up.

* Each had a logind session, runtime directory, bus, compositor and sound server of its own, which the other could not open.
* Keys, copied text and a tone reached only the desktop they were for.
* Copied files and shared drives appeared only with the permission, for their own user, and went when it was taken back.
* A restart of `rdpd` kept both desktops. A logout left no process, mount or directory of its session, and the other desktop kept its work.
* A user logged in at the machine's own screen while both were connected.

The check of one user, `check.py`, passed again on the Xfce desktop at that commit and on the memory desktop at `b6ae6d2b14`.

## Firefox wheel scrolling on the installed desktop, 2026-12-16

With the wheel fix of #6339, Firefox answered every turn of the wheel in the private Xfce desktop. The session accumulated fractional turns separately on both axes. A new connection started with empty remainders.

Thunar's detailed list, `less` in Foot, and a file with long lines in VS Code scrolled down, up, right and left.

The machine was the installed Rach2 desktop of the first user-test round, in QEMU under KVM on the testing host, with four virtual processors and 8 GiB. The trial used the rebuilt `rdp-session` on an overlay of that disk. The client was FreeRDP 3.34.0 at 1366x768 over unshaped TCP. The server used software x264 with AVC444v2.

`rdp-measure -n 12 -e 1 -q 750 scroll` turned the wheel one notch at a time, alternating down and up, on `page.html#scroll` in full-screen Firefox.

| Inputs answered | Median ms | p95 | p99 | Most | Distinct frames | Frames/s | Gaps over 250 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| 12 of 12 | 98.8 | 111.0 | 111.0 | 111.0 | 60 | 20.1 | 0 |

From the end of motion to sharp text the median was 1268.2 ms and the p95 was 1414.8 ms. The intervals between distinct frames had a median of 49.6 ms and a p95 of 58.0 ms.

## The Lenovo's GPU with no output, 2026-12-17

The GPU draws a desktop that has no screen, so the private desktop can be drawn there as well as in memory (#6073).

* Machine: the Lenovo, its HD 4400 on the installed GNU system of the fix-up of 2026-12-14, at a fresh boot with the login window stopped. Its panel stayed attached and belonged to the console; neither check opened an output of the card.
* As the account `desktop`, `headless.py /dev/dri/renderD128` drew four coloured rectangles at 1366x768 into a renderbuffer and read every pixel back as drawn. Its renderer was `Mesa Intel(R) HD Graphics 4400 (HSW GT2)`.
* `headless-session.sh` started labwc on wlroots' headless backend with its GLES2 renderer, the same GPU by name. The capture read 12 advancing pictures of the full-screen pattern at 1366x768, each equal to the one rebuilt from its damage.
* The render ring retired 3 requests for the first check and 49 for the second, with no reset.

The first run of the second check failed in our own capture: wlroots offers a GLES buffer red first, and the `wayland` source took blue first alone. The source takes both since 55252a88d8. The RDP server's Xfce still sets `WLR_RENDERER=pixman` (`nix/rdp-server/xfce.nix`), so no remote desktop has met the fault.

## Windows App's first picture, 2026-12-17

At 02:38 Windows App 11.4.5 (3151) on macOS dropped its connection to the Lenovo as the first picture arrived. The manager recorded the original server, `e9edab1f91`, with rdp-probe. All 44 AVC444v2 commands had the substream lengths, LC bits and regions specified by MS-RDPEGFX. The GPU's first PPS started 43 bytes after the SPS start code, past the app's 39-byte search window. In the software run the app passed VideoToolbox a sample of 104,834 bytes for an 86,207-byte IDR. The recorded libx264 stream decoded when the two views were passed to VideoToolbox one at a time. [Task 6383](https://github.com/toksaitov/rach2/issues/6383)

At 03:02 the manager repeated the recordings on the Lenovo trial with the package from `282e524e52`. The commands carried one AVC420 picture apiece, and the Mac decoder check, with the app's parameter-set search, decoded every picture. The SPS and PPS sizes include their start codes.

| Encoder | Requested | Visible | Coded | SPS bytes | PPS bytes | Decoded |
| --- | --- | --- | --- | ---: | ---: | ---: |
| VA upload | 1496x827 | 1496x826 | 1504x832 | 32 | 8 | 4 of 4 |
| VA upload | 1280x720 | 1280x720 | 1280x720 | 32 | 8 | 4 of 4 |
| libx264 | 1496x827 | 1496x826 | 1504x832 | 31 | 8 | 12 of 12 |
| libx264 | 1280x720 | 1280x720 | 1280x720 | 31 | 8 | 7 of 7 |

## Full-picture RGB conversion on WSL, 2026-12-17

The CPU converter in #6390 uses one thread and processes AVC420 with SSE2 on both x86 builds. In WSL on the testing host, the 2992x1692 conversion took 2.873 ms with the 64-bit build and 3.774 ms with the 32-bit build. Splitting the rows between two threads saved 1.290 and 1.577 ms respectively on this host.

The source was a fixed pseudorandom XRGB8888 picture in memory. Both sides of the comparison used GCC at `-O2`, with `gcc` for 64 bits and `i686-linux-gnu-gcc` for 32 bits. The old converter was from `712098e1bc`. Each figure is the median of 41 conversions after one warm-up. In the two-thread comparison a persistent worker converted the bottom half and both threads met at barriers before and after the picture. Times exclude capture, VA upload and encoding.

| Build | Size | Old scalar, ms | SSE2, ms | SSE2 on two threads, ms |
| --- | --- | ---: | ---: | ---: |
| 64-bit | 1496x846 | 7.601 | 0.730 | 0.452 |
| 64-bit | 2992x1692 | 29.110 | 2.873 | 1.583 |
| 32-bit | 1496x846 | 4.208 | 0.781 | 0.443 |
| 32-bit | 2992x1692 | 16.338 | 3.774 | 2.197 |

The manager measured the first build on the Lenovo between 04:02 and 04:04, against `282e524e52` on the same headless Pixman desktop. Each row is a median of 20 pictures. An unrelated run used the machine at the same time.

| Size | Terminal | Conversion before, ms | Conversion after, ms | VA upload after, KiB |
| --- | --- | ---: | ---: | ---: |
| 1496x846 | one number changes | 20.6 | 0.0 | 0 |
| 1496x846 | scrolling | 34.1 | 10.3 | 1796 |
| 2992x1692 | scrolling | 199.7 | 51.2 | 7292 |

The manager found a scrolling window behind the 2992x1692 still case and repeated that row at 04:08 with one changing number alone. The new build then converted 504 pixels and uploaded 756 bytes with each small change after the first two pictures. The medians were 3.9 ms for capture, under 0.1 ms for conversion and 23.5 ms for encoding.

The next build compares the actual RGB of consecutive shared-memory captures when the compositor reports broad damage. On WSL, labwc's headless Pixman backend drew a fixed checkerboard with changing position marks. The client damaged its whole surface on every redraw. All 18 pictures after the first two converted less than an eighth of the output, with no missed request slots in the 20-picture run. This used the software encoder.

The manager measured both builds on the Lenovo at 04:14. At 1496x846 both delivered 29.6 pictures a second on the still terminal. The earlier and later builds delivered 20.0 and 23.2 pictures a second on the moving terminal. At 2992x1692 they delivered 20.8 and 20.6 still, and 10.5 and 13.7 moving. The moving terminal repeated its text, so consecutive pictures sometimes differed little. The benchmark begins each capture at the beginning of its slot, and the ages of its stages start at the compositor's time stamp, after it waited for the repaint.

In the server, the private session now captures and converts the next AVC420 picture while VA encodes the current one. The Lenovo's earlier DMA-BUF run measured 1.5 ms for EGL conversion at 1366x768 with no CPU upload. It used the local desktop. For motion that changes most of the output, DMA-BUF can also remove the remaining RGB capture and CPU upload. [Task 6390](https://github.com/toksaitov/rach2/issues/6390)

The manager measured the server with the overlap, `6ee2720240`, on the Lenovo between 04:34 and 04:44, through `rdp-measure` on the Mac, against the server the owner had used. It passed: 19.1 distinct pictures a second at 2992x1692 where the earlier server gave 6.0, and 28.6 at 1496x846 where it gave 19.4. The figures are in the Results of `rdp/Readme.md`. A changing number in a still terminal was measured only by `rdp-encodebench`, not through the client.

## Unity's editor over the remote desktop, 2026-12-19

At about 13:09 the owner saw Unity 6.7 LTS (6000.7.1f1) over the remote desktop with its menu drawn, its main window white and its New Scene window black, while CLion loaded the Lenovo, just before the machine stopped answering (#6586, #6584). The Lenovo was not read: the owner was working there.

The remote desktop gave Unity no GPU. Its labwc drew with Pixman (`WLR_RENDERER=pixman` in `nix/rdp-server/xfce.nix`), and labwc 0.20.2 offers `linux-dmabuf` and `wl_drm` only with a renderer that takes DMA-BUFs (`src/server.c`), so Xwayland found no device for glamor and Mesa gave every X program llvmpipe. Unity's editor then drew all its windows on the i3-4030U's two cores, at 2992x1692, beside CLion and the encoder. At the machine's own desktop, labwc draws on the HD 4400 and so does Unity. The editor's log of its start at 13:01, in the project's `Logs/Editor.log`, names `Renderer: llvmpipe (LLVM 21.1.8, 256 bits)` on OpenGL 4.6 Core.

The private desktop now draws on the GPU of the listener's render node, which `nix/system/lenovo.nix` names, by f091edfff4 of #6582, which Telegram's Vulkan windows needed: `rdp-xfce` gives wlroots a node under `/dev/dri` as `WLR_RENDER_DRM_DEVICE`. labwc's renderer is GLES2 there, Xwayland has glamor and DRI3, and X programs' OpenGL runs on the GPU. Rach2 makes render nodes 0666 (`rach2/sys/drm/drm.c`), as udev does on Linux. With no node, or with one the account cannot open or neither GLES2 nor Vulkan can use, wlroots 0.20.2 draws with Pixman as before (`render/wlr_renderer.c`), and says `Failed to open` in the account's journal when the open failed. This task had first chosen the node itself, with a check that the account could open it and a line `rdp-xfce: drawing on NODE` in the journal. The check repeats wlroots' own, and the line named the node even where wlroots then fell back to Pixman, so the merged choice stays.

The first connection to such a desktop ended at its first picture: the capture took wlroots' red-first read back since 55252a88d8, but a surface command named that order on the wire, which FreeRDP refuses (`rdpgfx_write_surface_command`). A command now names XRGB or ARGB whatever the frame's order, and the codecs read the frame in its own.

The proof, at both changes together, was the Linux reference in QEMU under KVM, running the server at the store path the Lenovo's system names, `/nix/store/sdya3fiqpxb7919g4j53xhczax1v88dp-rach2-rdp-1`. The guest had a second GPU, `virtio-gpu-gl-pci` under QEMU's egl-headless display on the host's llvmpipe, whose render node, `renderD129`, the listener named. rdp-probe connected at 1366x768 through an SSH forward as the account `rdpgpu`, and the server coded AVC420 with x264:

| Connection | labwc, Xwayland and glxgears hold | `glxinfo -B` through X | Pictures |
|---|---|---|---|
| the first, node open to the account | `renderD129` | `virgl (LLVMPIPE (LLVM 21.1.8, 256 bits))`, accelerated | the first, then 60 more as the probe asked while glxgears ran at 60 a second; 124 sent |
| the second, asking AVC444 and resizing to 2992x1692 at 200% | `renderD129` | the same | the size taken and 41 more; 51 sent, the picture whole |
| a third, after a new login with the node 0600 and root's | none | `llvmpipe (LLVM 21.1.8, 256 bits)`, not accelerated | 21; the account's journal had wlroots' `Failed to open '/dev/dri/renderD129': Permission denied` |

In each picture saved, glxgears drew its red, green and blue gears in their own colours. An earlier run of this task, whose `rdp-xfce` set the same variables in these cases, found the same fallback with the first GPU's node, which has no virgl, and with `/dev/null`: llvmpipe, and no render node in Xwayland. The Lenovo's HD 4400 is the next proof, with the editor itself.

On the Lenovo, from 16:17 to 16:34, the same server ran beside the installed one, on 127.0.0.1:3390 with a credential of its own in `/run`, for the account `test`; the installed rdpd and the owner's session were not touched. The client was `rdp-measure` on the Lenovo, at 2992x1692 and 200%, AVC420, the frames coded by `vaapi-upload`:

* labwc held `renderD128` ten times and Xwayland five times; wlroots logged nothing, and rdpd no `Format ... not supported!`.
* `glxinfo -B` through X: `Mesa Intel(R) HD Graphics 4400 (HSW GT2)`, accelerated, direct rendering. glxgears ran at 43 to 62 frames a second, and 259 pictures came in 11 s while it ran, its gears in their own colours.
* The GPU's four engines had a reset count of 0 before and after, and the kernel logged no hang.

`rdp-measure -n 30 -e 30 scroll` on `page.html#scroll` in Firefox, with the desktop on the GPU and, through an `rdp-xfce` that chose Pixman, in memory with the same server, against the installed release's server, af6bf17e5d, which draws in memory:

| Server | Desktop | 2992x1692: frames a second, freezes over 250 ms, sharp after | 1496x846: frames a second, sharp after |
|---|---|---|---|
| this branch, d7a4817af | GPU | 6.1, 20, 282 ms | 20.5, 233 ms |
| this branch, d7a4817af | memory | 5.9, 34, 266 ms | 19.9, 195 ms |
| the release, af6bf17e5d | memory | 7.1, 4, 1586 ms | 29.1, 212 ms |

Drawing on the GPU costs nothing that this measure sees. The branch's server sends fewer frames than the release's, more of them sharpening passes, and is sharp within 0.3 s at 2992x1692 where the release took 1.6 s. Neither reaches the 19.1 frames a second that #6390 measured at 2992x1692 on 2026-12-17. The editor itself on the new server waits for the owner, whose account alone has Unity's sign-in.

## Scrolling's frame rate against the release, 2026-12-19

From 18:44 to 19:34 each server ran in turn beside the installed one on the Lenovo, as for #6586, with the desktop in memory, Firefox in kiosk on `page.html#scroll` and `rdp-measure -n 30 -e 30 scroll` on the Lenovo at 2992x1692 and 200%, then at 1496x846 and 100%, AVC420 coded by `vaapi-upload`. The test account's session ended between servers. The release's server, row A, gave #6586's figures again.

| Row | Server | 2992x1692: frames a second, freezes over 250 ms, sharp after | 1496x846: frames a second, freezes, sharp after |
|---|---|---|---|
| A | the release, af6bf17e5d | 7.1, 4, 1611 ms | 29.0, 0, 237 ms |
| B | the branch, d7a4817af | 6.0, 22, 178 ms | 25.7, 0, 213 ms |
| C | the branch at a constant bit rate (`RDP_VAAPI_CBR`) | 8.8, 3, 207 ms (p95 1736) | 29.0, 0, 0 ms |
| D | 42e6c17bde: a motion's change a frame's share, passes after a longer rest | 6.7, 1, 417 ms | 26.1, 0, 207 ms |
| E | 42e6c17bde at a constant bit rate | 10.1, 0, 285 ms (p95 1651) | 28.9, 0, 228 ms |
| X2 | 42e6c17bde with a frame's share for every change | 8.2, 0, 388 ms | 25.9, 0, 214 ms |
| F | eb7f30c884, three runs at 2992x1692 | 6.8, 6, 0 ms; 7.1, 1, 393 ms; 7.3, 1, 381 ms | 28.6, 0, 109 ms |

Coding at the encoder's own quantizers cost the frames, and the rate rules did not: at a constant bit rate the branch's server, C and E, gave as many frames as the release or more. Three things made the quantizer path slower:

* A change after a rest had half a second of the rate, so a scroll's first picture was 47 to 65 KB at 2992x1692, three times the rest, and held back the next while the client decoded it. X2 gave every change but an IDR a frame's share, and the frames rose from 6.7 to 8.2.
* On the HD 4400 a picture at the encoder's own quantizers takes half as long again to code: over 1,000 pictures at 1496x846, 24.5 ms against 15.5 at a constant bit rate, though its pictures were no bigger, 14 to 17 KB against 12 to 26. No change to the rate rules recovers that, so at 1496x846 the quantizer path stayed a tenth short of the release.
* Every fall of the rate in the quantizer path's runs and the constant bit rate's alike came from the round trip: the client reported no queue, and TCP lost nothing. The link's best, set by a small picture sent alone, was 5 to 6 ms at 1496x846 and 18 to 65 ms at 2992x1692, so a motion's 90 to 250 ms, mostly the client decoding on the same two cores, read as congestion. That is the same for both, so it does not set them apart.

At a constant bit rate the passes after a scroll at 2992x1692 took up to 1.7 s to make the text sharp, as the release's did; at the quantizers they take under 0.5 s. The server therefore codes at its own quantizers only a desktop larger than 1920x1080, and a smaller one at a constant bit rate (eb7f30c884). F measures it: at 2992x1692 a mean of 7.35 frames a second against the release's 7.1, freezes no more than the release's in two of three runs, and sharp text in under 0.4 s against 1.6; at 1496x846 the release's coding, 28.6 frames a second against 29.0, which is the spread of runs at the 30-frame ceiling, and sharp in 0.11 s. 1920x1080 itself was not measured. `encoder-case --vaapi`, which now asks for the quantizers by `RDP_VAAPI_QP` at its 320x240 page, passed on the HD 4400. The GPU's four engines kept a reset count of 0. [Task 6604](https://github.com/toksaitov/rach2/issues/6604)

In #6586's runs the journal had at 2992x1692 about 20 MiB a minute from the branch's server and 5.4 MiB in the first minute from the release's, which started 8 to 11 new streams as its rate fell.
