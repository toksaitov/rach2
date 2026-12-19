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
      description = "Port of the listener, TCP and, where udp has it, UDP.";
    };
    udp = lib.mkOption {
      type = lib.types.enum [ "off" "auto" "on" ];
      default = "off";
      description = ''
        Whether a client that can is offered a UDP tunnel for its pictures and
        input: never, when the earlier connections on its path speak for it,
        or always.
      '';
    };
    maxFrameRate = lib.mkOption {
      type = lib.types.enum [ 30 60 ];
      default = 30;
      description = "Maximum number of frames each connection can send in a second.";
    };
    desktop = lib.mkOption {
      type = lib.types.enum [ "xfce" "memory" ];
      default = if config.rach2.desktop.enable then "xfce" else "memory";
      description = "The private desktop available to each enrolled account.";
    };
    renderNode = lib.mkOption {
      type = lib.types.nullOr pemPath;
      default = null;
      example = "/dev/dri/renderD128";
      description = ''
        The DRM render node for VA-API encoding and for drawing each private
        desktop. Null selects software for both.
      '';
    };
    arguments = lib.mkOption {
      type = lib.types.listOf lib.types.str;
      default = [ ];
      internal = true;
      description = "More of rdpd's options, for the modules beside this one.";
    };
    openFirewall = lib.mkEnableOption "the remote desktop port in the firewall";
  };

  config = lib.mkIf cfg.enable {
    environment.systemPackages = [ package ] ++ lib.optional (cfg.desktop == "xfce") pkgs.wlr-randr;
    users.groups.rdp = { };
    users.users.rdp = {
      isSystemUser = true;
      group = if cfg.renderNode != null then "render" else "rdp";
    };
    networking.firewall.allowedTCPPorts = lib.optional cfg.openFirewall cfg.port;
    networking.firewall.allowedUDPPorts =
      lib.optional (cfg.openFirewall && cfg.udp != "off") cfg.port;

    systemd.services.rdpd = {
      description = "Remote Desktop Protocol listener";
      wantedBy = [ "multi-user.target" ];
      after = [ "network.target" ];
      documentation = [ "man:rdpd(8)" ];
      unitConfig.ConditionPathExists = [ cfg.certificate cfg.key ];
      # The system's keyboards, which each desktop's keymap begins with,
      # before the client's own layout.
      environment = {
        RDP_RENDER_NODE = if cfg.renderNode == null then "/dev/null" else cfg.renderNode;
        XKB_DEFAULT_LAYOUT = config.services.xserver.xkb.layout;
        XKB_DEFAULT_VARIANT = config.services.xserver.xkb.variant;
        XKB_DEFAULT_OPTIONS = config.services.xserver.xkb.options;
      } // lib.optionalAttrs (cfg.renderNode != null) {
        LIBVA_DRIVERS_PATH = "/run/opengl-driver/lib/dri";
      };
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
          "-d" cfg.desktop
          "-U" cfg.udp
          "-P" "/run/rdpd.pid"
        ] ++ lib.optionals (cfg.listenAddress != null) [ "-a" cfg.listenAddress ]
        ++ cfg.arguments)}
      '';
    };
  };
}
