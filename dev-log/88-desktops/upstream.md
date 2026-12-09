# Upstream faults of milestone 88

The format and the index of all milestones' faults are in [`dev-log/upstream.md`](../upstream.md).

## xdg-desktop-portal-wlr fixates a modifier the consumer did not offer

* Project: xdg-desktop-portal-wlr 0.7.1, Debian's `0.7.1-2`, from the snapshot of 2026-11-08; the source read is upstream's tag `v0.7.1`, commit 74428f2a8fa7f252e2a46fdf5b697536c66c8a1c.
* Fails: when the consumer's offered modifiers cannot be allocated together, portal-wlr falls back to `gbm_bo_create` for the implicit modifier and then fixates the format to whatever `gbm_bo_get_modifier` says of that buffer (`src/screencast/pipewire_screencast.c`, lines 246 to 266, the assignment at line 263), not to the implicit modifier the consumer offered. On virgl GBM calls the buffer LINEAR, which the consumer did not offer, so the fixated format matches nothing, PipeWire falls back to portal-wlr's unfixed formats, and the negotiation starts again, without end and without a frame.
* Found: 2026-12-08, on the testing PC, in the graphics tests' Debian 13 guest on the virgl profile, milestone 88, task 88-6, while the ScreenCast consumer offered DMA-BUF with the implicit modifier alone, the only one Mesa's EGL lists for virgl.
* Reproduction: in that guest, an Xfce session on labwc with portal-wlr's chooser off, run `tests/graphics/screencast/consumer` built from commit 4a08dd2d86; portal-wlr's TRACE log repeats `unable to allocate a dmabuf with modifiers. Falling back to the old api`, and the consumer prints thousands of format lines and no frame.
* Evidence: the transcripts on the issue of task 88-6, "Write the ScreenCast consumer and its moving test client (88-6)".
* Rach2: the consumer offers DMA-BUF only for a format whose driver lists an explicit modifier, a7f1f911b0, unless `-i` asks for the implicit modifier alone, as OBS Studio offers it. The x86-64 roots take portal-wlr rebuilt with `vendor/gnu/portal-wlr/fixate-offered-modifier.patch`, which fixates the modifier the consumer offered; with it OBS under Debian records in DMA-BUF buffers on virgl (`dev-log/91-obs/91-4.md`).
* Status: unreported.
* Next: the same assignment is on upstream's master, commit 8388b8a6214470462146840e92909aff5983eeac, at line 473, and Debian's 0.7.1-2 carries no patch of its own; report the fault and the patch upstream.

## xdg-desktop-portal-wlr aborts when GBM gives no plane count for the fixated modifier

* Project: xdg-desktop-portal-wlr 0.7.1, as above.
* Fails: for a fixated modifier other than the implicit one, portal-wlr asks for as many buffer blocks as `gbm_device_get_format_modifier_plane_count` returns (`src/screencast/pipewire_screencast.c`, lines 293 to 297), without checking for its error, -1, which a driver without modifier support returns; the buffer then has a number of blocks different from its planes, and the assertion at line 372 aborts portal-wlr.
* Found: 2026-12-08, as above, while the consumer offered LINEAR beside the implicit modifier, so that the first fault's fixation matched.
* Reproduction: as above, with the consumer of commit de6d832ec7; portal-wlr's log ends with `pwr_handle_stream_add_buffer: Assertion 'xdpw_buffer->plane_count >= 0 && buffer->buffer->n_datas == (uint32_t)xdpw_buffer->plane_count' failed`.
* Evidence: the transcripts on the issue of task 88-6.
* Rach2: as above; the consumer no longer offers LINEAR where the driver lists no modifier, a7f1f911b0.
* Status: unreported.
* Next: the same code is on upstream's master, commit 8388b8a6214470462146840e92909aff5983eeac, at lines 505 and 583; check Debian's packaging as above.

## e2fsprogs reports a failed cache eviction as errno 0 and deadlocks after a write error

* Project: e2fsprogs 1.47.4, `vendor/e2fsprogs/e2fsprogs-1.47.4.tar.gz`, SHA-256 `da274408bebbfd13a5a2fc3cfc66e3ffff17c48534673aa67f88d49b99123b96`.
* Fails: two faults of the write-back cache in `lib/ext2fs/unix_io.c`. First, `unix_write_blk64` keeps the error of `reuse_cache`, the failed write of the dirty block it evicts, in a local `err` (line 1349) and passes the write handler and its caller `retval` (line 1376), which is 0, so the write is reported done and e2fsck prints "Error writing block N (No error information)", musl's `strerror(0)`. Second, `flush_cached_blocks` without `FLUSH_NOLOCK` takes `CACHE_MTX` at the top of its retry loop (line 712), drops it around the write handler, takes it again after it (line 737) and jumps back to the top, which takes it a second time; the mutex is a normal one, so with pthreads configured the thread waits on itself for ever. e2fsck opens with `EXT2_FLAG_THREADS`, and its handler in preen mode closes the file system, whose flush meets the second fault after the first write error.
* Found: 2026-12-09 at 03:57 UTC+6, on the LENOVO's installed system with the release kernel, milestone 88, issue 5961: `e2fsck -fp` of the unmounted data partition, whose node refuses every write under an ordinary kernel, printed the errno-0 message and then slept in `futex_wait_queue` until killed. Its futex word was `0x80000010`, a normal musl mutex held (`EBUSY`) with the waiter bit, and its user PC the end of musl's `sccp`, the cancellable futex call that `__timedwait` makes.
* Reproduction: an ext2 partition of 64 MiB with 1 KiB blocks, so eight groups and more bitmap blocks than the cache's eight entries, with `freeb` of a used block and `setb` of a free block in each group by debugfs; under an ordinary Rach2 kernel, `e2fsck -fp` on its node prints the errno-0 message and hangs on both architectures, and with the patch prints "Operation not permitted" and exits with status 4, the disk unchanged.
* Evidence: the issue of task 5961, "Fix (Lenovo): a refused write to a partition node reports errno 0, and e2fsck then hangs on a futex", and the patch `vendor/e2fsprogs/patches/write-error.patch`.
* Rach2: `write-error.patch` backports upstream's fixes, and the build pins pthreads on for every host, since configure found them on the testing PC's compiler and not on the Mac's (`vendor/e2fsprogs/Readme.md`).
* Status: fixed upstream on the maint branch, commits b4d184a87605 ("don't lose cache eviction write errors in unix_write_blk64()") and 09ce957be71b ("fix deadlocks when writing back the unix_io cache fails"), of 2026-11-22; in no release as of 1.47.4.
* Next: drop the patch when the vendored release carries both commits.

## A press after the pointer jumps onto Zoom's X11 window misses the window

* Project: not settled among Xwayland 24.1.6, Debian's `24.1.6-1`; labwc 0.8.3, Debian's `0.8.3-1`; and the Qt 6.8.9 that Zoom 7.2.5.6661 bundles. The sources read are Xwayland's tag `xwayland-24.1.6` and qtbase's and qtwayland's tag `v6.8.3`.
* Fails: Zoom as an X11 client through Xwayland, its settings window over its home window, takes no press when the only motion before it brought the pointer onto the settings window from another surface in one jump; a motion over the window before the press makes it taken. The code that loses the press is not found. Qt's xcb platform delivers a press to the window the X server names (`src/plugins/platforms/xcb/qxcbwindow.cpp`, `handleButtonPressEvent`) and drops none for want of an earlier motion. Xwayland's `pointer_handle_enter` (`hw/xwayland/xwayland-input.c`, lines 513 to 557) sets the X pointer on the entered surface and calls `CheckMotion`, whose window comes from `XYToWindow` by X's own stacking (`xwl_xy_to_window`, line 3223); whether X's stacking differs there from labwc's was not measured.
* Found: 2026-12-09, on the LENOVO, milestone 90, in task 90-4's boot of the native Zoom case, whose probe moved the pointer onto each target in one motion; then reproduced on the testing PC in QEMU by task 5992.
* Reproduction: on Rach2 in QEMU, the GNU root with `GNU_APPS=all` on labwc and an empty `~/.config/zoomus.conf`, so that `ZoomLauncher` sets `QT_QPA_PLATFORM=xcb`; open Zoom's Settings and, through wlr-virtual-pointer, move the pointer from outside the settings window onto one of its pages in one absolute motion and press. Five such presses were not taken, two of them reaching the home window, which came to the front; nine presses after a motion over the settings window were taken. With `xwayland=false`, so that Zoom is a Wayland client, all twelve presses of the same run were taken, six of them such jumps, and under Linux on the LENOVO Zoom as a Wayland client took such jumps on its test meeting's dialogs.
* Evidence: the comments on the issue of task 90-4, "Add the stack cases to the Lenovo native collection (90-4)"; commit d01f305d7c; the issue of task 5992 and `man/man1/zoom.1`, BUGS.
* Rach2: the image's `zoomus.conf` says `xwayland=false`, so Zoom runs as a Wayland client; the probe in `tests/graphics/zoom.py` moves the pointer 10 pixels off a target before it, d01f305d7c.
* Status: unreported.
* Next: reproduce with a plain Qt or Xlib client of two overlapping windows and a jump from a Wayland surface, under Debian's labwc and under another compositor, to settle whether Xwayland or labwc loses the press; then trace Xwayland's enter, `CheckMotion` and button handling for that press.
