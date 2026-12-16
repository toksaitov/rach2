# Serve enrolled users at boot, with a credential store writable only by root.
{ config, lib, pkgs, ... }:
let
  cfg = config.rach2.rdp;
  package = pkgs.callPackage ./package.nix { };
  pemPath = lib.types.strMatching "/.*";
in
{
  options.rach2.rdp = {
    enable = lib.mkEnableOption "the remote desktop listener";
    certificate = lib.mkOption {
      type = pemPath;
      default = "/var/lib/rdp/cert.pem";
      description = "Absolute path to the listener's PEM certificate chain.";
    };
    key = lib.mkOption {
      type = pemPath;
      default = "/var/lib/rdp/key.pem";
      description = "Absolute path to the listener's private key outside the Nix store.";
    };
    listenAddress = lib.mkOption {
      type = lib.types.nullOr lib.types.str;
      default = null;
      description = "Numeric listen address. Null listens on all addresses.";
    };
    port = lib.mkOption {
      type = lib.types.ints.between 1 65535;
      default = 3389;
      description = "TCP port of the listener.";
    };
    maxFrameRate = lib.mkOption {
      type = lib.types.enum [ 30 60 ];
      default = 30;
      description = "Maximum number of frames each connection can send in a second.";
    };
    openFirewall = lib.mkEnableOption "the remote desktop TCP port in the firewall";
  };

  config = lib.mkIf cfg.enable {
    environment.systemPackages = [ package ];
    users.groups.rdp = { };
    users.users.rdp = {
      isSystemUser = true;
      group = "rdp";
    };
    networking.firewall.allowedTCPPorts = lib.optional cfg.openFirewall cfg.port;

    systemd.services.rdpd = {
      description = "Remote Desktop Protocol listener";
      wantedBy = [ "multi-user.target" ];
      after = [ "network.target" ];
      documentation = [ "man:rdpd(8)" ];
      unitConfig.ConditionPathExists = [ cfg.certificate cfg.key ];
      environment.HOME = "/var/empty";
      serviceConfig = {
        StateDirectory = "rdp";
        StateDirectoryMode = "0700";
        Restart = "on-failure";
        RestartSec = 2;
      };
      script = ''
        exec ${lib.escapeShellArgs ([
          "${package}/bin/rdpd"
          "-c" cfg.certificate
          "-k" cfg.key
          "-p" (toString cfg.port)
          "-F" (toString cfg.maxFrameRate)
          "-P" "/run/rdpd.pid"
        ] ++ lib.optionals (cfg.listenAddress != null) [ "-a" cfg.listenAddress ])}
      '';
    };
  };
}
