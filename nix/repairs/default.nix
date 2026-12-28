# The repairs of packages that most of the system depends on: GLib and
# e2fsprogs. An overlay of such a package builds anew all that depends on it,
# the desktop first. Here the patched package alone is built, and
# ../system/eval.nix puts it into the finished system (./replace.nix). So the
# modules, and what a machine installs beside its system, have the package as
# nixpkgs builds it.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  patched =
    package: patches:
    package.overrideAttrs (old: {
      patches = (old.patches or [ ]) ++ patches;
    });

  # Each output has a store path of its own.
  repair =
    package: patches:
    map (output: {
      oldDependency = package.${output};
      newDependency = (patched package patches).${output};
    }) package.outputs;

  # A save that fails leaves the old file, where a full disk emptied it.
  glib = package: repair package [ ./glib-failed-replace.patch ];

  # The patches of the e2fsck that the other systems of the machine have
  # (vendor/e2fsprogs/Readme.md). Three of them change only a build for Rach2's
  # own C library.
  e2fsprogs = ../../vendor/e2fsprogs/patches;
  series = lib.filter (name: name != "") (
    lib.splitString "\n" (builtins.readFile (e2fsprogs + "/series"))
  );
in
{
  options.rach2.repairs = {
    replacements = lib.mkOption {
      type = lib.types.listOf (lib.types.attrsOf lib.types.package);
      default = [ ];
      description = ''
        Packages to replace in the finished system, each as `oldDependency`
        and `newDependency`, whose names must be of one length. One that the
        system does not have is left out, and is not built.
      '';
    };
    keepBase = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = ''
        Keep the system without the repairs in the store, several GB, so that
        a rebuild on the machine itself does not fetch or build it again.
      '';
    };
    marker = lib.mkOption {
      type = lib.types.package;
      internal = true;
      default = pkgs.writeText "repaired-from" "The store keeps no system without the repairs.\n";
      description = "What ./replace.nix puts the names of its sources in the place of.";
    };
  };

  config = lib.mkIf config.rach2.desktop.enable {
    rach2.repairs.replacements =
      glib pkgs.glib
      # Steam's libraries.
      ++ glib pkgs.pkgsi686Linux.glib
      ++ repair pkgs.e2fsprogs (map (name: e2fsprogs + "/${name}") series);
    environment.etc."nixos/repaired-from".source = config.rach2.repairs.marker;
  };
}
