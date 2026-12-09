# Upstream faults of milestone 90

The format and the index of all milestones' faults are in [`dev-log/upstream.md`](../upstream.md).

## Zoom reads a NULL default sink name from PulseAudio

* Project: Zoom 7.2.5 (6661) for Linux, `zoom_amd64.deb` of SHA-256 5cd7b9f1e6dc7226a44193df23d0664790496e8267f26152b0cbbd5888025444; closed source, so the place is a file address of `/opt/zoom/zoom`.
* Fails: Zoom passes `pa_server_info.default_sink_name`, offset 0x30, to `strlen` without checking it for NULL, in its callback for `pa_context_get_server_info` at file address 0x96FDA92 of `/opt/zoom/zoom`, called from libpulse's `context_get_server_info_callback` (`src/pulse/introspect.c`, line 122); it checks `server_name`, offset 0x18, just before. PulseAudio gives that name as NULL while the server has no sink, so Zoom exits on `SIGSEGV` in its thread `threaded-ml` about 3 s after its start.
* Found: 2026-12-08, on the testing PC, milestone 90, task 90-2, starting Zoom on Rach2 in QEMU without a sound device, and then in the graphics tests' Debian 13 guest (libpulse 17.0) with a PulseAudio configuration that loads no null sink.
* Reproduction: on Linux with no sound card, run `pulseaudio -n --file=F` where F loads only `module-native-protocol-unix`, check that `pactl info` gives `Default Sink: (null)`, and start `zoom`; it exits within seconds with the backtrace above. Debian's own `default.pa`, whose `module-always-sink` adds `auto_null`, hides it.
* Evidence: [`90-2.md`](90-2.md), the section No sound device.
* Rach2: `vendor/gnu/desktop/default.pa` loads `module-always-sink` since task 90-2, so that a machine without sound offers `auto_null`.
* Status: unreported.
* Next: check a newer Zoom for Linux; report through Zoom's support with the backtrace, since Zoom has no public tracker.

## QEMU stops when Zoom opens its settings on the virgl profile under WSL

* Project: QEMU 10.2.1, Ubuntu's `1:10.2.1+ds-1ubuntu3.4`, with virglrenderer 1.2.0 (`1.2.0-2ubuntu2`) and Mesa 26.2.4's D3D12 driver on WSL; which of them stops is not known.
* Fails: with `virtio-vga-gl` and `egl-headless`, a click on Zoom 7.2.5's Settings button stops the QEMU process: its main thread sleeps on a futex and takes no processor time, its vCPU threads spin or sleep, and the guest's serial console and slirp network go silent until QEMU is killed. The code that waits is not identified.
* Found: 2026-12-08, on the testing PC, milestone 90, task 90-2, in the graphics tests' Debian 13 guest with and without strace, and on Rach2, each the same way.
* Reproduction: in either guest on that profile, the Xfce session on labwc, start Zoom 7.2.5 and click Settings in its sign-in window. On the 2D `virtio-gpu` profile the settings open.
* Evidence: [`90-2.md`](90-2.md), the section The virgl profile.
* Rach2: nothing; the `zoom` suite boots with the 2D `virtio-vga`.
* Status: unreported, draft, cause not traced.
* Next: attach gdb to the stopped QEMU with `ptrace_scope` at 0 and take every thread's backtrace; then reproduce with a GL client that does what Zoom's settings do, and file it with QEMU or virglrenderer as the stacks show.

## Zoom widens its meeting window by its participants panel's width

* Project: Zoom 7.2.5 (6661) for Linux, `zoom_amd64.deb` of SHA-256 5cd7b9f1e6dc7226a44193df23d0664790496e8267f26152b0cbbd5888025444, with its own Qt 6; closed source, and the code that sizes the window is not located in `/opt/zoom/zoom`.
* Fails: opening the participants panel docked in the meeting window, by Alt+U or the Participants button, resizes the window to its width plus 441 pixels at scale 1, and closing it to its width less 441, whatever the screen's width; a window that fits the screen then runs past its right edge with the panel. As a native Wayland client Zoom does so in the maximized state too, where xdg-shell requires the client to keep the geometry the configure event gives, or the compositor to raise `xdg_wm_base.invalid_surface_state` (`stable/xdg-shell/xdg-shell.xml` of Debian's wayland-protocols, `xdg_wm_base` version 7, the `maximized` state). Under X11 a maximized window keeps its size and Zoom docks the panel inside it.
* Found: 2026-12-09, on the testing PC, milestone 90: the user test's round 5 saw it on Rach2 in QEMU, in Xfce on labwc at 1280x800 ([`../88-desktops/user-test.md`](../88-desktops/user-test.md#round-5-qemu-5955)), and task #5983 measured it in the graphics tests' Debian 13 guest, below.
* Reproduction: in Debian 13 at 1280x800 with Zoom 7.2.5, join `https://zoom.us/test` without an account and press Alt+U in the window titled `Meeting`. Under Xfce on X11, `xwininfo` gives the window's width before and after; under Xfce on labwc, Zoom started with `WAYLAND_DEBUG=1` logs each `xdg_surface.set_window_geometry` and labwc's `xdg_toplevel.configure` in `~/.zoom/logs/zoom_stdout_stderr.log`.
* Evidence: the measurements below; [`debian-x11-participants.png`](debian-x11-participants.png), the panel past the edge under X11; [`debian-labwc-participants.png`](debian-labwc-participants.png), the same on labwc; [`debian-labwc-maximized.png`](debian-labwc-maximized.png), a maximized window 839 pixels wide on labwc once the panel closed.
* Rach2: nothing in its configuration changes the size Zoom commits, and Rach2 shows what Debian's Xfce on labwc shows, with the same labwc and Zoom; [zoom(1)](../../man/man1/zoom.1) tells the user to pop the panel out, which Zoom remembers.
* Status: unreported.
* Next: check a newer Zoom for Linux; report through Zoom's support with the Wayland log lines below, since Zoom has no public tracker.

### Measurements

The graphics tests' Debian 13 guest, `debian-ref.sh run -p virtio-vga -c 8 -m 8192`, under KVM, its output at 1280x800, with labwc 0.8.3-1, Xfce 4.20 (xfce4-session 4.20.2-2, xfwm4 4.20.0-1), Xorg 21.1.16-1.3+deb13u4 and Zoom's package installed by apt, and `~/.config/zoomus.conf` as the root's, `enableWaylandShare=true` and `xwayland=false`. Each run joined the public test meeting without an account.

| Desktop | Meeting window before | After the panel opens |
|---|---|---|
| Xfce on X11, xfwm4, work area 1280x773 at (0, 27) | 1188x800 at (46, 27) | 1629x800 at (0, 27); the panel's left 92 pixels on the screen |
| Xfce on X11, maximized by `wmctrl` | 1280x773, `_NET_WM_STATE_MAXIMIZED_HORZ` and `_VERT` | 1280x773, the panel inside |
| Xfce on labwc, a native Wayland client | committed 1188x773 at (46, 27) | committed 1629x773 at (46, 27) with no new configure; the panel past the edge |
| Xfce on labwc, maximized by a window rule at its map | configure 1280x773, maximized and activated; committed 1280x773 | committed 1721x773 with no new configure; closing the panel, 1280x773 |
| labwc with no panel, maximized by the rule | configure 1280x800; committed 1280x800 | committed 1721x800 |
| Xfce on labwc, the panel docked, then maximized by Super+A | configure 1280x773, maximized; committed 1280x773, the panel inside | closing the panel, committed 839x773; opening it, 1280x773 |

Neither labwc 0.8.3 nor its master of 2026-12-06, 82813b6, corrects a committed size that differs from the configure: `handle_commit` in `src/xdg.c` applies the client's geometry to the view, maximized or not, so a maximized Zoom runs past the screen or leaves it uncovered. The setting `bForceMaximizeWM=true` in `zoomus.conf` changed nothing. The panel's pop-out button, at its top, shows the panel as a window of its own, 450x500 and centred, with "Merge to meeting window" to dock it again; Zoom keeps that choice in its encrypted database under `~/.zoom/data`, whose key is made for each install, so the next meeting, after a restart of Zoom, opened the panel as that window on X11 and on labwc, and the meeting window kept its width.
