# Run the pinned Docker and containerd on a local socket.
{ config, lib, pkgs, ... }:
let
  cfg = config.rach2.containers;
  onRach2 = !config.boot.kernel.enable;
in
{
  options.rach2.containers = {
    snapshotter = lib.mkOption {
      type = lib.types.enum [ "native" "overlayfs" ];
      default = "native";
      description = "Containerd snapshotter used by Docker.";
    };

    stateDirectory = lib.mkOption {
      type = lib.types.str;
      default = if onRach2 then "/data/containers" else "/var/lib/rach2-containers";
      description = "Absolute path to the persistent Docker and containerd directories.";
    };
  };

  config = {
    virtualisation.containerd = {
      enable = true;
      settings = {
        root = "${cfg.stateDirectory}/containerd";
        disabled_plugins = [
          "io.containerd.grpc.v1.cri"
          "io.containerd.cri.v1.images"
          "io.containerd.cri.v1.runtime"
        ];
      };
    };

    virtualisation.docker = {
      enable = true;
      extraPackages = [ pkgs.nftables ];
      daemon.settings = {
        containerd = "/run/containerd/containerd.sock";
        "data-root" = "${cfg.stateDirectory}/docker";
        "exec-opts" = [ "native.cgroupdriver=systemd" ];
        "firewall-backend" = "nftables";
        "storage-driver" = cfg.snapshotter;
        features."containerd-snapshotter" = true;
      };
    };

    systemd.services.docker = {
      after = [ "containerd.service" "nftables.service" "systemd-sysctl.service" ];
      requires = [ "containerd.service" ];
      unitConfig = {
        RequiresMountsFor = cfg.stateDirectory;
        ConditionPathIsMountPoint = lib.mkIf onRach2 "/data";
      };
    };

    systemd.services.containerd.unitConfig.RequiresMountsFor = cfg.stateDirectory;
    systemd.services.containerd.unitConfig.ConditionPathIsMountPoint = lib.mkIf onRach2 "/data";

    networking.nftables.enable = true;
    boot.kernel.sysctl."net.ipv6.conf.all.forwarding" = true;
    users.users.test.extraGroups = [ "docker" ];

    environment.systemPackages = [
      (pkgs.runCommand "rach2-containers-manual" { } ''
        install -Dm644 ${../../man/man8/rach2-containers.8} "$out/share/man/man8/rach2-containers.8"
      '')
    ];
  };
}
