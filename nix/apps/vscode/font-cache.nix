# The immutable system fonts in the cache format of Code's own Electron.
{
  pkgs,
  package,
  fonts,
}:
let
  inherit (pkgs) lib;
  libraries = with pkgs; [
    alsa-lib
    at-spi2-core
    cairo
    cups
    dbus
    expat
    glib
    gtk3
    libgbm
    libx11
    libxcb
    libxcomposite
    libxdamage
    libxext
    libxfixes
    libxkbcommon
    libxrandr
    nspr
    nss
    pango
    stdenv.cc.cc.lib
    systemdLibs
  ];
in
pkgs.runCommand "vscode-font-cache" { nativeBuildInputs = [ pkgs.patchelf ]; } ''
  # Only the build's copy needs a loader. The installed package is unchanged.
  mkdir code
  cp -as ${package}/usr/share/code/. code/
  chmod u+w code
  for file in code chrome_crashpad_handler; do
    cp --remove-destination ${package}/usr/share/code/$file code/$file
    chmod u+w code/$file
    patchelf --set-interpreter ${pkgs.stdenv.cc.bintools.dynamicLinker} \
      --add-rpath "$PWD/code:${lib.makeLibraryPath libraries}" code/$file
  done

  # Electron scans fonts before opening its main process's command socket.
  # Give it only store fonts and keep its temporary profile out of the result.
  mkdir -p "$out/cache" "$out/etc/fonts/conf.d" home runtime
  chmod 700 runtime
  export HOME=$PWD/home XDG_RUNTIME_DIR=$PWD/runtime
  export XDG_CACHE_HOME=$HOME/cache XDG_CONFIG_HOME=$HOME/config
  export XDG_DATA_HOME=$HOME/data FONTCONFIG_FILE=$PWD/fonts.conf
  cat > fonts.conf <<END
  <?xml version="1.0"?>
  <!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
  <fontconfig>
  ${lib.concatMapStringsSep "\n" (font: "<dir>${font}</dir>") fonts}
  <cachedir>$out/cache</cachedir>
  </fontconfig>
  END

  # The build sandbox already confines this headless instance.
  timeout 60 ./code/code --no-sandbox --disable-gpu --disable-extensions \
    --disable-crash-reporter --ozone-platform=headless \
    --user-data-dir="$HOME/code" --extensions-dir="$HOME/extensions" > code.log 2>&1 &
  child=$!
  trap 'kill "$child" 2>/dev/null || :; wait "$child" 2>/dev/null || :' EXIT
  while kill -0 "$child" 2>/dev/null; do
    if find "$XDG_RUNTIME_DIR" -maxdepth 1 -type s -name 'vscode-*-main.sock' | grep -q .; then
      break
    fi
    sleep 0.1
  done
  if ! kill -0 "$child" 2>/dev/null; then
    cat code.log >&2
    exit 1
  fi
  kill "$child"
  wait "$child" || :
  trap - EXIT

  # Keep only this version's regular cache files, not its compatibility links.
  find "$out/cache" -mindepth 1 -maxdepth 1 \
    ! \( -type f -name '*-le64.cache-11' \) -delete

  # Code looks a directory's cache up by the MD5 sum of its path. A Code with
  # another format, or one that opens its socket before the scan has ended,
  # leaves a directory without its file and fails the build here.
  find -L ${toString fonts} -type d | while read -r dir; do
    sum=$(printf %s "$dir" | md5sum | cut -d ' ' -f 1)
    if ! test -s "$out/cache/$sum-le64.cache-11"; then
      echo "vscode-font-cache: no cache of $dir" >&2
      exit 1
    fi
  done

  cat > "$out/etc/fonts/conf.d/01-vscode-cache.conf" <<END
  <?xml version="1.0"?>
  <!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
  <fontconfig><cachedir>$out/cache</cachedir></fontconfig>
  END
''
