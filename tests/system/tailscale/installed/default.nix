# The installed console with Tailscale and a site DNS server on loopback.
{ networkTrial ? false }:
let
  test = { pkgs, ... }: {
    rach2.tailscale.enable = true;
    systemd.services.tailscaled.environment.SSL_CERT_FILE = "/var/lib/tailscale/test-ca.pem";
    services.dnsmasq = {
      enable = true;
      resolveLocalQueries = false;
      settings = {
        no-resolv = true;
        listen-address = "127.0.0.1";
        bind-interfaces = true;
        address = "/site.test/192.0.2.5";
      };
    };
    environment.etc."rach2-test/udp-errors.py".source = ./udp-errors.py;
    environment.systemPackages = [ pkgs.curl pkgs.iproute2 pkgs.nftables pkgs.python3Minimal ];
  };
in
(import ../../../../nix/system {
  modules = [ ../../../../nix/systemd/console.nix test ] ++
    (if networkTrial then [
      ../../../../nix/activation/network-trial.nix
      ({ lib, ... }: {
        networking.networkmanager = {
          enable = true;
          unmanaged = [ "interface-name:tailscale0" "interface-name:lo" ];
          # As on the Lenovo, take over the address set by the kernel and
          # obtain the lease and its name servers from DHCP.
          settings.device.keep-configuration = "no";
        };
        networking.dhcpcd.enable = false;
        networking.useDHCP = false;
        networking.resolvconf.enable = true;
        systemd.services.NetworkManager-wait-online.enable = false;
        # Leave NM's unit inactive for the deliberately broken trial.
        systemd.services.NetworkManager.unitConfig.ConditionPathExists =
          "!/var/lib/rach2-network-trial/disable";
        systemd.services.rach2-health.serviceConfig.StandardOutput = "journal+console";
        systemd.services.rach2-health.serviceConfig.StandardError = "journal+console";
        rach2.health.timeout = lib.mkForce 120;
      })
    ] else []);
}).toplevel
