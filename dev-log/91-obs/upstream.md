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
