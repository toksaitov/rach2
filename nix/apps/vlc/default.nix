# VideoLAN's Ubuntu amd64 packages, in the layout the binaries expect.
{ lib, pkgs, ... }:
let
  version = "4.0.0~rc1~~git20261227+r113554+449~ubuntu26.04.1";
  ppa = "https://ppa.launchpadcontent.net/videolan/master-daily/ubuntu/pool/main/v/vlc";
  fetchDeb = name: arch: sha256: pkgs.fetchurl {
    name = "${name}-4.0.0-rc1-r113554-${arch}.deb";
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
  package = pkgs.runCommand "videolan-vlc-r113554-upstream" {
    nativeBuildInputs = [ pkgs.dpkg ];
    srcs = [
      (amd64 "libvlc-bin" "df663ac2c429b9d0b0155056eac9448d3858752ad29096c40078033ede59c06d")
      (amd64 "libvlc5" "7836085f74de9403933a0497b07e03b10021cc6040945eb010913c12696af91e")
      (amd64 "libvlccore9" "15a33ca0599ba333e8c30e1ac100153a5e0a6b613b887ccc930de0d28b22f61c")
      (amd64 "vlc" "894252280846437965bf3b4243dddee8e067bb6f41806a54f7f9bd6e59b3bf01")
      (amd64 "vlc-bin" "7387fbce796dbbfdccce44b82133812acdc76e807583a51a34e387c564204ff6")
      (all "vlc-data" "669f89d73667a57bcbbcbca32904599fca00262d7b6c8970c164bd9d6f924691")
      (all "vlc-l10n" "08634f597be54cb0088462aba01de01463be46796393e408b2af982f60844f4a")
      (amd64 "vlc-plugin-base" "5337823c3b1f71325b437d2a662da3a74d0a7e487ee6e5c78bfe9879e02eee19")
      (amd64 "vlc-plugin-qt" "725454704569d4b87b00b0f925325ad6e7a7104c1b2fbba776f31c822bed76ea")
      (amd64 "vlc-plugin-video-output" "790825e979108810b3aff46b357704a98add249c0b364be2e12d093fbdb978cd")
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
  letterbox = pkgs.runCommandCC "vlc-wayland-letterbox-r113554" {
    nativeBuildInputs = [ pkgs.pkg-config ];
    buildInputs = [ pkgs.wayland ];
    src = pkgs.fetchurl {
      url = "${ppa}/vlc_${version}.tar.xz";
      sha256 = "830677b1f2533c959157a12a96439fff47b1846ed5424c3f038da38265edaae1";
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
