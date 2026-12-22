# Blender

Blender 4.5.17 LTS is the Blender Foundation's Linux x64 release. It is unpacked with its notices under the store path. [Release archive](https://download.blender.org/release/Blender4.5/)

## Use

Start Blender from the Graphics menu or type `blender`. The launcher requests the OpenGL backend. Use `LIBGL_ALWAYS_SOFTWARE=1 blender` for Mesa's software display driver. In a scene, select Cycles and CPU to render without a supported compute GPU.

## Local changes

The release's Python modules are compiled when the package is built. The release carries compiled copies of 855 of its 2467 modules, and each names the time of its source; the store sets every file's time to 1, so Python refused them all, could write no others into the store, and compiled what it loaded at every start. The package's copies name no time (`--invalidation-mode unchecked-hash`), so Python takes them as they are. Blender must be updated with the nixpkgs Python of its own minor version, which the build checks.

## Limits

The Lenovo's HD 4400 has OpenGL 4.6 on Crocus in the Linux reference measurements. It has Vulkan 1.2, 15 GiB of system RAM, and two CPU cores with four threads. This build uses OpenGL for the viewport and CPU Cycles for the proof. Blender lists Broadwell as the minimum supported Intel graphics generation for the 4.x line. [Lenovo measurements](../../../dev-log/76-graphics/research/work/tonight/lenovo.md) [Blender's Haswell issue](https://projects.blender.org/blender/blender/issues/115244)

## Tests

Run `sh prove.sh` with the module installed. It edits the startup scene, saves a `.blend`, renders a 64 by 64 frame in Cycles on the CPU, reopens the file, checks the edit and compares the pixels of the two PNGs. Both Russian and Kyrgyz appeared in the menus of the Linux guest. Some labels remain in English. Preferences, Interface, Translation selects the language.

On Rach2's installed desktop in QEMU `prove.sh` passed. Blender 4.5.17 LTS first opens on its viewport under the Quick Setup splash. Russian and Kyrgyz appeared in its menus, again with some labels in English.

On the Lenovo, on 2026-12-17, `prove.sh` passed. EEVEE rendered the startup scene at 1920x1080 in 26 s on `Mesa Intel(R) HD Graphics 4400 (HSW GT2)`.
