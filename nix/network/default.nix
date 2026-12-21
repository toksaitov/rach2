# The network of the installed system: NetworkManager on eth0 and wlan0, with
# wpa_supplicant on D-Bus for Wi-Fi, and at the machine's screen its applet in
# the panel's tray and its connection editor in the menu and the Settings
# Manager. Readme.md beside this file says how it is used and proved.
{ lib, pkgs, ... }:
let
  applet = pkgs.networkmanagerapplet;

  # The applet as a status notifier item, which the panel's tray shows under
  # Wayland; without --indicator it makes an X11 tray icon, which no panel
  # here shows. The entry has the name of the package's own, which it hides
  # in the session at the machine, the first to read /etc/xdg/rach2-xfce.
  autostart = pkgs.runCommand "rach2-nm-applet.desktop" { } ''
    sed 's/^Exec=nm-applet$/Exec=nm-applet --indicator/' \
        ${applet}/etc/xdg/autostart/nm-applet.desktop > $out
    grep -qx 'Exec=nm-applet --indicator' $out
  '';

  # The connection editor's entry in Xfce's Settings Manager too, which lists
  # only the entries of its own categories, under Hardware.
  editor = pkgs.runCommand "rach2-nm-connection-editor" { } ''
    mkdir -p $out/share/applications
    sed 's/^Categories=\(.*\);$/Categories=\1;X-XFCE-SettingsDialog;X-XFCE-HardwareSettings;/' \
        ${applet}/share/applications/nm-connection-editor.desktop \
        > $out/share/applications/nm-connection-editor.desktop
    grep -q '^Categories=.*;Settings;.*X-XFCE-HardwareSettings;$' \
        $out/share/applications/nm-connection-editor.desktop
  '';
in
{
  networking.networkmanager = {
    enable = true;
    # wpa_supplicant, which NixOS runs as wpa_supplicant.service and
    # NetworkManager drives over D-Bus alone.
    wifi.backend = "wpa_supplicant";
    # The cards keep their own addresses, in a scan as in a connection.
    wifi.scanRandMacAddress = false;
    wifi.macAddress = "preserve";
    ethernet.macAddress = "preserve";
    # Tailscale's, Docker's and the loopback's interfaces belong to their own
    # programs and the kernel.
    unmanaged = [
      "interface-name:tailscale0"
      "interface-name:docker0"
      "interface-name:br-*"
      "interface-name:veth*"
      "interface-name:lo"
    ];
    # The lowest metric wins among default routes, so the cable's is used
    # while it is connected, and the Wi-Fi's once the cable loses carrier and
    # NetworkManager takes its connection down.
    settings = {
      # Rach2 brings each card up as it probes it, for netconsole, so the
      # card has an IPv6 link-local address before NetworkManager starts,
      # which would take it as configured from outside and run no DHCP on it.
      device.keep-configuration = "no";
      connection-eth0 = {
        match-device = "interface-name:eth0";
        "ipv4.route-metric" = 100;
        "ipv6.route-metric" = 100;
      };
      connection-wlan0 = {
        match-device = "interface-name:wlan0";
        "ipv4.route-metric" = 600;
        "ipv6.route-metric" = 600;
      };
    };
  };
  # NetworkManager gives resolv.conf its servers through openresolv, as
  # resolvconf(8) of a connection, and tailscaled its own as another, as
  # dhcpcd did before.
  networking.resolvconf.enable = true;
  networking.dhcpcd.enable = false;
  # The machine has no modem.
  networking.modemmanager.enable = false;
  # No unit waits for an address: a machine away from every network starts as
  # fast as one on the cable.
  systemd.services.NetworkManager-wait-online.enable = false;

  # 2.12 stops trying for good when it selects again the access point that
  # just failed, unless it scans whenever it started no new attempt;
  # vendor/hostap/Readme.md of Rach2 says how. This is that directory's patch,
  # written out so that the module names nothing outside nix/.
  nixpkgs.overlays = [
    (final: prev: {
      wpa_supplicant = prev.wpa_supplicant.overrideAttrs (old: {
        pname = "rach2-wpa_supplicant";
        postPatch = (old.postPatch or "") + ''
          substituteInPlace wpa_supplicant/wpa_supplicant.c --replace-fail \
            'if (count == 1 && wpa_supplicant_fast_associate(wpa_s) == 1)' \
            'if (count == 1 && wpa_supplicant_fast_associate(wpa_s) == 1 &&
                (radio_work_pending(wpa_s, "sme-connect") ||
                 radio_work_pending(wpa_s, "connect")))'
        '';
      });
    })
  ];

  environment.systemPackages = [
    applet
    (lib.hiPrio editor)
  ];
  # The applet starts in each session at the machine, and in none over the
  # remote desktop, whose rdp-xfce reads /etc/xdg/rach2-xfce-remote first.
  environment.etc = {
    "xdg/rach2-xfce/autostart/nm-applet.desktop".source = autostart;
    "xdg/rach2-xfce-remote/autostart/nm-applet.desktop".text = ''
      [Desktop Entry]
      Type=Application
      Name=NetworkManager Applet
      Hidden=true
    '';
  };
  rach2.desktop.networkTray = true;
}
