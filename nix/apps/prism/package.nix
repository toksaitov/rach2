# Prism Launcher's x86-64 portable release and its matching AppImage.
{ pkgs }:
let
  version = "12.0.0";
  release = "https://github.com/PrismLauncher/PrismLauncher/releases/download/${version}";
  portable = pkgs.runCommand "prism-launcher-${version}-upstream" {
    src = pkgs.fetchurl {
      url = "${release}/PrismLauncher-Linux-Qt6-Portable-${version}.tar.gz";
      sha256 = "2a3e849fa41c1b19721c13d8b9a4058eb883ba75bcd8986982811fbb5b4390bb";
    };
  } ''
    mkdir -p "$out"
    tar -xzf "$src" -C "$out"
    test -x "$out/PrismLauncher"
  '';
  image = pkgs.fetchurl {
    url = "${release}/PrismLauncher-Linux-x86_64.AppImage";
    name = "prism-launcher-${version}.AppImage";
    sha256 = "272c0a3278a8035dd3fcee9dc124783cc27d4c8b9f820684704034b0786b6863";
  };
in
{ inherit portable image; }
