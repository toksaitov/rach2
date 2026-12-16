# The AppImage test invokes its own FUSE runtime.
{ pkgs, ... }:
let
  inherit (import ./package.nix { inherit pkgs; }) image;
  executable = pkgs.runCommand "prism-launcher-appimage" { } ''
    install -Dm755 ${image} "$out/libexec/PrismLauncher.AppImage"
  '';
in
{
  environment.systemPackages = [
    (pkgs.writeShellScriptBin "prism-appimage" ''
      unset APPIMAGE_EXTRACT_AND_RUN
      unset FUSERMOUNT_PROG
      exec ${executable}/libexec/PrismLauncher.AppImage "$@"
    '')
  ];
}
