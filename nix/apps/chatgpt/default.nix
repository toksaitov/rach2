# OpenAI's amd64 Debian package, left intact in the private closure.
{ pkgs, ... }:
let
  version = "26.1212.32238";
  package = pkgs.runCommand "chatgpt-${version}-upstream" {
    src = pkgs.fetchurl {
      url = "https://persistent.oaistatic.com/codex-app-prod/linux/deb/pool/main/c/chatgpt/chatgpt_${version}_amd64.deb";
      sha256 = "890df54dcb3858906bd39d70e15df2af31b75ec0f0d913cedc350cb4f4f8d3eb";
    };
    nativeBuildInputs = [ pkgs.dpkg ];
  } ''
    dpkg-deb -x "$src" "$out"
  '';
in
{
  rach2.apps.chatgpt = {
    inherit package;
    program = "usr/bin/chatgpt";
    pages = [ ../../../man/man1/chatgpt.1 ];
    libraries = p: [ p.openssl p.systemd p.tpm2-tss p.libusb1 ];
    desktop = {
      desktopName = "ChatGPT";
      icon = "${package}/usr/share/pixmaps/chatgpt.png";
      categories = [ "Utility" "Development" ];
      mimeTypes = [ "x-scheme-handler/codex" ];
    };
  };
}
