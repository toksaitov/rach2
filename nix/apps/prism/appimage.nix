# The AppImage test invokes its own FUSE runtime.
{ pkgs, ... }:
let
  inherit (import ./package.nix { inherit pkgs; }) image;
  executable = pkgs.runCommand "prism-launcher-appimage" { } ''
    install -Dm755 ${image} "$out/libexec/PrismLauncher.AppImage"
  '';
in
{
  programs.fuse.enable = true;
  environment.systemPackages = [
    (pkgs.writeShellScriptBin "prism-appimage" ''
      unset APPIMAGE_EXTRACT_AND_RUN
      export FUSERMOUNT_PROG=/run/wrappers/bin/fusermount3
      exec ${executable}/libexec/PrismLauncher.AppImage "$@"
    '')
  ];
}
