# The RDP server

`rdp/` serves a desktop over Microsoft's Remote Desktop Protocol. The protocol, TLS, authentication, compression and rate control run in user programs on Linux and on Rach2 alike: one unprivileged process for each connection, built on the pinned FreeRDP, and a small service that checks credentials and keeps each user's desktop alive between connections. The desktop's frames come through the capture interface of [`capture/capture.h`](capture/capture.h), whose sources are a compositor, PipeWire, or a desktop drawn in memory, and its pictures are coded by the encoders the same header describes.

## Use

`make -C rdp` builds into `build/rdp/` on a Linux host. `make -C rdp capture` builds the capture interface's library, `librdpcapture.a`, and `rdp-capdump`, which needs nothing but the C library.

`rdp-capdump SOURCE ARG [COUNT [OUT.ppm]]` takes COUNT frames, one by default, from the source SOURCE opened with ARG, prints a line for each with its size, its damage and its time from the first, and writes the last as a PPM picture. `rdp-capdump memory 1366x768@60 120` takes two seconds of the memory desktop's test pattern.

## Interfaces

[`capture/capture.h`](capture/capture.h) is the contract between the server and what feeds it.

* A source, `struct rdp_capture_ops`, delivers one desktop's frames. The server pulls: it asks for a frame with `request` when the client's acknowledgements leave room for one, polls the source's descriptor, and on `dispatch`'s `RDP_CAPTURE_FRAME` takes the frame with `acquire` and gives it back with `release`. A frame is in memory, with a memfd another process may map, or in a GPU buffer with its planes, modifier and fence. Its damage is what changed since the frame acquired before it; a frame released unsent passes its damage to the next, so that a stale frame is dropped without losing a change. The pointer travels apart from the frames, through `cursor`.
* An encoder, `struct rdp_encoder_ops`, codes frames as H.264 for the graphics pipeline's AVC420 and AVC444 codecs, every frame whole, with no B-frames. `rdp_encoders` lists them in the order the server tries them; one that cannot code the codec, size, kind or format returns `-ENOTSUP` from `open`, and the server tries the next.
* `capture/registry.c` names the sources and the encoders. A new one is a file of its own and a line in its table.

The memory source, `memory`, is a desktop drawn in memory, `WIDTHxHEIGHT`, which whatever draws there changes with `rdp_memory_pixels`, `rdp_memory_damage` and `rdp_memory_cursor`; `WIDTHxHEIGHT@FPS` has it draw a moving test pattern FPS times a second.
