# 91 OBS: the plan

The fourth milestone of the stack on `milestone/88-desktops`, added on 2026-12-08 by the owner's order and released with the stack, GitHub milestone 28. Drafted at 23:20 UTC+6 and revised at 23:36 and 23:50 after Codex's two reviews (`build/flow/manager/review-91/answer1.md` and `answer2.md` on the Mac). The stack's plan, [`../88-desktops/plan.md`](../88-desktops/plan.md), holds the desktops, the session, ScreenCast and the apps layer this milestone builds on; this file holds 91's goal, decisions, tasks and checkpoint. What it relies on was measured first: [`91-1.md`](91-1.md), OBS's closure and OBS on Rach2 in QEMU, and `91-2.md`, OBS and VA-API's encode under Linux on the Lenovo, and Rach2's encode there (on `task/5926` until that task merges).

## Goal

A person in Xfce on labwc or in Sway starts OBS Studio from the desktop's menu, adds the screen as a source, and records the whole screen with its sound to a local file that plays back. On the Lenovo OBS encodes H.264 on the GPU, through VA-API, as it does under Linux on the same machine; in QEMU, which has no video encoder, it encodes with x264.

### Done, in figures

Every row is a case of a suite or of the Lenovo's native collection, so the release runs it.

* `obs`, a new suite, in QEMU on WSL under KVM, on the virgl profile 91-1 used (`virtio-vga-gl`, four virtual CPUs, HD Audio duplex), on a root built with `GNU_APPS=obs`, one case per desktop that offers ScreenCast, `machine.obs.xfce` and `machine.obs.sway`, in `tests/cases/machine.obs.json`:
  * OBS 30.2.3 starts from the session's own menu by its display name, `OBS Studio`, as 88-7's cases start foot, with an empty profile and scene;
  * through OBS's own WebSocket server on loopback, in that same launch, the case sets the canvas to the output's size at 30 frames a second, the Simple output mode with x264 into Matroska, adds a "Screen Capture (PipeWire)" source of the monitor, with portal-wlr's chooser off, and Desktop Audio on PulseAudio's sink monitor, and waits until the source has the output's size;
  * 88-6's pattern client draws its moving pattern full screen and `paplay` plays a 1 kHz tone of 8 s at -12 dBFS into the default sink;
  * OBS records 10 s; on the host the file is decoded: one H.264 video track at the output's size and one AAC audio track; the pattern client, run with the position marks 91-6 adds to it (a distinct mark in each corner and at the centre, the default drawing unchanged for 88-7 and 90-4), is decoded from each frame with a tolerance for NV12 and H.264's loss: every mark found in its own place, so a flipped, cropped or scaled capture fails, and the step advancing, with at least as many distinct steps and frames as the threshold 91-4c fixes from a recording whose steps were verified to advance (90% of that recording's figures); the audio track's strongest frequency is within 10 Hz of 1 kHz, its level within 6 dB of the tone's, for at least 7 s;
  * the case writes portal-wlr's chooser setting and OBS's profile for its run in the desktop user's home and puts back what it found on every exit, from a trap installed first.
* On the Lenovo, a case of the native collection, `obs`, on the release's trial boot, in Xfce on i915, with 91-2a's profile under Linux: the Advanced output mode, encoder `ffmpeg_vaapi_tex` ("FFmpeg VAAPI H.264"), NV12, CBR at 6000 kb/s, a 2 s keyframe interval, a canvas of 1366x768 at 60 frames a second, Matroska, recording 30 s of the pattern client full screen, and a private PulseAudio null sink, which plays nothing aloud, carrying the same tone into Desktop Audio:
  * the encoder the recording output used, as OBS's log names it when the recording starts, is `ffmpeg_vaapi_tex`, and its profiler has `gpu_encode_frame` entries; the encoders OBS lists at its start are not judged;
  * OBS's own counters: frames output at least 90% of Linux's 1819, frames skipped for encoding lag at most 1% (Linux: 1 of 1824);
  * the file, decoded on the Lenovo by a decoder the case stages privately against the root's Debian video libraries: an H.264 track of at least 90% of the 1818 frames Linux's file held, at 1364x768 as OBS writes it from a 1366x768 canvas, the pattern's step advancing as in QEMU, and the tone in the audio track as in QEMU; the case's own exit is the verdict, so nothing is judged after `etude` removes its workspace;
  * the requests the i915 driver completed on the video ring, `vcs0`, rose during the recording by at least the threshold 91-5 derives, from the same recording with x264 as the control, so the GPU's video engine did the encoding.
* If 91-5 finds hardware encoding impossible on Rach2 and qualifies an x264 profile instead (91-5e), the same Lenovo case runs with that profile: the recording output's encoder `obs_x264`, frames output and skipped within the figures that profile gave under Linux on the Lenovo, the picture and the tone decoded as above, and no `vcs0` row; its log says why.

## The owner's decisions

* 2026-12-08 about 23:00, the owner's order, verbatim: "Ok, next. I completely forgot, that I also want OBS to record screen as part of this milestone. Think, how you can integrate it into the plan, research what will cost to bring it to our OS, I am OK if Zoom can't use hardware accelerated video encoding. For open source OBS, I really want hardware accelerated video encoding if our Lenovo's GPU can do that. Ground with the Internet, plan things, plan parallel split, plan how to inject into current milestone updating it, the dev log, the board without too much disturbance, review all that with Astra, then inject it. Do your best!"
* The order is the approval in advance: this addition is injected once Codex's review has answered and its findings are fixed.
* So: OBS records to a local file and streams nowhere, signs in nowhere; Zoom keeps software encoding and none of Zoom's tasks changes; the hardware encoder is VA-API H.264, the codec chosen for OBS among the two the HD 4400 encodes, H.264 and MPEG-2 (91-2a's `vainfo`).

## What the measurements settle

* The free i965 driver encodes with FFmpeg. The research expected the encode shaders only in the non-free `i965-va-driver-shaders`; under Linux on the Lenovo the free `i965-va-driver` 2.4.1+dfsg1-2, the one the root installs, offered the same encode entry points and FFmpeg's `h264_vaapi` encoded 600 of 600 frames at 143.2 frames a second, against 140.4 with the non-free one (91-2a). OBS's two recordings under Linux ran with the non-free driver, so OBS with the free driver is not yet measured; 91-5 settles it, as its task says, before the image's driver is decided.
* The GPU is the only usable encoder on the Lenovo at the reference profile. Under Linux, 30 s at 1366x768 and 60 frames a second: VAAPI 1819 frames output, 1 of 1824 skipped, OBS at 29% of one thread; x264 1834 output but 837 of 1860 skipped, OBS at 314% of one thread and the machine 89% busy (91-2a).
* OBS's closure adds 45 packages to the root and the desktops closure, 26 MB of .debs and 94 MB installed, Qt 6 the largest part; 40 with Zoom selected (91-1).
* OBS on Rach2 in QEMU opens its window, offers the PipeWire screen source and both PulseAudio sources, and writes a readable x264 file; no system call returned `ENOSYS` (91-1). The recorded picture was black: portal-wlr never finished its buffer negotiation on virgl, retrying its allocation through the old GBM call 1,315 times with no buffer added. `../88-desktops/upstream.md` records the same loop in Debian's guest on virgl with a consumer that offers DMA-BUF: portal-wlr 0.7.1 fixates to the modifier GBM reports for its fallback buffer, LINEAR, which the consumer did not offer. A freshly added source also stayed at zero size in 91-1 until OBS was started again. That is 91-4's work.
* Rach2's own `ffmpeg` and `ffprobe`, built from `vendor/gnu/ports/ffmpeg.sh` with `--disable-everything`, have no `lavfi`, `hwupload`, `h264_vaapi`, H.264 decoder or Matroska demuxer; the measurements and cases stage Debian's pinned FFmpeg privately where they need one, and the root's FFmpeg is not changed.

## Design

* OBS enters through the apps layer, `vendor/gnu/apps/`, as Zoom does, so that every desktop gets it and `GNU_APPS=all`, the release's, selects it. Unlike Zoom it is a Debian package and has no vendor file to fetch: its package is the list `obs.list`, `obs-studio` and `obs-plugins` at 30.2.3+dfsg-3, with Debian's desktop entry, `com.obsproject.Studio.desktop`, which puts it in each desktop's menu. Its recipe, `packages/obs.sh`, names its Debian packages in `DEBIAN` and stages nothing; `fetch_agents.sh`, which refused an empty `FILES` or `NOTICES`, takes such a recipe and checks that `obs.list` pins those packages at `VERSION`. So `GNU_APPS_ALL`, the stamps and the install stay as they are, and nothing changes `mk/gnu-desktops.mk`, which 88-4 has changed on its branch.
* The screen comes through the portal's ScreenCast and PipeWire, the path the stack builds for Zoom; no wlroots-only capture plugin.
* The sound is PulseAudio's sink monitor, the desktop's own sound; the cases feed it a tone through a sink that plays nothing aloud on the Lenovo.
* The proof that the GPU encoded is the kernel's own count: the i915 driver counts, for each engine, the requests submitted and retired since it started, and `i915_engine_info` prints the counts; a case reads them before and after its recording.
* If hardware encoding proves impossible on Rach2, 91-5 records the cause with its evidence, and the Lenovo case falls back to an x264 profile 91-5 qualifies under Linux on the same machine (a lower rate or preset at which x264 skips at most 1%), so the owner's goal is met in the best way the machine allows and the report says why.

## Tasks

The measurements, 91-1 and 91-2, came first; 91-1 is done. Each task writes only files no open task owns; a file an open task owns is changed through that task, or after it closes, as said. A task whose writing needs no other task's code carries no block on GitHub, so that `next` offers it at once; when only its runs remain and they wait for another task, its worker hands it back marked blocked by that task, as 88-7 and 90-5 did.

#### 91-1: OBS's closure and OBS on Rach2 in QEMU (done)

Recorded in [`91-1.md`](91-1.md).

#### 91-2: OBS and VA-API's encode on the Lenovo, Linux and Rach2

Files: `dev-log/91-obs/91-2.md`, `tools/lenovo/debian-ref/obs.sh`, `obsctl.py`. Label `owner-only`.

* 91-2a (done): Linux's figures.
* 91-2b: on a trial boot of the branch's head, a boot of its own since it uses the GPU, 91-2a's FFmpeg command unchanged, with Debian's pinned FFmpeg 7.1.5 and its libraries staged privately in RAM and the root's free `i965-va-driver`: frames, rate, and every refusal of the i915 driver (kernel log, command parser, EXECBUFFER2).

Done: 91-2b recorded.

#### 91-3: OBS as a package of the apps layer

Files: `vendor/gnu/apps/packages/obs.sh`, `vendor/gnu/apps/obs.list`, `vendor/gnu/apps/Readme.md`, `vendor/gnu/agents/fetch_agents.sh` and `vendor/gnu/agents/Readme.md` where they take a recipe that stages nothing, `vendor/gnu/install_root.sh` only if an empty stage needs it, and `man/man1/obs.1`. Not `mk/gnu-desktops.mk`, which 88-4 owns until it closes, nor `vendor/gnu/apps/commands`, which 90-5 has made on its branch; OBS's commands go there in 91-8. Label `linux-host`.

* 91-3a: the layer takes a recipe that names its Debian packages and stages nothing: selected by name and by `all`, its list checked against `VERSION`, its closure taken, nothing installed under `/opt`.
* 91-3b: `obs.sh` and `obs.list` with `obs-studio` and `obs-plugins` at 30.2.3+dfsg-3; the Readme's table and a section for OBS; `obs(1)`, with the Lenovo's profile of the Done as its example of hardware encoding.
* 91-3c: two roots built: `ARCH=x86_64 GNU_APPS=obs`, where OBS's libraries and plugins resolve by the root's `ldd`, its desktop entry is in `/usr/share/applications` and Zoom is absent, and `GNU_APPS=all`, which holds both OBS and Zoom.

Done: 91-3c as written.

#### 91-4: ScreenCast's buffers on virgl

Files: as 91-4a finds: for portal-wlr's fault, a patched xdg-desktop-portal-wlr built as a port of the GNU layer, its lines in the desktops closure's build, and `dev-log/91-obs/upstream.md` with its index line; for a kernel fault, `rach2/sys/drm/virtio_gpu*.c` and `rach2/sys/drm/Readme.md`. A change to the desktops' portal configuration, which 88-4 owns, goes to 88-4 as a subtask. Label `linux-host`.

* 91-4a: OBS 30.2.3 in the Debian guest on the same QEMU virgl profile, under KVM, with an empty scene and the source added in that launch: whether it gets frames and the buffer type portal-wlr negotiates and allocates, from its debug log. Then the same on Rach2, traced.
* 91-4b: if both fail as `upstream.md` records, portal-wlr is patched to fixate to the modifier the consumer offered, built into the image and recorded upstream; if only Rach2 fails, the first call whose result differs is fixed, as Linux behaves, with a probe row that makes it alone. The source that stays at zero size when first added is traced to its cause in the same way and fixed where it lies.
* 91-4c: OBS on Rach2 in QEMU, source added in a fresh launch, records 10 s of the moving pattern, its step decoded on the host from each frame and verified to advance; the same in the Debian guest, with the fixed portal-wlr if 91-4b patched it; the frames and distinct steps of both recordings and the active x264 encoder's skipped share go in `91-1.md`, and the Debian guest's fix the `obs` suite's threshold. 88-6's consumer still gets frames.
* 91-4d: in the Debian guest, which buffer types Zoom 7.2.5's PipeWire input offers when it shares the screen, if 90-2d's answer lets Zoom join the test meeting, so that 90-3's share case knows whether it needs 91-4b.

Done: 91-4c as written. 88-7's rows are proved again at the checkpoint, not here.

#### 91-5: Rach2's encode on the i915 driver, the video ring's count and the driver's choice

Files: `rach2/sys/drm/i915/i915_request.c` (submission and retirement), the engine's state where the counts live, `rach2/sys/drm/i915/i915_debugfs.c`, the i915 host test that covers them, `rach2/sys/drm/i915/Readme.md`, `man/man5/debugfs.5`, and the driver's files 91-2b's refusals name (the command parser's tables, EXECBUFFER2). For the conditional driver change: `vendor/gnu/debian/va.list`, `vendor/gnu/debian/fetch_debs.sh` and the licence notes of the Debian layer's Readme. Blocked by 91-2; its OBS recordings need 91-3 merged.

* 91-5a: each engine's requests submitted and retired since the driver started, counted where a request is submitted and where it retires successfully, and printed by `i915_engine_info` as a line of their own, with a host row.
* 91-5b: each refusal 91-2b records fixed, as Linux 6.12's i915 behaves, until 91-2a's FFmpeg command gives 600 of 600 frames on Rach2 on a trial boot.
* 91-5c: on a trial boot, OBS with the Lenovo's profile of the Done records 30 s with `ffmpeg_vaapi_tex` and 30 s with x264, nothing else using the video ring, the `vcs0` counts read just before and after each recording; the threshold the native case uses is set below the VAAPI recording's rise and above the x264 control's, and both are written in `91-2.md`.
* 91-5d: if OBS's VAAPI encoder fails on Rach2 with the free driver, the same profile under Linux on the Lenovo with the free driver, in a Debian boot of its own. Only if Linux fails there and succeeds with the non-free driver does the image change: `i965-va-driver-shaders` in place of the free package in `va.list`, pinned by digest, the `non-free` component read for that one package as 91-1 tried, the licence noted, and kept only once OBS's VAAPI recording succeeds on Rach2 with it on a trial boot; the existing `video/decode` cases prove it at the checkpoint and the release, not in this task.
* 91-5e: if hardware encoding cannot work on Rach2, the cause with its evidence in `91-2.md`, and an x264 profile qualified under Linux on the Lenovo at which x264 skips at most 1%, for the Lenovo case.

Done: 91-5c's figures in `91-2.md`, or 91-5e's.

#### 91-6: The obs suite

Files: `tests/graphics/obs.py`, `tests/cases/machine/obs_scenario.c`, `tests/cases/machine.obs.json`, the position marks in `tests/graphics/screencast/pattern.c` and `pattern.h` behind an option of the client, its default drawing and decoding unchanged, the `obs` suite's lines in `tests/registry`, `tests/system/suites.mk` and `tests/system/suites.md`, its scenario in the top-level `Makefile`'s list beside `desktops_scenario` and `zoom_scenario`, and its line in `tools/ci/kvm-suites`, as 88-1c wired the stack's three. Label `linux-host`. No block on GitHub; it uses 88-7's menu and probe code once 88-7 has merged, and its runs need 91-3 and 91-4 merged.

* 91-6a: the wiring, with the suite's root built with `GNU_APPS=obs`, and the host scenario: the boot, OBS from the menu, the profile and source over WebSocket in one launch, the tone, the recording, the restore trap.
* 91-6b: the client's position marks and their tolerant decoder, and `obs.py`: the decode on the host, the marks and the step in each frame, the tone's frequency, level and length.
* 91-6c: each case alone in QEMU, once 88-7, 91-3 and 91-4 have merged.

Done: 91-6c's cases pass alone.

#### 91-7: OBS on the Lenovo

Files: new `tests/native/obs.sh` and the decoder it stages, and its line in `tests/native/gpu.cases` and paragraph in `tests/native/Readme.md`, which 90-4 changes, so those two wait for 90-4 to close. No block on GitHub for its writing; its run needs 91-3, 91-5 and 90-4 closed.

* 91-7a: `obs.sh`: the Done's Lenovo case, its thresholds from 91-2a and 91-5c (or 91-5e's x264 profile), the private sink, the decode and judgement on the Lenovo with the case's exit as the verdict, the profile and the chooser setting put back on every exit, no sound played aloud, volume at `mixer vol 1`.
* 91-7b, last, on a trial boot of the branch's head: its line in `gpu.cases`, its paragraph, and the case alone through `etude run native -- obs`, announced ten minutes before.

Done: 91-7b's case passes.

#### 91-8: OBS in the manual

Files: `man/programs.md`, `vendor/gnu/apps/commands`, the generator `man/programs.sh` where a recipe that stages nothing needs it, and the aliases. Blocked by 90-5, which changes the generator, and by 91-3.

* 91-8a: OBS's commands added to `vendor/gnu/apps/commands`; the generator lists an app whose recipe stages nothing; `man/programs.md` regenerated; each command OBS installs, compared against the `GNU_APPS=obs` image's additions, resolves to `obs(1)` or an alias of it.

Done: 91-8a as written.

## Waits and order

* Filed before the review answered, so that idle loops started: 91-3 and 91-4; the review's additions to them are subtasks under their cards.
* Offered at once: 91-2 (its 91-2b), 91-3, 91-4, 91-6 and 91-7 for their writing.
* Blocked on GitHub: 91-5 by 91-2; 91-8 by 90-5 and 91-3. 91-6 and 91-7 are marked blocked by their workers when only their runs remain.
* The board keeps the stack's present critical path first, 88-4, 88-7, 90-2, 90-3 and 90-4, then 91-4, 91-2, 91-3, 91-5, 91-6, 91-7 and 91-8. 91-2b and 91-5's boots use the GPU, so each has a boot of its own under the lock.

## Checkpoint

`RACH2_QEMU_ACCEL=kvm ARCH=x86_64 RACH2_CASES=machine.obs.xfce tests/run obs` in QEMU on WSL, since the WSL runner sets TCG unless told, and a trial boot on the Lenovo with `obs.sh`, since 91 changes the i915 driver.

The QEMU half passed at 93ac740f33, on 9 December after the Zoom checkpoint (from 03:31, UTC+6): 9 of 9 (session, menu, setup, record, restore, tracks, marks, steps, tone); `run: result: all 1 suites passed`.

The Lenovo half passed at 1f11b43b1d, on 9 December at 06:26 (UTC+6), in the user test's Lenovo boot (#5956), after `desktops/xfce`: the native case `obs`, `obs.sh vaapi 956`. OBS recorded with `ffmpeg_vaapi_tex`, GPU encoding in the profiler; 1818 frames output, 1 of 1824 skipped for encoding lag (Linux: 1819 output); the capture negotiated BGRx 1366x768 with the Y-tiled modifier; the file, 22,939,624 bytes, decoded as H.264 1364x768, 1817 frames, every one the pattern's, 1782 new pictures, none backward, and AAC at 48000 Hz for 30.29 s with the tone, 7.98 s at 1000.2 Hz, -11.8 dBFS; the video ring retired 1837 requests, at least 956. `obs: result: vaapi: pass`.
