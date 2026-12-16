# The generations that check.py installs, switches between and rolls back:
# the console's system of ../../../nix/systemd with a mark of each one's name
# in /etc/rach2-test, built from the same nixpkgs as the installed system.
#
#   g1  what the disk is installed with
#   g2  g1 with more packages, so that a switch to it fetches store paths
#   g3  g2 whose checks never pass, so that its boot is marked as failed
#   g4  g1 with its root in memory, made again at each boot
#
# `nix-build tests/system/generations -A g2` builds one.
let
  generation =
    name: more:
    (import ../../../nix/system {
      modules = [
        ../../../nix/systemd/console.nix
        ../../../nix/cache/client.nix
        (
          { lib, pkgs, ... }:
          lib.mkMerge [
            {
              environment.etc.rach2-test.text = name + "\n";
              # A case holds a boot's checks back while this file is there,
              # so that it can record the boot itself, step by step.
              rach2.health.checks.held = "[ ! -e /var/lib/rach2-test/hold ]";
              rach2.health.timeout = 900;
            }
            (more { inherit lib pkgs; })
          ]
        )
      ];
    }).toplevel;
  more =
    { pkgs, ... }:
    {
      environment.systemPackages = [
        pkgs.hello
        pkgs.jq
        pkgs.tree
        pkgs.python3Minimal
      ];
    };
in
{
  g1 = generation "g1" (_: { });
  g2 = generation "g2" more;
  g3 = generation "g3" (
    args:
    (more args)
    // {
      rach2.health.checks.broken = "false";
      rach2.health.timeout = args.lib.mkForce 30;
    }
  );
  g4 = generation "g4" (_: {
    rach2.root.inMemory = true;
    rach2.root.keep.directories = [ "/var/lib/rach2-test" ];
  });
}
