# Build the server with the same FreeRDP sources and patches as the host build.
{ lib, stdenv, callPackage, fetchurl, cmake, ninja, pkg-config, openssl, zlib,
  wayland, wayland-scanner, libxkbcommon, pipewire, libdrm, ffmpeg,
  libva, libglvnd, libgbm, glib, fuse3, libpng, pam }:
let
  source = import ./sources.nix lib;
  files = fileset: lib.fileset.toSource {
    root = ../..;
    inherit fileset;
  };
  sources = lib.splitString "\n" (builtins.readFile source.pins);
  pin = name:
    let
      fields = lib.splitString " " (lib.findFirst (lib.hasPrefix "${name} ") null sources);
    in fetchurl {
      url = builtins.elemAt fields 2;
      sha256 = builtins.elemAt fields 3;
    };
  freerdp = stdenv.mkDerivation {
    pname = "rach2-freerdp";
    version = "3.34.2";
    src = files source.freerdp;
    nativeBuildInputs = [ cmake ninja pkg-config ];
    buildInputs = [ openssl zlib ];
    dontUseCmakeConfigure = true;
    dontUseNinjaBuild = true;
    dontUseNinjaInstall = true;
    buildPhase = ''
      runHook preBuild
      FREERDP_STAGE="$out" FREERDP_JOBS="$NIX_BUILD_CORES" \
        sh vendor/freerdp/build_freerdp.sh ${pin "freerdp"} ${pin "openh264"}
      runHook postBuild
    '';
    dontInstall = true;
  };
in
stdenv.mkDerivation {
  pname = "rach2-rdp";
  version = "1";
  outputs = [ "out" "tools" ];
  src = files source.server;
  nativeBuildInputs = [ pkg-config wayland-scanner ];
  buildInputs = [
    openssl freerdp wayland libxkbcommon pipewire libdrm ffmpeg libva libglvnd libgbm
    glib fuse3 libpng pam
  ];
  enableParallelBuilding = true;
  buildPhase = ''
    runHook preBuild
    make -j"$NIX_BUILD_CORES" -C rdp CC="$CC" FREERDP_DIR=${freerdp} FREERDP_STAMP= capture server probe headless-cases
    "$CC" -O2 -o build/mkunifont tools/font/mkunifont.c term/unifont.c
    gzip -dc vendor/unifont/unifont_all-18.0.01.hex.gz > build/unifont.hex
    build/mkunifont build/unifont.hex build/unifont.font
    runHook postBuild
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 -t "$out/libexec" \
      build/rdp/{rdpd,rdp-session,rdp-connection,rdp-udp,rdp-files,rdp-login}
    ln -s ${callPackage ./xfce.nix { }} "$out/libexec/rdp-xfce"
    install -Dm755 build/rdp/rdp-cred "$out/bin/rdp-cred"
    ln -s ../libexec/rdpd "$out/bin/rdpd"
    install -Dm644 build/unifont.font "$out/unifont/unifont.font"
    install -Dm644 -t "$out/share/man/man8" man/man8/{rdpd,rdp-cred}.8
    install -Dm755 -t "$tools/bin" build/rdp/{rdp-probe,rdp-relay,ntlm-case,gfx-case,damage-case,encoder-case}
    install -Dm755 -t "$tools/bin" build/rdp/{rdp-encodebench,rdp-portal}
    runHook postInstall
  '';
}
