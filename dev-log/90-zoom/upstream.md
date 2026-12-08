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
