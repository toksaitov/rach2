# The system that check.py boots and what its cache serves, from the nixpkgs
# that the installed system is built from.
#
#   system     the console's system of ../../../nix/systemd, with the package
#              manager as every installed system has it, the account
#              `second` beside `test`, and in /etc/rach2-test the catalogues
#              and the builds that the cases ask for
#   served     the packages the cache gives, by name; the cases install them
#              by these names and their store paths
#   catalogue  the two catalogues: flakes whose package `greet` says 1 and 2
#
# `nix-build tests/system/nix -A system` builds the system.
let
  nixpkgs = import ../../../nix/lock;
  pkgs = import nixpkgs { system = "x86_64-linux"; };
  inherit (pkgs) lib;
  source = builtins.storePath (toString pkgs.path);

  # A flake of one program, `greet`, that prints its version, a store path
  # for each version as a catalogue of a newer date has. Its sources are those
  # of the system, which the store holds.
  catalogue =
    version:
    pkgs.runCommand "rach2-catalogue-${version}" { } ''
      mkdir $out
      cp ${./greet.nix} $out/greet.nix
      cat > $out/flake.nix << 'EOF'
      {
        inputs.nixpkgs.url = "path:${source}";
        outputs =
          { nixpkgs, ... }:
          {
            packages.x86_64-linux.greet = import ./greet.nix {
              pkgs = nixpkgs.legacyPackages.x86_64-linux;
              version = "${version}";
            };
          };
      }
      EOF
      cp ${lock} $out/flake.lock
    '';
  # The lock that Nix writes for that flake, which it cannot write in the
  # store itself.
  lock = pkgs.writeText "flake.lock" (
    builtins.toJSON {
      nodes = {
        nixpkgs = {
          locked = {
            lastModified = 0;
            inherit (pin) narHash;
            path = source;
            type = "path";
          };
          original = {
            path = source;
            type = "path";
          };
        };
        root.inputs.nixpkgs = "nixpkgs";
      };
      root = "root";
      version = 7;
    }
  );
  pin = (builtins.fromJSON (builtins.readFile ../../../nix/lock/flake.lock)).nodes.nixpkgs.locked;
  catalogues = {
    "1" = catalogue "1";
    "2" = catalogue "2";
  };

  # What a local build sees, written by a builder that is BusyBox's sh, for
  # nix-build: `one` with one ID, `many` with a range of them, `local`
  # that prefers to be built here, `unsandboxed` that asks for no sandbox,
  # `failing` that fails having left a process, and `cc` a C program built by
  # the standard environment. `tag` makes each a new derivation, which no
  # cache has.
  sandbox = pkgs.writeText "sandbox.nix" ''
    { tag, cache ? "" }:
    let
      busybox = builtins.storePath "${pkgs.busybox}";
      probe = more: derivation ({
        name = "rach2-sandbox-''${tag}";
        system = "x86_64-linux";
        builder = "''${busybox}/bin/sh";
        args = [ (builtins.storePath "${./probe.sh}") ];
        PATH = "''${busybox}/bin";
        inherit cache;
      } // more);
      nixpkgs = import <nixpkgs> { };
    in
    {
      one = probe { };
      many = probe { requiredSystemFeatures = [ "uid-range" ]; };
      local = probe { preferLocalBuild = true; allowSubstitutes = false; };
      unsandboxed = probe { __noChroot = true; };
      failing = probe { fail = "1"; };
      cc = nixpkgs.runCommandCC "rach2-cc-''${tag}" { } '''
        printf 'int main(void) { return 42; }\n' > main.c
        cc -o main main.c
        mkdir $out
        ./main || echo "status $?" > $out/report
      ''';
    }
  '';

  system =
    (import ../../../nix/system {
      modules = [
        ../../../nix/systemd/console.nix
        (_: {
          users.users.second = {
            isNormalUser = true;
            uid = 1002;
            description = "Second";
          };
          # A system account, which the daemon must refuse.
          users.users.outsider = {
            isSystemUser = true;
            group = "nogroup";
          };
          environment.etc = {
            "rach2-test/catalogue-1".source = catalogues."1";
            "rach2-test/catalogue-2".source = catalogues."2";
            "rach2-test/sandbox.nix".source = sandbox;
          };
          environment.systemPackages = [ pkgs.sqlite ];
        })
      ];
    }).toplevel;

  # The packages that check.py installs, runs and collects. None is in the
  # system's closure, which check.py --prepare confirms. bc is a program that
  # waits on its input, libev a library that nothing names, figlet, tree and
  # hello hold a file, an environment and a directory.
  served = {
    inherit (pkgs)
      bc
      figlet
      hello
      libev
      tree
      ;
    greet-1 = greet "1";
    greet-2 = greet "2";
    # Built here and served unsigned, which an account must not install.
    greet-3 = greet "3";
    # What a C program's build needs.
    stdenv = pkgs.stdenv;
  };

  # The program of a catalogue, the same derivation that the guest finds
  # there, which the cache then has.
  greet = version: import ./greet.nix { inherit pkgs version; };
in
{
  inherit system served;
  catalogue = catalogues;
}
