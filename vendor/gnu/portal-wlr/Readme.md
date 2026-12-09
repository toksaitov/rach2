# xdg-desktop-portal-wlr

The desktops' ScreenCast and Screenshot portal for wlroots compositors, Debian's xdg-desktop-portal-wlr 0.7.1-2 rebuilt with one patch, so that a consumer that offers DMA-BUF with the implicit modifier alone, as OBS Studio does on QEMU's virgl GPU, gets frames. The x86-64 root takes it in place of the package the [desktops closure](../desktops/Readme.md) installs.

## Sources and license

[`sources.txt`](sources.txt) pins Debian's source package, `xdg-desktop-portal-wlr_0.7.1-2.dsc` with its upstream and Debian archives, from the snapshot of 2026-11-08, by SHA-256. portal-wlr is MIT-licensed; the build script and the patch are in-house.

## Local changes

[`fixate-offered-modifier.patch`](fixate-offered-modifier.patch): when no buffer can be allocated with the consumer's modifiers together, portal-wlr allocates one through `gbm_bo_create` for the implicit modifier and fixated the stream's format to what `gbm_bo_get_modifier` said of that buffer. Mesa's virgl driver cannot allocate with modifiers at all, since it has no `resource_create_with_modifiers`, and calls a buffer it allocated LINEAR, the modifier its resources are created with. OBS offers virgl's formats with the implicit modifier alone, since EGL lists no modifier there; the fixated LINEAR format matched nothing OBS offered, PipeWire fell back to portal-wlr's unfixed formats, and the negotiation began again, without end and without a frame, on Debian's kernel as on Rach2's. The patch fixates the modifier the consumer offered and the buffer was allocated for.

## Building

`make ARCH=x86_64 gnu-portal-wlr` runs [`build_portal_wlr.sh`](build_portal_wlr.sh), which fetches the source package that [`sources.txt`](sources.txt) pins from the snapshot the desktops closure comes from and checks each file's SHA-256, boots the Debian builder guest of [`tests/graphics/debian-ref`](../../../tests/graphics/debian-ref) as a light guest of 2 processors, adds the patches that [`series`](series) lists to the package, names the version 0.7.1-2+rach2.1 in a changelog entry of a fixed date, and builds the binary package with Debian's rules and flags. The host checks the package against [`debs.sha256`](debs.sha256), so a build that gives other bytes stops, and unpacks it into `portal-wlr/` of the GNU build tree.

Every x86-64 root with the desktops closure is made with `GNU_PORTAL_WLR=1` ([`mk/gnu-image.mk`](../../../mk/gnu-image.mk)), and [`install_root.sh`](../install_root.sh) removes every file the closure's `xdg-desktop-portal-wlr` installed and puts the rebuilt package's in their place; it refuses a closure with another version of the package. The i686 root keeps Debian's.

Where the builder guest does not run, the root takes the package a build made, `work/portal-wlr/debs/xdg-desktop-portal-wlr_0.7.1-2+rach2.1_amd64.deb` of an x86-64 Linux host's GNU build tree, copied to `vendor/gnu/downloads/`, and `build_portal_wlr.sh stage DIR` checks it against `debs.sha256` and unpacks it as the build does. The tooling machine has no QEMU to run the guest: [`tooling_image.sh`](../tooling_image.sh) checks the package and stages it with the tree, the job unpacks it before it makes the image, and the host's make refuses to make an x86-64 root with the desktops closure there without it. A Linux host without QEMU stages it in the `gnu-portal-wlr` step when `vendor/gnu/downloads/` has it, and keeps Debian's otherwise.

## Tests

The ScreenCast consumer's `-i` offers the implicit modifier alone where EGL lists none, as OBS does, and so makes the allocation that failed ([`tests/graphics/screencast/`](../../../tests/graphics/screencast/Readme.md)).

Measured in the graphics tests' Debian guest on QEMU's `virtio-vga-gl` with the rebuilt package installed: OBS 30.2.3 recorded the moving pattern in DMA-BUF buffers with the implicit modifier, 1,729 distinct frames of 1,737, after one fallback to `gbm_bo_create`, where Debian's package fell back 2,810 times in 30 s, added no buffer and recorded one black frame; the consumer's `-i` passed, 60 frames of 60 in DMA-BUF buffers.
