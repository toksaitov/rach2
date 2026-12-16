# The installed console with Tailscale and a site DNS server on loopback.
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
  modules = [ ../../../../nix/systemd/console.nix test ];
}).toplevel
