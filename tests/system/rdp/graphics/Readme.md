# RDP graphics cases

These cases check desktop capture and the H.264 encoders through the RDP library's ordinary interfaces. They run independently of the RDP server.

## Running

The case `graphics` of `tests/run installed-rdp` runs the two that need no desktop, `damage-case` and `encoder-case`, as Nix builds them with the server. To run either by itself, build them on Debian 13 with the dependencies of [the RDP library](../../../../rdp/Readme.md#building); `graphics-cases` builds `desktop-case` too:

```sh
make -C rdp capture headless-cases
build/rdp/damage-case
build/rdp/encoder-case
```

`damage-case` reconstructs the complete picture after 45 disjoint changes with unequal x and y coordinates, an incomplete producer list, clipped rectangles, skipped frames and an unsent frame. It also checks resize and independent cursor-only movement. `encoder-case` rejects VA-API on an unavailable render node, checks colour and the padding to whole macroblocks, and AVC444v2's to a width that is a multiple of 32 with the V samples of its chroma view from half of it, decodes both AVC444 views using one H.264 decoder, checks that a frame that changes nothing codes one AVC444 view, and checks recovery with an IDR after a rejected input, on 66x34 RGB. It then sharpens a page of text with x264, with AVC420 and with AVC444: a 320x240 page of thin dark letters on light grey, drawn over another at 250 kbit/s and 30 frames a second, comes out coarser than quantizer 24, and, for AVC444, in the luma view alone. Refined until the encoder calls it sharp, which takes 19 and 22 passes and may take 32, it must end at quantizer 24 or finer and over 6 dB nearer the page than the coarse picture, its first pass within a frame's share of the rate. A pass is sharp only at quantizer 24 or finer and under an eighth of a frame's share, the size in bytes that `rdp_small_bytes()` gives, and an AVC420 pass that is both is sharp; the case checks the size at 3 Mbit/s too. Halving the rate after that gives no IDR. The figures are printed.

Run `desktop.sh build/rdp PATH/pattern` inside a desktop session with a working ScreenCast portal and a compositor that offers wlr-screencopy. Build the existing `pattern` client as its [Readme](../../../graphics/screencast/Readme.md#building) describes. The portal must be configured to choose the same output. Both sources have to deliver 12 advances of the full-screen pattern. The case applies just the reported rectangles to the preceding reference, compares every visible RGB pixel with the actual buffer, and tests the damage carried from a frame it discarded.

`measure.sh build/rdp PATH/pattern OUT` takes the desktop's screen and measures the three conversion paths at 30 and 60 requests a second, with one H.264 view and, where supported, two AVC444v2 views. It first checks both sources against the complete picture. Set `RDP_MEASURE_FRAMES` to change the count from 120 per row. Set `RDP_RENDER_NODE` if the GPU is on another render node. `summary.py OUT/*.csv` reports the median, p95 and p99 age and bytes copied. The result directory keeps the actual source and encoder names, CPU times, elapsed time, missed slots, bitstreams and available GPU counters. RC6 measures idle residency of the whole GPU, and the engine snapshots give the ring sequence and resets. These figures cover the local encoder and optional output sink.

Look at the saved AVC420 stream on a second machine, and use the source count, visible edge marks and decoder picture types to check that it contains complete pictures at 1366x768 and zero B-frames. The AVC444v2 stream holds the luma view and the auxiliary chroma view of each picture, each when it changed, in the same H.264 sequence; the RDP graphics client combines them and shows the visible region. The client's network send and display ages are measured with the integrated server.
