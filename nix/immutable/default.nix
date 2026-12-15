# A root in memory, built again at every boot. With rach2.root.inMemory the
# generation carries the file rach2-root, by which nix-init(8) mounts a tmpfs
# of a fixed size as the root and binds into it, from the root image, the paths
# named here. Anything else that was changed outside the configuration is gone
# at the next boot. The store, the homes and /data are on the data partition
# with either root, and the records of generations are always kept.
{ config, lib, ... }:
let
  cfg = config.rach2.root;
  plain = p: lib.hasPrefix "/" p && builtins.match "(/[A-Za-z0-9_+=,:@%-][A-Za-z0-9._+=,:@%-]*)+" p != null;
  kept = lib.unique (cfg.keep.directories ++ cfg.keep.files);
in
{
  options.rach2.root = {
    inMemory = lib.mkOption {
      type = lib.types.bool;
      default = false;
      description = "Whether the root is in memory and built again at every boot.";
    };
    size = lib.mkOption {
      type = lib.types.strMatching "[0-9]{1,9}[KMG%]";
      default = "1G";
      description = "The most memory the root may take: a number and K, M or G, or a share in %.";
    };
    keep = {
      directories = lib.mkOption {
        type = lib.types.listOf lib.types.str;
        description = "Directories kept from one boot to the next, with all that is in them.";
      };
      files = lib.mkOption {
        type = lib.types.listOf lib.types.str;
        description = ''
          Files kept from one boot to the next. A program must write such a file
          in place: it cannot be renamed over, since it is a mount.
        '';
      };
    };
  };

  config = lib.mkMerge [
    {
      rach2.root.keep = {
        directories = [
          "/root"
          "/var/lib/nixos" # the numbers of accounts and groups
          "/var/lib/rach2" # the SSH host keys, and credentials put there
          "/var/lib/systemd" # timers, the random seed, backlights, linger
          "/var/lib/tailscale"
          "/var/log/journal"
        ];
        files = [ "/etc/machine-id" ];
      };
    }
    # What a service has when the system runs it.
    (lib.mkIf config.services.accounts-daemon.enable {
      rach2.root.keep.directories = [ "/var/lib/AccountsService" ];
    })
    (lib.mkIf config.hardware.bluetooth.enable {
      rach2.root.keep.directories = [ "/var/lib/bluetooth" ];
    })
    (lib.mkIf config.virtualisation.containerd.enable {
      rach2.root.keep.directories = [ "/var/lib/containerd" ];
    })
    (lib.mkIf config.virtualisation.docker.enable {
      rach2.root.keep.directories = [
        "/var/lib/containerd"
        "/var/lib/docker"
      ];
    })
    (lib.mkIf cfg.inMemory {
      system.systemBuilderCommands = ''
        cp ${
          builtins.toFile "rach2-root" (
            lib.concatMapStrings (l: l + "\n") (
              [ "size=${cfg.size}" ]
              ++ map (p: "dir " + p) (lib.unique cfg.keep.directories)
              ++ map (p: "file " + p) (lib.unique cfg.keep.files)
            )
          )
        } $out/rach2-root
      '';
      # /etc/rach2 is kept for the records, and the configuration puts files of
      # its own there: what is neither goes, before /etc is set up.
      system.activationScripts.rach2-records = ''
        if [ -d /etc/rach2 ]; then
          find /etc/rach2 -mindepth 1 -maxdepth 1 ! -name 'generation' \
            ! -name 'generation.*' ! -name health -exec rm -rf {} +
        fi
      '';
      system.activationScripts.etc.deps = [ "rach2-records" ];
      # The accounts' file is made again at each boot, so a password set with
      # passwd(1) would be lost without a word.
      users.mutableUsers = lib.mkDefault false;
      assertions = [
        {
          assertion = !config.users.mutableUsers;
          message = "rach2.root.inMemory needs users.mutableUsers = false: /etc/shadow is not kept";
        }
        {
          assertion = lib.elem "ro" config.boot.nixStoreMountOpts;
          message = "rach2.root.inMemory needs the store mounted read-only, as boot.nixStoreMountOpts has it";
        }
        {
          assertion = lib.all plain kept && lib.all (p: lib.stringLength p < 256) kept;
          message = "rach2.root.keep takes absolute paths of letters, digits and ._+=,:@%-";
        }
      ];
    })
  ];
}
