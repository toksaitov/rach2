# GLib

GLib's `libgio`, with which the desktop's programs save their files, rebuilt from Debian's glib2.0 2.84.4-3~deb13u5 with one repair of upstream's, so that a save that fails, as on a full disk, leaves the old file as it was. Every GNU root takes it in place of Debian's, for amd64 and for i386, and keeps the rest of the package.

## Sources and license

[`sources.txt`](sources.txt) pins Debian's source package, the `.dsc` with its two upstream archives and the Debian one, from the snapshot of 2026-11-08, by SHA-256. GLib is under the LGPL 2.1 or later; the patch is upstream's commit and the build script is in-house.

## Local changes

* [`failed-replace.patch`](failed-replace.patch), upstream's fd3c6a06 of GLib 2.91.1: `g_file_replace_contents` writes a temporary file and renames it over the old one as it closes the stream. After a failed write it closed the stream in the same way, which left the file empty or with the bytes that found room. It now closes it cancelled, which removes the temporary file. Mousepad, Thunar, the panel's launchers and GTK's list of places save by this function.

The installed NixOS system has the same repair in its own GLib ([Repaired packages](../../../nix/Readme.md#repaired-packages)).

## Building

`make ARCH=x86_64 gnu-glib` and `make gnu-glib` run [`build_glib.sh`](build_glib.sh), which boots the Debian builder guest of [`tests/graphics/debian-ref`](../../../tests/graphics/debian-ref) as a light guest of 2 processors and builds the package there with Debian's rules and flags, for i386 as a cross build. The tests, the documents and the introspection data are left out. From the package it takes `libgio-2.0.so.0.8400.4` alone, the one library the patch changes, and checks it against [`libs.sha256`](libs.sha256), so a build that gives other bytes stops. An i686 tree builds i386's, an x86-64 tree both, the second for its i386 layer.

The setting `GNU_GLIB` has [`install_root.sh`](../install_root.sh) put the library in the place of Debian's, once every closure is in; a root whose GLib is of another version is refused. Where the builder guest does not run, the root takes the libraries a build made, both files of `work/glib/libs` in an x86-64 Linux host's GNU build tree, copied to `vendor/gnu/downloads/`; without them it keeps Debian's, which has the fault.

## Updating

When the Debian snapshot has another GLib, pin its source package in `sources.txt`, set `VERSION` and `LIB` in the script and the library's name in `install_root.sh` and `mk/gnu-extra.mk`, build, and write the digests that the build prints into `libs.sha256`. Drop the directory with a GLib that has the commit.

## Tests

The row `glib` of `tests/run gnu` saves a file by the function past the limit of a file's size and requires the old text; it fails in a root that kept Debian's library.
