# The reference with NetworkManager and the import of nix/network/nm-import.nix,
# and four access points on Linux's simulated radios for the imported
# networks to join: rach2-net, WPA2 with a passphrase; rach2-cafe, open;
# rach2-uni, WPA2-Enterprise whose server's certificate is self-signed, as the
# owner's university's is; and rach2-ttls, WPA2-Enterprise whose server's
# certificate a test CA signed. Each gives addresses by DHCP. The access
# points' radios are in a network namespace of their own, ap, so that the
# station's DHCP goes over the air. A made-up GNU
# root, an ext2 volume of wlan0.conf and the test CA, is the guest's second
# disk. Every name, passphrase and key here is made up.
{ lib, pkgs, ... }:
let
  # The servers' keys and certificates, the GNU root's file of networks, with
  # the pin of rach2-uni's certificate, and the volume that holds it.
  made = pkgs.runCommand "rach2-nm-import-check" { nativeBuildInputs = [ pkgs.openssl pkgs.e2fsprogs ]; } ''
    mkdir -p $out root/etc/wpa_supplicant root/etc/ssl
    openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj /CN=radius.university.test \
      -addext subjectAltName=DNS:radius.university.test \
      -keyout $out/uni.key -out $out/uni.pem
    openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj "/CN=Rach2 Test CA" \
      -keyout ca.key -out $out/ca.pem
    openssl req -newkey rsa:2048 -nodes -subj /CN=radius.ttls.test \
      -keyout $out/ttls.key -out ttls.csr
    printf 'subjectAltName=DNS:radius.ttls.test\n' > ext
    openssl x509 -req -in ttls.csr -CA $out/ca.pem -CAkey ca.key -CAcreateserial \
      -days 3650 -extfile ext -out $out/ttls.pem
    pin=$(openssl x509 -in $out/uni.pem -outform DER | sha256sum | cut -d ' ' -f 1)
    echo "$pin" > $out/uni.pin
    cp $out/ca.pem root/etc/ssl/rach2-test-ca.pem
    ln -s rach2-test-ca.pem root/etc/ssl/ca.pem
    cat > root/etc/wpa_supplicant/wlan0.conf <<EOF
    ctrl_interface=/var/run/wpa_supplicant
    update_config=1

    network={
    	ssid="rach2-net"
    	bgscan="simple:30:-65:300"
    	key_mgmt=WPA-PSK WPA-PSK-SHA256 SAE
    	ieee80211w=1
    	psk="rach2-net-psk"
    	priority=2
    }

    network={
    	ssid="rach2-uni"
    	bgscan="simple:30:-65:300"
    	key_mgmt=WPA-EAP WPA-EAP-SHA256
    	ieee80211w=1
    	eap=PEAP TTLS
    	identity=73747564656e74
    	anonymous_identity="anonymous@university.test"
    	password="made-up-secret"
    	phase2="auth=MSCHAPV2"
    	ca_cert="hash://server/sha256/$pin"
    	domain_suffix_match="radius.university.test"
    }

    network={
    	ssid="rach2-ttls"
    	key_mgmt=WPA-EAP
    	eap=TTLS
    	identity="ttls-user"
    	password="ttls-made-up"
    	phase2="auth=PAP"
    	ca_cert="/etc/ssl/ca.pem"
    }

    network={
    	ssid="rach2-wep"
    	key_mgmt=NONE
    	wep_key0="rach2wep13key"
    }
    EOF
    chmod 600 root/etc/wpa_supplicant/wlan0.conf
    mke2fs -q -t ext2 -d root $out/gnu.ext2 8M
    # This system's own file, as rach2-wifi's wpa_supplicant writes it.
    printf '%s\n' 'ctrl_interface=/run/wpa_supplicant' 'update_config=1' \
      'network={' '	ssid="rach2-cafe"' '	key_mgmt=NONE' '	priority=1' '}' > $out/own.conf
  '';

  # ap NAME CONFIG: hostapd on radio NAME in the namespace ap.
  ap = name: config: {
    description = "Simulated access point on ${name}";
    wantedBy = [ "multi-user.target" ];
    requires = [ "hwsim-netns.service" ];
    after = [ "hwsim-netns.service" ];
    path = [
      pkgs.hostapd
      pkgs.iproute2
    ];
    serviceConfig = {
      Restart = "always";
      RestartSec = 2;
    };
    script = ''
      exec ip netns exec ap hostapd ${pkgs.writeText "hostapd-${name}.conf" config}
    '';
  };

  # The EAP server's users: any outer identity, and the inner ones.
  users = pkgs.writeText "hostapd-eap-users" ''
    * PEAP,TTLS
    "student" MSCHAPV2,TTLS-MSCHAPV2 "made-up-secret" [2]
    "ttls-user" TTLS-PAP "ttls-made-up" [2]
  '';
  enterprise = name: ssid: channel: cert: ''
    interface=${name}
    driver=nl80211
    ssid=${ssid}
    hw_mode=g
    channel=${toString channel}
    ieee8021x=1
    eapol_version=2
    eap_server=1
    eap_user_file=${users}
    server_cert=${made}/${cert}.pem
    private_key=${made}/${cert}.key
    wpa=2
    wpa_key_mgmt=WPA-EAP
    rsn_pairwise=CCMP
  '';
in
{
  imports = [ ../../../nix/network/nm-import.nix ];

  networking.networkmanager = {
    enable = true;
    # The access points' radios are hostapd's.
    unmanaged = [
      "wlan1"
      "wlan2"
      "wlan3"
      "wlan4"
    ];
  };

  # NetworkManager's wpa_supplicant, which qemu-vm.nix turns off in every
  # guest with mkVMOverride, priority 10.
  networking.wireless.enable = lib.mkOverride 5 true;

  boot.kernelModules = [ "mac80211_hwsim" ];
  boot.extraModprobeConfig = "options mac80211_hwsim radios=5";
  environment.systemPackages = [ pkgs.iw ];

  # The made-up GNU root, read only.
  virtualisation.qemu.options = [
    "-drive file=${made}/gnu.ext2,if=virtio,format=raw,readonly=on"
  ];
  environment.etc."rach2-nm-import-check".source = made;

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
  systemd.services.hwsim-ap3 = ap "wlan3" (enterprise "wlan3" "rach2-uni" 1 "uni");
  systemd.services.hwsim-ap4 = ap "wlan4" (enterprise "wlan4" "rach2-ttls" 3 "ttls");

  # The access points' radios, wlan1 to wlan4, moved to the namespace ap.
  systemd.services.hwsim-netns = {
    description = "The simulated access points' namespace";
    wantedBy = [ "multi-user.target" ];
    path = [
      pkgs.iproute2
      pkgs.iw
    ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
    };
    script = ''
      [ -e /run/netns/ap ] || ip netns add ap
      ip netns exec ap ip link set lo up
      for n in 1 2 3 4; do
        until [ -e /sys/class/net/wlan$n ] || ip netns exec ap test -e /sys/class/net/wlan$n; do
          sleep 1
        done
        if [ -e /sys/class/net/wlan$n ]; then
          iw phy "$(cat /sys/class/net/wlan$n/phy80211/name)" set netns name ap
        fi
      done
    '';
  };

  # Addresses for the stations, 192.168.7N.0/24 on the access point of wlanN.
  systemd.services.hwsim-dhcp = {
    description = "DHCP on the simulated access points";
    wantedBy = [ "multi-user.target" ];
    requires = [ "hwsim-netns.service" ];
    after = [ "hwsim-netns.service" ];
    path = [
      pkgs.dnsmasq
      pkgs.iproute2
    ];
    serviceConfig = {
      Restart = "always";
      RestartSec = 2;
    };
    script = ''
      for n in 1 2 3 4; do
        ip netns exec ap ip addr replace 192.168.7$n.1/24 dev wlan$n
      done
      exec ip netns exec ap dnsmasq --keep-in-foreground --conf-file=/dev/null --port=0 --bind-interfaces \
        --interface=wlan1 --interface=wlan2 --interface=wlan3 --interface=wlan4 \
        --dhcp-range=192.168.71.10,192.168.71.50,1h --dhcp-range=192.168.72.10,192.168.72.50,1h \
        --dhcp-range=192.168.73.10,192.168.73.50,1h --dhcp-range=192.168.74.10,192.168.74.50,1h \
        --dhcp-leasefile=/run/hwsim-dhcp.leases
    '';
  };
}
