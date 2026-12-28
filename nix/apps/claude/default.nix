# Anthropic's amd64 Debian package, left intact in the private closure.
{ pkgs, ... }:
let
  version = "20.3155.2";
  package = pkgs.runCommand "claude-desktop-${version}-upstream" {
    src = pkgs.fetchurl {
      url = "https://downloads.claude.ai/claude-desktop/apt/stable/pool/main/c/claude-desktop/claude-desktop_${version}_amd64.deb";
      sha256 = "e99991bef3885b50237c0abd65259d2c501f1d4f86638efc708320f0e9dbcdd0";
    };
    nativeBuildInputs = [ pkgs.dpkg ];
  } ''
    mkdir -p "$out"
    dpkg-deb --fsys-tarfile "$src" | tar -x -C "$out" --no-same-owner --no-same-permissions
  '';
in
{
  rach2.apps.claude-desktop = {
    inherit package;
    program = "usr/bin/claude-desktop";
    pages = [ ../../../man/man1/claude-desktop.1 ];
    # The desktop program invokes secret-tool, busctl, sh and ps by path.
    fhs = true;
    libraries = p: [
      p.procps
      p.systemd
      p.util-linux
      p.xdg-utils
    ];
    desktop = {
      desktopName = "Claude";
      icon = "${package}/usr/share/icons/hicolor/128x128/apps/claude-desktop.png";
      startupWMClass = "com.anthropic.Claude";
      categories = [ "Utility" "Development" ];
      mimeTypes = [ "x-scheme-handler/claude" "application/vnd.anthropic.mcpb" "application/vnd.anthropic.skill" ];
    };
  };
}
