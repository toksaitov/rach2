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
