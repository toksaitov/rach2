# A plain graphical session to try programs in: labwc, a Wayland compositor
# with Xwayland, started for the account `desktop` as a login on seat0, with
# no greeter and no virtual terminal. logind gives labwc the screen and the
# input devices, as it would on any seat but seat0.
{ lib, pkgs, ... }:
{
  programs.labwc.enable = true;
  hardware.graphics.enable = true;
  fonts.enableDefaultPackages = true;

  services.pipewire = {
    enable = true;
    alsa.enable = true;
    pulse.enable = true;
  };
  security.rtkit.enable = true;

  users.users.desktop = {
    isNormalUser = true;
    uid = 1001;
    extraGroups = [
      "audio"
      "input"
      "render"
      "video"
      "wheel"
    ];
  };
  security.sudo.wheelNeedsPassword = false;

  security.pam.services.reference-session.startSession = true;
  systemd.services.reference-session = {
    description = "Graphical session of the account desktop";
    wantedBy = [ "graphical.target" ];
    wants = [ "dbus.socket" ];
    after = [
      "dbus.socket"
      "systemd-logind.service"
      "systemd-user-sessions.service"
    ];
    environment = {
      XDG_SEAT = "seat0";
      XDG_SESSION_CLASS = "user";
      XDG_SESSION_DESKTOP = "labwc";
      XDG_SESSION_TYPE = "wayland";
      XDG_CURRENT_DESKTOP = "labwc:wlroots";
    };
    serviceConfig = {
      User = "desktop";
      PAMName = "reference-session";
      WorkingDirectory = "~";
      # The login shell gives the session the environment of a login.
      ExecStart = "${pkgs.runtimeShell} -lc 'exec labwc'";
    };
    restartIfChanged = false;
  };
  systemd.defaultUnit = "graphical.target";

  # run.sh starts a program through the user's systemd, which learns here
  # where the display is. The portals start only within the target that stands
  # for a graphical session, which labwc does not start itself.
  environment.etc."xdg/labwc/autostart".text = ''
    dbus-update-activation-environment --systemd \
        DISPLAY WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE
    systemctl --user start nixos-fake-graphical-session.target
    foot &
  '';
  environment.systemPackages = [
    pkgs.foot
    pkgs.mesa-demos
  ];

  # What programs for a desktop expect of the distribution they run on, beside
  # nix-ld's own short list. The path is for a program that carries its own
  # libxkbcommon: without the keymaps there Telegram's build ends on a null
  # pointer.
  systemd.tmpfiles.settings.vendor."/usr/share/X11/xkb"."L+".argument =
    "${pkgs.xkeyboard-config}/share/X11/xkb";
  programs.nix-ld.libraries = with pkgs; [
    alsa-lib
    at-spi2-core
    cairo
    cups
    dbus
    expat
    fontconfig
    freetype
    fribidi
    gdk-pixbuf
    glib
    gtk3
    harfbuzz
    libdrm
    libgbm
    libGL
    libgpg-error
    libpulseaudio
    libx11
    libxcb
    libxcomposite
    libxcursor
    libxdamage
    libxext
    libxfixes
    libxi
    libxkbcommon
    libxkbfile
    libxrandr
    libxrender
    libxshmfence
    libxtst
    nspr
    nss
    pango
    vulkan-loader
    wayland
  ];
}
