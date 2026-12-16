# Build the server with the same FreeRDP sources and patches as the host build.
{ lib, stdenv, fetchurl, cmake, ninja, pkg-config, openssl, zlib }:
let
  files = paths: lib.fileset.toSource {
    root = ../..;
    fileset = lib.fileset.unions paths;
  };
  sources = lib.splitString "\n" (builtins.readFile ../../vendor/gnu/sources-extra.txt);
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
    src = files [ ../../vendor/freerdp ];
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
  src = files [
    ../../rdp
    ../../mk
    ../../term
    ../../tools/font/mkunifont.c
    ../../vendor/unifont/unifont_all-18.0.01.hex.gz
    ../../man/man8/rdpd.8
    ../../man/man8/rdp-cred.8
  ];
  buildInputs = [ openssl freerdp ];
  enableParallelBuilding = true;
  buildPhase = ''
    runHook preBuild
    make -j"$NIX_BUILD_CORES" -C rdp CC="$CC" FREERDP_DIR=${freerdp} FREERDP_STAMP= server
    "$CC" -O2 -o build/mkunifont tools/font/mkunifont.c term/unifont.c
    gzip -dc vendor/unifont/unifont_all-18.0.01.hex.gz > build/unifont.hex
    build/mkunifont build/unifont.hex build/unifont.font
    runHook postBuild
  '';
  installPhase = ''
    runHook preInstall
    install -Dm755 -t "$out/libexec" build/rdp/{rdpd,rdp-session,rdp-connection}
    install -Dm755 build/rdp/rdp-cred "$out/bin/rdp-cred"
    ln -s ../libexec/rdpd "$out/bin/rdpd"
    install -Dm644 build/unifont.font "$out/unifont/unifont.font"
    install -Dm644 -t "$out/share/man/man8" man/man8/{rdpd,rdp-cred}.8
    runHook postInstall
  '';
}
