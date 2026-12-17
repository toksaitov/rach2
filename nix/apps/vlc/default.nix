# VideoLAN's Ubuntu amd64 packages, in the layout the binaries expect.
{ lib, pkgs, ... }:
let
  version = "4.0.0~rc1~~git20261214+r113292+449~ubuntu26.04.1";
  ppa = "https://ppa.launchpadcontent.net/videolan/master-daily/ubuntu/pool/main/v/vlc";
  fetchDeb = name: arch: sha256: pkgs.fetchurl {
    name = "${name}-4.0.0-rc1-r113292-${arch}.deb";
    url = "${ppa}/${name}_${version}_${arch}.deb";
    inherit sha256;
  };
  amd64 = name: fetchDeb name "amd64";
  all = name: fetchDeb name "all";
  # The precompiled QML in VideoLAN's Qt plug-in requires Ubuntu's Qt minor.
  qt = pkgs.runCommand "vlc-ubuntu-qt-6.10.2" {
    nativeBuildInputs = [ pkgs.dpkg ];
    srcs = map (line:
      let fields = lib.splitString " " line;
      in pkgs.fetchurl {
        url = "https://archive.ubuntu.com/ubuntu/${builtins.elemAt fields 0}";
        sha256 = builtins.elemAt fields 1;
      }
    ) (lib.filter (line: line != "") (lib.splitString "\n" (builtins.readFile ./qt6.sources)));
  } ''
    mkdir -p "$out"
    for deb in $srcs; do
      dpkg-deb --fsys-tarfile "$deb" | tar -x -C "$out" --no-same-owner --no-same-permissions
    done
  '';
  qtLib = "${qt}/usr/lib/x86_64-linux-gnu";
  package = pkgs.runCommand "videolan-vlc-r113292-upstream" {
    nativeBuildInputs = [ pkgs.dpkg ];
    srcs = [
      (amd64 "libvlc-bin" "5f4ef1464cdfee500732ac2d0fe57cdcf3ccb6229c9baf53782d608237ca3321")
      (amd64 "libvlc5" "243a6f206d4abd6d29c5beece12be8675cc0d6962a6a1136e058aa635ff73379")
      (amd64 "libvlccore9" "34f140956ccec6857d3271b67f9b1c029af37f66aa6458837fc26c4d8764c3ff")
      (amd64 "vlc" "55c1df6f191e14506c83980dd453844ae52672d5753dc94ea07d052afd09df6b")
      (amd64 "vlc-bin" "33c5486963def59e0fc6e5231af38fb77bf33305fc6654f0d787f6b73b4cfaac")
      (all "vlc-data" "74e75234acdd68ccf5ac9acaa38cd22bfe3b2d0385524814cccde25158a65edf")
      (all "vlc-l10n" "9e133d0f874013a3b5af8ed3853f1e6642825aea4a8d5999f5dab58720477d31")
      (amd64 "vlc-plugin-base" "6ab8af6641494035b2792971e1be30accc417218c0003f97bda1bec83a89ea77")
      (amd64 "vlc-plugin-qt" "45b464746258db4b14621aab1ce3ceb153d18f5c0ba942af39288b6080c0e1e2")
      (amd64 "vlc-plugin-video-output" "4d596becd264d3acbb717183219e427d7947f5809cbbbaa9bfcf14ae4a700e92")
    ];
  } ''
    mkdir -p "$out"
    for deb in $srcs; do
      dpkg-deb --fsys-tarfile "$deb" | tar -x -C "$out" --no-same-owner --no-same-permissions
    done
    ln -s usr/lib/x86_64-linux-gnu "$out/lib"
    ln -s usr/share "$out/share"
    test -x "$out/usr/bin/vlc"
  '';
  letterbox = pkgs.runCommandCC "vlc-wayland-letterbox-r113292" {
    nativeBuildInputs = [ pkgs.pkg-config ];
    buildInputs = [ pkgs.wayland ];
    src = pkgs.fetchurl {
      url = "${ppa}/vlc_${version}.tar.xz";
      sha256 = "ec097f83b6c9c699bd522b0ac2abd4ef04efc38b90f2409c6d88173bebd9996a";
    };
  } ''
    mkdir source
    tar -xf "$src" -C source --strip-components=1
    wayland=source/modules/video_output/wayland
    plugins="$out/lib/vlc/plugins"
    mkdir -p "$plugins"
    $CC -std=gnu11 -D_GNU_SOURCE -DVLC_DYNAMIC_PLUGIN -DMODULE_NAME=rach2_wl_shm \
      -fPIC -fvisibility=hidden -shared -Wl,-z,defs \
      -Isource/include -I"$wayland" $(pkg-config --cflags wayland-client) \
      ${./letterbox.c} "$wayland/registry.c" \
      -L${package}/lib -l:libvlccore.so.9 $(pkg-config --libs wayland-client) \
      -o "$plugins/librach2_wl_shm_plugin.so"
  '';
in
{
  rach2.apps.vlc = {
    inherit package;
    program = "usr/bin/vlc";
    pages = [ ../../../man/man1/vlc.1 ];
    arguments = [
      # Paint the whole window even on the reference guest without a GPU.
      "--vout=rach2_wl_shm,wl_shm,any"
      # Resizing to the video's dimensions can move the controls off screen.
      "--no-qt-video-autoresize"
      # VLC cannot draw subtitles on a picture that stays in the GPU's memory.
      "--no-hw-dec"
      # VLC's own title bar on Wayland saves the window's size with its
      # shadow, and the window grows by the shadow at each start.
      "--qt-titlebar"
    ];
    prepare = "${pkgs.python3.interpreter} -I ${./geometry.py}";
    environment = {
      VLC_PLUGIN_PATH = "${letterbox}/lib/vlc/plugins";
      VLC_LIB_PATH = "${package}/lib/vlc";
      VLC_DATA_PATH = "${package}/share/vlc";
      LD_LIBRARY_PATH = "${package}/lib/vlc:${qtLib}";
      QT_PLUGIN_PATH = "${qtLib}/qt6/plugins";
      QML_IMPORT_PATH = "${qtLib}/qt6/qml";
      QML_DISK_CACHE = "aot-bytecode,qmlc";
    };
    libraries = p: with p; [
      package
      brotli
      dav1d
      double-conversion
      ffmpeg_8.lib
      flac
      gnutls
      icu78
      libarchive
      libass
      libb2
      libdvbpsi
      libebml
      libgcrypt
      libidn
      libinput
      libkrb5
      libmatroska
      libogg
      libpng
      libproxy
      libva
      libvorbis
      libxcb-cursor
      libxcb-image
      libxcb-keysyms
      libxcb-render-util
      libxcb-util
      libxcb-wm
      libxml2
      md4c
      mpg123
      mtdev
      ncurses
      opus
      pcre2
      taglib
      tslib
      zlib
      zstd
    ];
    desktop = {
      desktopName = "VLC media player";
      icon = "${package}/share/icons/hicolor/128x128/apps/vlc.png";
      startupWMClass = "vlc";
      categories = [ "AudioVideo" "Player" ];
      mimeTypes = [ "video/mp4" "video/x-matroska" "video/webm" "audio/mpeg" "audio/flac" ];
    };
  };

  systemd.tmpfiles.settings.vlc = lib.genAttrs [
    "/usr/share/locale/ru/LC_MESSAGES/vlc.mo"
    "/usr/share/locale/ky/LC_MESSAGES/vlc.mo"
  ] (path: { "L+".argument = "${package}${path}"; });
}
