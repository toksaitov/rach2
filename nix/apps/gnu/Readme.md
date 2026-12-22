# The GNU root's programs

The module runs programs of the machine's GNU root in the installed system's desktop, unchanged, as they were built and tested there: OBS Studio ([obs](../obs/Readme.md)) and Zoom ([zoom](../zoom/Readme.md)). It mounts the GNU root's partition read only at `/run/rach2-gnu`, and gives `rach2.apps` the package of each program, a launcher that runs the program from that root in [bubblewrap](https://github.com/containers/bubblewrap), as pressure-vessel runs a game in Steam's runtime. The program keeps the root's own libraries, Qt, FFmpeg, Mesa and fonts, and the version that wrote the user's settings on the GNU root, so the settings are read as they are. Of the [apps layer](../../../vendor/gnu/apps/Readme.md), Steam is nixpkgs' ([steam](../steam/Readme.md)), and OBS Studio and Zoom are this module's.

## Use

A module of `nix/apps` imports `../gnu` and sets one entry of `rach2.apps`, whose `package` is `config.rach2.gnu.program NAME PATH`, the launcher `bin/NAME` that runs PATH of the GNU root:

```nix
rach2.apps.zoom = {
  package = config.rach2.gnu.program "zoom" "/usr/bin/zoom";
  program = "bin/zoom";
  desktop.desktopName = "Zoom Workplace";
};
```

The program starts from its menu entry or as `NAME` from a terminal of the session, which it shares: its windows, its sound and its screen are the session's. A machine whose GNU root lacks the program, or has no GNU root at `/dev/disk0p3`, starts nothing; the launcher says why on stderr and in a notice of the desktop. A new version of a program comes with a new GNU root, which a release installs.

## Interfaces

* `rach2-gnu.service` mounts `/dev/disk0p3`, the GNU root's partition, the third of the first disk by the kernel's name, read only, `nosuid` and `nodev`, at `/run/rach2-gnu`, mode 0755, which every account reaches; the files keep their own modes, so the root's `/etc/shadow` and `/etc/wpa_supplicant` stay root's. The kernel refuses a second mount of a partition, so when root or another unit has mounted it, the service binds that mount instead. A partition without `/usr/bin` and `/lib64/ld-linux-x86-64.so.2` is unmounted again, lazily, since another service's start may hold its copy of the mount. The service never fails, and the mount stays until the machine stops.
* `rach2.gnu.program NAME PATH` is a package whose `bin/NAME` runs [run.sh](run.sh) with PATH and its arguments.
* `RACH2_GNU_ROOT` names another directory than `/run/rach2-gnu` as the root, for a check of an image mounted elsewhere.

## Design

[run.sh](run.sh) makes the program's file system on a new tmpfs, with the order of [nixpkgs' buildFHSEnv](https://github.com/NixOS/nixpkgs/tree/master/pkgs/build-support/build-fhsenv-bubblewrap), which already runs programs on Rach2's kernel: the GNU root's `/bin`, `/lib`, `/lib64`, `/sbin`, `/usr`, `/opt` and `/var`, read only, and each other directory at the top of the system's, `/dev`, `/proc`, `/sys`, `/run`, `/tmp`, `/home` and `/data` among them, as they are. The root's `/var/run`, to which its `/run` links, is the system's `/run`, and its `/var/tmp` the system's. `/etc` is a tmpfs with each file of the root's `/etc` but those that describe this machine and its accounts, `passwd`, `group`, `hosts`, `hostname`, `resolv.conf` and `machine-id`, which are the system's. `/etc/localtime` links to the root's zoneinfo of the zone the system's link names, and `/etc/timezone` holds that name, since Qt and ICU read the zone's name from the link. A link of the root's is kept as a link, so the root's absolute links, such as `/usr/bin/zoom` to `/opt/zoom/ZoomLauncher`, lead into the root.

So the program reaches what the session's programs reach: the Wayland socket and X11's, PipeWire's and PulseAudio's sockets in `/run/user/UID`, the session's bus with its portals, through which OBS and Zoom take the screen with xdg-desktop-portal-wlr, the camera's `/dev/video*` and the sound devices, with the access the session's ACLs give the user, and the user's files. Only bubblewrap's own user namespace is new, which keeps the user's numbers, so the program's bus, sockets and files see the same user. A program that makes a namespace of its own, as Zoom's embedded Chromium does for its sandbox, makes it below that one; Rach2 nests seven.

The launcher drops every variable whose value names the Nix store, a profile or NixOS's `/run/current-system`, `/run/wrappers` and `/run/opengl-driver`, and the loader's and NixOS's own, `LD_*`, `LOCALE_ARCHIVE` and `NIX_*`, since a library of the root would load a module of another glibc, GTK or Qt that one names. `PATH` and `XDG_DATA_DIRS` are the root's defaults, and `XDG_CONFIG_DIRS` is `/etc/xdg/rach2-xfce:/etc/xdg`, as the GNU root's Xfce session gives its programs. The session's other variables stay: `WAYLAND_DISPLAY`, `DISPLAY`, `XDG_RUNTIME_DIR`, `DBUS_SESSION_BUS_ADDRESS`, `PULSE_SERVER` over the remote desktop, `XDG_CONFIG_HOME`, `XDG_CURRENT_DESKTOP`, `QT_QPA_PLATFORM`, `GDK_BACKEND`, the language and the keyboard's.

The program starts in the directory it was started from, in which a terminal program's arguments name their files, wherever the file system has the system's directory there: in the home, `/data`, `/tmp`, `/var/tmp`, `/nix` or `/run`, among others. At `/`, and under `/etc` and the root's own directories but `/var/tmp`, which hold the root's files in place of the system's, it starts in the home, and says so on stderr but at `/`.

## Limits

* The root's programs are x86-64 and the module is for an x86-64 machine with a GNU root built with the [apps layer](../../../vendor/gnu/apps/Readme.md).
* The menu entries take their icons from `/run/rach2-gnu`, so a machine without the mount shows none.
* A program of the root cannot run a program of the system, whose paths are in the Nix store and whose variables the launcher drops.

## Tests

On the testing host, with the GNU root image built and mounted read only with fuse2fs at `DIR`, `RACH2_GNU_ROOT=DIR obs --version` runs the root's OBS in the sandbox, and `RACH2_GNU_ROOT=DIR .../run.sh /bin/sh` gives a shell in it, in which `ldd` reads each program's libraries. The proof of each program in a session is in its own Readme.
