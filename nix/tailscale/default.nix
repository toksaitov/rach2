# An installed tailnet node with its own kernel interface and persistent state.
{ config, lib, pkgs, ... }:
let
  cfg = config.rach2.tailscale;
  package = pkgs.callPackage ./package.nix { };
in
{
  options.rach2.tailscale.enable = lib.mkEnableOption "Tailscale on the installed system";

  config = lib.mkIf cfg.enable {
    environment.systemPackages = [ package ];
    networking.nftables.enable = true;
    networking.firewall.allowedUDPPorts = [ 41641 ];
    networking.dhcpcd.denyInterfaces = [ "tailscale0" ];

    systemd.services.tailscaled = {
      description = "Tailscale node agent";
      wantedBy = [ "multi-user.target" ];
      after = [ "network-pre.target" "nftables.service" "systemd-resolved.service" ];
      stopIfChanged = false;
      path = [ pkgs.iproute2 pkgs.nftables ]
        ++ lib.optional config.networking.resolvconf.enable config.networking.resolvconf.package;
      environment = {
        TS_DEBUG_FIREWALL_MODE = "nftables";
        TS_NO_LOGS_NO_SUPPORT = "true";
      };
      serviceConfig = {
        ExecStart = "${package}/bin/tailscaled --tun=tailscale0 --state=/var/lib/tailscale/tailscaled.state --socket=/run/tailscale/tailscaled.sock --port=41641";
        ExecStopPost = "${package}/bin/tailscaled --cleanup --tun=tailscale0";
        Restart = "on-failure";
        RestartSec = 2;
        RuntimeDirectory = "tailscale";
        RuntimeDirectoryMode = "0755";
        StateDirectory = "tailscale";
        StateDirectoryMode = "0700";
      };
    };
  };
}
