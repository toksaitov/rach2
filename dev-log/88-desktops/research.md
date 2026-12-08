# Desktops and Zoom: the chat's research of 2026-12-08

This is the chat's research as the owner approved it, copied into the milestone by the manager on 2026-12-08 and corrected where a reading of the tree at master 54e8a97acd or a measurement of that evening disagreed with it; each correction says so in place. The measurements themselves are in [measurements.md](measurements.md).

The owner asked which desktop to port so that Zoom, the browsers and the games start from a desktop, and approved the answer: the labwc window manager with the Xfce 4.20 desktop, both from Debian 13. This file is that research whole, for the milestone's own directory. A claim marked "community" comes from forums or wikis; one marked "inference" is the chat's reading and was not tested; the rest was read from the tree or from the page named.

## What Rach2 has (read at master 54e8a97acd)

* The desktop is Weston 14.0.2 with kiosk-shell, Xwayland on, no idle blanking (`vendor/gnu/desktop/weston.ini`). One program fills the screen; there is no panel, menu or launcher.
* `vendor/gnu/desktop/rach2-desktop` supervises it: it starts systemd-udevd outside systemd and seatd with `SEATD_VTBOUND=0`, and starts the session on SIGHUP, ends it on SIGUSR2, and restarts it when its DRM card goes or comes. `rach2-session` hardcodes PulseAudio and Weston, `XDG_CURRENT_DESKTOP=Weston`, `LIBSEAT_BACKEND=seatd`, and a private D-Bus session bus by `dbus-run-session`.
* The packages are Debian trixie's own, pinned by suite hash in `vendor/gnu/debian/fetch_debs.sh` and listed in `vendor/gnu/debian/desktop.list`, `sound.list`, `browsers.list`, `mesa.list` and others. `vendor/gnu/games/weston` is the games' own Weston configuration.
* There is no systemd as init, no logind, no cgroup file system (`rach2/sys/proc/Readme.md`, Limits), no VT interface, and no system bus started by the desktop scripts.
* Sound: the kernel gives OSS's `/dev/dsp` over HD Audio, playback and capture (`rach2/sys/audio/Readme.md`); it has no ALSA PCM devices. PulseAudio runs `module-oss`, sink `oss_output` and source `oss_input`; ALSA clients go through the OSS plugin.
* Camera: none. `rach2/sys/usb/Readme.md` says there are no isochronous transfers, so no USB audio or video; no file in the kernel names V4L2 or `/dev/video`.
* PipeWire, WirePlumber and xdg-desktop-portal are in no package list.
* DRM: atomic and legacy mode setting, GEM, PRIME, syncobj, leases, vgem, vkms, virtio-gpu with virgl and Venus, and i915 for Haswell GT2 with rendering through EXECBUFFER2. udmabuf exists.
* Present system calls a desktop leans on: memfd_create, pidfd_open, inotify_init1, unshare, setns, clone3, seccomp, timerfd, signalfd4, eventfd2, name_to_handle_at, membarrier. Absent: fanotify_init, io_uring_setup, bpf, userfaultfd, landlock_create_ruleset. (Corrected: the research listed rseq as absent; `rach2/syscalls.md` registers it on both kernels, and pidfd_getfd, pidfd_send_signal, memfd_secret and futex_waitv as well.)
* No wlroots compositor has run on Rach2. `dev-log/80-games/80-2.md` ran cage 0.2.0 on wlroots 0.18.2, but on the Lenovo's Linux, as the reference. (Corrected by measurement: labwc 0.8.3 on wlroots 0.18.2 starts on Rach2 at master in QEMU's virgl profile with no change, as measurements.md says.)
* `rach2/hardware.md` is stale: its Audio section says there is no capture and its Display section says i915 renders nothing, against the audio and i915 Readmes.

## What Zoom needs

From Zoom's own pages:

* The newest Linux version is 7.2.5 (6661), released 2026-10-31 (release notes, KB0061222). Its package is `https://cdn.zoom.us/prod/7.2.5.6661/zoom_amd64.deb`, 304618854 bytes, SHA-256 `5cd7b9f1e6dc7226a44193df23d0664790496e8267f26152b0cbbd5888025444`, fetched on 2026-12-08.
* Supported: Ubuntu 20.04, Debian 11, Fedora 32, RHEL 9, openSUSE 16, Arch, or "Other Linux OS with GCC 9.4 or higher"; "Linux requires a processor or graphics card that can support OpenGL 2.0 or higher" (system requirements, KB0060748).
* "Linux sessions utilizing Wayland can only share an entire desktop or whiteboard. To share just a specific application, you need to launch your Linux session with Xorg instead." (sharing your screen, KB0060596). So single-window sharing is not possible on any Wayland desktop.
* "Dual and single-core laptops have a reduced frame rate when screen sharing (around 5 frames per second)" (KB0060748). The Lenovo's i3-4030U has two cores and four threads.
* The 2026 release notes list Wayland fixes: 2026-03-24, "screen sharing was not working on the Zoom desktop app for Linux on Wayland"; 2026-10-31, "blank video and shared content on Linux systems using NVIDIA graphics with native Wayland display". So Zoom 7 can run as a native Wayland client and its Wayland sharing is maintained.
* The hardware acceleration switches are documented for Windows (advanced screen sharing settings, KB0063824).

Community:

* Wayland sharing goes compositor, xdg-desktop-portal's ScreenCast, PipeWire, Zoom. `~/.config/zoomus.conf` has `enableWaylandShare=true` and `xwayland=false` (to run without Xwayland); Settings, Share Screen, Advanced has "Screen capture mode on Wayland", to be set to PipeWire Mode instead of Automatic (ArchWiki, niri discussion 1453).
* Zoom checks the desktop's name. On niri its dialog told a user to use GNOME, Sway, Hyprland or X (niri discussion 1453); the xdg-desktop-portal-wlr FAQ says to start Zoom 5.10 or later with `XDG_CURRENT_DESKTOP=GNOME` so that it takes the portal path. Which names 7.2.5 accepts is not known; it is a launch setting, not a change to Zoom. xdg-desktop-portal chooses its backend by its own environment, not Zoom's.
* A control file of 7.0.0 posted by a user lists the Depends: libglib2.0-0, the libxcb packages, libxkbcommon-x11-0, libpulse0, ibus, desktop-file-utils, libgbm1, libdrm2, libatomic1, libfreetype6; since 7.0.0 it also needs libopengl0, which the package does not declare (Zoom community, confirmed there by a Zoom employee). (Corrected by `dpkg-deb -I` of 7.2.5: its Depends are libglib2.0-0, libxcb-keysyms1, libdbus-1-3, libxcb-shape0, libxcb-randr0, libxcb-shm0, libxcb-xfixes0, libxcb-image0, libxcb-xtest0, libxcb-cursor0, libfontconfig1, libpulse0, libopengl0, libxcb-xinerama0, libxi6, libsm6, libxrender1, libxcomposite1, libxslt1.1, libsqlite3-0, libxtst6, ibus, libxkbcommon-x11-0, desktop-file-utils, libgbm1, libdrm2, libxcb-icccm4, libatomic1 and libfreetype6 (>= 2.6), and it recommends libegl1-mesa and libgl1-mesa-glx; libopengl0 is declared now. Its maintainer scripts are a postinst of 66 lines and a postrm of 23, which Rach2's install does not run.)
* Cameras are read through V4L2: users select v4l2loopback devices and IPU6's V4L2 nodes in Zoom. Sound goes through PulseAudio.
* Linux users report no hardware acceleration option in Zoom's video settings, so Zoom most likely encodes on the processor.
* Zoom crashed with PipeWire 1.2.x when a share stopped (2024 and 2025 reports); Debian 13 has 1.4.2. `disableCef=true` turns off ZoomWebviewHost, the embedded browser.

"Accelerated screen sharing" has two parts. Capture: xdg-desktop-portal-wlr gives PipeWire DMA-BUFs since 0.6.0, so the compositor's frame need not be copied through the processor; whether Zoom asks PipeWire for DMA-BUFs or for memory buffers is documented nowhere and must be measured on Linux. Encoding: see above.

## The desktops in December 2026

Versions in Debian are from the archive's madison service.

| Desktop | Upstream | Debian 13 (trixie) | Debian testing | Notes |
|---|---|---|---|---|
| labwc | 0.20 series, on wlroots 0.20 | 0.8.3, wlroots 0.18.2 | 0.20.3 | stacking window manager; Raspberry Pi OS's default on every model since 2024-10, replacing Wayfire for speed |
| Xfce | 4.20; 4.22's first prerelease 2026-12-15, final in 2027 | 4.20 whole (session 4.20.2, panel 4.20.4) | 4.20.4 | `startxfce4 --wayland` starts xfce4-session from labwc; installs `wayland-sessions/xfce-wayland.desktop`; Wayland support called experimental |
| LXQt | 2.4 | 2.1 (session 2.1.1), no lxqt-wayland-session | 2.4.0 with lxqt-wayland-session 0.4.0 | no compositor of its own; works with labwc, KWin, niri, Wayfire |
| Sway | active | 1.10.1 | | wlroots, same portal backend as labwc; tiling |
| Wayfire | active | 0.9.0, wf-shell 0.9.0 | | wlroots, plugins and effects |
| KDE Plasma | 6.8, Wayland-only since 2026-10 | 6.3.6 | | KWin takes its devices from logind (from memory, not checked) |
| GNOME | 50, Wayland-only since 2026-03 | 48.7 | | tied to systemd more with each release |
| Hyprland | active | backports only, 0.55.2 | | |
| COSMIC, niri | active | absent | absent | |
| Budgie, MATE, Cinnamon, Enlightenment, IceWM, Openbox | | 10.9.2, 1.26.1, 6.4.10, 0.27.1, 3.7.4, 3.6.1 | | X11 sessions in Debian 13 |

Other packages in Debian 13: pipewire 1.4.2 (backports 1.6.9), wireplumber 0.5.8, xdg-desktop-portal 1.20.3, xdg-desktop-portal-wlr 0.7.1, xdg-desktop-portal-gtk 1.15.3, xdg-desktop-portal-kde 6.3.5, seatd 0.9.1, elogind 255.17, greetd 0.10.3, waybar 0.12.0, foot 1.21.0, fuzzel 1.12.0, v4l-utils 1.30.1, libcamera 0.4.0.

Xfce 4.20 on Wayland lacks, by its own tour: workspaces, tray icons of programs that use GtkStatusIcon instead of StatusNotifier, the keyboard and mouse settings dialogs, power keys, the screensaver and lock, xfwm4, xfdashboard. Its screenshooter uses wlr-screencopy. Xfce's wiki now names its own compositor, xfwl4 (Rust, smithay, "somewhat usable but not stable yet"), as the target, and says labwc and wayfire "should work fine with Xfce components".

Idle memory figures disagree: 745 MiB for LXQt, 888 for Xfce and 894 for GNOME on Ubuntu 26.04 in one test; 1360 for Xfce, 1370 for LXQt, 2100 for GNOME and 2670 for KDE on Fedora 42 in another. The Lenovo has 16 GiB; its processor and GPU are the limit.

QEMU: a UVC camera device (`usb-video` with `-videodev`) was posted to qemu-devel in 2025; no source shows it merged. (Measured: the testing host's QEMU 10.2.1, Debian 1:10.2.1+ds-1ubuntu3.4, has no camera device; it has `qemu-xhci`, `usb-redir`, `usb-host` and `usb-audio`.)

## What the owner approved, and why

* labwc as the window manager, Xfce 4.20 as the desktop on it, both from Debian 13.
* Least new kernel work (inference): labwc asks for what Weston gets, libseat on seatd, libinput with udev, DRM and GBM, where KWin and GNOME's shell want a login service, which wants cgroups and VTs.
* It has Zoom's sharing path: xdg-desktop-portal-wlr and PipeWire, the pair Sway uses.
* Everything is in Debian 13, so nothing is built here or mixed from another release.
* Xfce gives the menu built from the installed programs' desktop files, a task bar, a StatusNotifier tray, notifications, Thunar, settings, a terminal and the handlers `xdg-open` uses.

Set aside:

* LXQt: perhaps the better partner for labwc in the long run, since Xfce moves to xfwl4, but Debian 13 has no Wayland session for it. It is the fallback, on the same window manager.
* An X11 desktop: the only way to share one window, but X11 capture copies through the processor, Rach2 has no X server that owns the screen, and GNOME and KDE dropped X11.
* Weston's desktop-shell: launchers by a change of configuration, but no ScreenCast portal backend for Weston was found.
* KDE Plasma and GNOME: heavy, and they need a login service first.

## Sources

* https://support.zoom.com/hc/en/article?id=zm_kb&sysparm_article=KB0060748
* https://support.zoom.com/hc/en/article?id=zm_kb&sysparm_article=KB0061222
* https://support.zoom.com/hc/en/article?id=zm_kb&sysparm_article=KB0060596
* https://support.zoom.com/hc/en/article?id=zm_kb&sysparm_article=KB0063824
* https://wiki.archlinux.org/title/Zoom_Meetings
* https://github.com/emersion/xdg-desktop-portal-wlr/wiki/FAQ
* https://www.github.com/emersion/xdg-desktop-portal-wlr/releases
* https://github.com/niri-wm/niri/discussions/1453
* https://community.zoom.com/meetings-2/no-option-for-hardware-acceleration-on-linux-8676
* https://community.zoom.com/meetings-2/zoom-workplace-fur-linux-missing-dependencies-since-v7-0-0-80100
* https://www.xfce.org/about/tour420
* https://wiki.xfce.org/releng/wayland_roadmap
* https://lxqt-project.org/release/2025/11/05/release-lxqt-2-3-0/
* https://github.com/labwc/labwc/blob/master/NEWS.md
* https://www.raspberrypi.com/news/a-new-release-of-raspberry-pi-os/
* https://9to5linux.com/kde-plasma-6-8-desktop-environment-to-drop-the-x11-session-and-go-wayland-only
* https://www.ghacks.net/2026/03/20/gnome-50-releases-with-x11-session-support-removed-and-wayland/
* https://system76.com/blog/post/cosmic-epoch-2-and-3-roadmap
* https://computingforgeeks.com/desktop-environment-ram-usage/
* https://forum.endeavouros.com/t/linux-des-resource-usage-compared/70060
* https://patchew.org/QEMU/20250708145828.63295-1-David.Milosevic@9elements.com
* https://api.ftp-master.debian.org/madison
