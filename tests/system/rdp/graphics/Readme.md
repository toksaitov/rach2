# RDP graphics cases

These cases check desktop capture and the H.264 encoders through the RDP library's ordinary interfaces. They run independently of the RDP server.

## Running

The case `graphics` of `tests/run installed-rdp` runs the two that need no desktop, `damage-case` and `encoder-case`, as Nix builds them with the server. To run either by itself, build them on Debian 13 with the dependencies of [the RDP library](../../../../rdp/Readme.md#building); `graphics-cases` builds `desktop-case` too:

```sh
make -C rdp capture headless-cases
build/rdp/damage-case
build/rdp/encoder-case
```

`damage-case` reconstructs the complete picture after 45 disjoint changes with unequal x and y coordinates, an incomplete producer list, clipped rectangles, skipped frames and an unsent frame. It also checks resize and independent cursor-only movement. `encoder-case` rejects VA-API on an unavailable render node, checks colour and macroblock padding, decodes both AVC444 views using one H.264 decoder, and checks recovery with an IDR after a rejected input. The encoder cases use 66x34 RGB and one or two views.

Run `desktop.sh build/rdp PATH/pattern` inside a desktop session with a working ScreenCast portal and a compositor that offers wlr-screencopy. Build the existing `pattern` client as its [Readme](../../../graphics/screencast/Readme.md#building) describes. The portal must be configured to choose the same output. Both sources have to deliver 12 advances of the full-screen pattern. The case applies just the reported rectangles to the preceding reference, compares every visible RGB pixel with the actual buffer, and tests the damage carried from a frame it discarded.

`measure.sh build/rdp PATH/pattern OUT` takes the desktop's screen and measures the three conversion paths at 30 and 60 requests a second, with one H.264 view and, where supported, two AVC444v2 views. It first checks both sources against the complete picture. Set `RDP_MEASURE_FRAMES` to change the count from 120 per row. Set `RDP_RENDER_NODE` if the GPU is on another render node. `summary.py OUT/*.csv` reports the median, p95 and p99 age and bytes copied. The result directory keeps the actual source and encoder names, CPU times, elapsed time, missed slots, bitstreams and available GPU counters. RC6 measures idle residency of the whole GPU, and the engine snapshots give the ring sequence and resets. These figures cover the local encoder and optional output sink.

Look at the saved AVC420 stream on a second machine, and use the source count, visible edge marks and decoder picture types to check that it contains complete pictures at 1366x768 and zero B-frames. The AVC444v2 stream alternates the luma view and auxiliary chroma view in the same H.264 sequence; the RDP graphics client combines them and shows the visible region. The client's network send and display ages are measured with the integrated server.
