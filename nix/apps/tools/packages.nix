# The packages of nix/apps/tools, as a list: nixpkgs' builds of the GNU root's
# command-line programs that a teacher and developer uses.
{ pkgs }:
let
  inherit (pkgs) lib;

  # NAME: the programs PROGRAMS of PACKAGE alone, with their pages, for a
  # package whose other programs would take the place of the system's, as
  # inetutils' hostname would, or of a wrapper's, as GCC's own gcc would. The
  # build fails when PACKAGE lacks one of them.
  only =
    name: package: programs:
    pkgs.runCommand "${name}-${package.version}" { } ''
      mkdir -p $out/bin
      for p in ${lib.escapeShellArgs programs}; do
        if [ ! -x ${lib.getBin package}/bin/$p ]; then
          echo "tools: $p: not in ${package.name}" >&2
          exit 1
        fi
        ln -s ${lib.getBin package}/bin/$p $out/bin/$p
        for m in ${lib.getMan package}/share/man/man?/$p.*; do
          [ -e "$m" ] || continue
          s=$(basename "$(dirname "$m")")
          mkdir -p $out/share/man/$s
          ln -s "$m" $out/share/man/$s/
        done
      done
    '';
in
with pkgs;
[
  # Building, beside gcc, make, cmake, ninja and gdb of nix/apps/clion.
  autoconf
  automake
  bison
  flex
  gnum4
  pkg-config
  pkgconf
  tinycc
  (only "gcc-tools" gcc.cc [
    "gcc-ar"
    "gcc-nm"
    "gcc-ranlib"
    "gcov"
    "gcov-dump"
    "gcov-tool"
    "lto-dump"
  ])
  (only "ccmake" cmakeCurses [ "ccmake" ])
  nodejs_26
  (import ./qemu.nix { inherit pkgs; })

  # Files and text: ripgrep, fd and ShellCheck are the agents layer's tools.
  vim
  ed
  hexedit
  dos2unix
  file
  tree
  zip
  unzip
  jq
  ripgrep
  fd
  shellcheck
  bc
  sqlite
  ascii
  gnupg
  ffmpeg

  # The network.
  wget
  # dig, delv, nslookup and nsupdate, without BIND's server and the host
  # that the system has.
  (lib.addMetaAttrs { outputsToInstall = [ "dnsutils" ]; } dig)
  whois
  traceroute
  socat
  (only "telnet" inetutils [ "telnet" ])
  (only "netstat" nettools [ "netstat" ])

  # Processes, devices and terminals.
  lsof
  psmisc
  sysstat
  pciutils
  usbutils
  tmux
  screen
]
