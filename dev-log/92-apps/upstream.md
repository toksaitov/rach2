# Upstream faults of milestone 92

The format and the index of every milestone's faults are in [dev-log/upstream.md](../upstream.md).

## FreeRDP's AVC444 encoder leaves a chroma-only frame in the second stream

* Project: FreeRDP 3.34.2, `freerdp-3.34.2.tar.gz`, SHA-256 `190007b45a08cccc9a46cd1f792e7e67680a2c545398a3a9a3e99b142e64ba94`.
* Fails: when only the chroma view of a frame changed, `avc444_compress()` sets LC to 2 and writes the chroma stream through `ppAuxDstData`, the second stream, and leaves `ppDstData` as it was (`libfreerdp/codec/h264.c:661` and `:700`). [MS-RDPEGFX] 2.2.4.5 puts the only stream of an LC 2 frame first, the server's writer sends `bitstream[0]` alone for any LC but 0 (`channels/rdpgfx/server/rdpgfx_main.c:904` and `:919`), and the client decodes that first stream as chroma (`libfreerdp/codec/h264.c:875`). The shadow server passes `bitstream[0]` and `bitstream[1]` in that order (`server/shadow/shadow_client.c:1636`) from a zeroed structure (`:1617`), so its chroma-only frames go out with an empty stream and the client's colour lags until the next frame that changes the luma.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 92-6), while writing the RDP server's GFX path on FreeRDP's encoder and reading the shadow server's for comparison.
* Reproduction: missing. A reproduction needs a source whose change is in chroma alone, such as a recoloured area of equal luma, sent through the shadow server to a client that logs its AVC444 streams' lengths.
* Evidence: `rdp/graphics/gfx.c`, `gfx_send()`, the swap of the two streams when LC is 2.
* Rach2: the server swaps `bitstream[0]` and `bitstream[1]` after `avc444_compress()` returns LC 2, in the commit that adds `rdp/graphics/gfx.c`.
* Status: unreported.
* Next: check FreeRDP's master for a change to `avc444_compress()` or the shadow server, write the reproduction above, then report it with the line references and the one-line fix of either side.
