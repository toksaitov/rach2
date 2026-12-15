# The RDP server

`rdp/` serves a desktop over Microsoft's Remote Desktop Protocol. The protocol, TLS, authentication, compression and rate control run in user programs on Linux and on Rach2 alike: one unprivileged process for each connection, built on the pinned FreeRDP, and a small service that checks credentials and keeps each user's desktop alive between connections. The desktop's frames come through the capture interface of [`capture/capture.h`](capture/capture.h), whose sources are a compositor, PipeWire, or a desktop drawn in memory, and its pictures are coded by the encoders the same header describes.

## Use

`make -C rdp` builds into `build/rdp/` on a Linux host. `make -C rdp capture` builds the capture interface's library, `librdpcapture.a`, and `rdp-capdump`, with the capture sources whose dependencies are installed.

`rdp-capdump SOURCE ARG [COUNT [OUT.ppm]]` takes COUNT frames, one by default, from the source SOURCE opened with ARG, prints a line for each with its size, its damage and its time from the first, and writes the last as a PPM picture. `rdp-capdump memory 1366x768@60 120` takes two seconds of the memory desktop's test pattern.

## Interfaces

[`capture/capture.h`](capture/capture.h) is the contract between the server and what feeds it.

* A source, `struct rdp_capture_ops`, delivers one desktop's frames. The server pulls: it asks for a frame with `request` when the client's acknowledgements leave room for one, polls the source's descriptor, and on `dispatch`'s `RDP_CAPTURE_FRAME` takes the frame with `acquire` and gives it back with `release`. A frame is in memory, with a memfd another process may map, or in a GPU buffer with its planes, modifier and fence. Its damage is what changed since the frame acquired before it; a frame released unsent passes its damage to the next, so that a stale frame is dropped without losing a change. The pointer travels apart from the frames, through `cursor`.
* An encoder, `struct rdp_encoder_ops`, codes frames as H.264 for the graphics pipeline's AVC420 and AVC444 codecs, every frame whole, with no B-frames. `rdp_encoders` lists them in the order the server tries them; one that cannot code the codec, size, kind or format returns `-ENOTSUP` from `open`, and the server tries the next.
* `capture/registry.c` names the sources and the encoders. A new one is a file of its own and a line in its table.

The memory source, `memory`, is a desktop drawn in memory, `WIDTHxHEIGHT`, which whatever draws there changes with `rdp_memory_pixels`, `rdp_memory_damage` and `rdp_memory_cursor`; `WIDTHxHEIGHT@FPS` has it draw a moving test pattern FPS times a second.

The `pipewire` source opens `NODE[@FD][,linear|,y-tiled]`. NODE is the video node number and FD is the already open PipeWire remote descriptor from the desktop's ScreenCast portal, inherited by the process. Omit FD to use the session's PipeWire remote. Without a modifier suffix the source asks for mapped RGB; with one it also offers that DMA-BUF layout. It holds the producer's newest complete buffer and borrows DMA-BUF planes until the frame is released. DMA-BUF capture exports the producer's write fence when the buffer supports it, and otherwise uses implicit synchronization. The source compares mapped RGB against the previous picture, so omissions or errors in the producer's damage cannot leave stale pixels. It sends a DMA-BUF picture with full damage. Cursor metadata, when the producer offers it, travels separately. [PipeWire video stream](https://docs.pipewire.org/video-play_8c-example.html)

The `wayland` source uses the compositor's wlr-screencopy protocol and shared-memory buffers. Its argument is `default` for the first output, or a Wayland registry number. Add `+cursor` to have the compositor draw the cursor into the picture. A request waits for the compositor's completed buffer and, after the first copy, for its damage events. The source uses the coordinates of the damaged destination when an area moves. [wlr-screencopy protocol](https://github.com/swaywm/wlr-protocols/blob/master/unstable/wlr-screencopy-unstable-v1.xml)

`rdp-portal memory|linear|y-tiled TOOL [ARG ...]` uses the desktop's ScreenCast portal to authorize a monitor and runs TOOL with `pipewire NODE@FD` inserted ahead of its arguments. The portal session stays open until TOOL exits. The tool can be `rdp-capdump` for raw capture or `rdp-encodebench` for H.264.

`rdp-encodebench SOURCE ARG ENCODER 420|444|444v2 FPS FRAMES [OUT.h264]` writes one CSV row per desktop picture. Capture, conversion, encoding and the optional output sink are ages in microseconds from the producer's monotonic time stamp. Copy counts cover CPU download from a tiled surface and NV12 upload to VA. The summary gives process CPU time, output bytes, missed request slots and encoder fallbacks. `auto` tries the encoders in registry order and moves to the next one if coding fails. The resulting bitstreams are one Annex B sequence, including both views in decoding order for AVC444. The benchmark measures its local sink.

## Sources and license

`capture/wlr-screencopy-unstable-v1.xml` is the upstream wlr-protocols description, with its license in the file.

## Design

The encoders take RGB and use limited-range BT.709. `vaapi-prime` imports a single linear or Intel Y-tiled XRGB8888 plane through legacy DRM PRIME and uses VA video processing for AVC420. `vaapi-egl` exports VA's NV12 surfaces through PRIME_2 and renders into their Y and UV planes. `vaapi-upload` converts on the CPU and uploads the NV12 surfaces. `software` converts on the CPU and codes with x264. Both CPU paths read linear DMA-BUFs under CPU-access synchronization and use EGL readback for tiled ones. `RDP_RENDER_NODE` selects the node for VA and EGL, by default `/dev/dri/renderD128`. [VA-API surface interfaces](https://intel.github.io/libva/group__api__core.html)

AVC420 sends one picture at the desktop size, which must be even. AVC444 sends a luma view and a packed chroma view through the same H.264 encoder, with zero B-frames. The two views repeat the edge pixels out to the next whole macroblock. The RDP regions use the visible desktop dimensions. After an encoding error or a rate change, encoding begins again with an IDR. [AVC444v2 stream combination](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/781406c3-5e24-4f2b-b6ff-42b76bf64f6d)

## Building

The PipeWire source needs pkg-config modules `libpipewire-0.3` and `libdrm`. The Wayland source needs `wayland-client` and `wayland-scanner`. Programs linking `librdpcapture.a` with the registry also link the libraries of the sources built into it.

The encoder and its measurement tool need pkg-config modules `libavcodec`, `libavutil`, `libva`, `libdrm`, `egl`, `glesv2` and `gbm`. FFmpeg must include `h264_vaapi` for hardware and `libx264` for software. The portal tool needs `gio-unix-2.0`.

## Limits

* Direct Wayland capture embeds the cursor when requested. The separate cursor needs a PipeWire producer that supplies cursor metadata.
* A DMA-BUF frame in PipeWire uses full damage. The mapped RGB source derives damage from pixels; neither source sends move commands.
* The two GPU conversion paths need an Intel VA driver and Mesa to accept the actual surface formats and layouts. The local benchmark leaves RDP send and client presentation to the integrated server.
