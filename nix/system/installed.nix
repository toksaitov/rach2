# Build from the saved sources, and give /etc/nixos what a rebuild on the machine
# reads. system.nix, release.nix and the link rach2, to the sources, are the
# generation's, so that a release, a switch or a return to an older generation
# changes them with it. configuration.nix is the administrator's: it is copied
# when there is none, and names the others by their places in /etc/nixos.
# One that an earlier release wrote, which named the modules of its own
# sources, has those lines replaced by ./release.nix as the system activates.
{
  nixpkgs,
  release,
  tree,
  # As deep as the administrator's file, since the order of the system's lists
  # follows the depth of their modules: a machine that changes nothing builds
  # the generation it was installed with.
  configuration ? {
    imports = [ release ];
  },
}:
let
  system = builtins.toFile "system.nix" ''
    # Edit configuration.nix to change this machine. Each release replaces
    # this file.
    let
      tree = builtins.storePath "${tree}";
    in
    import (tree + "/nix/system/installed.nix") {
      inherit tree;
      nixpkgs = builtins.storePath "${nixpkgs}";
      release = builtins.storePath "${release}";
      configuration = /etc/nixos/configuration.nix;
    }
  '';
  first = builtins.toFile "configuration.nix" ''
    # This machine's configuration. No release changes it.
    {
      imports = [
        ./release.nix
      ];
    }
  '';
in
import ./eval.nix {
  inherit nixpkgs;
  modules = [
    configuration
    (
      { pkgs, ... }:
      {
        # The earlier file was `imports = [`, a line for each module as a
        # quoted store path, and `];`; the administrator's other lines stay.
        system.activationScripts.rach2-configuration = ''
          c=/etc/nixos/configuration.nix
          if [ -f $c ] && ! grep -q release\\.nix $c &&
            grep -Eq '^    "/nix/store/[0-9a-z]{32}-[^"]*"$' $c; then
            ${pkgs.gawk}/bin/awk '
              /^    "\/nix\/store\/[0-9a-z]{32}-[^"]*"$/ {
                if (!done) print "    ./release.nix"
                done = 1
                next
              }
              { print }' $c > $c.new &&
              chmod 0644 $c.new && sync && mv $c.new $c
          fi
        '';
      }
    )
    {
      environment.etc = {
        "nixos/system.nix".source = system;
        "nixos/release.nix".source = release;
        "nixos/rach2".source = tree;
      };
      systemd.tmpfiles.settings.rach2-configuration."/etc/nixos/configuration.nix".C = {
        mode = "0644";
        user = "root";
        group = "root";
        argument = "${first}";
      };
    }
  ];
}
