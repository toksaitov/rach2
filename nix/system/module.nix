# The system definition that Rach2 and the Linux reference share. Each side
# adds its kernel and its root: rach2.nix here, ../reference/module.nix there.
# A part of the installed system that both run, such as the desktop or Docker,
# is imported here.
{ config, lib, ... }:
let
  pin = (builtins.fromJSON (builtins.readFile ../lock/flake.lock)).nodes.nixpkgs.locked;
in
{
  imports = [
    ../compat
    ../desktop
    ../desktop/logins.nix
    ../devices
    ../locales
    ../rdp-server
    ../tailscale
  ];

  system.stateVersion = "27.05";

  # A generation is activated by NixOS's ordinary scripts. The alternatives
  # mount /etc as an overlay or replace the scripts with a compiled program.
  system.etc.overlay.enable = false;
  system.nixos-init.enable = false;
  systemd.sysusers.enable = false;
  services.userborn.enable = false;

  nix = {
    settings = {
      experimental-features = [
        "nix-command"
        "flakes"
      ];
      # It would keep a link to each file of the store in one directory, over
      # 100,000 entries, and ext2 searches a directory from its start.
      auto-optimise-store = false;
    };
    optimise.automatic = false;
    # `nix shell nixpkgs#git` takes the same revision as the system.
    channel.enable = false;
    registry.nixpkgs.to = {
      type = "github";
      inherit (pin) owner repo rev;
    };
  };

  services.openssh = {
    enable = true;
    settings.PasswordAuthentication = false;
  };

  # Rach2 filters packets by nftables alone, and has none of the older
  # interface that NixOS's firewall otherwise loads its rules through.
  networking.nftables.enable = true;

  # Rach2 has no virtual terminals: no keymap or font is loaded into one, and
  # no login waits on one.
  console.enable = false;
  services.logind.settings.Login = {
    NAutoVTs = 0;
    ReserveVT = 0;
  };
  systemd.services."getty@".enable = false;
  systemd.targets.getty.wants = lib.mkForce [ ];
}
