# Wi-Fi for the reference on Linux: three of mac80211_hwsim's simulated
# radios, wlan0 for the station and two access points on the others, so that
# NetworkManager has networks to join. `rach2-net` on wlan1 is WPA2 with the
# passphrase `rach2-net-psk`, and `rach2-cafe` on wlan2 is open; dnsmasq gives
# addresses in 10.77.1.0/24 and 10.77.2.0/24 on them, and no DNS.
{ lib, pkgs, ... }:
let
  # ap NAME CONFIG: hostapd on radio NAME, started once the radio is there.
  ap = name: config: {
    description = "Simulated access point on ${name}";
    wantedBy = [ "multi-user.target" ];
    path = [ pkgs.hostapd ];
    serviceConfig = {
      Restart = "always";
      RestartSec = 2;
    };
    script = ''
      until [ -e /sys/class/net/${name} ]; do sleep 1; done
      exec hostapd ${pkgs.writeText "hostapd-${name}.conf" config}
    '';
  };
in
{
  boot.kernelModules = [ "mac80211_hwsim" ];
  boot.extraModprobeConfig = "options mac80211_hwsim radios=3";
  environment.systemPackages = [ pkgs.iw ];
  # qemu-vm.nix takes wpa_supplicant out of every guest by mkVMOverride, of
  # priority 10, as a guest has no radio; these radios need it.
  networking.wireless.enable = lib.mkOverride 9 true;
  networking.networkmanager.unmanaged = [
    "interface-name:wlan1"
    "interface-name:wlan2"
  ];
  networking.firewall.interfaces.wlan1.allowedUDPPorts = [ 67 ];
  networking.firewall.interfaces.wlan2.allowedUDPPorts = [ 67 ];

  systemd.services.hwsim-ap1 = ap "wlan1" ''
    interface=wlan1
    driver=nl80211
    ssid=rach2-net
    hw_mode=g
    channel=6
    wpa=2
    wpa_key_mgmt=WPA-PSK
    rsn_pairwise=CCMP
    wpa_passphrase=rach2-net-psk
  '';
  systemd.services.hwsim-ap2 = ap "wlan2" ''
    interface=wlan2
    driver=nl80211
    ssid=rach2-cafe
    hw_mode=g
    channel=11
  '';
  systemd.services.hwsim-dhcp = {
    description = "Addresses on the simulated access points";
    wantedBy = [ "multi-user.target" ];
    path = [
      pkgs.dnsmasq
      pkgs.iproute2
    ];
    serviceConfig = {
      Restart = "always";
      RestartSec = 2;
    };
    script = ''
      until [ -e /sys/class/net/wlan1 ] && [ -e /sys/class/net/wlan2 ]; do sleep 1; done
      ip address replace 10.77.1.1/24 dev wlan1
      ip address replace 10.77.2.1/24 dev wlan2
      exec dnsmasq --keep-in-foreground --conf-file=/dev/null --port=0 \
        --bind-dynamic --interface=wlan1 --interface=wlan2 \
        --dhcp-range=10.77.1.10,10.77.1.99,1h --dhcp-range=10.77.2.10,10.77.2.99,1h \
        --dhcp-leasefile=/run/hwsim-dhcp.leases
    '';
  };
}
