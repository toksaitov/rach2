# Desktops and Zoom: the measurements of 2026-12-08

The plan's facts about what the desktops and Zoom ask of a kernel come from these runs, made by the manager on the testing PC before the plan, without the Lenovo. Each ran at master 54e8a97acd.

## The Debian 13 guest

The graphics tests' reference guest, `tests/graphics/debian-ref/debian-ref.sh run -p virgl -c 8 -m 8192`, its packages from the snapshot of 2026-11-08, Debian's kernel 6.12, QEMU 10.2.1 under KVM. Installed with `--no-install-recommends`: labwc 0.8.3, xfce4-session 4.20.2 with the panel, desktop, settings, Thunar, terminal, notifier, appfinder, sound plugin and Whisker menu, pipewire 1.4.2, wireplumber 0.5.8, xdg-desktop-portal 1.20.3, xdg-desktop-portal-wlr 0.7.1, xdg-desktop-portal-gtk 1.15.3, GStreamer's PipeWire elements, strace, seatd, foot, grim and wlr-randr, then Zoom's `zoom_amd64.deb` 7.2.5.6661 by apt, which resolved its Depends. systemd-logind ran but nothing used it: seatd served the seat with `SEATD_VTBOUND=0`, as on Rach2.

* `startxfce4 --wayland`, the `Exec` of Debian's `/usr/share/wayland-sessions/xfce-wayland.desktop`, whose `DesktopNames` is `XFCE`, ran `labwc --config-dir ~/.config/xfce4/labwc --config ~/.config/xfce4/labwc/rc.xml --session xfce4-session`, which started xfsettingsd, xfce4-panel, xfdesktop, Thunar's daemon, xfce4-notifyd and xfconfd. The panel, the desktop and the dock drew; labwc set the output's 1280x800 mode on virtio-gpu.
* Debian's session files are `labwc.desktop` (`Exec=labwc`, `DesktopNames=labwc;wlroots`), `weston.desktop` (`Exec=weston`, no `DesktopNames`) and `xfce-wayland.desktop`. Debian ships `xfce-portals.conf` with `default=gtk;` and no ScreenCast line, so under `XDG_CURRENT_DESKTOP=XFCE` the portal offers no ScreenCast; with `org.freedesktop.impl.portal.ScreenCast=wlr` in a `xfce-portals.conf` of higher precedence it chose `wlr.portal` and offered ScreenCast version 5.
* The portal's ScreenCast session (CreateSession, SelectSources of a monitor, Start) gave a stream, PipeWire node 46, 1280 by 800. xdg-desktop-portal-wlr logged `unable to allocate a dmabuf with modifiers. Falling back to the old api` on virgl and negotiated a buffer. GStreamer's `pipewiresrc` did not take the frames: without `media.type` in its stream properties WirePlumber 0.5.8's linking script failed (`attempt to concatenate a nil value (field 'media.type')`), and with them it stopped at `unhandled format`. A consumer of the plan's own takes the frames (88-4).
* Zoom 7.2.5 started as a native Wayland client, with `enableWaylandShare=true` and `xwayland=false` in `~/.config/zoomus.conf`, and drew its sign-in window, version line `7.2.5 (6661)`, within 75 s. It reported `XDG_CURRENT_DESKTOP = XFCE`, connected to the session bus, the system bus (`/run/dbus/system_bus_socket`), Wayland and PulseAudio, started ZoomWebviewHost, its embedded Chromium, and rendered through the render node (EXECBUFFER and WAIT on virtio-gpu). It opened no `/dev/video*` before a meeting or its settings.
* Of every system call these programs made, the only one Rach2's x86-64 table lacks is `landlock_create_ruleset`, which Zoom's embedded Chromium probes; Linux without Landlock answers `ENOSYS` there too.
* The ioctls beyond what Rach2 has: `SIOCETHTOOL`, `SIOCGIWMODE` and `SIOCGIWESSID` from Zoom on its network sockets, and the ALSA sequencer's on `/dev/snd/seq` from PipeWire. Every DRM ioctl, among them `MODE_CREATE_LEASE`, `SYNCOBJ_EVENTFD`, `AUTH_MAGIC` and the virtio-gpu ones, and every evdev ioctl, among them `EVIOCREVOKE` and `EVIOCSCLOCKID`, is one Rach2 has.
* Sockets: `AF_UNIX` of the three types, `AF_INET` and `AF_INET6`, and `AF_NETLINK` with `NETLINK_ROUTE` and `NETLINK_KOBJECT_UEVENT`.

The traces and logs are kept in the manager's scratch of that evening, not in the tree.

## Rach2 in QEMU

The x86-64 GNU root built at master on the testing PC (`make ARCH=x86_64 os-real-gnu-ext2`, which took every step from the host's store), copied, with Debian packages added by hand into the copy: the closures of the lists above that the desktop closure lacks, resolved by `fetch_debs.sh` against the root's own snapshot (18 packages for labwc, foot, grim, wlr-randr and swaybg; 179 for the whole set), and Zoom's package unpacked into `/opt/zoom`. Booted with `rach2.root=ext2` on virtio, `virtio-vga-gl` with `egl-headless` on the host's GPU, 4 processors, 4 GiB, under KVM, logged in as root on the serial port.

* labwc on its own, run as `desktop` under seatd from the image's `rach2-desktop`: libseat opened the seat with the seatd backend, labwc found virtio_gpu on `/dev/dri/card0`, one CRTC and two planes, created its GLES2 renderer on `virgl (D3D12 (NVIDIA GeForce RTX 4080 SUPER))` with Mesa 25.0.7, allocated its swapchain through GBM, set 1280x800 at 74.994 Hz and showed a foot terminal with its decorations, which grim captured. Its strace shows no failure that Linux does not give as well. labwc needs no kernel change to start.
* The Xfce session, PipeWire, WirePlumber, the portal and Zoom, in one boot with no sound device: the session started and the portal's backends were activated. Differences from the Debian guest that are the kernel's:
  * a pidfd's `/proc/PID/fdinfo/N` has no `Pid:` or `NSpid:` line, so dbus-daemon 1.16 records each peer's process as 18446744073709551615 (-1), where Debian's recorded the real one;
  * `getsockopt(SO_PEERPIDFD)` fails with `ENOPROTOOPT`;
  * `/proc/sys/kernel/ngroups_max`, `/proc/tty/drivers` and `/sys/kernel/cpu_byteorder` are missing;
  * `SIOCGIWMODE` on a wired interface fails with `ENOTTY`, where Linux answers `EOPNOTSUPP`;
  * `/dev/fuse` is missing, so xdg-document-portal fails to mount `/run/user/1001/doc`; the other portals run without it.
* Zoom exited on `SIGSEGV`, a NULL read in its PulseAudio thread, 3 s after its start, when PulseAudio had neither sink nor source because the boot had no sound device.
* The same boot again with QEMU's HD Audio (`ich9-intel-hda` with `hda-duplex`): PulseAudio opened `/dev/dsp` and had its sink and source, and Zoom 7.2.5 started from the unmodified package, drew its sign-in window in the Xfce session ([`rach2-zoom.png`](rach2-zoom.png)) and ran until the script ended it with SIGTERM 75 s later. Zoom needs no kernel change to start and draw.
* The portal's ScreenCast on Rach2 behaved as in the Debian guest: version 5, one monitor source, a stream of 1280 by 800, and `pipewiresrc` stopping at `unhandled format`, the consumer's fault on both systems.
* labwc's own capture on Rach2 is [`rach2-labwc.png`](rach2-labwc.png).
