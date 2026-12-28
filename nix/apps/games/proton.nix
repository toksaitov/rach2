# GE-Proton11-12 as the GNU root stages it at /opt/proton: the release archive
# the tree pins, with DirectInput rebuilt with the process-exit correction and
# WineD3D with the depth range correction (vendor/gnu/proton/Readme.md).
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
  release = pin (gnu + "/sources-extra.txt") "ge-proton";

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

  # wined3d.dll for x86-64 and i386, from the same Wine with every patch of
  # GE's own build, since its changes to WineD3D use what others add to Wine's
  # headers. The part of GE's script that patches Wine runs as it is there: it
  # goes on past a patch whose hunk of the generated `configure` finds no file.
  wined3d = pkgs.stdenv.mkDerivation {
    pname = "ge-proton-wined3d";
    version = "11-12";
    src = pin sources "ge-source";
    inherit (dinput) configureFlags;
    nativeBuildInputs = dinput.nativeBuildInputs ++ [ pkgs.git ];
    postPatch = ''
      rm -rf wine wine-staging
      mkdir wine wine-staging
      tar -xzf ${pin sources "wine-source"} -C wine --strip-components=1
      tar -xzf ${pin sources "staging-source"} -C wine-staging --strip-components=1
      patchShebangs wine-staging wine/tools wine/dlls/winevulkan/make_vulkan
      script=patches/protonprep-valve-staging.sh
      {
        sed -n '/^apply_patch()/,/^}/p; /^apply_all_in_dir()/,/^}/p' $script
        sed -n '/WINE: -WINEOPENXR- copy files/,/RUN AUTOCONF/p' $script
      } > prepare.sh
      cd wine
      bash ../prepare.sh
      patch --batch --fuzz=0 -p1 < ${gnu + "/proton/wined3d-depth-range.patch"}
      patch --batch --fuzz=0 -p1 < ${gnu + "/proton/wined3d-constant-table.patch"}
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
    # The release's WineD3D translates shaders with the newer vkd3d that the
    # release has as DLLs, and Wine's configure would link the older one that
    # Wine bundles. So that one's archive is replaced, once it is built, by an
    # import library of the release's DLLs.
    buildPhase = ''
      make -j"$NIX_BUILD_CORES" libs/vkd3d/{x86_64,i386}-windows/libvkd3d.a
      tar -xzf ${release} --strip-components=1 --wildcards \
        '*/files/lib/vkd3d/*.dll' '*/files/lib/wine/*-windows/wined3d.dll'
      for arch in x86_64 i386; do
        machine=i386
        [ $arch = i386 ] || machine=i386:x86-64
        library=libs/vkd3d/$arch-windows/libvkd3d.a
        echo "create $library" > merge
        for dll in files/lib/vkd3d/$arch-windows/*.dll; do
          name=$(basename "$dll" .dll)
          { echo "LIBRARY $name.dll"; echo EXPORTS; llvm-readobj --coff-exports "$dll" | sed -n 's/^ *Name: *//p'; } > $name.def
          llvm-dlltool -m $machine -d $name.def -l $arch-$name.a
          echo "addlib $arch-$name.a" >> merge
        done
        printf 'save\nend\n' >> merge
        rm $library
        llvm-ar -M < merge
      done
      make -j"$NIX_BUILD_CORES" dlls/wined3d/{x86_64,i386}-windows/wined3d.dll
    '';
    doCheck = true;
    # The DLLs of the release and of this build use the same DLLs, and the same
    # functions of vkd3d; those of the C library differ with the compiler.
    checkPhase = ''
      for arch in x86_64 i386; do
        for dll in files/lib/wine/$arch-windows/wined3d.dll dlls/wined3d/$arch-windows/wined3d.dll; do
          llvm-readobj --coff-imports $dll | sed -n 's/^ *\(Name\|Symbol\): \([^ ]*\).*/\2/p' |
            grep -i 'dll$\|^vkd3d\|^D3D' | sort
        done | sort | uniq -c | awk '$1 != 2 { print; bad = 1 } END { exit bad }'
      done
    '';
    installPhase = ''
      for arch in x86_64 i386; do
        llvm-strip --strip-debug dlls/wined3d/$arch-windows/wined3d.dll
        install -Dm644 dlls/wined3d/$arch-windows/wined3d.dll "$out/$arch-windows/wined3d.dll"
      done
    '';
    dontFixup = true;
  };
in
pkgs.runCommand "ge-proton-11-12"
  {
    passthru = { inherit dinput wined3d; };
    src = release;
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
      chmod u+w "$out/files/lib/wine/$arch-windows/wined3d.dll"
      cp ${wined3d}/$arch-windows/wined3d.dll "$out/files/lib/wine/$arch-windows/wined3d.dll"
      chmod a-w "$out/files/lib/wine/$arch-windows/wined3d.dll"
    done
    mkdir -p "$out/share/rach2-dinput"
    cp ${gnu + "/proton/dinput-shutdown.patch"} "$out/share/rach2-dinput/dinput-shutdown.patch"
    cp ${sources} "$out/share/rach2-dinput/sources.txt"
  ''
