# Wi-Fi for the reference on Linux: three of mac80211_hwsim's simulated
# radios, wlan0 for the station and two access points on the others, so that
# the station's wpa_supplicant and the Wi-Fi window have networks to join.
# `rach2-net` on wlan1 is WPA2 with the passphrase `rach2-net-psk`, and
# `rach2-cafe` on wlan2 is open. Neither gives an address.
{ pkgs, ... }:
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
  networking.dhcpcd.denyInterfaces = [
    "wlan1"
    "wlan2"
  ];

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
}
