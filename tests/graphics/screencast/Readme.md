# ScreenCast

A Wayland client that draws a moving pattern and a consumer of the desktop portal's ScreenCast that counts the frames PipeWire delivers, records each buffer's type as it arrives and reads the pattern's step from each frame. Together they check that a desktop shares its screen through xdg-desktop-portal, xdg-desktop-portal-wlr and PipeWire, frame by frame, and whether the frames stay in GPU memory, on Rach2 and on Linux alike.

## Running

`build.sh OUT` builds both programs in the graphics tests' Debian 13 guest and puts `pattern` and `consumer` in OUT; they run in that guest and in Rach2's GNU root, whose libraries are Debian's:

    sh tests/graphics/screencast/build.sh build/tmp/screencast

Inside a running session, as its user, with its `WAYLAND_DISPLAY` and session bus, [`run.sh`](run.sh) runs one check: it replaces the session's portal-wlr with one that logs at TRACE level, starts the client, runs the consumer for 60 frames and compares the buffer types the two sides saw:

    sh run.sh [-f] [-i] [-n FRAMES] [-t SECONDS] BIN OUT

`-f` draws the client full screen, `-i` has the consumer offer the implicit modifier alone where EGL lists none, `-n` sets the frames, and `-t` stops the consumer after SECONDS, for a developer's run that must end; a suite gives no limit. The session's portal must offer ScreenCast through portal-wlr with its chooser off, `chooser_type=none` in the user's `~/.config/xdg-desktop-portal-wlr/config`. OUT receives `pattern.log`, `consumer.log` and portal-wlr's `xdpw.log`.

[`debian.sh`](debian.sh) runs the check in the Debian guest on the virgl profile, in Xfce on labwc and in Sway, each with the client in a window and full screen, through [`session.sh`](session.sh), which starts seatd and, under one session bus, PipeWire, WirePlumber and the desktop, as Rach2's desktops do:

    RACH2_QEMU_ACCEL=kvm sh tests/graphics/screencast/debian.sh OUT

It prints the transcript, keeps every log in `OUT/screencast-debian.tar` and exits 0 when the four runs passed.

The programs alone:

    pattern [-f] [-m] [-s WxH] [-n FRAMES]
    consumer [-i | -m] [-n FRAMES] [-r RENDER_NODE]

`pattern` maps a toplevel titled `rach2-pattern`, of the size the compositor gives or WxH (640x480), or full screen with `-f`, prints its `drawing` line again whenever the compositor resizes it, draws position marks and a bar of the step over the pattern with `-m`, for a reader of a lossy recording such as the `obs` suite's, and stops after FRAMES frames with `-n`, when its window is closed, or on SIGINT or SIGTERM. `consumer` offers memory alone with `-m`, and with `-i` offers a format for which EGL lists no modifier as DMA-BUF with the implicit modifier alone, as OBS Studio does, as well as in memory; it reads DMA-BUFs on RENDER_NODE, by default the first `/dev/dri/renderD*` that opens.

## Results

The client prints `pattern: drawing WxH window|fullscreen`, with ` marks` after it when it draws them, with the first frame of each size and `pattern: result: steps N` at its end. The consumer prints

    consumer: offer: FORMAT dmabuf modifiers N | FORMAT dmabuf none
    consumer: offer: memory
    consumer: portal: ScreenCast version V
    consumer: portal: stream node N size WxH
    consumer: format: FORMAT WxH modifier 0xMOD [unfixed of N] | none
    consumer: buffers: dmabuf | memory
    consumer: buffer: unread, TYPE: WHY
    consumer: frame I: type TYPE, step S | none, votes V, others O
    consumer: result: pass|fail: frames N, advancing A, TYPE COUNT..., negotiations N, seconds S, rate R

TYPE is the buffer's `spa_data.type` as PipeWire delivered it: `MemPtr`, `MemFd` or `DmaBuf`. S is the monotonic time from the first frame to the last, and R the frames after the first divided by S, the rate at which frames reached the consumer. VOTES counts the samples that read as the step, and OTHERS those that read as another step, which a torn frame has. A frame advances when its step was read and is later than the last frame's. The result passes when FRAMES frames came and every one advanced; the status is 0 then and 1 otherwise. A format line is printed when the format changes; the negotiations count every format the stream was given, so a producer and a consumer that never agree show as a count that grows with no frame. An unread line names why a memory buffer was not read, its planes, its stride or its chunk, and the buffer counts as a frame whose step was not read. `run.sh` ends with

    screencast: result: pass|fail: consumer TYPES, portal-wlr TYPES

which passes when the consumer passed and its frames' types and the types portal-wlr logged as it added each buffer to the stream (`pipewire: selected buffertype N`) are one and the same.

## Design

[`pattern.h`](pattern.h) encodes a 16-bit step in a checkerboard of 32-pixel squares. A square of one kind holds the step's low byte, its high byte and a check byte in red, green and blue; a square of the other kind holds their complements under a different check. The decoder samples one pixel in 8 each way and takes a sample as a step only when the sample 32 pixels to its right is of the other kind and gives the same step, so the desktop around a window, of whatever colour, gives no step; the step is the one with the most such samples, at least 64. The compositor shows the client's pixels unscaled, so the bytes reach the consumer as drawn.

With `-m` the client draws five position marks over the pattern, 32 pixels in from each corner and at the centre, each a grid of three by three 32-pixel cells, white or black by a code of its own on a grey border, and the step as a bar of 16 cells of 24 pixels, low bit leftmost, each white for 1 above a cell of its complement, centred 32 pixels below the top. `pattern_marks_read` reads a frame's luma plane at those places: a cell is white or black by the mean of its middle quarter, which survives NV12's chroma and H.264's loss, a mark is found only with its own code, and a bit only when its two cells differ. No code equals another, or any code turned or mirrored, so a flipped, cropped or scaled capture misses a mark; a frame a cell's quarter narrower than the surface, as OBS's 1364-pixel recording of a 1366-pixel canvas, still reads. The marks need a surface of 704x416 or more; on a smaller one the client draws the pattern alone and says so on its standard error.

The client draws into three shared-memory buffers of XRGB8888 and advances the step at each frame callback, so the step on the screen counts the frames the compositor showed of it.

The consumer calls the portal's CreateSession, SelectSources of one monitor, Start and OpenPipeWireRemote over GDBus, and connects an input stream to the node Start gave, on the connection OpenPipeWireRemote gave, with the media properties WirePlumber's linking needs. It offers each 8-bit RGB format as DMA-BUF, with the modifiers EGL lists for the render node and the implicit modifier, marked mandatory and left for the producer to fixate, and then in memory. A format for which EGL lists no modifier, as on virgl, is offered in memory alone, since Debian's portal-wlr 0.7.1 cannot allocate a DMA-BUF for it: offered the implicit modifier alone, it fixates the modifier GBM reports for its buffer, LINEAR on virgl, and the negotiation never ends; offered LINEAR as well, it aborts on the plane count GBM cannot give. With `-i` the format is offered with the implicit modifier alone, which Rach2's rebuilt portal-wlr ([`vendor/gnu/portal-wlr`](../../../vendor/gnu/portal-wlr/Readme.md)) serves in DMA-BUF buffers and Debian's does not. When the negotiated format has a modifier, the consumer asks for DMA-BUFs, and otherwise for memory. It imports each DMA-BUF once as an EGL image, samples it with OpenGL ES 2 into a framebuffer of one texel per 8 pixels, each texel one source pixel exactly, and reads that back; it reads a memory buffer's samples in place, once the buffer is found to have one plane, a stride neither negative nor shorter than a row, a chunk inside the mapped data, and in the chunk the last byte the samples take.

## Building

[`cc.sh`](cc.sh) compiles both programs with the guest's GCC against the packages [`deps.sh`](deps.sh) names, which `build.sh` and `debian.sh` install from the guest's snapshot for that boot alone; wayland-scanner makes the client's xdg-shell code from wayland-protocols. Rach2's GNU root has the same packages in its desktops layer ([`vendor/gnu/desktops/common.list`](../../../vendor/gnu/desktops/common.list)), where the Lenovo's native cases compile both programs with the root's GCC; since the root's pkgconf, a port, does not search Debian's multiarch directory, `cc.sh` adds `/usr/lib/x86_64-linux-gnu/pkgconfig` to `PKG_CONFIG_PATH`.

## Limits

* The consumer offers 8-bit RGB formats alone; an output that portal-wlr captures in 10-bit formats gives it no format.
* On a driver that lists no modifier, as virgl in QEMU, the frames come in memory on Debian and on Rach2 alike; DMA-BUF is seen there only with `-i` and the rebuilt portal-wlr, and otherwise only on a GPU whose driver lists modifiers, as the Lenovo's i915.
