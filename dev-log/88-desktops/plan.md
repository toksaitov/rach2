# 88 desktops, 89 camera, 90 Zoom, 91 OBS: the plan

Drafted 2026-12-08 20:03 UTC+6 against master 54e8a97acd (worktree `build/worktrees/plan-88`), and revised at 20:20, 20:40, 21:10 and 21:40 after Codex's four reviews. The research the owner approved is [`research.md`](research.md), corrected against the tree; what the plan relies on was measured first, in a Debian 13 guest and in Rach2 in QEMU, and is recorded in [`measurements.md`](measurements.md).

The three milestones form one stack on the branch `milestone/88-desktops`, released together at its end: 89's camera needs nothing of 88's code, but 90's Zoom needs both, and one branch lets a fix to a shared file land once. Each milestone's checkpoint is recorded in its own `plan.md`: this file's Checkpoint section for 88, and `dev-log/89-camera/plan.md` and `dev-log/90-zoom/plan.md`, which point here for the rest. A fourth milestone, 91 OBS, joined the stack on 2026-12-08 by the owner's order: OBS Studio recording the screen, with H.264 encoded on the Lenovo's GPU. Its plan, measurements and checkpoint are in [`../91-obs/plan.md`](../91-obs/plan.md); it changes none of 88's, 89's or 90's tasks, and adds its own after them on the board.

## Goal

A person who boots Rach2's GNU root on x86-64 gets a graphical desktop, Xfce 4.20 on the labwc compositor, with a panel and a menu that starts the programs the root has: the browsers, the terminal, the file manager, the native games and Crysis. A command lists the desktops, chooses one, switches to it at once and keeps the choice across a boot. Debian's Zoom, unchanged, runs in that desktop: its window opens, it hears the internal microphone through PulseAudio, it sees the camera through V4L2, and it can share the screen through the desktop portal and PipeWire.

### Done, in figures

Every row below is a case of a suite or of the Lenovo's native collection, so the release runs it; none is judged from a worker's transcript.

* `desktops`, in QEMU on WSL, on the `desktop` case's machine (`virtio-vga` with Mesa's llvmpipe, on which QMP's screen dump reads the screen), one case per desktop directory, each named `machine.desktops.NAME` in `tests/cases/machine.desktops.json`, which a new desktop gains one line in; a case of its own, `machine.desktops.inventory`, fails when the directories under `vendor/gnu/desktops/`, the installed `/usr/share/rach2/desktops/` and `desktopctl list` do not name the same desktops, or one of them has no case; today `xfce`, `sway` and `kiosk`, each selectable with `RACH2_CASES` (`machine.desktops.xfce`, `machine.desktops.sway`, `machine.desktops.kiosk`):
  * the session starts as uid 1001 from the supervisor;
  * a test client draws a known colour that QMP's screen dump shows at its window's place;
  * the session's own menu starts foot by its display name, `Foot`, from its desktop entry, so a missing entry fails the case, and foot's toplevel appears: in Xfce the Whisker menu opened by its key and the name typed, in Sway the desktop-entry launcher the Sway directory binds to the menu key; the kiosk offers no menu, and its case asserts that it has none;
  * in Xfce and Sway, which must offer ScreenCast, a portal ScreenCast session gives 60 frames to 88-6's consumer at the output's size, each frame's pattern step, drawn by the test client, later than the last, and each buffer's PipeWire data type recorded; the kiosk asserts that the portal offers no ScreenCast;
  * every process of the session shares one session bus: the bus id that `org.freedesktop.DBus.GetId` returns to a probe started from the menu (in the kiosk, started directly) equals the one PipeWire, WirePlumber and the portal hold;
  * SIGUSR2 ends the session, no process of uid 1001 remains, and the console's frame and keyboard come back; a second start ended from inside, by the desktop's own logout, leaves no process of uid 1001 either.
* `desktops`, the switch case (`machine.desktops.switch`): as uid 1001, from a terminal of the running Xfce session, `desktopctl switch sway` prints `accepted` with a new session generation before Xfce ends, and from outside the session `desktopctl wait GENERATION` returns once Sway's compositor accepts a Wayland connection; two requests in quick succession are each answered, and acknowledged in the reverse order, and the later generation wins; a client stopped with SIGSTOP before its `ack` changes nothing and its generation reads `superseded` after 30 s; `wait` for a superseded generation fails; `desktopctl enable` and a reboot start Sway with no signal; `desktopctl switch xfce` and `desktopctl disable` return the default.
* `camera`, in QEMU on WSL, with the emulated camera of 89-5 behind `qemu-xhci` and the kernel's test device, in the cases `machine.camera.usb`, `machine.camera.vtest` and `machine.camera.unplug`:
  * each device found by its `QUERYCAP` driver and card names and its sysfs parent, never by its minor; the USB one has udev's `ID_V4L_CAPABILITIES=:capture:` and a `/dev/v4l/by-id/` link that resolves to it;
  * the emulated camera first sends one frame marked bad: the stream shows one gap in `sequence` and the driver's discard count is 1; then, as uid 1001, `v4l2-ctl --stream-mmap --stream-count=120` takes from the USB camera 120 frames of YUYV 640x480 and 120 of MJPEG 1280x720, and from the test device 120 of YUYV 640x480, each frame's embedded counter decoded (after JPEG decoding for MJPEG), the counters and `sequence` without a gap, and the discard count unchanged; a stream off and on again at the same endpoint address, which changes the alternate setting twice, streams again;
  * WirePlumber lists the USB camera as a PipeWire video source;
  * unplugging the emulated camera while one buffer is mapped, another exported as a DMA-BUF and a control ioctl is waiting for its transfer ends the stream and the ioctl with `ENODEV`, the mapping and the DMA-BUF stay valid until closed, and the kernel logs no fault;
* On the Lenovo, cases of the native collection run on the release's trial boot, input given by writing key events to the keyboard's evdev node, which the kernel injects as Linux's `input_inject_event` does:
  * the internal camera, the Lenovo EasyCamera `0bda:579a`, at the mode 88-8 measures as Linux's default: 300 frames, `sequence` without a gap and the driver's discard count unchanged across them; the rate within 5% of Linux's at that mode;
  * the microphone: the kernel's playback-to-capture loopback off, PulseAudio's default source `oss_input`, the internal microphone's ADC pin read from the HDA driver, 10 s muted and 10 s unmuted in the same boot, the capture stream's `lost` count 0 and its position advancing by the frames recorded; the RMS of each in dBFS with a floor of one least significant bit, so a digitally silent muted sample reads -90.3 dBFS for 16 bits; the unmuted at least 6 dB above the muted;
  * Xfce on i915, the same session rows as in QEMU, the menu driven by injected keys;
  * ScreenCast at the panel's native mode, the same on both systems, of the test client's full-screen moving pattern, to the consumer offering DMA-BUF with the modifiers the GPU reports as well as memory: the frame rate at least 80% of Linux's under the same load, and DMA-BUF buffers wherever Linux's run had them; a fallback to memory buffers where Linux had DMA-BUFs fails the case. The case writes portal-wlr's chooser setting for its run and puts back the file it found on every exit, from a trap installed first.
* `zoom`, in QEMU and as a Lenovo native case: Zoom 7.2.5 started from its desktop entry in the Xfce session maps its toplevel `Zoom Workplace`; PulseAudio lists a client whose `application.process.binary` is `zoom`; the session bus and the system bus each name a connection whose process is Zoom's (88-5 makes that readable); after 5 minutes a click on its Settings button, which the sign-in window offers, opens Zoom's settings, which the capture shows; uid 1001 can write `~/.config/zoomus.conf`, and a setting changed there survives a second session; the kernel logs no fault of Zoom's processes. If 90-2d finds the test meeting joinable without an account, the `zoom` suite's meeting case (`machine.zoom.meeting`) joins it in QEMU and passes the Zoom section's four checks: the self-view showing `vtest`'s frames, changing; the input level moving with the loopback's tone; the whole screen shared with Zoom's figures for its frame rate and resolution recorded; and the buffer type Zoom takes, equal to the Debian guest's in the same QEMU setup. If 90-2 finds that Zoom on Debian shows a camera preview in its settings before sign-in, Zoom on Rach2 in QEMU must show `vtest`'s frames there, changing, read from the capture; on the Lenovo, 90-4's case checks the EasyCamera's preview the same way.

## The owner's decisions

* 2026-12-08, the owner's order, verbatim: "I am planning the next milestone. I need Zoom from Linux ported without modifications (only os can be adjusted to make it work). I especially need accelerated screen sharing to work, the camera, and the microphone. Next, we have Crysis, some other games, Firefox, Chromium, probably some other ported desktop apps. Starting them currently is a pain in the pooper as we only have the terminal interface. It is time to port some lightweight desktop environments with a Window Manager."
* 2026-12-08, after the research, verbatim: "Ok, I like it, now devise a plan for all that, but in such a way that later we may port, integrate, and switch between multiple DEs. Review with Astra xhigh, resolve all the found issues, when all is good, without my approval, kick off the factory as per the documented pipeline. As usual, optimize for velocity, specifically ensure that work is highly parallelized, and minimum roadblocks are there in the process. The notebook is currently off, I will turn it on in 2-3 hours. Do your best! Make no mistakes!"
* 2026-12-08 about 21:20, four answers through the chat:
  * The boot, verbatim: "Boot into Desktop, but through grub, we should be able to boot into just console". The installed system boots into the chosen desktop; GRUB's menu has an entry that boots to the console alone, by the word `rach2.desktop=console` on the kernel's command line, which the supervisor reads.
  * Zoom's public test meeting, asked whether the agents may join `https://zoom.us/test` without an account, which agrees to Zoom's terms on the owner's behalf, verbatim: "QEMU and the Lenovo". An agent may join that test meeting and accept the terms joining it shows, in QEMU and on the Lenovo, and nothing more: no sign-in, no account made, no credential entered, no other meeting.
  * The share's scope, asked whether sharing the whole screen is enough, verbatim: "more than, hate app sharing, always share whole desktop even on other oses". The share is the whole screen; no window sharing and no X11 session are wanted.
  * The menu, at 21:23, verbatim: "I mean, make, menu entries, so default is Desktop, but there are options of no desktop in addition, to the old recovery option or options". The default entry starts the desktop; a new entry starts the same system on the console alone; every present entry stays and works as before.
  * Messages between the sessions: the owner will allow them; until then the manager and the chat keep to files.
* So labwc with Xfce 4.20 from Debian 13 is the owner's choice of desktop, and this plan is approved once Codex's review has answered and its findings are fixed.

The owner's requests the plan leaves out: none. KDE Plasma and GNOME are not ported; their needs go to the list for later below, and the desktop contract leaves room for them.

The boot starts the chosen desktop, as the owner decided. Whether it does is one setting of the image, `GNU_DESKTOP_AUTOSTART`, 1 by default, written to `/usr/share/rach2/desktop-autostart`; `desktopctl enable` and `disable` override it on one machine. The word `rach2.desktop=console` on the kernel's command line makes that boot leave the console with the screen whatever the settings say, and a session still starts on request. GRUB's menu on an installed disk gains, after its present entries so that their numbers stay, "Start Rach2 with no desktop", the candidate's line with that word. The QEMU scenarios that boot a GNU root and need the console, and the release's trial boot on the Lenovo, whose acceptance and native cases expect the console, put the word on their command lines.

## What the measurements settle

* labwc 0.8.3 starts on Rach2 at master with no kernel change: seatd, virtio-gpu, GLES2 on virgl, GBM, a 1280x800 mode, a foot window, grim's capture.
* The Xfce session on labwc, PipeWire, WirePlumber and the portal start on Rach2. One kernel gap shows: a pidfd's fdinfo lacks `Pid:` and `NSpid:`, so dbus-daemon 1.16 records every peer's process as -1, and nothing can learn which process holds a bus connection. dbus-daemon tries `SO_PEERPIDFD` first and, on `ENOPROTOOPT`, opens a pidfd and reads its fdinfo, so the fdinfo is the fix. The other differences (missing `/proc/sys/kernel/ngroups_max`, `/proc/tty/drivers`, `/sys/kernel/cpu_byteorder` and `/dev/fuse`, `SO_PEERPIDFD`, an errno of `SIOCGIWMODE`) changed nothing that was measured, and go to the list for later.
* Init already starts and supervises the system bus (`utils/init.c`, `spawn_bus`), which Zoom connects to; the desktop uses it as it is.
* Debian's `startxfce4 --wayland` always wraps labwc in a `dbus-run-session` of its own (its lines 160-164), so a session bus started before it would be a second one. Rach2's Xfce desktop therefore has its own session file and launcher, which do what `startxfce4 --wayland` does on the bus the session already has.
* Debian's `xfce-portals.conf` gives no ScreenCast backend; Rach2's Xfce desktop ships its own, choosing `wlr`, which the Debian guest showed working.
* Zoom 7.2.5, unmodified, already starts on Rach2 at master in the Xfce session on labwc with QEMU's HD Audio, draws its sign-in window, with its Settings button, and runs until stopped. With no sound device it exited on a NULL read in its PulseAudio thread 3 s after its start; 90-2 settles whether Linux does the same. The suites always give Zoom a sound device.
* The portal's ScreenCast on Rach2 gives a 1280 by 800 stream as on Debian, and on both GStreamer's `pipewiresrc`, given only a serial, refused the format, so the consumer is 88-6's work, not the kernel's. Portal version 5 gives the PipeWire node id in `Start`'s answer and the authorized connection through `OpenPipeWireRemote`. xdg-desktop-portal-wlr's debug log names the buffer type it negotiated (`buffer_type`) and, when it allocates them, each buffer's type, which shows from the producer's side what a consumer took without changing the consumer.
* The testing host's QEMU 10.2.1 has no emulated camera (`usb-video` is not upstream). It has `qemu-xhci` and `usb-redir`, so the camera suite's device is a usbredir server of the plan's own, proven first under Linux's `uvcvideo`, and the V4L2 core is also proven by an in-kernel test device that needs no USB.
* The Lenovo's camera is the Lenovo EasyCamera, Realtek `0bda:579a`, UVC 1.00, on a USB 2 port (`dev-log/70-wifi-chip/linux/dmesg.txt`); 88-8 reads its descriptors, modes and rates under Linux.

## Design

### Desktops

A desktop is a directory `vendor/gnu/desktops/NAME/`, and nothing else in Rach2 names it:

* `packages.list`, Debian packages in the format of `vendor/gnu/debian/*.list`, possibly empty;
* its session entry: either `session/SESSION.desktop`, its own, installed into `/usr/share/wayland-sessions/`, or, when Debian's entry serves as it is, a one-line file `session` naming Debian's;
* `root/`, files copied verbatim into the root: its launcher, its portal choice, its portal backend's settings, its compositor's and panel's defaults.

The offered sessions are the desktop directories, each offered under its directory's name: `xfce` (its own `rach2-xfce`, the default), `sway` (Debian's `sway`) and `kiosk` (its own `rach2-weston-kiosk`). The build writes `/usr/share/rach2/desktops/NAME`, one line naming the session entry, for each. Debian's other session files (`xfce-wayland`, `labwc`, `weston`) stay installed as Debian ships them, but are not offered: `desktopctl` lists and switches to offered sessions only, so every session a person can choose is one the suite tests. The image's default is image policy, `GNU_DESKTOP_DEFAULT` (`xfce`), written by the build to `/usr/share/rach2/desktop-default`, and so is whether a boot starts it, `GNU_DESKTOP_AUTOSTART` (0 or 1), written to `/usr/share/rach2/desktop-autostart` and read when `/var/lib/rach2-desktop/autostart` does not exist; the scripts name no desktop.

Three layers, each with one owner:

* Device services, shared by every desktop, started at boot as root: init's system bus, as today, and `rach2-desktop`'s udevd and seatd (`SEATD_VTBOUND=0`).
* Session services, shared by every desktop, started by `rach2-session` as the desktop user before the desktop, all on one session bus that `rach2-session` starts: `dbus-run-session` runs a session parent that sources the fragments `/usr/lib/rach2/session.d/NN-name` in order, starts the session's `Exec` as its child, waits for it, and then stops and reaps the services, however the desktop ended: by its own logout, by the supervisor's SIGUSR2, or by its failure. The fragments are `05-skel`, which copies into the home what `/etc/skel` has and the home lacks, as uid 1001, overwriting nothing; `10-pulseaudio`, PulseAudio as today; `20-pipewire`; and `30-wireplumber`, with WirePlumber's ALSA monitor off (Rach2 has OSS, not ALSA devices; PulseAudio keeps the sound) and its V4L2 monitor on. Each records the pids it starts in the session parent, which stops them when the desktop ends. A service is added by a file. xdg-desktop-portal is started on demand by the session bus from its service file, as on Debian.
* The desktop's own programs: compositor, shell, panel, portal backend and its configuration, from the desktop's directory alone. A compositor chooses its own Wayland socket (Sway 1.10 starts at `wayland-1`), so each desktop's startup pushes the socket it chose to the session bus before any portal starts, with `dbus-update-activation-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP`: from labwc's `autostart` in the Xfce directory, and from a file under `/etc/sway/config.d/` in Sway's. `rach2-session` no longer sets `WAYLAND_DISPLAY`.

The Xfce desktop's launcher, `/usr/libexec/rach2-xfce` in its `root/`, the `Exec` of its `rach2-xfce.desktop` (`DesktopNames=XFCE`), does what `startxfce4 --wayland` does except the second bus: the environment it sets, the private labwc directory `~/.config/xfce4/labwc` seeded from the Xfce directory's own `rc.xml`, `environment` and `autostart` under `/etc/xdg/rach2-xfce/labwc/` (the Whisker menu on the Super key, the socket pushed to the bus), then `labwc --config-dir ~/.config/xfce4/labwc --config ~/.config/xfce4/labwc/rc.xml --session xfce4-session`.

The session contract:

* `rach2-session [SESSION]` reads the session file's `Exec`, `TryExec` and `DesktopNames`; with no argument, the one the supervisor chose. `XDG_CURRENT_DESKTOP` is `DesktopNames` with `;` turned to `:`; `XDG_SESSION_DESKTOP` is the first entry of `DesktopNames`, as LightDM sets it; with no `DesktopNames`, both are the session name. `XDG_SESSION_TYPE=wayland`. `Exec` is split into arguments by the desktop entry specification's quoting rules and its field codes expanded as the specification says: `%%` to `%`; `%f`, `%F`, `%u`, `%U` to nothing, since a session is given no files; `%i` to `--icon` and the `Icon` value when there is one; `%c` to the `Name`; `%k` to the file's path; the deprecated `%d`, `%D`, `%n`, `%N`, `%v` and `%m` to nothing; any other code makes the entry invalid, and the supervisor refuses it. No shell parses `Exec`.
* The display choice the supervisor makes today for Weston (`BACKEND CARD RENDERER`, the card as `cardN`) is exported for every session as `RACH2_DISPLAY_BACKEND` (`drm` or `headless`), `RACH2_DISPLAY_CARD` (`/dev/dri/cardN`) and `RACH2_DISPLAY_RENDERER` (`gl` or `pixman`), and from them the wlroots variables: `WLR_DRM_DEVICES=/dev/dri/cardN` and, for `pixman`, `WLR_RENDERER=pixman`; `WLR_BACKENDS` unset on DRM, so wlroots chooses DRM with libinput under the seat, and `WLR_BACKENDS=headless` with `WLR_LIBINPUT_NO_DEVICES=1` for a headless session. The kiosk's launcher, `rach2-weston`, turns the same three into Weston's options.
* The supervisor owns the choice and the sessions. It listens on a Unix stream socket `/run/rach2-desktop/control`, in a directory of root and group `desktop`, mode 0750, the socket mode 0660, group `desktop`, and reads each connecting client's uid with `SO_PEERCRED`. A request is one line: `switch NAME`, `choose NAME` (for the next start only), `start`, `stop`, `enable`, `disable`, or, from uid 0 only, `weston-args ARGS`, kept until the next `stop`, for tests. The supervisor checks NAME against the offered sessions, writes `/var/lib/rach2-desktop/session` and `autostart` as root by a write to a temporary file and a rename, and answers on the connection with `accepted GENERATION` or `refused REASON`. An accepted request reserves its generation before the answer is sent; the client prints the answer and only then writes `ack` on the connection, and the supervisor acts on the request only on that `ack`. A request whose client closes or stays silent for 30 s without `ack` is cancelled and its generation marked `superseded`, so that `desktopctl switch` run from the outgoing session's own terminal has printed its answer before that session ends, and a suspended client ends nothing. Each session it starts has the next generation number; `/run/rach2-desktop/generations/N` holds generation N's state (`starting`, `serving`, `ended` or `superseded`) and its compositor's pid, kept for the last 16 generations; `serving` means the session's Wayland socket accepts a connection. Root's SIGHUP and SIGUSR2 keep their meanings. The restart on DRM card loss restarts the chosen session. A missing or unknown choice falls back to `/usr/share/rach2/desktop-default`, and to the first offered session in sorted order when that is missing too.
* `desktopctl list` prints each offered session's name, session entry and `Name=`; `current` the chosen one and the running generation and state; `switch`, `choose`, `start`, `stop`, `enable` and `disable` send the request, print the supervisor's reply, write `ack` and close; `wait GENERATION` returns once that generation is `serving`, and fails when it has `ended` or been `superseded`. Any member of group `desktop`, uid 1001 among them, may use it.
* A graphical chooser is left room: greetd can later run `rach2-session SESSION` as its session command. Nothing in this stack starts greetd.

The second desktop is Sway, Debian's `sway.desktop`, whose directory is a package list, a `session` file naming `sway`, and under `root/etc/sway/config.d/` the socket push and the menu key bound to a desktop-entry launcher from Debian (`fuzzel`, which lists `.desktop` entries by their names) in place of Debian's `wmenu-run`, which lists the path. It proves that a desktop is added by its directory alone, and it uses the same portal backend as Xfce, so ScreenCast is checked on both.

The kiosk lives wholly in `vendor/gnu/desktops/kiosk/`: its session file, its launcher `/usr/libexec/rach2-weston`, and its configuration, moved from Weston's default `/etc/xdg/weston/weston.ini` to `/etc/rach2/weston-kiosk.ini`, which the launcher passes with `--config`, so Debian's plain `weston` session no longer loads the kiosk shell. The launcher appends the arguments root gave with `weston-args`. The callers that start Weston today, or count it as the only desktop (the `desktop` and `desktop_display` runners, `games-wm`, the browser and browser sound runners, the bed's KVM case, the Lenovo's `display.sh`, `bed.sh`, `crysis.sh`, `crysis-shm.sh`, the games and graphics `lenovo.sh` runners, and `bootscreen.sh -l`, which the release's acceptance runs), choose the kiosk or, for those that need the console, check that no session holds the card by the supervisor's state and the DRM master, pass Weston options with `weston-args`, read the kiosk's configuration at its new path, and restore the supervisor's choice and running state they found. The native collection's console fixture (`tools/etude/guest/fixture.c`) stops whatever session runs, by the supervisor's state, and restores it afterwards, naming no compositor.

The portal backend's chooser: on an installed desktop portal-wlr keeps Debian's chooser (`chooser_type=simple` with slurp), so that no program captures the screen without the person's choice; the suites' sessions set `chooser_type=none` in the test user's own `~/.config/xdg-desktop-portal-wlr/config`.

The games also start from the Xfce menu: SuperTuxKart and 0 A.D. ship desktop entries; Crysis gets one that runs `crysis.sh run`, which sets its directory, prefix and save path.

### The build

A desktop's directory reaches the image with no other change:

* `install_root.sh` installs every `vendor/gnu/desktops/*/session/*` and `root/`, writes `/usr/share/rach2/desktops/NAME` for each directory, the tree `vendor/gnu/desktop/root/` where the session services' new files live, the selected apps' `root/`, and `vendor/gnu/games/applications/`, beside its explicit lines for the four files it installs today besides `weston.ini`, which moves into the kiosk's directory.
* The Debian layer `desktops` is one closure from the desktop closure's snapshot, installed after it as the `va` and games layers are, of `vendor/gnu/desktops/common.list`, every `vendor/gnu/desktops/*/packages.list` in sorted order, and the Debian list of each app `GNU_APPS` selects. Its inputs are those lists and the set of their names, so adding, changing or removing a desktop runs the fetch and the image again, and no port. A list names concrete trixie packages, as the fetcher's grammar requires.
* The image tracks the desktop trees, the apps' `root/` trees and `vendor/gnu/games/applications/` recursively, the set of desktop directories, and `GNU_DESKTOP_DEFAULT`, `GNU_DESKTOP_AUTOSTART` and `GNU_APPS` as option files, as `GNU_I386` is tracked today.
* The tooling guest receives `GNU_APPS`, `GNU_DESKTOP_DEFAULT` and `GNU_DESKTOP_AUTOSTART` through `tooling_image.sh`'s job file and builds `gnu-desktops` and `gnu-apps` among its targets. The release's root (`tools/flow/release.sh`'s `make machine`) and the `zoom` suite's root build with `GNU_APPS=all`.

### Zoom

Zoom's own `zoom_amd64.deb` 7.2.5.6661, 304,618,854 bytes, SHA-256 `5cd7b9f1e6dc7226a44193df23d0664790496e8267f26152b0cbbd5888025444`, from `https://cdn.zoom.us/prod/7.2.5.6661/zoom_amd64.deb`, is a package of a new layer, `vendor/gnu/apps/`, built as the agents layer is: a recipe `packages/zoom.sh` that fetches the file, checks the digest, unpacks it unmodified with `dpkg-deb -x` into the stage and does in the stage what its postinst does. Its Depends, read from the deb's control file, are mapped to the concrete trixie amd64 packages that satisfy them (`libglib2.0-0` to `libglib2.0-0t64`, and so for each), each version constraint checked against the pinned index, in `vendor/gnu/apps/zoom.list`, resolved in the desktops closure only when Zoom is selected. `GNU_APPS` lists the layer's packages, empty by default, x86-64 only; `all` selects every one. The finished image's `/opt/zoom/version.txt` is checked against the pin.

What is configuration, not change: `zoomus.conf` with `enableWaylandShare=true` and `xwayland=false` in `/etc/skel/.config/`, which the session's `05-skel` copies into the desktop user's home as uid 1001 on its first session, keeping any settings already there; and the launch environment Zoom's desktop entry already sets. No file of Zoom's is edited.

An agent may join Zoom's public test meeting, `https://zoom.us/test`, without an account, and accept the terms that joining shows, in QEMU and on the Lenovo, as the owner allowed; nothing else: no sign-in, no account made, no credential entered, no other meeting. 90-2d first measures in the Debian guest whether Zoom 7.2.5 joins that meeting without an account; if it does not, the report says so and the meeting's checks below go to the sitting. Otherwise they are automatic cases of the `zoom` suite in QEMU (90-3) and of the Lenovo's native cases (90-4), each on the Lenovo against Zoom under Linux on the Lenovo (88-9c):

* the camera's self-view shows the camera's frames, changing;
* the microphone: a known tone into the input moves Zoom's input level and its test playback;
* sharing the whole screen, with Zoom's own statistics for the share's frame rate and resolution;
* whether Zoom takes DMA-BUFs from PipeWire: the agent finds Zoom's PipeWire input node and its link with `pw-dump`; for a direct link to portal-wlr, the buffer type portal-wlr's debug log gives when it allocates that link's buffers (its add-buffer callback, not its format negotiation); for a link through a converter, the type on the converter's side that faces Zoom.

On the Lenovo the real camera and microphone are live beside the owner during such a case, so it is announced on its issue ten minutes before, as the `machine` skill says for a step that plays sound or takes the screen.

The sitting keeps what needs the owner's account, filed at kick-off as a task in milestone 86, the one that ends with the sitting: sign in with the owner's account and accept the terms; join the test meeting signed in; leave and quit Zoom.

88-9 shows beforehand, with 88-6's consumer, that this observation gives the type the consumer received, on Linux and on Rach2.

### Camera

The camera is V4L2's `/dev/video*`, char major 81, in the `video4linux` class of sysfs, from a USB Video Class driver over xHCI's isochronous transfers. The USB stack's live path calls `xhci_*` directly from the core; `struct usb_hcd` in `hcd.h` is not used and stays so. 89-1 commits the interfaces complete, the stack's new files as stubs, and in `xhci.c` and `core.c` a stub of each new function (`xhci_iso_submit`, `xhci_endpoints_reconfigure`, the core's waits and submits), each doing nothing more than its type allows (`-ENOSYS` from an operation that returns an error, `NULL` from `v4l2_buffer_next`, no match from a driver's `match`, nothing from a `void` callback), so that every head of the branch links, warnings as errors, whatever order 89-2, 89-3, 89-4 and 89-6 merge in. Its writes end with its merge, and every later writer of those files is blocked by it, so no file has two writers at a time.

* Isochronous transfers, in `hcd.h` and `xhci.h`:

        struct usb_iso_packet {
            uint32_t offset;  /* from the transfer's buffer */
            uint32_t length;  /* bytes asked for */
            uint32_t actual;  /* bytes moved, set at completion */
            int status;       /* one of the USB_XFER_ values */
        };
        struct usb_iso_transfer {
            uint8_t *buffer;
            uint32_t length;
            struct usb_iso_packet *packets; /* the caller's, valid until retired */
            int count;                      /* 1 to USB_ISO_MAX_PACKETS (32) */
            uint32_t generation;
            int asap;                       /* 1: the next free service interval */
            uint32_t frame;                 /* when asap is 0: the start frame */
        };
        int xhci_iso_submit(struct xhci_ctrl *hc, int device, int endpoint,
                            const struct usb_iso_transfer *t);

  `struct usb_endpoint` gains `mult`, `max_burst` and `max_esit_payload`, zero for an endpoint without them. An isochronous endpoint takes up to 8 transfers in flight; bulk and interrupt endpoints keep their two transfer records (`XHCI_TD_RECORDS`), so a bulk camera streams with two. `xhci_poll` reports an isochronous transfer once, when its last packet ends, in a `usb_completion` whose new member `iso` points at the caller's transfer, every packet's `actual` and `status` filled in, a short packet anywhere in the transfer with its own `actual`. Stopping an endpoint retires its transfers with `USB_XFER_FAILED`, each reported by `xhci_poll`; the buffer is the caller's until its transfer is reported.
* Class drivers, in `core.h`: `struct usb_class_driver { const char *name; int (*match)(const struct usb_function *); int (*attach)(struct usb_function *); void (*completion)(struct usb_function *, const struct usb_completion *); void (*gone)(struct usb_function *); void (*detach)(struct usb_function *); }`, a table the core walks after the hub, HID and storage drivers. `struct usb_function` names the controller, the device, its interfaces (one, or an interface association's range), their alternate settings with their endpoints, and the raw class-specific descriptors. The core routes every completion on an endpoint the function opened to its driver's `completion`.
  * Context: `attach`, `completion`, `gone` and `detach` run in the pump, with interrupts off, and must not sleep. From process context, which may sleep, a driver calls `usb_core_control_wait(function, setup, buffer, length)`, which has the pump queue a control transfer and sleeps on a wait queue until its completion, and `usb_core_set_interface_wait(function, interface, alternate, handles)`, which, in Linux's order (`usb_set_interface`), first refuses new submissions on the interface and cancels or drains the old setting's transfers, as Linux's `usb_set_interface` requires, then has the controller reserve the new alternate setting's endpoints and bandwidth, by one Configure Endpoint command that drops the old contexts and adds the new (`xhci_endpoints_reconfigure`, 89-2's); sends SET_INTERFACE only once that succeeded; and on the controller's refusal, or SET_INTERFACE's failure, restores the old contexts and returns the error with the device unchanged and the old setting able to stream again; it returns the new endpoint handles; and `usb_core_submit(function, endpoint, transfer)` and `usb_core_iso_submit(...)`, which queue a transfer from either context.
  * A control request is an object of its own, holding its buffer and a reference to the function, which the pump holds while the controller has it and the calling process holds while it waits; it is freed when both have let it go, so a request retired after its caller woke with `-ENODEV` still has its buffer.
  * Removal, in order, all in the pump: the core marks the function gone, so every later call returns `-ENODEV` and every sleeper in a `_wait` call wakes with it; calls the driver's `gone`, which stops submitting and wakes the driver's own sleepers; stops each endpoint the function opened and its requests on endpoint zero, whose transfers come back through `completion` with `USB_XFER_FAILED`; if a stop fails, disables the device's slot, which retires every transfer the controller holds; and after the last retirement calls `detach`, once. The function's record and the driver's transfer storage stay valid until `detach`; what may sleep in the driver's cleanup runs later, in process context, when the driver's last reference goes.
* The USB device and interface in sysfs, from the core for every device, in the existing `/sys/devices/usb` tree and its bus links: the device's `idVendor`, `idProduct`, `serial`, `manufacturer`, `product`, `busnum`, `devnum` and `speed`, and its interfaces' `bInterfaceClass`, `bInterfaceSubClass`, `bInterfaceProtocol` and `driver`, with their uevents, so that udev's `usb_id` gives a camera its `ID_SERIAL` from its USB ancestors. HID's interface entries and links stay as they are, with `driver` added.
* `rach2/sys/media/videodev2.h`: Linux 6.12's UAPI structures and ioctl numbers, as `linux/videodev2.h` lays them out on each architecture, for the ioctls the core serves.
* `rach2/sys/media/v4l2.h`:
  * `struct v4l2_dev_ops` with `querycap`, `enum_fmt`, `try_fmt`, `s_fmt`, `enum_framesizes`, `enum_frameintervals`, `g_parm`, `s_parm`, `queryctrl`, `g_ctrl`, `s_ctrl`, `stream_on` and `stream_off`, called in process context and never after `v4l2_disconnect`;
  * `v4l2_register(ops, priv, name, bus_info, parent)`, the parent a sysfs directory (the USB interface, or the platform for the test device), returning the device with one reference, the driver's;
  * the buffer handoff, callable from the pump with interrupts off: `v4l2_buffer_next(dev)` takes the oldest queued buffer and returns a `struct v4l2_kbuf` with its index, its kernel address and its capacity, or NULL when none is queued; `v4l2_buffer_done(dev, kbuf, bytesused, sequence, timestamp_ns, error)` hands it to the dequeue side; a driver with a frame and no buffer drops the frame and still advances `sequence`;
  * `v4l2_disconnect(dev)`, callable from the pump, which never sleeps: the device is marked gone, queued and filling buffers return with `V4L2_BUF_FLAG_ERROR`, sleepers in `DQBUF` and `poll` wake, and every later call on an open file fails with `ENODEV`; `v4l2_put(dev)` drops the driver's reference, and the device's memory goes with the last reference, the driver's or an open file's. A buffer's pages are an object of their own, counted by the queue, by each mapping and by each exported DMA-BUF, and freed at the last of them, so a mapping or a DMA-BUF outlives the stream and the device.

The core serves `VIDIOC_QUERYCAP`, `ENUM_FMT`, `G_FMT`, `S_FMT`, `TRY_FMT`, `ENUM_FRAMESIZES`, `ENUM_FRAMEINTERVALS`, `G_PARM`, `S_PARM`, `ENUMINPUT`, `G_INPUT`, `S_INPUT`, `QUERYCTRL`, `QUERY_EXT_CTRL`, `G_CTRL`, `S_CTRL`, `G_EXT_CTRLS`, `S_EXT_CTRLS`, `TRY_EXT_CTRLS`, `QUERYMENU`, `REQBUFS`, `CREATE_BUFS`, `QUERYBUF`, `QBUF`, `DQBUF`, `EXPBUF`, `STREAMON`, `STREAMOFF`, `G_PRIORITY` and `S_PRIORITY`, with `V4L2_MEMORY_MMAP`, `mmap`, `poll` and nonblocking `DQBUF`; `EXPBUF` exports through `rach2/sys/dmabuf/`. The video device's sysfs entry has `name`, `index`, `dev` and its class link, and add and remove uevents with `MAJOR`, `MINOR` and `DEVNAME`; udev's `v4l_id` sets the capabilities and Debian's `60-persistent-v4l.rules` the by-id link; the node is group `video`, mode 0660.

UVC: the driver matches class 14, subclass 1, with its interface association, parses the VideoControl and VideoStreaming class descriptors (UVC 1.0, 1.1 and 1.5), offers the uncompressed (YUYV, NV12) and MJPEG formats with their frame sizes and intervals, runs probe and commit, chooses the alternate setting with the least bandwidth that carries the committed payload, and assembles frames from the payload headers, isochronous or bulk. `sequence` advances at each frame boundary the camera sends, as Linux's `uvc_video.c` does; a frame with the error bit or an overflow is discarded, so it shows as a gap in `sequence`, and counted in the interface's sysfs attribute `uvc_discarded`. Its controls are brightness, contrast, saturation, gain, white balance and exposure where the camera has them. Its `gone` calls `v4l2_disconnect`, its `detach` frees the transfers and calls `v4l2_put`.

The kernel's test device, `vtest`, enabled by `rach2.vtest=1`, produces YUYV 640x480 at 30 fps from a timer, each frame carrying its sequence number in its first pixels.

The camera of the suites, `tests/fixtures/uvcredir/`, is a usbredir server that presents a UVC 1.1 camera with YUYV 640x480 and MJPEG 1280x720, 30 fps, over an isochronous endpoint. Each frame carries its counter as blocks of 16 by 16 pixels, black or white, which survive JPEG coding; on request it sends one frame with the error bit, and unplugs. QEMU connects it with `-chardev socket` and `-device usb-redir` on `qemu-xhci`, attached and detached through QMP.

### Screen sharing

ScreenCast goes through xdg-desktop-portal, xdg-desktop-portal-wlr and PipeWire, as on Debian. The consumer connects with the file descriptor `OpenPipeWireRemote` gives and the node id `Start` gives, and records each buffer's `spa_data.type` as PipeWire delivers it, before any conversion. On virgl, portal-wlr fell back from modifiers to the old allocation; on the Lenovo's i915 the case records which it uses, against Linux on the same machine. Accelerated sharing means the frames stay in GPU memory from the compositor to the consumer; Zoom's own buffer type and share rate need a meeting, so they are read at the sitting from the producer's log and Zoom's statistics.

## Tasks

Nine loops work at once: five team loops, the owner's Codex loop and the manager's three. A task that needs another's code to start is blocked by it on GitHub; the foundations others build on, 88-1 and 89-1, are small and first on the board. A task whose last proof needs a foundation's merge, but whose writing does not, starts at once, and says so: 88-1 merges in the first hours, long before such a proof. A task labelled `linux-host` builds the GNU root. During the milestone a task runs only the new tests it writes, each alone (one case by `RACH2_CASES`, one host row or probe row by its selector, added where the program has none), and the trial boots its work needs; full suite passes and the existing host tests run at the checkpoints and the end.

### 88 desktops

#### 88-1: The install trees, the image's inputs and the suites' wiring

Files: `vendor/gnu/install_root.sh`, `mk/gnu-image.mk`, `tools/image/mkdisk_grub.sh`, `utils/bootctl.c` and `rach2-install` where they touch the menu's entries, `tools/flow/bootwords.sh`, the QEMU scenarios' command lines that need the console, `Makefile` (the `-include mk/gnu-desktops.mk` line, and the three new scenarios in its list of machine scenarios), `tests/registry`, `tests/system/suites.mk`, `tests/system/suites.md`; the move of `vendor/gnu/desktop/weston.ini` into `vendor/gnu/desktops/kiosk/root/etc/xdg/weston/weston.ini`, its installed path unchanged until 88-3 moves it, and a one-line `vendor/gnu/desktops/kiosk/session` naming Debian's `weston` entry, which 88-3 replaces with the kiosk's own `session/rach2-weston-kiosk.desktop`; and the stubs, each exiting with "not yet", of `tests/cases/machine/desktops_scenario.c`, `camera_scenario.c` and `zoom_scenario.c` and of `tests/graphics/desktops.py`, `camera.py` and `zoom.py`, handed to 88-7, 89-7 and 90-3, which 88-1 blocks. Label `linux-host`.

Subtasks:

* 88-1a: `install_root.sh` as The build says, and `/usr/share/rach2/desktop-default` and `desktop-autostart`.
* 88-1e: `GNU_DESKTOP_AUTOSTART` defaults to 1, as the owner decided.
* 88-1f: the installed disk's GRUB menu, `tools/image/mkdisk_grub.sh`, gains "Start Rach2 with no desktop", the candidate's line plus `rach2.desktop=console`, after the text entry, so that the numbers its comment makes a contract (0 candidate, 1 fallback, 2 recovery, 3 text) stay, with `utils/bootctl.c` and `rach2-install` wherever they write or read those entries, and their pages; the word on the command lines of the QEMU scenarios that boot a GNU root and need the console, and on the release's trial line in `tools/flow/bootwords.sh`, which reaches master by itself once it works, as a change to `tools/flow` does. The ISO's and the flash drive's menus boot no root with the desktop and stay as they are; a menu found to boot one gets the same entry.
* 88-1b: `mk/gnu-image.mk` as The build says, with `GNU_DESKTOPS_STAMP` and `GNU_APPS_STAMP`, which 88-2 defines.
* 88-1c: the three suites, `machine.desktops.json` with a case for each of today's three desktops and the inventory case, `desktops`, `camera` and `zoom`: their lines in `tests/registry` with their architecture (x86-64), tools and memory; their stanzas in `suites.mk` with their roots, scenarios and runners; their paragraphs in `suites.md`; each case selectable with `RACH2_CASES`.
* 88-1d: a build of the x86-64 root on the testing host: its installed files are master's plus `/usr/share/rach2/desktop-default`, `desktop-autostart` and `/usr/share/rach2/desktops/kiosk`.

Done: 88-1d as written.

#### 88-2: The desktops closure, the apps layer, the tooling guest and the release's root

Files: new `mk/gnu-desktops.mk`, `vendor/gnu/desktops/Readme.md`, `vendor/gnu/desktops/common.list` (pipewire, wireplumber, xdg-desktop-portal, python3-gi, gir1.2-glib-2.0, gir1.2-gstreamer-1.0, gstreamer1.0-pipewire, v4l-utils, and what 88-6's consumer needs), `vendor/gnu/tooling_job.sh`, `vendor/gnu/tooling_image.sh`, the layer list of `vendor/gnu/Readme.md`, and `tools/flow/release.sh`'s `make machine` line (`GNU_APPS=all`), which goes to master by fast-forward as a change of `tools/flow`. Label `linux-host`.

Subtasks:

* 88-2a: the closure step `gnu-desktops`: `fetch_debs.sh desktops` over the sorted lists, paths relative to `vendor/gnu` as the fetcher takes them, the selected apps' lists included, cached in the host store as the other closures are.
* 88-2b: `GNU_APPS` and `gnu-apps`, modelled on `mk/gnu-agents.mk` and `fetch_agents.sh`'s recipe format, x86-64 only, reading recipes from `vendor/gnu/apps/packages/` when it exists.
* 88-2c: `tooling_image.sh`'s job file and `tooling_job.sh`'s targets; the release's `make machine` with `GNU_APPS=all`.
* 88-2d, after 88-1's merge: on a warm build, add a scratch desktop directory whose list names a package with an executable no other closure has, its own session file and a nested configuration file; then change the nested file; then remove the directory. The executable, the session entry, `/usr/share/rach2/desktops/NAME` and the configuration appear, change and disappear together, and `gnu-ports`' stamp does not change.

Done: 88-2d as written, with the transcripts on the task.

#### 88-3: The session contract, the supervisor, desktopctl, the session services and the kiosk

Files: `vendor/gnu/desktop/rach2-desktop`, `rach2-session`, `vendor/gnu/desktop/root/usr/bin/desktopctl`, `root/usr/lib/rach2/session.d/05-skel`, `10-pulseaudio`, `20-pipewire`, `30-wireplumber`, `root/usr/share/wireplumber/wireplumber.conf.d/` (ALSA monitor off, V4L2 on), the whole of `vendor/gnu/desktops/kiosk/` after 88-1's move (session file, `root/usr/libexec/rach2-weston`, `root/etc/rach2/weston-kiosk.ini`), `vendor/gnu/desktop/Readme.md`, `man/man7/desktop.7`, `man/man1/desktopctl.1`, and the callers that start Weston or look for it: `tests/graphics/desktop.py`, `tests/graphics/desktop_display.py`, `tests/system/games/wm.py`, `tests/system/games/lenovo.sh`, `tests/graphics/runners/lenovo.sh`, `tests/graphics/browser/run.py`, `tests/graphics/browser/sound.py`, `tests/kvm/bed-shm.sh`, `tests/native/display.sh`, `tests/native/bed.sh`, `tests/native/crysis.sh`, `tests/native/crysis-shm.sh`, `tests/graphics/bootscreen.sh` and `tools/etude/guest/fixture.c`. Label `linux-host`. It starts at once; 88-3h runs after 88-1's and 88-2's merges, since the session services' packages come with 88-2's closure.

Subtasks:

* 88-3a: `rach2-session SESSION`: the session file's parsing, `Exec` by the specification, the two variables from `DesktopNames`, one bus with the session parent, its fragments and the desktop under it; `WAYLAND_DISPLAY` no longer set.
* 88-3b: the fragments and WirePlumber's settings; the session parent's stop of the services however the desktop ends.
* 88-3c: the supervisor: the choice and its fallback, the boot's start from `autostart` or the image's `desktop-autostart`, the control socket with `SO_PEERCRED`, replies, generations, `autostart`, the display variables for every session, SIGHUP and SIGUSR2 as today, the restart on card loss.
* 88-3d: the kiosk: its launcher with `--config` and `weston-args`, its configuration at its new path.
* 88-3e: `desktopctl` and its page.
* 88-3f: the callers and the console fixture, as the Design says.
* 88-3i: the supervisor reads `rach2.desktop=console` from `/proc/cmdline` and starts no session at boot when it is there; a session still starts on request.
* 88-3j, with 88-3h after 88-1's merge: a boot in QEMU of the GNU disk image from each entry: "Start Rach2" starts Xfce; "Start Rach2 with no desktop" leaves the console with the card and `desktopctl current` reports no session; the previous kernel, recovery and text mode boot as before.
* 88-3g: `desktop(7)` and the Readme: the three layers, the contract, how to add a desktop.
* 88-3h: a boot in QEMU of a root with the change and a scratch second desktop directory, committed nowhere, whose `session` file names Debian's `weston`: as uid 1001, from a terminal of the kiosk, switch to it and back, with replies read before the session ends and generations; two requests in succession, acknowledged in reverse order, and one held back by SIGSTOP; `enable`, a reboot, the chosen session serving; `disable`, a reboot, the console holding the card and `current` reporting no session; then an image built with `GNU_DESKTOP_AUTOSTART=1` and no saved choice, the default serving after boot, and after `disable` and a reboot the console again; one bus id across the services and a program the session starts; the services gone after the desktop's own exit and after SIGUSR2.

Done: 88-3h as written, with the transcript on the task.

#### 88-4: The Xfce desktop and the Sway desktop

Files: `vendor/gnu/desktops/xfce/` (`packages.list`, `session/rach2-xfce.desktop`, `root/usr/libexec/rach2-xfce`, `root/etc/xdg/rach2-xfce/labwc/` with `rc.xml`, `environment` and `autostart`, `root/etc/xdg-desktop-portal/xfce-portals.conf` choosing `wlr` for ScreenCast and Screenshot and `gtk` for the rest, portal-wlr's settings with Debian's chooser, and Xfce's default panel with the Whisker menu), `vendor/gnu/desktops/sway/` (`packages.list`, `session`, `root/etc/sway/config.d/`), `vendor/gnu/games/applications/crysis.desktop` and its line in `vendor/gnu/games/install_games.sh`, `vendor/gnu/desktops/xfce/Readme.md`, and the desktop commands' entries in `vendor/gnu/debian/commands`' companion for the desktops layer, `vendor/gnu/desktops/commands`. Label `linux-host`. It starts at once; 88-4e runs after 88-2's and 88-3's merges.

Subtasks:

* 88-4a: Xfce's package list from the Debian guest's install (`measurements.md`): labwc, xfce4-session and its parts, Thunar, xfce4-terminal, mousepad, ristretto, the screenshooter, the PulseAudio plugin, the Whisker menu, xdg-desktop-portal-wlr, xdg-desktop-portal-gtk, slurp, Xwayland and foot.
* 88-4b: the launcher and its configuration, the socket pushed to the session bus from `autostart`.
* 88-4c: the menu shows the browsers, the terminal, the native games and Crysis, whose entry runs `crysis.sh run`.
* 88-4d: Sway's directory: sway, swaybg, xdg-desktop-portal-wlr, slurp, fuzzel; the socket push and the menu key on fuzzel.
* 88-4f: `vendor/gnu/desktops/commands`, name, package and path of each program the two desktops' lists add, in the format of `vendor/gnu/debian/commands`, for 90-5's manual inventory.
* 88-4e: a boot in QEMU: Xfce's panel and desktop draw, the Whisker menu opens by its key, foot and Firefox start from it; Sway starts and fuzzel starts foot; captures on the task.

Done: 88-4e as written, and the commands list complete.

#### 88-5: The process behind a bus connection

Files: the pidfd fdinfo in `rach2/sys/fs/procfs.c`; `tests/musl/pidfdmusl.c`; the `pidfd_open(2)` page under `man/`.

Subtasks:

* 88-5a: a pidfd's fdinfo gives `Pid:` and `NSpid:` as Linux 6.12's `pidfd_show_fdinfo` does, relative to the PID namespace of the procfs mount the file was opened through (the `vp->pidns_ino` the renderer is now given): `Pid:` the process's id in that namespace and `NSpid:` that id followed by its ids in each descendant namespace down to its own; a zombie's ids kept, -1 once it is reaped, 0 for a process outside the mount's namespace.
* 88-5b: rows of `pidfdmusl` for each state, through a procfs inherited from an ancestor namespace and one newly mounted, run alone by their selector in QEMU on both architectures; both kernels link.

Done: the rows pass, and dbus-daemon's log in the Xfce session names real peer processes.

#### 88-6: The ScreenCast consumer and the test client

Files: new `tests/graphics/screencast/` (the consumer, the moving-pattern test client and their Readme), its paragraph in `tests/graphics/Readme.md`.

Subtasks:

* 88-6a: the test client: a Wayland client that fills its surface, or the whole output when asked, with a pattern that encodes a step number and advances it each frame.
* 88-6b: the consumer: the portal's CreateSession, SelectSources of one monitor, Start and OpenPipeWireRemote, then a PipeWire stream on that remote's file descriptor to the node `Start` gave, offering DMA-BUF with the modifiers the GPU reports and memory, through a small program against libpipewire (GStreamer's `pipewiresrc` cannot be made to offer both), built in the GNU root by the graphics tests' existing toolchain; frames counted, their size and format recorded, each buffer's `spa_data.type` recorded as delivered, and the pattern's step read from each.
* 88-6c: made to work in the Debian guest, in Xfce on labwc and in Sway: 60 frames with advancing steps, the consumer's buffer type equal to the one portal-wlr's debug log gives at allocation; the transcript on the task.

Done: 88-6c as written.

#### 88-7: The desktops suite

Files: `tests/graphics/desktops.py`, `tests/cases/machine/desktops_scenario.c`, `tests/cases/machine.desktops.json`. Blocked by 88-1, 88-3, 88-4 and 88-6. Label `linux-host`.

Subtasks:

* 88-7a: the host scenario: the boot, QMP's input and screen dump, the guest probe, as `desktop_scenario.c` does for the `desktop` case.
* 88-7b: `desktops.py`: the Done's rows, one case per desktop directory, the inventory case and the switch case; a scratch desktop's case, given its line in the manifest, runs alone by its own id.
* 88-7c: each case alone by `RACH2_CASES` in QEMU on the testing host.

Done: each case passes alone.

#### 88-8: The Lenovo's camera and microphone under Linux

Files: `dev-log/88-desktops/88-8.md`. Label `owner-only`: it is all a step on the Lenovo, under its Debian reference system. It is filed in Backlog, since `next` cannot tell that the machine is off, and the manager moves it to the top of Ready once the Lenovo answers; its first reboot is announced ten minutes before.

Subtasks:

* 88-8a: the EasyCamera's `lsusb -v`, `v4l2-ctl --list-formats-ext`, the default mode `v4l2-ctl` chooses, and a 300-frame capture's rate and sequence gaps at it and at the largest YUYV and MJPEG modes.
* 88-8b: the internal microphone through PulseAudio: its source, its ADC pin, 10 s muted and 10 s unmuted, their RMS in dBFS as the Done defines it.

Done: `88-8.md` holds the figures.

#### 88-9: ScreenCast and the desktop on the Lenovo, Linux and Rach2

Files: `dev-log/88-desktops/88-9.md`. Label `owner-only`: it is two runs on the Lenovo and their record. Blocked by 88-4, 88-5 and 88-6.

Subtasks:

* 88-9a: on Linux on the Lenovo, Xfce on labwc: the consumer's rate and buffer type at the panel's native mode with the test client full-screen, and portal-wlr's logged type beside it.
* 88-9c: on Linux on the Lenovo, if 90-2d found the test meeting joinable, Zoom 7.2.5 in Xfce on labwc joins `https://zoom.us/test` without an account, after the ten-minute notice: the self-view, the input level with a tone, the whole screen shared with Zoom's figures, and the buffer type Zoom takes; the figures in `88-9.md` for 90-4.
* 88-9b: on a trial boot of Rach2, after the ten-minute notice: Xfce on i915, the same consumer run, and the microphone as in 88-8b through `oss_input` with the loopback off.

Done: `88-9.md` holds both runs and their comparison.

### 89 camera

#### 89-1: The camera stack's interfaces and stubs

Files: `rach2/sys/usb/hcd.h`, `xhci.h`, `core.h`, `rach2/sources.mk`; new `rach2/sys/media/videodev2.h`, `v4l2.h`, `uvc.h`; the stubs of the new functions in `rach2/sys/usb/xhci.c` and `core.c`; and as stubs, handed to their writers below, new `rach2/sys/usb/usb_sysfs.c`, `rach2/sys/media/v4l2.c`, `vtest.c` and `uvc.c`.

Subtasks:

* 89-1a: the declarations of the Design, complete; the stubs as the Design says, so that any order of the four later merges links; every manifest line of the stack; both kernels link.

Done: both kernels link; it merges in the first hours, since 89-2, 89-3, 89-4 and 89-6 are blocked by it.

#### 89-2: Isochronous transfers on xHCI

Files: `rach2/sys/usb/xhci.c`, `xhci.h` after 89-1, `tests/host/xhci_hosttest.c`. Blocked by 89-1.

Subtasks:

* 89-2a: endpoint contexts for isochronous endpoints with `Mult`, `Max Burst`, `Max ESIT Payload` and the interval converted per speed; rings sized for 8 transfers of 32 packets.
* 89-2e: `xhci_endpoints_reconfigure`: one Configure Endpoint command that drops a set of endpoint contexts and adds another, with the controller's bandwidth answer, and the old set restored on refusal.
* 89-2b: isochronous TDs with TBC, TLBPC and Frame ID or SIA, one TD per packet, IOC on the last; Missed Service, Ring Underrun and Overrun events; the completion with each packet's status and length, short packets before the last among them; stop and reset with transfers in flight.
* 89-2c: host rows against the model controller of `xhci_hosttest.c`, each run alone by its selector: a transfer of 32 packets, short packets in the middle, a missed service interval, an underrun, a stop in flight, a reconfigure accepted and one refused for bandwidth.

Done: the new host rows pass and both kernels link.

#### 89-3: The USB core's class drivers, alternate settings, associations and sysfs

Files: `rach2/sys/usb/core.c`, `core.h` after 89-1, `usb.c`, `usb.h`, `usb_sysfs.c` after 89-1, the USB interface publisher in `rach2/sys/evdev_sysfs.c`, `tests/host/usb_hosttest.c`. Blocked by 89-1. Its merge needs 89-2's reconfigure to be merged first for the camera to stream, but links before it through 89-1's stubs.

Subtasks:

* 89-3a: interface associations grouping interfaces into one function; every alternate setting and its endpoints kept; class-specific descriptors kept raw.
* 89-3b: configurations larger than `USB_DESC_MAX` (3072) read whole into a buffer of their own; the device record stays one frame.
* 89-3c: the class driver table, completion routing, the control request objects, the `_wait` calls and submits, `usb_core_set_interface_wait` in Linux's order with its rollback, the removal order of the Design with the failed-stop path.
* 89-3d: the USB device and interface attributes and uevents for every device, HID's entries and links kept with `driver` added.
* 89-3e: host rows with a recorded UVC camera's configuration, each run alone by its selector: the function, its alternate settings and endpoints, SET_INTERFACE and its rollback on refusal with transfers queued at the start, the old setting streaming again after it, the same endpoint address after alternate 0 and back, a removal with streaming transfers and a waiting control request, and a removal whose Stop Endpoint the model controller fails, with storage held until Disable Slot succeeds, and held still when Disable Slot fails or times out.

Done: the new host rows pass and both kernels link.

#### 89-4: The V4L2 core and its test device

Files: `rach2/sys/media/v4l2.c` and `vtest.c` after 89-1, `v4l2.h` after 89-1, the char major 81 in the devfs code that owns majors, `man/man4/video4linux.4` and `vtest.4`, new `tests/v4l2probe.c`, its entry in `tests/Makefile`'s `PROGS`, and its case on both architectures in the probes' suite, listed in `tests/native/machine` as QEMU-only, since `vtest` exists only on a boot with `rach2.vtest=1`. Blocked by 89-1.

Subtasks:

* 89-4a: the device files, the ioctls, the buffer queue with MMAP, `mmap`, `poll`, `EXPBUF`, the buffer pages' counting, `v4l2_disconnect` and `v4l2_put`.
* 89-4b: the sysfs entry and uevents, the node's group and mode; udev's `v4l_id` and `60-persistent-v4l.rules` run on it in the GNU root.
* 89-4c: `vtest`, with a command-line trigger that disconnects it, for the probe.
* 89-4d: `v4l2probe`, run alone in QEMU on both architectures with `vtest`: the capabilities, the formats, 120 frames with no gap, EXPBUF imported by the DRM driver, STREAMOFF with buffers queued, close while streaming, a disconnect while one buffer is mapped and another exported.

Done: `v4l2probe` passes alone on both architectures.

#### 89-5: The emulated USB camera

Files: new `tests/fixtures/uvcredir/` (the usbredir server, the frame generator, the counter's encoder and decoder, its Readme), and a usbredir attachment option in `tests/graphics/debian-ref/debian-ref.sh`.

Subtasks:

* 89-5a: the usbredir protocol's server side for one device, from the protocol's published header: hello, device and interface info, endpoint info, control, isochronous and bulk packets; a UVC 1.1 camera's descriptors, probe and commit; the frames; on request the bad frame and the unplug. QEMU's xHCI completes Stop Endpoint on a valid endpoint by itself, so the failed-stop path is proved in the host model (89-3e), not here.
* 89-5b: the reference guest attaches it; Linux's `uvcvideo` binds it, and `v4l2-ctl` takes 120 frames of each format whose decoded counters have no gap, and shows the bad frame's gap.

Done: 89-5b as written.

#### 89-6: The UVC driver

Files: `rach2/sys/media/uvc.c` and `uvc.h` after 89-1, `man/man4/uvc.4`, new `tests/host/uvc_hosttest.c` and its entry in the host tests' manifest. Blocked by 89-1.

Subtasks:

* 89-6a: matching and descriptor parsing, the formats, frame sizes and intervals offered to V4L2.
* 89-6b: probe and commit, the alternate setting by bandwidth, isochronous streaming with 8 transfers in flight and bulk with two, payload headers, frame assembly, `sequence` at each boundary, `uvc_discarded`; `gone` and `detach` as the Design says.
* 89-6c: the controls.
* 89-6d: host rows, run alone, with recorded descriptors of a UVC 1.0 and a UVC 1.1 camera and payload streams with errors and short packets.

Done: the host rows pass and both kernels link.

#### 89-7: The camera suite, the camera in QEMU and on the Lenovo, and the documents

Files: `tests/graphics/camera.py`, `tests/cases/machine/camera_scenario.c`, `tests/cases/machine.camera.json`, `rach2/sys/usb/Readme.md`, new `rach2/sys/media/Readme.md`, `rach2/hardware.md`, `dev-log/89-camera/89-7.md`. Label `linux-host`. Blocked by 88-1 and 89-5. It starts with the documents and the scenario; 89-7b's runs need 89-2, 89-3, 89-4 and 89-6 merged, and 88-3's session services for the WirePlumber row; 89-7d needs 88-8's figures.

Subtasks:

* 89-7a: `rach2/hardware.md`'s Audio and Display sections rewritten from the code as it is (HD Audio playback and capture, OSS, the PulseAudio route; i915 and the display stack).
* 89-7b: the host scenario, which starts the usbredir server, attaches it through QMP, triggers the bad frame and the unplug, and reaps the server on every exit; `camera.py`: the Done's rows; each case alone in QEMU.
* 89-7c: the USB Readme's xHCI and core sections and the media Readme, from the merged code.
* 89-7d, last, on a trial boot on the Lenovo after the ten-minute notice: the EasyCamera at 88-8's default mode, 300 frames, the rate against Linux's, the discard count; then `hardware.md`'s claim that USB video is unsupported replaced by what passed, with the camera's identity.

Done: each camera case passes alone, and 89-7d's figures are in `89-7.md` and `hardware.md`.

### 90 Zoom

#### 90-1: Zoom as a package of the apps layer

Files: `vendor/gnu/apps/packages/zoom.sh`, `vendor/gnu/apps/zoom.list`, `vendor/gnu/apps/root/etc/skel/.config/zoomus.conf`, `vendor/gnu/apps/Readme.md` (the layer and Zoom), `man/man1/zoom.1`. Label `linux-host`. It starts at once; 90-1d runs after 88-2's merge.

Subtasks:

* 90-1a: the recipe: fetch, digest, `dpkg-deb -x`, the postinst's work in the stage, the version check.
* 90-1b: `zoom.list`: the deb's Depends mapped to concrete trixie amd64 packages, each version constraint checked against the pinned index.
* 90-1c: `zoomus.conf` in `/etc/skel`; the page.
* 90-1d: the root built with `GNU_APPS=zoom`: `/opt/zoom/version.txt` matches the pin, Zoom's libraries all resolve (`ldd` on `/opt/zoom/zoom` and `ZoomWebviewHost` in the image), and the closure holds each mapped package.

Done: 90-1d as written.

#### 90-2: What Zoom needs of the system beyond starting

Files: `dev-log/90-zoom/90-2.md`, `dev-log/90-zoom/upstream.md` and its index line in `dev-log/upstream.md`. Label `linux-host`.

Subtasks:

* 90-2a: in the Debian guest, with Debian's `vivid` module as a camera: whether Zoom's settings open before sign-in and show a changing camera preview; and, with no sound device, the sinks and sources PulseAudio offers there and on Rach2 in the same case, and whether Zoom exits on the same NULL read; if Debian's Zoom does with the same sinks and sources, the fault is Zoom's and is recorded upstream.
* 90-2b: on Rach2 in QEMU with HD Audio, with Zoom unpacked into a copy of the root as `measurements.md` did: Zoom under strace through its start, its settings' audio page, and its window for 10 minutes; each failure set beside the Debian guest's trace.
* 90-2d: in the Debian guest, whether Zoom 7.2.5 joins `https://zoom.us/test` without an account, and where it shows its share statistics; no sign-in, no account and no other meeting.
* 90-2c: a failure that changes what Zoom does is fixed, as a subtask of the open task that owns the file, or here if none does; a difference that changes nothing goes to the list for later.

Done: `90-2.md` lists each difference with what it changes, says whether Debian's Zoom shows the preview before sign-in, and every difference that changes Zoom's behaviour is fixed or assigned.

#### 90-3: The zoom suite

Files: `tests/graphics/zoom.py`, `tests/cases/machine/zoom_scenario.c`, `tests/cases/machine.zoom.json`. Label `linux-host`. Blocked by 88-1, 88-7, 89-4, 90-1 and 90-2; its bus row needs 88-5 merged as well.

Subtasks:

* 90-3a: the host scenario and `zoom.py`: the Done's rows in QEMU, in the Xfce session, with HD Audio and `vtest`, the preview row as 90-2 found on Debian, the settings file's ownership and survival, and, as 90-2d found, the meeting case.
* 90-3b: each case alone in QEMU.

Done: each case passes alone.

#### 90-4: The stack's cases on the Lenovo

Files: `tests/native/gpu.cases`, new `tests/native/desktops.sh`, `camera.sh`, `mic.sh` and `zoom.sh`, and their paragraph in `tests/native/Readme.md`. Blocked by 88-9, 89-7 and 90-3.

Subtasks:

* 90-4a: the Lenovo's native cases of the Done: the Xfce session rows by injected keys, the microphone, ScreenCast against 88-9's Linux figures, the camera against 88-8's, Zoom, and the meeting's four checks against 88-9c's Linux figures; those that take the screen or the microphone after the silent ones, with the ten-minute notice in the handoff; each that changes a file of the desktop user's (the portal's chooser, Zoom's settings) puts back what it found on every exit, from a trap installed first.
* 90-4b, last, on a trial boot of the branch's head: the new cases alone through `etude run native -- CASE...`.

Done: 90-4b's cases pass.

#### 90-5: The stack's programs in the manual

Files: `man/programs.sh`'s inputs for the desktops and apps layers (reading `vendor/gnu/desktops/commands` beside `vendor/gnu/debian/commands`, and the apps' recipes), `man/programs.md`, `man/aliases`, and the local pages or family aliases `mancheck` needs for the programs the stack stages. Label `linux-host`, since 90-5c reads the built root. Blocked by 88-4 and 90-1, whose lists it inventories.

Subtasks:

* 90-5a: the generator reads the new inputs; `man/programs.md` regenerated.
* 90-5b: every new program has a page or an alias to a page in `man/`, as the desktop's commands have today.
* 90-5c: a comparison of the commands the finished x86-64 image adds over master's (the common packages', the desktops', the selected apps', `desktopctl`) against the generated table, each resolving to a local page or alias.

Done: 90-5c finds no command without a page; `make mancheck` runs at the end with the other checks.

## Waits and order

* Ready at kick-off, needing no other task to start: 88-1, 88-2, 88-3, 88-4, 88-5, 88-6, 89-1, 89-5, 90-1, 90-2, more than the nine loops can take. 88-8 waits in Backlog until the Lenovo is on. Once 89-1 merges, 89-2, 89-3, 89-4 and 89-6 open; once 88-1 and 89-5 merge, 89-7.
* Blocked on GitHub: 88-7 by 88-1, 88-3, 88-4 and 88-6; 88-9 by 88-4, 88-5 and 88-6; 89-2, 89-3, 89-4 and 89-6 by 89-1; 89-7 by 88-1 and 89-5; 90-3 by 88-1, 88-7, 89-4, 90-1 and 90-2; 90-4 by 88-9, 89-7 and 90-3; 90-5 by 88-4 and 90-1.
* Proofs that wait for a merge without a block, each named in its task: 88-2d for 88-1; 88-3h for 88-1 and 88-2; 88-4e for 88-2 and 88-3; 89-7b for 88-3, 89-2, 89-3, 89-4 and 89-6; 89-7d for 88-8; 90-1d for 88-2; 90-3's bus row for 88-5. The foundations they wait for are small and first on the board.
* The board's order: 88-1, 89-1, 88-2, 88-3, 88-5, 88-6, 89-5, 88-4, 90-1, 90-2, 89-2, 89-3, 89-4, 89-6, 89-7, 88-7, 88-9, 90-3, 90-5, 90-4; 88-8 goes to the top when the Lenovo is on.
* The sitting's Zoom task is filed in milestone 86 at kick-off.
* 88-1e and 88-1f, added after the owner's decision on the boot, go in 88-1, which owns the image setting; the boot from each menu entry is 88-3j, run with 88-3h after 88-1's merge, so that 88-1 merges first and 88-3 after it, with no circular wait.
* 88-4's QEMU boot (88-4e) needs 88-1, 88-2 and 88-3 merged; 88-4 is blocked by all three on GitHub so that `next` offers its last step once they have closed.

## Checkpoints

Each runs once every task of its milestone is closed, at the branch's head, with the head's commit in its record; a trial boot that takes the Lenovo's screen is announced ten minutes before.

* 88, in this file's Checkpoint section below: `ARCH=x86_64 tests/run desktops` in QEMU on WSL, with `RACH2_CASES` naming `machine.desktops.xfce`, `machine.desktops.sway` and `machine.desktops.switch`, and a trial boot on the Lenovo with Xfce on i915, since 88 changes what the Lenovo's screen runs.
* 89, in `dev-log/89-camera/plan.md`: `ARCH=x86_64 tests/run camera` in QEMU on WSL with `RACH2_CASES` naming `machine.camera.usb` and `machine.camera.unplug`, and a trial boot on the Lenovo with the EasyCamera's 300 frames, since 89 touches its USB controller.
* 90, in `dev-log/90-zoom/plan.md`: `ARCH=x86_64 tests/run zoom` in QEMU on WSL with `RACH2_CASES` naming `machine.zoom.start`, the case of the Done's Zoom rows.
* 91, in `dev-log/91-obs/plan.md`: `ARCH=x86_64 tests/run obs` with `RACH2_CASES=machine.obs.xfce`, and a trial boot on the Lenovo with its `obs` native case.

## The release

At the stack's end, the release's runs as `AGENTS.md` says, with `GNU_APPS=all`, the Lenovo's install and its native cases, 90-4's among them, and `desktops`, `camera`, `zoom` and `obs` among the suites: `sh tools/flow/release.sh -f "$detail" -c 25 -c 26 -c 27 28 "$sha"`, whose numbers are GitHub's for the milestones 88, 89, 90 and 91, which `release.sh` reads as `/milestones/N`, 28, milestone 91, being the stack's last; a retry adds `-r` with the same `-c`, and the preparation, which takes no `-c`, is `sh tools/flow/release.sh -p 28 "$sha"`.

## The list for later

* KDE Plasma and GNOME: a login service (systemd-logind or elogind), cgroup v2 with a file system, virtual terminals with `VT_ACTIVATE`, and for GNOME, Mutter's own needs.
* A graphical chooser: greetd running `rach2-session SESSION`.
* Plain labwc and Debian's plain Weston as offered sessions.
* `/dev/fuse` for xdg-document-portal.
* `/proc/sys/kernel/ngroups_max`, `/proc/tty/drivers`, `/sys/kernel/cpu_byteorder`, `SIOCGIWMODE`'s errno on a wired interface, `SIOCETHTOOL`, `SO_PEERPIDFD` and `SO_PASSPIDFD`: read by the desktop's programs or Zoom, with no change in what they did.
* From Zoom's traces (90-2), each with no change in what Zoom did: `FIONREAD` on IP sockets; `SIOCGIWESSID`'s errno; `TCP_NODELAY`'s errno on a socket that refuses it, `EOPNOTSUPP` on Linux; `SO_RCVBUFFORCE` without privilege, `EPERM` on Linux; `PR_GET_SPECULATION_CTRL`; `/proc/self/smaps_rollup`, `/proc/PID/clear_refs`, `/proc/sys/kernel/yama/ptrace_scope`, `/sys/class/tty/tty0/active`, `/sys/class/power_supply` and the DMI `product_name` and `sys_vendor`; `/proc/self/maps` of an exiting thread, `ESRCH` on Linux; `readlink` of another user's `/proc/PID/exe`, `EACCES` on Linux.
* A USB root hub's `usbB` directory between its controller's PCI function and its devices, and a device behind a hub in its hub's directory, as Linux nests them in sysfs.
* The media controller, `/dev/media0`, for libcamera; `V4L2_MEMORY_USERPTR` and `V4L2_MEMORY_DMABUF` imports; 32-bit V4L2 callers on the x86-64 kernel; more than two bulk transfers in flight.
* The ALSA sequencer `/dev/snd/seq`.
* Landlock.
* im-config, which IBus recommends and the closure leaves out: Debian starts `ibus-daemon` through it at a login to a session other than GNOME's, where Rach2's session starts none, so IBus Preferences asks to start it (`man/man1/ibus.1`).

## Checkpoint

The QEMU half passed at 366b5c9022, on 9 December from 03:00 (UTC+6): `RACH2_QEMU_ACCEL=kvm ARCH=x86_64 RACH2_CASES="machine.desktops.xfce machine.desktops.sway machine.desktops.switch" tests/run desktops` on WSL. Xfce and Sway passed session, draw, menu, screencast, bus, sigusr2 and logout; the switch passed session, switch, requests, stopped, enable, booted and default; `run: result: all 1 suites passed`.

The Lenovo half passed at 1f11b43b1d, on 9 December at 06:25 (UTC+6), in the user test's Lenovo boot (#5956): the native case `desktops/xfce` on a trial boot of that head's kernel and GNU root with `GNU_APPS=all` and `rach2.desktop=console`. Every row passed: labwc (pid 331) and xfce4-session (pid 408) as uid 1001 under the supervisor; the test client's 640x480 pattern found in a capture, 4560 votes, 0 others; foot started from the Whisker menu, one window; the ScreenCast, consumer and portal-wlr both DmaBuf at 1366x768; PipeWire, WirePlumber and xdg-desktop-portal on foot's bus; no process of uid 1001 after SIGUSR2, the console back on card0 at 1366x768; none after Xfce's own logout. `desktops: result: xfce: pass`.
