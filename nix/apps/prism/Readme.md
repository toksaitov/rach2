# Prism Launcher

Prism Launcher 12.0.0 is the project's x86-64 Qt 6 portable release, unpacked as published. The module starts it with per-user data in `$XDG_DATA_HOME/PrismLauncher`, or `$HOME/.local/share/PrismLauncher`, and puts Temurin 25 first on the launcher's path. Prism is licensed under GPL version 3 or later. Mojang supplies the game files at launch under its own terms. [Prism's Linux releases](https://prismlauncher.org/download/linux/) [Mojang's demo](https://www.minecraft.net/en-us/free-trial)

## Use

Start Prism Launcher from the Game menu. Add an instance for Minecraft 26.1.2, which requires Java 25. In the instance editor under Settings, Java, select the `bin/java` from `with-java25 sh -c 'printf "%s\n" "$JAVA_HOME"'`. Use the arrow beside Launch with an empty account list to play the demo. Use the same player name when reopening the world.

## Tests

Run `sh prove.sh demo` from a graphical session with the module installed. Follow its prompts to play, save and reopen a fresh demo. It reads the world's saved statistics for movement, a mined block and two departures, then removes the separate profile. Russian appeared in the toolbar and dialogs in the Linux guest. The catalogue has no Kyrgyz entry. The launcher offers its languages in Quick Setup and in Settings.

Import `appimage.nix` with `default.nix` to repeat `sh prove.sh appimage`. This uses the matching upstream AppImage's own FUSE runtime and checks for a FUSE mount, an unmount and a version reply. The runtime serves the mount from a second process of the image, which unmounts only after it finds the launcher gone, so the script waits for that process to end before it looks for the mount.

The Linux guest downloaded Minecraft 26.1.2 with an empty account list. The first demo launch used Microsoft Java 25.0.5.1, which Prism fetched automatically. Temurin 25.0.5.1+2 reopened the same world and showed the mined block still missing. The saved statistics recorded 863 cm walked, one grass block mined and two departures. The AppImage mounted as `fuse.PrismLauncher.AppImage`, unmounted and replied with version 12.0.0.

On Rach2's installed desktop in QEMU both scripts passed. Prism first opens on Quick Setup's language page, whose list has Russian and no Kyrgyz. A language chosen there or in Settings with a fresh profile is downloaded and saved but takes effect only at the next start, a fault of Prism's own recorded in `dev-log/92-apps/upstream.md`; the next start showed Russian in the toolbar and dialogs. With Temurin 25 the demo walked 818 cm, mined five blocks and reopened the world in a second session with the blocks still gone. The AppImage mounted, unmounted and replied with version 12.0.0.

On the Lenovo, on 2026-12-17, the AppImage mounted, unmounted and replied with version 12.0.0. The demo world waits for the owner's sitting.
