# What the Linux reference lacks of an installed system, so that ../prepare.sh
# and the test's steps can be tried there: the login window at boot, /data on
# the homes' file system, and a configuration in /etc/nixos that nixos-rebuild
# finds and an administrator edits. QEMU starts the guest from its own files,
# so a switch there lasts until the next start; name the half's module beside
# this one to `run.sh start`, and its programs and accounts are there each time.
{ lib, ... }:
let
  # What an evaluation of nix/reference reads, with the files that the build
  # writes outside version control where there are any.
  rdp = import ../../../../nix/rdp-server/sources.nix lib;
  tree = lib.fileset.toSource {
    root = ../../../..;
    fileset = lib.fileset.unions [
      ../../../../krffs/rach2_demo_ed25519.pub
      ../../../../krffs/rach2_test_ed25519.pub
      (lib.fileset.maybeMissing ../../../../krffs/authorized_keys)
      (lib.fileset.maybeMissing ../../../../krffs/shadow)
      (lib.fileset.maybeMissing ../../../../krffs/test_authorized_keys)
      ../../../../man/man1
      ../../../../man/man7
      ../../../../man/man8
      ../../../../nix
      ../../../../tools/nix/space.sh
      ../../../../vendor/gnu/desktop
      ../../../../vendor/gnu/desktops
      ../../../../vendor/tailscale/LICENSE
      ../../../../vendor/tailscale/PATENTS
      ../../../../vendor/tailscale/third-party.txt
      rdp.pins
      rdp.freerdp
      rdp.server
      ../.
    ];
  };
  # Copied once, so that the administrator's changes stay.
  copy = name: text: {
    "/etc/nixos/${name}".C = {
      mode = "0644";
      argument = "${builtins.toFile name text}";
    };
  };
in
{
  rach2.desktop.autologin = lib.mkForce null;

  virtualisation.fileSystems."/data" = {
    device = "/var/data";
    fsType = "none";
    options = [ "bind" ];
  };
  systemd.tmpfiles.rules = [ "d /var/data 0755 root root -" ];

  boot.loader.grub.enable = false;

  systemd.tmpfiles.settings.user-test =
    copy "system.nix" ''
      import ${tree}/nix/reference { modules = [ ./configuration.nix ]; }
    ''
    // copy "configuration.nix" ''
      {
        imports = [
          ${tree}/tests/fixtures/user-test/machine/reference.nix
        ];
      }
    '';
}
