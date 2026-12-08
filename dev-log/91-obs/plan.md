# 91 OBS: the plan

The fourth milestone of the stack on `milestone/88-desktops`, added on 2026-12-08 at 23:40 UTC+6 by the owner's order, and released with the stack. The stack's plan, [`../88-desktops/plan.md`](../88-desktops/plan.md), holds the desktops, the session, ScreenCast and the apps layer this milestone builds on; this file holds 91's goal, decisions, tasks and checkpoint. What it relies on was measured first: [`91-1.md`](91-1.md), OBS's closure and OBS on Rach2 in QEMU, and [`91-2.md`](91-2.md), OBS and VA-API's encode under Linux on the Lenovo, and Rach2's encode there.

## Goal

A person in Xfce on labwc or in Sway starts OBS Studio from the desktop's menu, adds the screen as a source, and records the whole screen with its sound to a local file that plays back. On the Lenovo OBS encodes H.264 on the GPU, through VA-API, as it does under Linux on the same machine; in QEMU, which has no video encoder, it encodes with x264.

### Done, in figures

Every row is a case of a suite or of the Lenovo's native collection, so the release runs it.

* `obs`, a new suite, in QEMU on WSL, on the virgl profile the 91-1 trial used (`virtio-vga-gl`, HD Audio duplex), with the root built with `GNU_APPS=obs`, one case per desktop that offers ScreenCast, `machine.obs.xfce` and `machine.obs.sway`, in `tests/cases/machine.obs.json`:
  * OBS 30.2.3 starts from the session's own menu by its display name, `OBS Studio`, as 88-7's cases start foot, and maps its toplevel;
  * through OBS's own WebSocket server on loopback, the case loads a profile of its own: the canvas at the output's size, 30 frames a second, the Simple output mode with x264, a Matroska recording, one "Screen Capture (PipeWire)" source over the portal with portal-wlr's chooser off, and Desktop Audio on PulseAudio's sink monitor;
  * 88-6's pattern client draws its moving pattern full screen and `paplay` plays a 1 kHz tone of 10 s into the default sink;
  * OBS records 10 s; on the host, `ffprobe` reads the file: one H.264 video track and one AAC audio track, at least 270 video frames, at least 30 distinct frame hashes among them (the pattern moves), and the audio track's strongest frequency within 10 Hz of 1 kHz;
  * OBS's log names `obs_x264` and no skipped-frame share over 10%;
  * the case writes portal-wlr's chooser setting and OBS's profile for its run in the desktop user's home and puts back what it found on every exit, from a trap installed first.
* On the Lenovo, a case of the native collection, `obs`, on the release's trial boot, in Xfce on i915: the same profile at 1366x768 and 60 frames a second, with the encoder "FFmpeg VAAPI H.264" (`ffmpeg_vaapi_tex`), recording 30 s of the pattern client full screen, judged against 91-2a's figures under Linux on the same machine:
  * OBS offers the VAAPI encoder and its log names the texture path, `gpu_encode_frame`;
  * frames output at least 90% of Linux's 1819, and frames skipped for encoding lag at most 1% (Linux: 0.1%);
  * the requests the i915 driver completed on the video ring, `vcs0`, read from `i915_engine_info` before and after, rose by at least one per frame in the file, so the GPU's video engine did the encoding, not the processor;
  * the file holds an H.264 track with at least the frames OBS's log reports, read by the host after the run.

## The owner's decisions

* 2026-12-08 about 23:00, the owner's order, verbatim: "Ok, next. I completely forgot, that I also want OBS to record screen as part of this milestone. Think, how you can integrate it into the plan, research what will cost to bring it to our OS, I am OK if Zoom can't use hardware accelerated video encoding. For open source OBS, I really want hardware accelerated video encoding if our Lenovo's GPU can do that. Ground with the Internet, plan things, plan parallel split, plan how to inject into current milestone updating it, the dev log, the board without too much disturbance, review all that with Astra, then inject it. Do your best!"
* The order is the approval in advance: this addition is injected once Codex's review has answered and its findings are fixed.
* So: OBS records to a local file and streams nowhere, signs in nowhere; Zoom keeps software encoding and none of Zoom's tasks changes; the hardware encoder is VA-API H.264, the only codec the HD 4400 encodes (91-2a's `vainfo`).

## What the measurements settle

* The free i965 driver encodes. The research expected the encode shaders only in the non-free `i965-va-driver-shaders`; under Linux on the Lenovo the free `i965-va-driver` 2.4.1+dfsg1-2, the one the root installs, offered the same encode entry points and FFmpeg's `h264_vaapi` encoded 600 of 600 frames at 143.2 frames a second, against 140.4 with the non-free one (91-2a). The image therefore keeps the free driver and reads no `non-free` component. OBS's two recordings under Linux ran with the non-free driver installed; if OBS's VAAPI encoder on Rach2 fails where FFmpeg's succeeded, 91-5 runs OBS under Linux with the free driver before anything else is changed, and only a failure there brings in the non-free package, pinned by digest with `non-free` read for it alone, as 91-1 tried.
* The GPU is the only usable encoder on the Lenovo. Under Linux, 30 s at 1366x768 and 60 frames a second: VAAPI 1819 frames output, 1 of 1824 skipped, OBS at 29% of one thread; x264 1834 output but 837 of 1860 skipped, OBS at 314% of one thread and the machine 89% busy (91-2a).
* OBS's closure adds 45 packages to the root and the desktops closure, 26 MB of .debs and 94 MB installed, Qt 6 the largest part; 40 with Zoom selected (91-1).
* OBS on Rach2 in QEMU opens its window, offers the PipeWire screen source and both PulseAudio sources, and writes a readable x264 file; no system call returned `ENOSYS` (91-1). The recorded picture was black: portal-wlr never finished its buffer negotiation on virgl, retrying its allocation through the old GBM call 1,315 times with no buffer added. That is 91-4's work.
* The root's own `ffprobe` lacks the Matroska demuxer, so the cases read the file on the host, as 91-1 did; the root's FFmpeg is not changed.
* Rach2's own encode on the Lenovo, 91-2b, has not yet run; it decides how large 91-5 is.

## Design

* OBS enters through the apps layer, `vendor/gnu/apps/`, as Zoom does, so that every desktop gets it and `GNU_APPS=all`, the release's, selects it. Unlike Zoom it is a Debian package: its package is `obs.list`, `obs-studio` and `obs-plugins` at 30.2.3+dfsg-3 pinned by the desktops closure's snapshot, with Debian's desktop entry, `com.obsproject.Studio.desktop`, which puts it in each desktop's menu. 91-3 makes the layer take such a package.
* The screen comes through the portal's ScreenCast and PipeWire, the path the stack builds for Zoom; no wlroots-only capture plugin.
* The sound is PulseAudio's sink monitor, which is the desktop's own sound; the microphone, `oss_input`, may be added by the user but is not in the cases.
* The proof that the GPU encoded is the kernel's own count: `i915_engine_info` gains, for each engine, the requests submitted and completed since the driver started, read before and after the recording.

## Tasks

The measurements, 91-1 and 91-2, are filed and 91-1 is done. The rest start at once unless a block is named; each writes only files no open task owns, and a file an open task owns is changed through that task or after it closes, as said.

#### 91-1: OBS's closure and OBS on Rach2 in QEMU (done)

Recorded in [`91-1.md`](91-1.md).

#### 91-2: OBS and VA-API's encode on the Lenovo, Linux and Rach2

Files: `dev-log/91-obs/91-2.md`, `tools/lenovo/debian-ref/obs.sh`, `obsctl.py`. Label `owner-only`.

* 91-2a (done): Linux's figures.
* 91-2b: on a trial boot of the branch's head, Rach2's FFmpeg `h264_vaapi` encode with the free driver: frames, rate and every refusal of the i915 driver (kernel log, command parser, EXECBUFFER2).

Done: 91-2b recorded.

#### 91-3: OBS as a package of the apps layer

Files: `vendor/gnu/apps/obs.list`, `vendor/gnu/apps/Readme.md`, `man/man1/obs.1`, and either a recipe `vendor/gnu/apps/packages/obs.sh` or the line of `mk/gnu-desktops.mk` that forms `GNU_APPS_ALL`. Label `linux-host`.

* 91-3a: the layer takes a program Debian packages: a recipe that names the Debian package and stages nothing, if `fetch_agents.sh -l apps` and the layer's checks accept one, or `GNU_APPS_ALL` formed from the lists as well as the recipes. `mk/gnu-desktops.mk` is changed on 88-4's branch, so the second way waits for 88-4's merge; the first needs no wait and is preferred.
* 91-3b: `obs.list` with `obs-studio` and `obs-plugins` at 30.2.3+dfsg-3; the Readme's table and section for OBS; `obs(1)`.
* 91-3c: the root built with `ARCH=x86_64 GNU_APPS=obs`: OBS's libraries and plugins resolve by the root's `ldd`, its desktop entry is in `/usr/share/applications`, and `GNU_APPS=all` selects both apps.

Done: 91-3c as written.

#### 91-4: ScreenCast's buffers on virgl

Files: as 91-4a finds: `rach2/sys/drm/virtio_gpu*.c` and `rach2/sys/drm/Readme.md` for a kernel fault; the desktops' portal configuration for a configuration one. Label `linux-host`.

* 91-4a: OBS 30.2.3 in the Debian guest on the same QEMU virgl device and the 91-1 profile: the buffer type portal-wlr negotiates with OBS and allocates, from its debug log, and the GBM calls it makes; then the same on Rach2, traced, to the first call whose result differs.
* 91-4b: the fix of that difference, with a probe row that makes the allocation that failed, alone.
* 91-4c: OBS on Rach2 in QEMU records the moving pattern with a buffer type equal to the Debian guest's, the frames changing.

Done: 91-4c as written; 88-7's ScreenCast rows unchanged or better.

#### 91-5: Rach2's encode on the i915 driver, and the video ring's count

Files: `rach2/sys/drm/i915/i915_debugfs.c`, `rach2/sys/drm/i915/Readme.md`, `man/man5/debugfs.5`, and the driver's files 91-2b's refusals name (the command parser's tables, EXECBUFFER2). Blocked by 91-2.

* 91-5a: `i915_engine_info` gives each engine's requests submitted and completed since the driver started, as a line of its own, with a host row.
* 91-5b: each refusal 91-2b records fixed, as Linux 6.12's i915 behaves, until FFmpeg's `h264_vaapi` encode of 91-2a's command gives 600 of 600 frames on Rach2 on a trial boot, with the requests completed on `vcs0` read before and after. If OBS's VAAPI encoder fails on Rach2 after that with the free driver, the check of the measurements section runs before anything else.

Done: 91-5b's encode on a trial boot, with the requests per frame recorded in `91-2.md`, which fixes the native case's threshold.

#### 91-6: The obs suite

Files: `tests/graphics/obs.py`, `tests/cases/machine/obs_scenario.c`, `tests/cases/machine.obs.json`, and the `obs` suite's lines in `tests/registry`, `tests/system/suites.mk` and `tests/system/suites.md`, as 88-1c gave the stack's three. Label `linux-host`. Blocked by 88-7, whose scenario's menu and probe code it uses; it starts at once with what does not need that code.

* 91-6a: the suite's wiring and the host scenario: the boot of a root with `GNU_APPS=obs`, OBS from the menu, the profile over WebSocket, the tone, the recording, the restore trap.
* 91-6b: `obs.py`: the file read on the host, as the Done says.
* 91-6c: each case alone in QEMU, once 91-3 and 91-4 have merged.

Done: 91-6c's cases pass alone.

#### 91-7: OBS on the Lenovo

Files: new `tests/native/obs.sh`, and its line in `tests/native/gpu.cases` and paragraph in `tests/native/Readme.md`, which 90-4 changes, so those two wait for 90-4 to close.

* 91-7a: `obs.sh`: the Done's Lenovo case, its thresholds from 91-2a and 91-5's requests per frame, the profile and the chooser setting put back on every exit, no sound played, volume at `mixer vol 1`.
* 91-7b, last, on a trial boot of the branch's head, after 90-4 has closed: its line in `gpu.cases`, its paragraph, and the case alone through `etude run native -- obs`, announced ten minutes before.

Done: 91-7b's case passes.

#### 91-8: OBS in the manual

Files: `man/programs.md` and the aliases its generator needs. Blocked by 90-5, which changes the generator, and by 91-3.

* 91-8a: `man/programs.md` regenerated with the apps layer's lists, every command OBS installs resolving to `obs(1)` or an alias of it, as 90-5c checks.

Done: 91-8a as written.

## Waits and order

* Ready now: 91-2 (its 91-2b), 91-3, 91-4, 91-6 for its writing, 91-7 for its writing.
* Blocked on GitHub: 91-5 by 91-2; 91-6 by 88-7; 91-7 by 91-5, 91-6 and 90-4; 91-8 by 90-5 and 91-3.
* The board keeps the stack's present critical path first, 88-3, 88-4, 88-7, 90-3 and 90-4, then 91-2, 91-3, 91-4, 91-5, 91-6, 91-7 and 91-8. The Lenovo serves 91-2b on the next free lock; it shares a trial boot with 88-9b or 89-7's Lenovo step when both are ready, as the `machine` skill allows.

## Checkpoint

`ARCH=x86_64 tests/run obs` in QEMU on WSL with `RACH2_CASES=machine.obs.xfce`, and a trial boot on the Lenovo with `obs.sh`, since 91 changes the i915 driver.

Not yet run.
