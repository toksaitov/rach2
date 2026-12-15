# Upstream faults of milestone 92

The [index](../upstream.md) lists these faults with those of the other milestones.

## portal-wlr can lose the left edge of merged screen damage

* Project: xdg-desktop-portal-wlr 0.7.1, `xdg-desktop-portal-wlr_0.7.1.orig.tar.xz`, SHA-256 `209a73a6973f749425596bd242e9d4064177562975ef4d535697eb6788fa252c`.
* Fails: `merge_damage` in `src/screencast/screencast_common.c:425` compares the first rectangle's x with the second rectangle's y when choosing the left edge. If the first begins at x=20 and the second at x=80, y=10, the merged rectangle starts at x=80 and misses the first rectangle.
* Found: December 16, 2026, during the source inspection recorded in task #6074.
* Reproduction: Start screen sharing on a wlroots compositor. Make more than four disjoint changes in one update so the fourth and fifth rectangles have the coordinates above. Compare the producer's video-damage metadata with the copied pixels.
* Evidence: `vendor/gnu/portal-wlr/sources.txt` pins the archive. Its `src/screencast/wlr_screencast.c:206-209` merges each rectangle after the fourth into the fourth.
* Rach2: `rdp/capture/pipewire.c` compares mapped frames with the preceding picture and marks DMA-BUF frames wholly changed. The direct compositor source receives the compositor's damage.
* Status: unreported.
* Next: Check the current upstream source and reproduce the metadata fault with a running compositor before reporting.
