# The installed desktop's screen saver, its settings panel and PAM locker.
{ config, lib, pkgs, ... }:
let
  screensaver = import ./screensaver-package.nix { inherit pkgs; };
in
{
  options.rach2.desktop.screensaver = lib.mkEnableOption "Xfce's Wayland screen saver and locker";

  config = lib.mkIf (config.rach2.desktop.enable && config.rach2.desktop.screensaver) {
    # Use the Wayland build in place of the package from NixOS's Xfce module.
    services.xserver.desktopManager.xfce.enableScreensaver = true;
    environment.xfce.excludePackages = [ pkgs.xfce4-screensaver ];
    environment.systemPackages = [ screensaver ];
    environment.etc."xdg/autostart/xfce4-screensaver.desktop".source =
      "${screensaver}/etc/xdg/autostart/xfce4-screensaver.desktop";
    # An account that saved the former system default must use Xfce's own
    # D-Bus Lock method too. Keep a command the account chose itself.
    environment.etc."xdg/rach2-xfce/screensaver-migrate".source = pkgs.writeShellScript "screensaver-migrate" ''
      if [ "$(xfconf-query -c xfce4-session -p /general/LockCommand 2>/dev/null)" = 'swaylock -f -c 121729' ]; then
        xfconf-query -c xfce4-session -p /general/LockCommand -r
      fi
    '';
  };
}
