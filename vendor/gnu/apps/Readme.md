# The apps layer

This directory adds desktop programs to the x86-64 [GNU system](../Readme.md). A program that Debian does not package is its vendor's own build for Linux, fetched for the person who builds the image, checked against a pinned digest, and installed unmodified under its own license, with the Debian packages it depends on taken into the [desktops layer's](../desktops/Readme.md) closure. A program that Debian packages is those packages, pinned and taken into the same closure. Nothing of a package is committed but its recipe, its list of Debian packages and the configuration the root gives it. The layer has two packages: Zoom Workplace, `zoom`, a vendor's build, and OBS Studio, `obs`, Debian's. A package is installed only when the builder names it.

## Use

`GNU_APPS` lists the packages the GNU root gets, by the names of their recipes in [`packages/`](packages), or is `all` for every package; it is empty by default. The packages are x86-64 programs, so the variable needs `ARCH=x86_64`:

    make ARCH=x86_64 GNU_APPS=zoom os-real-gnu-ext2
    make ARCH=x86_64 GNU_APPS=all machine

`make ARCH=x86_64 GNU_APPS=zoom gnu-apps` fetches and stages the packages without building the root. A change to the list, to a recipe, to a package's Debian list or to [`root/`](root) builds the root again; [`mk/gnu-desktops.mk`](../../../mk/gnu-desktops.mk) has the rules. The release to the installed machine builds with `GNU_APPS=all` (`tools/flow/release.sh`), and so does the root `tests/run zoom` boots.

On the machine a vendor's build is a directory of `/opt`, as its vendor published it, and a Debian package is where Debian puts it; each has its desktop entry in the desktops' menus. Its page in the manual says how it runs there: [zoom(1)](../../../man/man1/zoom.1) and [obs(1)](../../../man/man1/obs.1).

## Interfaces

A package of the layer is:

* `packages/NAME.sh`, its recipe, in the agents layer's format ([`../agents/Readme.md`](../agents/Readme.md#recipes)): `VERSION`, `LICENSE`, `FILES` and `NOTICES`, and the functions `package_stage`, `package_verify` and `package_check`.
* `NAME.list`, when the program needs Debian's libraries or is Debian's: the Debian packages it depends on, or that are the program, in the Debian layer's format ([`../debian/Readme.md`](../debian/Readme.md)), each a concrete trixie package. The desktops closure takes it when `GNU_APPS` selects the package.

The recipe of a program that Debian packages sets `DEBIAN` to those packages and leaves out `FILES`, `NOTICES` and `package_stage`, so that its stage is empty; `fetch_agents.sh` refuses it unless `NAME.list` pins each of `DEBIAN` at the recipe's `VERSION`. A new version of such a program changes the two files together.

`root/` holds the files the root gets when `GNU_APPS` selects any package, copied as they are, as a desktop's `root/` is.

## Sources and license

| Package | Version | License | From | Pinned by |
| --- | --- | --- | --- | --- |
| [`zoom`](packages/zoom.sh) | 7.2.5.6661 | Zoom Terms of Service | `zoom_amd64.deb` at `https://cdn.zoom.us/prod/7.2.5.6661/` | its SHA-256, `5cd7b9f1e6dc7226a44193df23d0664790496e8267f26152b0cbbd5888025444`, and its control file's package, version and architecture |
| [`obs`](packages/obs.sh) | 30.2.3+dfsg-3 | GPL-2.0-or-later | Debian's `obs-studio` and `obs-plugins` in trixie | the Debian layer's signed snapshot, and [`obs.list`](obs.list)'s versions |

A package keeps its vendor's license, which the recipe names in `LICENSE` and installs beside the program; `NOTICES` lists those files, and the stage fails without them. Zoom publishes neither a digest nor a signature for its package, so the pin is the digest of the file as it was first fetched for this layer. The package has no license file, and its control file's `License` reads "see https://www.zoom.us/", so the recipe writes `/usr/share/doc/zoom/copyright`, which names Zoom's [Terms of Service](https://www.zoom.com/en/trust/terms/). Zoom is proprietary: the recipe fetches it for the person who builds the image, and nothing of it is redistributed. A Debian package's notices are its `/usr/share/doc/PACKAGE/copyright`, which comes with it from Debian; OBS Studio is under the GNU General Public License, version 2 or later. The recipes, the lists and `root/` are in-house.

## Design

### Fetching and staging

`fetch_agents.sh -l apps NAME...` fetches, checks and stages a package as it does the agents' ([`../agents/Readme.md`](../agents/Readme.md#fetching-and-staging)): its downloads go once to `../downloads/apps/NAME/`, which Git ignores, and are checked against their digests at each use, and the stage is `apps/NAME/` of the layer's build tree, `build/x86_64/vendor/gnu/apps/NAME/`, made from nothing. Make runs it behind a stamp for each package, `apps/NAME.stamp`. [`install_root.sh`](../install_root.sh) copies each selected stage into the root after the agents' packages, and refuses a file the root already has.

### Zoom

Zoom's package is a Debian package, `zoom_amd64.deb`, which `package_verify` checks names `zoom`, version 7.2.5.6661, for amd64, and `package_stage` unpacks with `dpkg-deb -x`, unmodified: `/opt/zoom`, with Zoom's programs, its own Qt 6, FFmpeg and CEF, Chromium embedded as `ZoomWebviewHost`; `/usr/bin/zoom`, an absolute link to `/opt/zoom/ZoomLauncher`; the desktop entry `Zoom.desktop`; its icons; and its MIME type, `application/x-zoom`. `package_check` requires `/opt/zoom/version.txt` to read the recipe's version and the three programs to be there.

Its maintainer scripts are not run. What its postinst does is done as follows:

* It runs `update-mime-database` and `update-desktop-database` over the system's directories. `install_root.sh` runs both over the whole root once every part is in it, since an index of one stage would be the wrong index for the root. The desktop database maps the entry's scheme handlers, `zoommtg:` and `zoomus:` among them, to Zoom, which is how a meeting's link in the browser reaches it.
* It makes `/opt/zoom/cef/chrome_sandbox` set-uid root, for a Chromium that cannot make a user namespace. Rach2 lets every account make one, so CEF uses its namespace sandbox, as Debian's own Chromium does. The image's set-id guard refuses a set-id file its manifest does not declare, so the helper keeps the mode 0755 the package gives it.
* It writes an AppArmor profile only where `/etc/apparmor.d/abi/4.0` exists. Rach2 has no AppArmor, so there is none.

[`zoom.list`](zoom.list) has the package's `Depends`, read from its control file: 30 names, 29 packages, since `libgbm1` is named twice. Each is mapped to the trixie amd64 package that satisfies it at the snapshot the Debian layer pins, `libglib2.0-0` to `libglib2.0-0t64`, which provides it, and the others to themselves, and each is pinned at the version that snapshot resolves, so that a moved snapshot stops the closure instead of changing Zoom's libraries. The two versioned dependencies hold: `libfreetype6` 2.13.3+dfsg-1+deb13u1 is at least 2.6, and `libgbm1` 25.0.7-2+deb13u1 at least 17.1.0~rc2. Its `Recommends`, `libegl1-mesa` and `libgl1-mesa-glx`, name packages trixie no longer has; their successors, `libegl1` and `libgl1`, are in the desktop closure. With their own dependencies the list resolves to 239 packages, of which the desktop, video and games closures lack 32, `ibus` and its GObject bindings the largest part. The ports supply `libatomic1` and `libsqlite3-0`'s libraries, so `install_root.sh` leaves those two out of the root.

[`root/etc/skel/.config/zoomus.conf`](root/etc/skel/.config/zoomus.conf) sets `enableWaylandShare=true`, so that Zoom shares the screen through the desktop portal's ScreenCast and PipeWire, and `xwayland=false`, so that it runs as a Wayland client with no X server. The session copies `/etc/skel` into the desktop user's home on its first session, overwriting nothing, so a setting changed in Zoom survives the next session ([`../desktop/Readme.md`](../desktop/Readme.md)). Zoom's desktop entry is used as it is: its `Exec=/usr/bin/zoom %U` runs `ZoomLauncher`, which starts `/opt/zoom/zoom` with `LD_LIBRARY_PATH=/opt/zoom/Qt/lib:/opt/zoom/cef:/opt/zoom`, since the RUNPATHs of Zoom's programs name directories of Zoom's build machine. With this `zoomus.conf` it leaves `QT_QPA_PLATFORM` empty, so that Qt takes Wayland; with no `zoomus.conf` it sets `xcb`, which needs an X server. Under that library path the root's `ldd` finds every library of `/opt/zoom/zoom` and `/opt/zoom/ZoomWebviewHost`: 21 and 8 of them in `/opt/zoom`, 65 and 90 in the root; without it, Zoom's own Qt, CEF and FFmpeg are not found, since nothing else names their directories.

### OBS

OBS Studio is Debian's: [`obs.list`](obs.list) pins `obs-studio` and `obs-plugins` at 30.2.3+dfsg-3, and the desktops closure resolves what they depend on from the snapshot the Debian layer pins and verifies. `obs-studio` has the program, `/usr/bin/obs`, its desktop entry `com.obsproject.Studio.desktop`, whose name in the menus is "OBS Studio", and the plugins of its own sources and outputs, x264's encoder and FFmpeg's encoders and muxer among them, under `/usr/lib/MULTIARCH/obs-plugins`; it depends on `libobs0t64`, OBS's libraries, and on Qt 6, FFmpeg 7, LuaJIT and Python 3.13. `obs-studio` only recommends `obs-plugins`, which the list names because it has the screen source, `linux-pipewire.so`, the one OBS takes the screen through on Wayland, and the ALSA and JACK sources. The list also names two of the packages `libqt6gui6` only recommends. `qt6-svg-plugins` has Qt's SVG image format and icon engine: OBS's themes draw their checkboxes and many of their icons from SVG images, and without the plugins Qt draws neither. `qt6-gtk-platformtheme` has Qt's GTK 3 platform theme, which Qt asks for first when `XDG_CURRENT_DESKTOP` names a GTK desktop, GNOME, Cinnamon, Pantheon, Unity, MATE, Xfce or LXDE; the Xfce session sets it to `XFCE`, so there OBS takes GTK's palette and file dialogs, as under Debian's Xfce, while under Sway Qt keeps its own. It brings `gnome-themes-extra-data`, GTK's Adwaita and HighContrast themes, with it. Of `libqt6gui6`'s other recommends, `qt6-wayland`, the Wayland platform with its decorations and shell integration, comes in as a dependency of `obs-studio`, as do the TIFF and WebP formats of `qt6-image-formats-plugins`; `qt6-qpa-plugins` has only the VNC platform and TUIO touch, and the list leaves it out. OBS is the root's only Qt program: no other package of the desktops, games or i386 closures links Qt 5 or Qt 6, and Zoom brings its own. Its VLC plugin cannot open `libvlc.so.5`, which it opens at run time and the root lacks, and its DeckLink plugin finds no DeckLink driver; OBS goes on without both. Under the root's `ldd`, `/usr/bin/obs`, `obs-ffmpeg-mux`, OBS's four libraries and each of its 20 plugins and two scripting modules find every library they link. [`packages/obs.sh`](packages/obs.sh) stages nothing; it names the two packages, and `fetch_agents.sh` checks that the list pins both at its version. No maintainer script runs: `obs-studio`'s postinst only compiles the Python of OBS's scripts to bytecode, which Python otherwise does in memory as it loads them, and `libobs0t64`'s trigger runs `ldconfig`, which the image's build runs over the whole root.

The screen comes through the desktop portal's ScreenCast and PipeWire, as Zoom's does, and the sound through PulseAudio, which OBS's own PulseAudio source reads. OBS's VA-API encoder uses the root's libva and Intel's i965 driver from the video layer ([`../debian/Readme.md`](../debian/Readme.md)), which encodes H.264 on the installed machine's GPU.

## Limits

* The packages are for x86-64 only, and the layer builds on an x86-64 Linux host or in the tooling machine, as the rest of the GNU layer does.
* Zoom 7.2.5 stops a few seconds after its start when PulseAudio has neither sink nor source, as on a machine with no sound device.
* Zoom 7.2.5 widens its meeting window by the participants panel's width when the panel opens docked, even when the window is maximized, so the panel can run past the screen's edge; [zoom(1)](../../../man/man1/zoom.1) says how to keep the panel in a window of its own.
* Zoom 7.2.5 as an X11 client, which `ZoomLauncher` makes it when `~/.config/zoomus.conf` does not say `xwayland=false`, as when the file is empty, takes no press whose only motion before it brought the pointer onto its window from another surface in one jump; in QEMU five such presses on its settings window missed, and two of them reached its home window under it. The image's `zoomus.conf` says `xwayland=false`, and as a Wayland client Zoom takes them ([zoom(1)](../../../man/man1/zoom.1), [`dev-log/upstream.md`](../../../dev-log/upstream.md)).
* Once, in QEMU, right after Zoom's test meeting had ended, Zoom's Settings was not on the screen 4.1 s and 12.7 s after a click on the home window's Settings, nor 4.1 s after a second click on its gear, and was up 39.4 s after the first click, in the next picture, taken after a pointer motion; whether the clicks were taken, and when the window came, is not known. Closed and opened again it showed within 0.8 s, and in another session it showed 0.23 s after one click in a newly started Zoom and 0.15 s after one following the same test meeting (the user test's record under `dev-log/`, QEMU's round 8, session A).
* OBS's screen source records black in QEMU on virgl: xdg-desktop-portal-wlr never finishes its buffer negotiation with OBS there, retrying its allocation through GBM's older call without adding a buffer.

## Tests

`tests/run zoom` boots a root with every package of this layer and starts Zoom from its desktop entry in the Xfce session ([`tests/system/suites.md`](../../../tests/system/suites.md)).

`tests/run obs` boots a root with this layer's OBS alone, starts OBS from the menu of Xfce and of Sway, records the screen and a tone, and judges the file on the host (`tests/graphics/obs.py`).
