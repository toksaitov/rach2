# The RDP server

`rdp/` serves a desktop over Microsoft's Remote Desktop Protocol. The protocol, TLS, network-level authentication, compression and rate control run in user programs, on Linux now and on Rach2 alike: [rdpd(8)](../man/man8/rdpd.8), a small service that listens before anyone logs in, keeps the users' RDP credentials and starts their sessions; one unprivileged process for each connection and one for the UDP port, built on the pinned [FreeRDP](../vendor/freerdp/Readme.md); and one session for each user, which keeps the desktop between connections and starts the program that mounts the client's files. Several users have their desktops at the same time. The desktop's frames come through the capture interface of [`capture/capture.h`](capture/capture.h), whose sources are a compositor, PipeWire, or a desktop drawn in memory, and its pictures are coded by the encoders the same header describes.

## Use

`make -C rdp` builds everything into `build/rdp/` on a Linux host, FreeRDP first when its stamp is missing or older than its script, patch or pins.

A user is enrolled with [rdp-cred(8)](../man/man8/rdp-cred.8), with an RDP password of its own, and `rdpd` is started with a certificate and its key:

```
rdp-cred add alice
rdpd -c cert.pem -k key.pem -P /run/rdpd.pid
xfreerdp3 /v:HOST /u:alice /sec:nla /cert:fingerprint:sha256:HASH
```

Run as root, `rdpd` serves every enrolled user and runs the connections as the account `rdp`. Run as any other user it serves only that user, which is how the tests run it:

```
openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=test -keyout key.pem -out cert.pem
printf 'a-password\n' | build/rdp/rdp-cred -f creds -p rdpd.pid add -s "$(id -un)"
build/rdp/rdpd -c cert.pem -k key.pem -a 127.0.0.1 -p 0 -f creds -r run -P rdpd.pid
```

On the installed system set `rach2.rdp.enable = true` and switch to the new generation. Put the certificate chain and private key in `/var/lib/rdp/cert.pem` and `/var/lib/rdp/key.pem`, or set `rach2.rdp.certificate` and `rach2.rdp.key` to their absolute paths. Create `/var/lib/rdp` with mode 0700, keep the private key readable only by root, and use `rdp-cred add USER` as root to enrol a user. Run `systemctl start rdpd` after placing the files. On subsequent boots the listener starts whenever both files exist, before any local login. The firewall opens its TCP port only with `rach2.rdp.openFirewall = true` or an explicit firewall rule. A root in memory keeps `/var/lib/rdp`, including enrolments.

On an installed system with the desktop enabled, each enrolled user gets a private Xfce session on a headless labwc output. It keeps its settings in `~/.config/rdp-xfce`, apart from those of the machine's own session, and starts with the same theme and the same dark colour scheme for programs. Its keyboard, pointer, clipboard and sound belong to that session, which `loginctl` lists as a remote session of the user. Disconnecting leaves its windows open. Set `rach2.rdp.renderNode = "/dev/dri/renderD128"` to try VA-API before software. The listener's connection account then uses the render group. The active codec and encoder are in `journalctl -b -u rdpd`.

`rach2.rdp.udp` decides whether a client that can is offered UDP for its pictures and input: `"off"`, the default, `"auto"`, which measures both transports on each client's path and takes the better, or `"on"`. With `openFirewall` it opens the UDP port too. `"off"` is the one to compare the others with.

The clipboard takes text and pictures at once. Files and the client's drives each need a permission, which `rdp-cred allow USER files` and `rdp-cred allow USER drives` give and which the next connection has. Files copied on the client are then pasted in the desktop, and files copied in the desktop on the client; a shared drive, `/drive:NAME,PATH` in FreeRDP's client, is a directory under Client in the file manager. `rach2.rdp.clipboard` lets the clipboard go `"both"` ways, only `"in"` to the desktop, only `"out"` of it, or `"off"`.

The standalone listener defaults to `memory`, a page drawn in memory. Its bar names the user and keyboard layout, typed text goes onto the page, each click leaves a mark of its button's colour (red, green, blue), Ctrl+C copies the page to the clipboard, Ctrl+V pastes the client's clipboard, F5 plays a tone, and Ctrl+Shift+Q logs out. Set `rach2.rdp.desktop = "memory"` to use it on an installed desktop.

`rdp-capdump SOURCE ARG [COUNT [OUT.ppm]]` takes COUNT frames, one by default, from the capture source SOURCE opened with ARG, prints a line for each with its size, its damage and its time from the first, and writes the last as a PPM picture. `rdp-capdump memory 1366x768@60 120` takes two seconds of the memory desktop's test pattern.

[`measure/`](measure/Readme.md) has `rdp-measure`, which times what the user of this server, or of any other, sees.

## Interfaces

[`capture/capture.h`](capture/capture.h) is the contract between the server and what feeds it.

* A source, `struct rdp_capture_ops`, delivers one desktop's frames. The server pulls: it asks for a frame with `request` when the client's acknowledgements leave room for one, polls the source's descriptor, and on `dispatch`'s `RDP_CAPTURE_FRAME` takes the frame with `acquire` and gives it back with `release`. A frame is in memory, with a memfd another process may map, or in a GPU buffer with its planes, modifier and fence. Its damage is what changed since the frame acquired before it; a frame released unsent passes its damage to the next, so that a stale frame is dropped without losing a change. The pointer travels apart from the frames, through `cursor`.
* An encoder, `struct rdp_encoder_ops`, codes frames as H.264 for the graphics pipeline's AVC420 and AVC444 codecs, every frame whole, with no B-frames. `rdp_encoders` lists them in the order the server tries them; one that cannot code the codec, size, kind or format returns `-ENOTSUP` from `open`, and the server tries the next, and FreeRDP's software coder after them all. With AVC444 an encoder may code only the views that changed, as `lc` says. Asked with `RDP_ENCODE_REFINE`, it codes the picture it coded last again, finer, and says in `qp` and `sharp` how finely the client's picture is coded now.
* `capture/registry.c` names the sources and the encoders. A new one is a file of its own and a line in its table.

The memory source, `memory`, is a desktop drawn in memory, `WIDTHxHEIGHT`, which whatever draws there changes with `rdp_memory_pixels`, `rdp_memory_damage` and `rdp_memory_cursor`; `WIDTHxHEIGHT@FPS` has it draw a moving test pattern FPS times a second.

The `pipewire` source opens `NODE[@FD][,linear|,y-tiled]`. NODE is the video node number and FD is the already open PipeWire remote descriptor from the desktop's ScreenCast portal, inherited by the process. Omit FD to use the session's PipeWire remote. Without a modifier suffix the source asks for mapped RGB; with one it also offers that DMA-BUF layout. It holds the producer's newest complete buffer and borrows DMA-BUF planes until the frame is released. DMA-BUF capture exports the producer's write fence when the buffer supports it, and otherwise uses implicit synchronization. The source compares mapped RGB against the previous picture, so omissions or errors in the producer's damage cannot leave stale pixels. It sends a DMA-BUF picture with full damage. Cursor metadata, when the producer offers it, travels separately. [PipeWire video stream](https://docs.pipewire.org/video-play_8c-example.html)

The `wayland` source uses the compositor's wlr-screencopy protocol and shared-memory buffers. It lends the order of colours the compositor writes: blue first from Pixman, and red or blue first from GLES, as the driver reads its buffers back. Its argument is `default` for the first output, or a Wayland registry number. Add `+cursor` to have the compositor draw the cursor into the picture. A request waits for the compositor's completed buffer and, after the first copy, for its damage events. The source uses the coordinates of the damaged destination when an area moves. [wlr-screencopy protocol](https://github.com/swaywm/wlr-protocols/blob/master/unstable/wlr-screencopy-unstable-v1.xml)

`rdp-portal memory|linear|y-tiled TOOL [ARG ...]` uses the desktop's ScreenCast portal to authorize a monitor and runs TOOL with `pipewire NODE@FD` inserted ahead of its arguments. The portal session stays open until TOOL exits. The tool can be `rdp-capdump` for raw capture or `rdp-encodebench` for H.264.

`rdp-encodebench SOURCE ARG ENCODER 420|444|444v2 FPS FRAMES [OUT.h264]` writes one CSV row per desktop picture. Capture, conversion, encoding and the optional output sink are ages in microseconds from the producer's monotonic time stamp. Copy counts cover CPU download from a tiled surface and NV12 upload to VA. The summary gives process CPU time, output bytes, missed request slots and encoder fallbacks. `auto` tries the encoders in registry order and moves to the next one if coding fails. The resulting bitstreams are one Annex B sequence, with each AVC444 view that was coded, in decoding order. The benchmark measures its local sink.

[`session/proto.h`](session/proto.h) is the protocol between the three processes: one packet of a `SOCK_SEQPACKET` socket a message, with the descriptors it passes. A session's frames cross as descriptors of their memfds or GPU buffers, which the connection maps once and reuses; input, the cursor, the clipboard's text and pictures, sound and the microphone cross as messages. [`redirect/wire.h`](redirect/wire.h) is the protocol between the connection and `rdp-files`, over a socket pair that the connection makes and the session hands on.

The credentials file is `NAME:UID:HASH[:PERMS]` a line, as [rdp-cred(8)](../man/man8/rdp-cred.8) gives it.

## Sources and license

The XML files in `capture/` are the upstream wlroots and wlr-protocols descriptions, with their licenses in the files.

The protocol is FreeRDP's, 3.34.2, with OpenH264 2.7.0 for H.264 in software, built by [`vendor/freerdp/`](../vendor/freerdp/Readme.md) with five local patches, which its Readme describes. Both are pinned in `vendor/gnu/sources-extra.txt`. The memory desktop draws with GNU Unifont through [`term/unifont.c`](../term/unifont.c).

## Design

### Processes

`rdpd` accepts each client and starts `rdp-connection` for it, as the account `rdp` with no new privileges and its client on descriptor 3 and a control socket to `rdpd` on 4. `rdpd` sends it the certificate and key, and the connection speaks TLS, the protocol and the channels through FreeRDP, and is not dumpable. After the logon it asks `rdpd` for its user's session, and `rdpd` connects to the session's socket, `RUNDIR/sessions/UID`, in a directory only `rdpd` may enter, starting `rdp-session` as the user when nobody answers there, and hands the connection the connected socket. From then on the connection talks to the session alone; `rdpd`'s end of the control socket going away does not end it.

A session outlives its connections. When a connection ends, the session keeps the desktop and waits; the next connection of the user takes it, and one that comes while another is attached replaces it, which then tells its client that another connection took the session. Killing a connection's process ends only that client's connection: `rdpd` reaps it, and the session takes the next. A session ends when its user logs out, and its connection tells the client so.

With `-S`, `rdpd` starts `rdp-login` in place of `rdp-session`. [`multisession/login.c`](multisession/login.c) stays root and opens a PAM session, by which logind gives the desktop a session of its own with a scope for its processes, remote and without a seat, so that the machine's own screen and its user are left alone. It starts `rdp-session` as the user in `rdp-PID`, a directory it makes in the user's runtime directory, and waits. A stop of `rdpd`'s service then does not reach the desktops, which would be killed with it if they ran in its control group. At the session's end `rdp-login` undoes the mounts under that directory, ends the processes of the scope, first by asking, removes the directory as the user, and closes the PAM session; logind removes the user's runtime directory when that session was the last.

For Xfce the session starts a compositor, a session bus and an audio sink as the enrolled user. Its sockets are in the session's runtime directory, or in `RUNDIR/runtime-UID` without `-S`, separate from those of a local login. The compositor draws into memory. The session asks its capture source for the headless output and sends input to that compositor's virtual keyboard and pointer. It accumulates partial wheel turns separately for each axis, sends whole notches to Wayland, and clears both remainders when the client leaves. Xfce's logout ends the compositor, and the session closes its connection and audio processes.

The panel's recording indicator ignores the playback relay on the private sink's monitor. Other programs that record from the session's default source still show the indicator.

### Authentication

Only network-level authentication is offered, so that no desktop and no session exist for a client that has not proved the password. NTLMv2 proves a password with an HMAC keyed by the user's NT hash, which is MD4 of the password and cannot be had from the account's own password hash, so each user is enrolled with an RDP password whose NT hash `rdpd` keeps. The connection's FreeRDP gets the client's NTLMv2 response, and the local patch hands it, with the user's name and domain, the server's challenge and the client's blob, to a callback, which sends it to `rdpd`. `rdpd` computes the expected NTProofStr in [`auth/ntlm.c`](auth/ntlm.c), compares it in constant time and, when it matches, gives back the session base key alone, with which FreeRDP finishes CredSSP. A wrong answer is told a second later, and the third closes the connection. The connection then requires the delegated credentials to name the same user, and wipes the password they carry.

`rdpd` refuses a user without a credential, a locked or expired account, one whose login shell is `nologin` or `false`, and one made again under another user ID since its enrolment. It reads the credentials again when the file changes and on SIGHUP, ends the connections of revoked users, and refuses a file that other users may open. The permissions `microphone`, `screen`, `files` and `drives` travel with the logon's answer to the connection. A connection whose user lost one that it was given is ended like one of a revoked user, so that nothing it opened stays.

### Graphics

The connection offers the graphics pipeline ([MS-RDPEGFX]) and picks from the client's capability sets: AVC444v2 from version 10.1 on unless the client is a thin client or has AVC off, AVC444 on 10.0, AVC420 on 8.1 when the client has it and on 10.x thin clients, Progressive where AVC is off, and Planar on 8.0. H.264 comes from the first encoder of `rdp_encoders` that takes the frame, and else from FreeRDP's software coder over OpenH264. A client without the pipeline gets 32-bit bitmaps, compressed as Planar, in tiles of 64 pixels. FreeRDP's AVC444 coder puts a chroma-only frame in the second stream, which the wire wants first; the connection swaps them, and `dev-log/upstream.md` indexes the fault.

The encoders take RGB and use limited-range BT.709, each chroma's coefficients rounded to sum to 0, so that grey has a chroma of 128 and grey text leaves AVC444's chroma view as it was. `vaapi-prime` imports a single linear or Intel Y-tiled XRGB8888 plane through legacy DRM PRIME and uses VA video processing for AVC420. `vaapi-egl` exports VA's NV12 surfaces through PRIME_2 and renders into their Y and UV planes. `vaapi-upload` converts on the CPU and uploads the NV12 surfaces. `software` converts on the CPU and codes with x264. At a bit rate x264 codes at a constant rate factor of 24, where text is sharp, within that rate and no finer than quantizer 24, and VA-API at a constant bit rate. Both CPU paths read linear DMA-BUFs under CPU-access synchronization and use EGL readback for tiled ones. `RDP_RENDER_NODE` selects the node for VA and EGL, by default `/dev/dri/renderD128`. [VA-API surface interfaces](https://intel.github.io/libva/group__api__core.html)

AVC420 sends one picture at the desktop size, which must be even. AVC444 sends a luma view and a packed chroma view through the same H.264 encoder, with zero B-frames. The CPU paths code only the views that changed since the last frame, or one when neither did, since views that alternate through one stream would each be predicted from the other's picture, which shares nothing with it; x264 keeps two reference pictures, so that each view's last one stays in reach. The two views repeat the edge pixels out to the next whole macroblock, and AVC444v2's out to a width that is a multiple of 32, since its chroma view's V samples start at half of that width. The RDP regions use the visible desktop dimensions. After an encoding error, or a change of rate on VA-API, encoding begins again with an IDR; x264 takes a new bit rate within its stream. [AVC444v2 stream combination](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/781406c3-5e24-4f2b-b6ff-42b76bf64f6d)

The client's acknowledgements govern the frames. At most `in_flight_max` frames, between one and four, are unacknowledged at once. The connection asks its session for a frame only when one may be sent, the client's socket is not blocked and has under 512 KiB unsent, and at most 30 times a second by default. `rdpd -F 60`, or `rach2.rdp.maxFrameRate = 60` on the installed system, raises that ceiling to 60. A capture that cannot be sent is given back unsent, its damage carried to the next, so that the picture sent is never an old one. A frame the encoder skips to keep its rate goes the same way, and is asked for again a frame's time later though nothing new changed, so that what it held is never lost; of an AVC444 frame's two views neither is ever skipped. Each acknowledgement times its frame. The smoothed round trip is compared with the link's best, the least round trip of a frame sent with no other in flight in the last ten seconds: when it exceeds twice the best by 80 ms, when the client reports more than two frames queued, or when TCP sent a segment again, the frames in flight and the H.264 rate drop by a step, at most every half second; while frames come back within 30 ms of the best, they rise slowly. The rate scales with the desktop's area, and carries over a resize in that proportion.

A picture that stands still is sharpened. At a poor line's rate H.264 codes a change at quantizers of 36 to 42, where text blurs, and no frame would follow once the damage stops. When an encoder of `rdp_encoders` coded the last change coarser than quantizer 24, `RDP_SHARP_QP`, or, if it does not say its quantizer, in more than a 64th of a frame's share of the rate, the connection waits until no change has come for 150 ms and the client has acknowledged the last one. It then asks the session for the whole picture again and codes it with `RDP_ENCODE_REFINE`. These passes go at the frame ceiling, with as many in flight as a round trip holds at that rate, from two to 32, and no more bytes in flight than the rate carries in a round trip. They end when the encoder calls the picture sharp, its last pass at quantizer 24 or finer and under a 64th of the share, or after 60 passes; a desktop at rest then sends nothing. A change goes at once, beside the passes in flight, and ends them. With AVC444 the luma view is refined first and then the chroma view, each in a run of its own. x264 keeps a refinement within a buffer of a frame's share, so that a change that follows waits behind little. With that buffer its rate control would code the top rows of every pass at the coarsest quantizer, since from the top the rest of the picture looks too costly, and they would never sharpen; so the cap on its rate factor comes down by 2 a pass from 51 to 30, and the later passes may take more than the share to finish those rows. Over `measure/line.sh -d 60 -r 5000 -l 1`, a page of text pasted on the 1280x720 memory desktop arrived at quantizer 39 and, 1.0 s after the paste and 20 passes later, had a structural similarity of 0.995 to the same page sent over a clean line, as much as the picture at rest has.

Keys, the pointer and the client's other input are read before frames on every turn of the loop. The pointer's shape goes as a cursor, up to 96 pixels as a colour pointer and larger as a large pointer.

### UDP

A client may carry its dynamic channels through a UDP tunnel beside the TCP connection ([MS-RDPEMT]), in which a lost packet holds back less than TCP's: RDP-UDP2, version 3 of the transport, with TLS inside and every lost datagram sent again. FreeRDP speaks all of it. Offered a tunnel, the client repeats a random cookie's hash in its first datagram and the cookie itself under TLS, so that no other client can take the tunnel. Once both sides have it, Soft-Sync moves all the open channels at once, the graphics pipeline and Core Input ([MS-RDPECI]) among them. The clipboard, the sound and the logon stay on TCP, and so does the input of a client without Core Input. The log names the transport that each kind came by as it came.

`rdp-udp` owns the UDP port, as the same unprivileged account as the connections. `rdpd` binds the port beside each TCP socket, starts `rdp-udp` with the first tunnel, and for each tunnel makes a socket pair, one end for the connection and one for `rdp-udp` with the cookie's hash and the client's address. [`udp/relay.c`](udp/relay.c) reads of a datagram only the hash in a first one, takes it only from the address of the TCP client, and then goes by its source; it answers from the address the client wrote to. A connection never holds the shared port, and the program that reads strangers' datagrams holds no key.

A datagram is at most 1,232 bytes, which is what IPv6 leaves of the 1,280 bytes that a tunnel such as Tailscale's carries; IPv4 would leave 1,252. The client and the server agree on the size in datagrams as long as that, so that a path which cannot carry them fails before anything uses it. Datagrams go with Don't Fragment set. A client that sends longer ones is read up to 2,304 bytes.

The channels cannot move back. A tunnel refused or lost before Soft-Sync leaves the connection on TCP as it was. One lost after it takes the pictures with it: the connection asks both paths a question every two seconds, gives up a tunnel that has been silent for four while TCP answers, and ends, and the client connects again to the same desktop. A change of the client's address or port counts as a loss, since RDP-UDP2 names no connection that could be found again. `rdpd` then keeps the path, a user at an address, on TCP: for a minute, and twice as long after each further failure, up to an hour.

With `-U auto`, [`udp/choice.c`](udp/choice.c) chooses. Each connection reports how long its frames took to be answered, how many came late and how much of the time the line was held back. The first connection on a path tries UDP, the second TCP, and then the one that measured better is taken, and left only for one that is better by a fifth. One frame in a thousand late, or a thousandth of the time held back, weighs as much as a millisecond on every frame. A measurement lasts a day.

### Channels

* Clipboard ([MS-RDPECLIP]): text as `CF_UNICODETEXT`, pictures as PNG or `CF_DIB`, and files as a `FileGroupDescriptorW` list whose contents are asked for piece by piece, in the directions that `-C` gives. Each side says what kinds it has and sends a kind when the other asks. The private Wayland desktop claims the selection when the client offers something and fetches a picture or a list of files only when a program pastes it. A text over 1 MiB, a picture over 32 MiB and a list over 10000 files are refused whole. A picture is read and written by libpng and checked before its pixels are.
* Drives ([MS-RDPEFS]): the disks the client announces, for a user with the `drives` permission. Printers, ports and smart cards are not taken.
* Sound ([MS-RDPEA]): PCM at 48 kHz, two channels, 16 bits, to a client that plays it, in blocks of 60 ms, each sent when it is full. The session sends its sound in pieces of 20 ms and leaves out the silent ones, but for the three after a sound, which fill the block that holds the sound's end; so the end is heard at once, and a desktop at rest sends nothing.
* Microphone ([MS-RDPEAI]): opened only for a user with the `microphone` permission, as PCM at 48 kHz, one channel, 16 bits.
* Display control ([MS-RDPEDISP]): the client's primary monitor's size becomes the desktop's, its width rounded down to even; a side outside 200 to 8192 pixels leaves the size as it was.
* Keyboard: the client's layout chooses the session's table, US English, Russian (0x0419) or Kyrgyz (0x0440), and characters an input method types arrive as Unicode.

### The client's files

A connection holds no right to the user's files and the user's programs none to the connection, so a third process stands between them: `rdp-files`, the user's own, which the session starts with one end of a socket pair whose other end the connection keeps. It mounts one FUSE file system at `client` in the session's runtime directory, with `drives/NAME` for each shared drive and `clipboard/N` for each list of files that the client copied, and turns each call into a question to the connection, which asks the client over RDPDR or the clipboard. In the other direction it reads the files that the desktop copied, with the user's rights, so that the client gets only what is in the list that the desktop offered and what the user may read.

The mount is without `allow_other`, so the kernel refuses everyone else, root too. `rdp-files` ends with its connection and takes the mount with it, and a call that waits then fails with an input/output error; so does one that the client leaves unanswered for a minute. The names that a client sends are checked: one that is empty or `.`, or has a slash or a control character in it, is left out, and a list with a `..` is refused whole. A copy of files stays readable through the next three copies, as long as the client locks its clipboard, so that a paste that has begun ends.

The client answers one directory entry a question, so [`redirect/cache.c`](redirect/cache.c) keeps a directory's list for two seconds, or for five times as long as it took to make, and lets every call that needs it wait for one making. Four pieces of 32 KiB are on their way at once when a file is read, and a read that fails before the file's end fails whole, since FUSE would take a short one for the end. A write sends a piece only once the one before it is written, so that a write that fails has changed nothing past the count it returns.

## Building

`make -C rdp` builds `capture`, `server` and `probe`. The server needs the host's OpenSSL for `rdpd` and `rdp-cred`, and the staged FreeRDP for `rdp-connection` and the tests' programs, which find its libraries through their run path, `$ORIGIN/../vendor/freerdp/lib`. `make -C rdp freerdp` builds FreeRDP alone. `make -C rdp clean` removes `build/rdp/`.

The PipeWire source needs pkg-config modules `libpipewire-0.3` and `libdrm`. The Wayland source needs `wayland-client` and `wayland-scanner`. Programs linking `librdpcapture.a` with the registry also link the libraries of the sources built into it.

Without `fuse3` there is no `rdp-files`, without `pam` no `rdp-login`, and without `libpng` no pictures on the clipboard.

The Xfce bridge also needs `xkbcommon`. The installed generation supplies the session launcher and `wlr-randr` for display changes.

The encoder and its measurement tool need pkg-config modules `libavcodec`, `libavutil`, `libva`, `libdrm`, `egl`, `glesv2` and `gbm`. FFmpeg must include `h264_vaapi` for hardware and `libx264` for software. The portal tool needs `gio-unix-2.0`.

## Limits

* The Xfce session has a private output and playback sink. Microphone input is available to the memory desktop. The machine's own screen is refused even with the `screen` permission.
* UDP is off unless it is asked for. It has been tried with FreeRDP's client alone, which has no Core Input; the tests' client adds it. Only the reliable tunnel is offered, and only to a client that has Soft-Sync.
* One session a user, and a user's connections take turns at it. Each user has their own, at the same time as the others.
* The memory desktop's clipboard is text alone.
* A shared drive has no owners, modes or links: `chmod` does nothing, `chown` to another account fails, and a symbolic or a hard link cannot be made. A change that the client makes itself shows when the list of its directory is made again. A large directory on a slow line takes a round trip an entry to open.
* A file copied on the client has no time limit but the clipboard's: after the fourth copy since, or when the client has no locks at the next one, it can no longer be read.
* A client must take 32-bit colour or the graphics pipeline.
* The microphone is taken only as 48 kHz mono PCM, and sound is sent only as 48 kHz stereo PCM; a client with neither gets none.
* Only the encoders of `rdp_encoders` sharpen a still picture; FreeRDP's coder over OpenH264 leaves it as it coded it.
* VA-API's encoders say no quantizer, so a pass ends the sharpening when it is small, and they keep the constant bit rate they opened with. `vaapi-egl`, whose pictures do not pass through the CPU, codes both AVC444 views of every frame. Their sharpening is untried on a GPU; an encoder that padded every picture to its share would run each sharpening to its 60 passes.
* The rate control reads the round trips of acknowledged frames, the client's queue and TCP's retransmissions. On a link that is slow but not filling, it keeps its rate, and the acknowledgements alone bound the delay to the frames in flight.
* Revoking a credential ends the user's connections but not the session, which a new enrolment finds again.

## Tests

`tests/run rdp` runs the server's cases on the loopback, the assertions of [`host.rdp.json`](../tests/cases/host.rdp.json), each with an `rdpd` of its own, a test certificate and a credential made for the run. `rdp-probe`, a FreeRDP client with a screen, sound card and microphone in memory, logs in with FreeRDP's own command line and runs a script of actions and checks; `rdp-relay` makes a slow link, and loses, cuts and counts what TCP and UDP carry over it. The cases:

* Logon and refusals: a logon reaches the desktop; a wrong password, a user without a credential, a revoked credential (which also ends the live connection), an account made again, a credentials file others can read, an untrusted or wrongly pinned certificate (before any password is sent), and the machine's screen with and without the permission are each refused with no desktop.
* Input: keys, Shift, Backspace and the wheel, the three buttons' marks, Unicode typing in Russian and Kyrgyz, and the Russian and Kyrgyz layouts by scan code.
* Channels: the clipboard both ways, one way and off, sound, the microphone refused and then allowed, and a resize.
* Graphics: each codec, AVC444v2, AVC444, AVC420 by a thin client and by version 8.1, Progressive, Planar and bitmaps, draws the desktop; AVC444v2 keeps the colours at widths of 1366 and 1360 pixels, which are no multiples of 32; a burst of 200 clicks with the client not reading leaves the picture caught up; over a link of 120 ms and 200 kbit/s the picture follows the input and the server measures the delay; and at the lowest rate, where OpenH264 skips pictures, every mark clicked reaches the client, whose screen is then what a new connection shows.
* Sessions: automatic reconnection after the connection's process is killed, an ordinary second logon, a connection that replaces another, a logout that ends the session and gives the next logon a fresh desktop, and a killed connection that leaves `rdpd` and the session alive with the work in it.
* UDP: the pictures, their answers, the keyboard and the pointer each go through the tunnel, by the server's account and by the relay's count; a client that declines UDP or cannot move is served over TCP; datagrams refused, cut off before and after the channels moved, or sent from another port leave the client with its work, over TCP; one datagram in twenty lost leaves the picture whole; a still desktop keeps its tunnel past the time that ends a silent one; a client without AVC; and the choice after a connection by each transport.

The cases are `tests/system/rdp/tcp/cases.sh [CASE...]`, which also runs by hand after `make -C rdp`. Unprivileged, as in the suite, they log in as the account that runs them. As root they make two test accounts and add the cases of a locked, an expired and a `nologin` account, and of a link of 1,280 bytes between two network namespaces, over IPv4 and IPv6, on which no datagram is too long and none is sent in fragments. The accounts' three passed in the NixOS reference guest at `8cccc5f376`. A run takes about a minute.

`tests/run installed-rdp` serves the desktops of the installed system in QEMU, as [`clients/`](../tests/system/rdp/clients/Readme.md) describes: one user's with the server's own picture and with Xfce, and two users' at once, looking at what one desktop can see of the other and at what a session leaves behind. The pictures, files and drives need a compositor and FUSE, so they are checked there. Its case `graphics` runs the checks of the capture's damage and of the encoders, from [`graphics/`](../tests/system/rdp/graphics/Readme.md).
