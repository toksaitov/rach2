# GE-Proton11-12 as the GNU root stages it at /opt/proton: the release archive
# the tree pins, with DirectInput rebuilt with the process-exit correction
# (vendor/gnu/proton/Readme.md).
{ pkgs }:
let
  inherit (pkgs) lib;
  gnu = ../../../vendor/gnu;

  # The archive that line NAME of the manifest LIST pins: its second field is
  # the version, its third the URL and its fourth the SHA-256. GitHub's
  # archives of a commit have no suffix, so the name gives one.
  pin =
    list: name:
    let
      lines = lib.filter (l: lib.hasPrefix "${name} " l) (lib.splitString "\n" (builtins.readFile list));
      fields = lib.filter (f: f != "") (lib.splitString " " (lib.head lines));
    in
    assert lib.length lines == 1;
    pkgs.fetchurl {
      name = "${name}-${lib.elemAt fields 1}.tar.gz";
      url = lib.elemAt fields 2;
      sha256 = lib.elemAt fields 3;
    };

  sources = gnu + "/proton/sources.txt";

  # dinput.dll and dinput8.dll for x86-64 and i386, built from GE's Valve
  # Wine with the patches fetch_dinput.sh applies, by clang for Windows.
  dinput = pkgs.stdenv.mkDerivation {
    pname = "ge-proton-dinput";
    version = "11-12";
    src = pin sources "wine-source";
    nativeBuildInputs = with pkgs; [
      autoconf
      bison
      flex
      llvmPackages.clang-unwrapped
      llvmPackages.lld
      llvmPackages.llvm
      perl
      python3
    ];
    postPatch = ''
      python3 ${gnu + "/proton/prepare_dinput.py"} ${pin sources "ge-source"} \
        ${pin sources "staging-source"} .
      patch --batch --fuzz=0 -p1 < ${gnu + "/proton/dinput-shutdown.patch"}
      patchShebangs tools dlls/winevulkan/make_vulkan
      XDG_CACHE_HOME="$TMPDIR/cache" python3 dlls/winevulkan/make_vulkan -x vk.xml -X video.xml
      ./tools/make_specfiles
      ./tools/make_requests
      autoreconf -f
    '';
    preConfigure = ''
      mkdir obj
      cd obj
    '';
    configureScript = "../configure";
    configureFlags = [
      "--enable-win64"
      "--enable-archs=x86_64,i386"
      "--with-mingw=clang"
      "--disable-tests"
      "--without-x"
      "--without-freetype"
    ];
    enableParallelBuilding = true;
    buildFlags = [
      "dlls/dinput/x86_64-windows/dinput.dll"
      "dlls/dinput8/x86_64-windows/dinput8.dll"
      "dlls/dinput/i386-windows/dinput.dll"
      "dlls/dinput8/i386-windows/dinput8.dll"
    ];
    installPhase = ''
      for arch in x86_64 i386; do
        for dll in dinput dinput8; do
          install -Dm644 dlls/$dll/$arch-windows/$dll.dll "$out/$arch-windows/$dll.dll"
        done
      done
    '';
    dontFixup = true;
  };
in
pkgs.runCommand "ge-proton-11-12"
  {
    src = pin (gnu + "/sources-extra.txt") "ge-proton";
    # The release's published SHA-512, kept beside the SHA-256 pin.
    sha512 = lib.removePrefix "# ge-proton sha512: " (
      lib.head (
        lib.filter (lib.hasPrefix "# ge-proton sha512: ") (
          lib.splitString "\n" (builtins.readFile (gnu + "/sources-extra.txt"))
        )
      )
    );
  }
  ''
    echo "$sha512  $src" | sha512sum -c --quiet
    mkdir -p "$out"
    tar -xzf "$src" -C "$out" --strip-components=1
    test -x "$out/proton" && test -d "$out/files"
    for arch in x86_64 i386; do
      for dll in dinput dinput8; do
        chmod u+w "$out/files/lib/wine/$arch-windows/$dll.dll"
        cp ${dinput}/$arch-windows/$dll.dll "$out/files/lib/wine/$arch-windows/$dll.dll"
        chmod a-w "$out/files/lib/wine/$arch-windows/$dll.dll"
      done
    done
    mkdir -p "$out/share/rach2-dinput"
    cp ${gnu + "/proton/dinput-shutdown.patch"} "$out/share/rach2-dinput/dinput-shutdown.patch"
    cp ${sources} "$out/share/rach2-dinput/sources.txt"
  ''
