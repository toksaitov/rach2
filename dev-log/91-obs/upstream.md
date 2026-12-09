# Upstream faults of milestone 91

The format and index are in [dev-log/upstream.md](../upstream.md).

## OBS leaves a WebSocket ScreenCast source at zero size

* Project: OBS Studio 30.2.3, Debian's `30.2.3+dfsg-3`, with obs-websocket 5.5.2.
* Fails: a regular WebSocket `CreateInput` registers the ScreenCast request's GDBus reply callback on a thread-default GLib main context that the WebSocket worker does not dispatch. The source stays at zero width and height after the portal accepts its session. `portal_signal_subscribe` registers the callback in `plugins/linux-pipewire/portal.c`. Its callback in `plugins/linux-pipewire/screencast-portal.c` should send `SelectSources`.
* Found: the testing PC under KVM, first in the Rach2 trial of [91-1](91-1.md) and then in the Debian 13 guest with the rebuilt portal-wlr.
* Reproduction: start OBS with an empty scene in Xfce on labwc, send a regular `CreateInput` for `pipewire-screen-capture-source`, and read its size with `GetSceneItemTransform`. Trace the session bus through the successful `CreateSession` response.
* Evidence: [91-4](91-4.md#adding-a-source-through-obss-websocket) records the subscription contexts and the calls made by both forms of `CreateInput`.
* Rach2: send `CreateInput` in a one-request `SerialFrame` batch. It runs on OBS's graphics thread, where GDBus uses the default GLib main context.
* Status: unreported.
* Next: check the regular request with a current OBS build before reporting the fault.

## wlroots 0.18 commits a frame that llvmpipe has not finished drawing

* Project: wlroots 0.18.2, Debian's `0.18.2-3`, as labwc 0.8.3 (`0.8.3-1`) and Sway run it, with Mesa 25.0.7 (`25.0.7-2+deb13u1`).
* Fails: wlroots' GLES2 renderer ends a frame with `glFlush` alone (`render/gles2/pass.c:39`) and its DRM backend commits the buffer with no in-fence (`atomic_connector_add` in `backend/drm/atomic.c`), so it relies on the buffer's implicit fence. llvmpipe puts none on the dma-buf, and its threads are still drawing after `glFlush`, so the commit goes out before the frame is drawn. A display that reads memory at each refresh shows the rest one refresh late; QEMU's 2D virtio-gpu copies the frame to the host at the commit, and the screen keeps tiles of the frame before until the next commit. wlroots refuses a software EGL device unless `WLR_RENDERER_ALLOW_SOFTWARE` is set (`render/egl.c:315-323`), but here it does not see one: on a virtio_gpu render node without 3D, Mesa's EGL device platform falls back to kms_swrast on that node (`src/egl/drivers/dri2/platform_device.c:288-296`), and labwc logged `NEEDS EXTENSION: falling back to kms_swrast` and drew with GLES2 on llvmpipe without the variable.
* Found: 2026-12-09, on the testing PC under KVM, in the stack's user test in QEMU (#5955, U3 and U9) and its card #5960: Xfce on labwc on QEMU 10.2.1's `virtio-vga` showed stale frames and black blocks until the pointer moved.
* Reproduction: boot the `desktops` suite's root on `virtio-vga`, without `-gl`, under KVM with four processors. In the Xfce session, run a client that maps a full-screen toplevel and, twelve times, commits one solid colour in a shared-memory buffer and waits for its frame callback; read the screen with QMP's `screendump` a second after each. With GLES2, all 12 colours were on the screen only in their first tiles at the top left: 809,248 to all 982,720 of the pixels read below the panel kept the colour before. Weston's GL renderer on the same llvmpipe, which presents through `eglSwapBuffers`, showed all 12 whole.
* Evidence: the counts on #5960; the client and the screen dumps were scratch and are not kept.
* Rach2: `rach2-session` gives wlroots `WLR_RENDERER=pixman` on a virtio-gpu that took no `VIRTIO_GPU_F_VIRGL`, and Weston keeps GL; with it all 12 colours were whole.
* Status: unreported.
* Next: run the reproduction with the current wlroots release; if it still commits before llvmpipe has drawn, report it with these traces. A sync file that llvmpipe exports waits for its threads (`lp_fence_get_fd` in `src/gallium/drivers/llvmpipe/lp_fence.c`), so an in-fence from the renderer would close it.

## xfce4-panel leaves its external plugins over a window that opens full screen

* Project: xfce4-panel 4.20.4, Debian's `4.20.4-1`, with libxfce4windowing 4.20.2 (`4.20.2-1`), under labwc 0.8.3 (`0.8.3-1`).
* Fails: on Wayland the wrapper that runs an external plugin puts the plugin's window on the layer-shell overlay layer (`wrapper/wrapper-plug-wayland.c:199`, in `wrapper_plug_wayland_init`), which a compositor draws above a full-screen window, and moves it to the top layer, which labwc hides under one, only from a `state-changed` signal of the active window whose mask has the full-screen bit (`wrapper_plug_wayland_window_state_changed`, lines 120-138). When the active window changes, `wrapper_plug_wayland_active_window_changed` (lines 141-158) connects to the new window's signal without reading its state. libxfce4windowing emits a new toplevel's `state-changed`, full screen and activated together, from its first `state` event (`toplevel_state`, `libxfce4windowing/xfw-window-wayland.c:542-589`), and makes it the active window only at its first `done` (`toplevel_done`, lines 643-661), so the wrapper connects after the full-screen change has passed, and every external plugin stays over a window that opens full screen. By the same code a switch to a window that was already full screen leaves them over it too. xfce4-panel's master has the same wrapper logic (`wrapper/wrapper-plug-wayland.c:195`).
* Found: 2026-12-09, on the testing PC in QEMU with `virtio-vga-gl`, in the stack's user test (#5955, U7) and its card #5964: with 0 A.D. full screen in Xfce on labwc, the Whisker Menu's button, the PulseAudio plugin's icon and the action button stayed drawn over it, while the internal plugins hid with the panel.
* Reproduction: in Xfce on labwc, with the default panel's external plugins, start a program that opens full screen, such as 0 A.D. from the menu, and read the screen with grim. The switch to a window already full screen follows from the code and has not been run.
* Evidence: the user test's picture `F4-panel-buttons-over-fullscreen.png`, kept under `build/user-test/1/qemu/` of the clone that ran the test and not in the repository; the sources cited above.
* Rach2: `vendor/gnu/desktops/xfce/root/etc/xdg/rach2-xfce/xfce4/panel/default.xml` sets `/force-all-internal`, which xfce4-panel reads after its migrate helper has copied the default into xfconf (`panel/panel-application.c:208-223`), so every plugin runs in the panel's process and draws in the panel's surface, which labwc hides under a full-screen window.
* Status: unreported.
* Next: search xfce4-panel's issues for a report and run the reproduction with the current release. A fix sets the layer from `xfw_window_is_fullscreen` of the new active window in `wrapper_plug_wayland_active_window_changed`.

## Debian's OBS frees a V4L2 scan's list twice when /dev/v4l/by-path is missing

* Project: OBS Studio 30.2.3, Debian's `30.2.3+dfsg-3`, whose `debian/patches/linux-v4l2-Save-device-by-id-or-path.patch` adds the scan. The patch comes from OBS's pull request 6493, which OBS closed without merging; OBS's master has no such scan, and Debian's `33.0.3+ds-1` no longer carries the patch.
* Fails: `v4l2_device_add_devices_from` in `plugins/linux-v4l2/v4l2-input.c` leaves `namelist` (line 415) unset when `scandir` (line 430) fails, and frees it all the same (line 512). `v4l2_device_list` calls it for `/dev/v4l/by-id/`, `/dev/v4l/by-path/` and `/dev/` in turn (lines 576-581). When by-path is missing, the second call's `namelist` holds what the first call left in the same stack slot, the list it has freed, and glibc aborts with `free(): double free detected in tcache 2`. The `DEVICE_OTHER` pass also reads `current_device->next` from `first_device` (lines 455-457) with no check that an earlier pass found a device, a null dereference when neither by-id nor by-path lists one.
* Found: 2026-12-09, on the testing PC in QEMU with `virtio-vga-gl` and the emulated UVC camera, in the stack's user test (#5955, U8) and its card #5965: OBS closed at once when the user added "Video Capture Device (V4L2)" or opened its properties. Rach2 put USB devices under `/sys/devices/usb`, with no PCI function above them, so udev's `path_id` gave the camera no `ID_PATH` and udev made no `/dev/v4l/by-path`.
* Reproduction: in Xfce, add a "Video Capture Device (V4L2)" source to OBS with a camera that has a `/dev/v4l/by-id` link and no `/dev/v4l/by-path`, or open its properties. On Linux the second condition needs the by-path directory removed by hand; that has not been run.
* Evidence: OBS's log on #5965, which names the camera at `/dev/v4l/by-id/usb-Rach2_Rach2_uvcredir_camera_0001-video-index0` and then aborts with exit 134; the source as sources.debian.org serves `30.2.3+dfsg-3` with its patches applied.
* Rach2: each USB device's directory in sysfs lies in its controller's PCI function's, as on Linux, so `path_id` gives the camera an `ID_PATH` and udev makes its by-path link, and all three scans find their directory (the commit that puts each USB device's sysfs directory in its controller's PCI function's; `man/man5/sysfs.5`).
* Status: unreported.
* Next: search Debian's bug tracker for obs-studio in trixie, then report it there with the lines above. A fix sets `namelist` to NULL and frees it only when `scandir` returned 0 or more, and starts the `DEVICE_OTHER` walk only when the list has a device.

## xdg-desktop-portal-wlr's default chooser shows nothing on a screen of one output

* Project: xdg-desktop-portal-wlr 0.7.1, Debian's `0.7.1-2`, from `xdg-desktop-portal-wlr_0.7.1.orig.tar.xz` with SHA-256 `209a73a6973f749425596bd242e9d4064177562975ef4d535697eb6788fa252c` (`vendor/gnu/portal-wlr/sources.txt`), running slurp 1.5.0, Debian's `1.5.0-1`.
* Fails: the chooser command portal-wlr runs by default, and gives as its manual's example, `slurp -f %o -or` (`src/screencast/wlr_screencast.c:511`, `xdg-desktop-portal-wlr.5.scd:32`), shows nothing a user can see on a screen of one output, so a request to share the screen looks as if it waits for ever, while the next click anywhere shares the output and Esc cancels. slurp draws with cairo's SOURCE operator throughout (`render.c:33`): the background, then each output's box in the choice colour (`render.c:44`), then the selection in the selection colour (`render.c:65`) and a border 2 pixels wide centred on the selection's edge (`render.c:70`). With `-o` and `-r` the selection is the output box under the pointer, taken as soon as the pointer enters (`pointer_handle_enter`, `main.c:129-150`), and the selection colour is transparent by default (`SELECTION_COLOR`, `main.c:19`). So on one output the whole surface is transparent but for one row of pixels at the screen's edges, which a dark edge hides. An opaque `-b` changes nothing, since the output's box covers the background.
* Found: 2026-12-09, in the stack's user test (#5955, U10 and U11) on the Lenovo, in Xfce on labwc 0.8.3 on i915, and its card #5978; reproduced the same day on the testing PC under KVM, on the 2D `virtio-vga` with labwc's pixman renderer.
* Reproduction: in Xfce on labwc with one output, run `slurp -f %o -or` as the desktop user and read the screen with QMP's `screendump`: it is the desktop's frame but for a black line one pixel wide along the screen's edges, which shows only across the panel. slurp's buffer, read through `/proc/PID/mem` of slurp and of labwc alike, holds transparent pixels everywhere but the border's opaque black.
* Evidence: the slurp trace and the Lenovo's frame CRCs on #5978; the screen dumps of the reproduction were scratch and are not kept.
* Rach2: the desktops' portal-wlr configurations, `vendor/gnu/desktops/xfce/root/etc/xdg/xdg-desktop-portal-wlr/XFCE` and `vendor/gnu/desktops/sway/root/etc/xdg/xdg-desktop-portal-wlr/sway`, give slurp a translucent blue selection colour, a blue border 6 pixels wide and a darker choice colour for the outputs not under the pointer, `-B 00000066 -s 3584e466 -c 3584e4ff -w 6`; Sway's takes slurp's own white veil as the choice colour, `-B ffffff40`, since Sway gives slurp's surface the pointer only at its first motion and a dark veil does not show on Sway's black background. With them the screen is tinted blue at once in Xfce, and veiled at once and tinted blue at the first motion in Sway; a click shares the output, and the portal's `Start` returns its stream (the commit that gives the screen sharing chooser a blue tint and border, and the one that gives Sway's chooser a white veil).
* Status: unreported.
* Next: check portal-wlr's and slurp's current defaults; a report to portal-wlr would ask for a default chooser whose selection shows, or a prompt in words.

## Mesa 26.2.4 under virglrenderer locks a mutex that QEMU's main thread already holds

* Project: Mesa 26.2.4, Ubuntu's `26.2.4-1ubuntu1~26.04.1` (`mesa-libgallium`, build ID `7b7c0e20c2d9f8662e88624599f9809060854c90`), its d3d12 driver under `GALLIUM_DRIVER=d3d12` and `MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA`, called from virglrenderer 1.2.0 in QEMU 10.2.1's `virtio-vga-gl`.
* Fails: QEMU's main thread, which runs virglrenderer, waits for ever in `pthread_mutex_lock` on a normal mutex whose `__owner` is that same thread, twelve frames inside `libgallium-26.2.4-1ubuntu1~26.04.1.so`. It was entered from `do_readpixels` (`src/vrend/vrend_renderer.c:9674`, a 128x128 `GL_BGRA`/`GL_UNSIGNED_BYTE` read under `vrend_decode_copy_transfer3d`) in Rach2's guest and from `vrend_fill_sysval_uniform_block` (`vrend_renderer.c:5560`, under `vrend_draw_vbo`) in Debian's; the four innermost Mesa frames are at the same offsets in both. Every other thread waits on a condition variable, so nothing releases the lock. QEMU then answers no QMP command and the guest's GL stops; the file and function inside Mesa are missing, since Ubuntu's debuginfod has no symbols for this build.
* Found: 2026-12-09, on the testing PC (WSL2, NVIDIA RTX 4080 SUPER), in milestone 91's release run: every dEQP case of the `virgl` suite stopped at its gap bound after its first line, alone as in the full run, once `apt-get full-upgrade` had moved the host from Mesa 26.0.8 to 26.2.4 on 2026-12-03.
* Reproduction: `sh tests/graphics/runners/debian.sh deqp -p virgl -c 8 OUT -v 1.4.1.1 -e 2 -s 1 -l /tmp/deqp-gles-virgl.txt.gz gles2` under `RACH2_QEMU_ACCEL=kvm` hangs within seconds of dEQP's start; `gdb -p QEMU -batch -ex 'thread 1' -ex bt` shows the stack. The same run with Ubuntu's Mesa 26.0.3 libraries (`mesa-libgallium`, `libegl-mesa0`, `libgbm1`) in QEMU's `LD_LIBRARY_PATH` and `GBM_BACKENDS_PATH` finished its 8,583 cases with each result as `tests/graphics/ref/virgl-wsl/deqp/gles2.csv.gz` gives it.
* Evidence: the stacks and the mutex's state on issue 6000.
* Rach2: nothing in Rach2; the testing host's QEMU must draw with a Mesa without the fault (issue 6005).
* Status: unreported.
* Next: get symbols for the frames, from a build of 26.2.4 with debug information or Ubuntu's `mesa-libgallium-dbgsym` of this exact build, run the reproduction with Mesa's current release, and search Mesa's issues for a recursive lock in d3d12's transfer path before reporting it.

## OBS draws a screen cast's DMA-BUF after giving it back to PipeWire

* Project: OBS Studio 30.2.3, Debian's `30.2.3+dfsg-3`, its `linux-pipewire` plugin, reading xdg-desktop-portal-wlr 0.7.1, Debian's `0.7.1-2` rebuilt with `vendor/gnu/portal-wlr/fixate-offered-modifier.patch`. The plugin's `pipewire.c` is the same in 32.0.1, 33.0.3 and master (d6101e1a8a), whose last change to it is c11253bb08 of 2025-08-22.
* Fails: the screen source makes its texture from a DMA-BUF and gives the buffer back to the producer before its graphics thread draws that texture. `process_video_sync` in `plugins/linux-pipewire/pipewire.c` dequeues the newest buffer (`find_latest_buffer`, lines 595-611, called at line 732), then waits for the graphics context (`obs_enter_graphics`, line 747), makes the texture with `gs_texture_create_from_dmabuf` (line 804) and queues the buffer back at its end (line 933); the graphics thread draws the texture at its ticks after that, in `obs_pipewire_stream_video_render` (lines 1355-1377). In 33.0.3 the same lines are 583-599, 723, 737, 820, 924 and 1324-1393. OBS asks for no number of buffers, so portal-wlr gives the stream two (`XDPW_PWR_BUFFERS`, `include/pipewire_screencast.h:6`, also in 0.9.0). While OBS's PipeWire thread holds the newer buffer and waits at line 747, the only buffer portal-wlr can fill is the one behind the current texture. When the wait outlasts a capture, portal-wlr refills that buffer with a newer frame, the graphics thread draws it, and once the PipeWire thread makes its texture, the next tick draws the older frame: the file shows a picture before one it has already shown. When the producer gives `SPA_META_SyncTimeline`, OBS 32.0.1 and 33.0.3 signal a buffer's release point once the graphics thread has drawn its texture (lines 1386-1392 of 33.0.3), or when the next buffer comes before any draw (lines 781-787); the producer then waits only for that first draw, while the texture stays current until the next buffer replaces it, so the same race needs two ticks during the wait. portal-wlr 0.7.1 and 0.9.0 give no `SPA_META_SyncTimeline`.
* Found: 2026-12-09, on the testing PC under KVM, in milestone 91's release run (issue 6010): `machine.obs.xfce`, OBS in Xfce on labwc on the `virgl-llvmpipe` profile, failed on a step read from the recording that went back from 32 to 29 at the fourth frame.
* Reproduction: on Rach2, run the case alone with no warm-up, so that the recording judged is the first of OBS's session: set `WARMUP_SECONDS = 0` in `tests/graphics/obs.py` and run `RACH2_QEMU_ACCEL=kvm ARCH=x86_64 RACH2_CASES=machine.obs.xfce tests/run obs`. One of six such runs failed (issue 6010): its file's first three frames read steps 45, 43 and 49, the second a coded B-frame of 7,445 bytes whose step neither of its references holds. On Linux, `RACH2_QEMU_ACCEL=kvm sh tests/graphics/obs-debian.sh -b 12 OUT` boots the Debian guest twelve times as the case's machine and records OBS's first recording of each boot the same way: one of 13 such recordings went back, its first frames reading steps 38, 37 and 41, the second a coded P-frame of 5,908 bytes. In both, OBS's profiler gives the session's longest conversion of a frame for the encoder at hundreds of times its median, 23 to 76 ms on Rach2 and 13 to 31 ms on Debian against medians of 0.02 to 0.04 ms, and the files that open with one picture held for several frames come with a long readback or tick: 88 ms on Rach2, 632 ms on Debian, whose file held one picture for its first 19 frames. [91-obs/6014.md](6014.md) has every session's figures.
* Evidence: [91-obs/6014.md](6014.md), with OBS's logs of the Debian sessions that went back and that held one picture, `dev-log/91-obs/6014/debian-boot-4.txt` and `debian-boot-8.txt`; Rach2's steps, logs and profiler figures on issue 6010; the sources cited above, as GitHub serves the tags `30.2.3`, `32.0.1` and `33.0.3` and the master of obsproject/obs-studio, and `v0.7.1` and `v0.9.0` of xdg-desktop-portal-wlr.
* Rach2: the `obs` suite records 2 s and removes that file before the recording it judges (`WARMUP_SECONDS` in `tests/graphics/obs.py`), so that the session's first conversion and readback come before it. In eight runs with it, no judged recording showed a step going back. In six of the seven whose logs were kept, OBS counted one lagged frame or none in the first recording and none in the second, and the second's first frames advanced. In the seventh, with one tick of OBS's graphics thread at 1.4 s, the first lagged 90 frames and the second 10, and the second held one picture for its first ten frames; its steps still never went back. The race remains at any later tick that holds OBS's graphics thread for longer than a capture; no recording, Rach2's or Debian's, showed a step going back past its first frames.
* Status: unreported. The report below is a draft, ready to file from the owner's account once the owner says yes.
* Next: OBS's form closes a report without a log uploaded to obsproject.com, so file it with `debian-boot-4.txt` uploaded, or the log of a new reproduction uploaded from OBS's Help menu, and with its link in the form's log field. No search of OBS's issues found a report of this fault on 2026-12-09; search again before filing. The reproduction ran OBS 30.2.3 alone; OBS 33.0.3's code is the same, but no run has tried it.

### Report to OBS

The form's fields, in its order. The title:

```
linux-pipewire: a DMA-BUF buffer is queued back before its texture is drawn, so a recording can show a frame before an older one
```

Operating System Info: Other. Other OS:

```
Debian 13 (trixie), Linux 6.12.115, labwc 0.8.3 with Xfce 4.20, PipeWire 1.4.2, xdg-desktop-portal-wlr 0.7.1, in QEMU 10.2.1 under KVM with virtio-vga-gl and Mesa 25.0.7
```

OBS Studio Version: Other. OBS Studio Version (Other):

```
30.2.3 (Debian 30.2.3+dfsg-3); plugins/linux-pipewire/pipewire.c is unchanged in 33.0.3 and master
```

OBS Studio Log URL: the link of the uploaded log. OBS Studio Crash Log URL: none.

Expected Behavior:

```
The recording shows the screen's frames in the order the compositor drew them.
```

Current Behavior:

```
At the start of a session's first recording, a recorded frame can show an older picture than the frame before it. A client that draws a frame counter full screen, recorded at 30 fps, gave counters 38, 37, 41 for the first three frames of one recording. The older frame is encoded as it was captured, so it is in the file, not a decoding artifact. Other first recordings open with one picture repeated for 2 to 19 frames. In 13 first recordings, each in a fresh boot, one went back; OBS's profiler showed render_convert_texture at most 13 to 31 ms against a median of about 0.03 ms, and in the recording that held one picture for 19 frames, a stage_output_texture of 632 ms.
```

Steps to Reproduce:

```
1. In a wlroots session with xdg-desktop-portal-wlr (here labwc with Xfce, on virtio-gpu with virgl, where the screen cast's buffers are DMA-BUFs), run a full-screen client that draws a counter it advances at each frame callback.
2. Start OBS, add "Screen Capture (PipeWire)" for the output, and set the canvas to the output's size at 30 fps, Simple output, x264, Matroska.
3. Record 10 seconds; this must be the first recording since OBS started.
4. Read the counter in each decoded frame. Repeat from a fresh boot; one of 13 such recordings went back at its first frames.
```

Anything else we should know?

```
process_video_sync in plugins/linux-pipewire/pipewire.c dequeues the newest buffer (find_latest_buffer, line 723 in 33.0.3), waits for the graphics context (obs_enter_graphics, line 737), creates a texture that aliases the buffer's DMA-BUF (gs_texture_create_from_dmabuf, line 820) and queues the buffer back to the producer at its end (pw_stream_queue_buffer, line 924). The graphics thread draws that texture at its later ticks (obs_pipewire_stream_video_render, line 1324), when the producer may already have written the buffer again.

xdg-desktop-portal-wlr gives the stream two buffers (XDPW_PWR_BUFFERS, also in 0.9.0), and OBS asks for no other number. While the PipeWire thread holds the newer buffer and waits for the graphics context, the only buffer the portal can fill is the one behind the current texture. When the wait outlasts a capture, the portal writes a newer frame into that buffer, the graphics thread draws it, and once the PipeWire thread has made its texture, the next tick draws the older frame.

SPA_META_SyncTimeline does not close it: the release point is signaled after the texture's first draw (lines 1386-1392) or at the next buffer (lines 781-787), while the texture stays current until the next buffer replaces it, so a second tick during the wait draws whatever the producer wrote. xdg-desktop-portal-wlr 0.9.0 gives no SyncTimeline in any case.

A fix keeps the newest buffer dequeued while its texture is current and queues it back when the next buffer's texture replaces it, or when the stream stops, together with any explicit-sync release.

The portal-wlr in this setup carries one local change, without which it never completes DMA-BUF negotiation on virgl: after an allocation through gbm_bo_create, it fixates the modifier the consumer offered and not the one gbm_bo_get_modifier reports (in pwr_handle_stream_param_changed, src/screencast/pipewire_screencast.c). It does not touch buffer handling.
```

## libxfce4windowing drops a workspace group's monitor that labwc announces early

* Project: libxfce4windowing 4.20.2, Debian's `4.20.2-1`, from `libxfce4windowing_4.20.2.orig.tar.bz2` with SHA-256 `0b9b95aee8b868a2953920c2feafc026672ad19584976f19e89119e93ab1abc8` (`vendor/gnu/libxfce4windowing/sources.txt`), under labwc 0.8.3, Debian's `0.8.3-1`, with xfdesktop 4.20.1, Debian's `4.20.1-1`.
* Fails: a workspace group takes a monitor only from the compositor's `output_enter`, and only when the screen already has a monitor for that `wl_output` (`group_output_enter`, `libxfce4windowing/xfw-workspace-group-wayland.c:302-316`); it does not look again when the screen adds one. The screen adds a monitor at its output's second `done`, after the `xdg_output` events, since `xdg_output` 3 ends them with `wl_output.done` (`output_done` and `finalize_output`, `libxfce4windowing/xfw-monitor-wayland.c:489-505` and `362-366`). labwc 0.8.3 sends `output_enter` as soon as the client binds the output, before those events, so the group keeps no monitor for the session's whole life. xfdesktop takes the workspaces of its monitor's group (`group_monitor_added`, `src/xfce-desktop.c:384-399`) and asks for a backdrop only once it has one (`fetch_backdrop`, lines 323-339), so the desktop is never drawn and shows black behind the icons, with nothing logged.
* Found: 2026-12-10, on the testing PC under KVM, in milestone 91 (issue 6018), from the picture of Xfce's first screen that issue 6013 recorded.
* Reproduction: boot the `desktops` suite's root in QEMU on `virtio-vga`; in the Xfce session, as the desktop user, `xfdesktop --quit`, then start `xfdesktop` with `WAYLAND_DEBUG=1`. The trace shows `ext_workspace_group_handle_v1.output_enter` for libxfce4windowing's own `wl_output` right after that output's first `done` and before its `zxdg_output_v1` events, and the screen stays black.
* Evidence: the trace and the screen dumps before and after in [6018.md](6018.md); upstream's two commits in `vendor/gnu/libxfce4windowing/`.
* Rach2: the x86-64 root takes libxfce4windowing 4.20.2-1 rebuilt with upstream's e59a1d51, refreshed for 4.20.2, and 6174eeb8 (`vendor/gnu/libxfce4windowing/`), so the group takes its monitor when the screen adds it, and xfdesktop draws its default backdrop.
* Status: fixed upstream in 4.20.4, by 6174eeb870a5f2d5063b4605aea955938cffdb30, which needs e59a1d5142f8a8a6d9f79a8fb1e0e24227d1090f of the same release.
* Next: none; drop the rebuild when the root's snapshot has 4.20.4 or later.
