# A root in memory, built again at every boot. With rach2.root.inMemory the
# generation carries the file rach2-root, by which nix-init(8) mounts a tmpfs
# of a fixed size as the root and binds into it, from the root image, the paths
# named here. Anything else that was changed outside the configuration is gone
# at the next boot. The store, the homes and /data are on the data partition
# with either root, and the records of generations and the time zone are always
# kept.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  cfg = config.rach2.root;
  plain =
    p: lib.hasPrefix "/" p && builtins.match "(/[A-Za-z0-9_+=,:@%-][A-Za-z0-9._+=,:@%-]*)+" p != null;
  directories = lib.unique cfg.keep.directories;
  files = lib.unique cfg.keep.files;
  kept = lib.unique (directories ++ files);
  records = [ "/etc/rach2" ]; # kept without being named
  # The mounts that nix-init makes in the root in memory: before it binds what
  # is kept, which a path in them would hide, and after, which would hide the
  # path, or fail on a file in the place of the directory.
  mounts = [
    "/proc"
    "/sys"
    "/dev"
    "/image"
    "/nix"
    "/run"
    "/home"
  ];
  within = p: top: lib.hasPrefix (top + "/") (p + "/");
  rootFile = lib.concatMapStrings (l: l + "\n") (
    [ "size=${cfg.size}" ] ++ map (p: "dir " + p) directories ++ map (p: "file " + p) files
  );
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
          "/etc/nixos"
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
    (lib.mkIf config.rach2.rdp.enable {
      rach2.root.keep.directories = [ "/var/lib/rdp" ];
    })
    (lib.mkIf config.networking.networkmanager.enable {
      rach2.root.keep.directories = [
        "/etc/NetworkManager/system-connections"
        "/var/lib/NetworkManager" # leases, the secret key, Wi-Fi's switch
      ];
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
        cp ${builtins.toFile "rach2-root" rootFile} $out/rach2-root
      '';
      # /etc/rach2 is kept for the records, and the configuration puts files of
      # its own there: what is neither goes, before /etc is set up, but for the
      # name of the release that installed the system (tools/flow/release.sh).
      # The records are those of ../activation/rach2-generation.sh, each by its
      # whole name.
      system.activationScripts.rach2-records = ''
        if [ -d /etc/rach2 ]; then
          find /etc/rach2 -mindepth 1 -maxdepth 1 ! -name generation \
            ! -name generation.candidate ! -name generation.fallback \
            ! -name generation.previous ! -name health ! -name release -exec rm -rf {} +
        fi
      '';
      system.activationScripts.etc.deps = [ "rach2-records" ];
      # journald writes the kept journal until systemd's last stage stops it,
      # as it does on the image when the image is the root, so the bind is
      # left out of umount.target. There it would be busy: the flush unit,
      # whose stop moves journald to /run, requires the mount by its
      # RequiresMountsFor= only when the mount has a unit file
      # (`unit_add_mount_dependencies` in systemd's src/core/unit.c), and this
      # one has none, so its stop does not stop the flush unit.
      systemd.units."var-log-journal.mount" = lib.mkIf (lib.elem "/var/log/journal" kept) {
        overrideStrategy = "asDropin";
        text = ''
          [Unit]
          DefaultDependencies=no
        '';
      };
      # The time zone is the link /etc/localtime of the image, which both kinds
      # of root share. timedatectl replaces that link by another, which a bind
      # does not allow, so it is copied here as the machine boots and copied
      # back when it changes. A zone in the configuration needs neither.
      system.activationScripts.rach2-zone = lib.mkIf (config.time.timeZone == null) ''
        if [ -L /image/etc/localtime ] && [ ! -L /etc/localtime ]; then
          cp -P /image/etc/localtime /etc/localtime
        fi
      '';
      # systemd watches the inode of a path and misses a link renamed over it,
      # so the directory is watched, and the service waits a moment for the
      # rename that ends a change.
      systemd.paths.rach2-zone = lib.mkIf (config.time.timeZone == null) {
        description = "Watch for another time zone";
        wantedBy = [ "paths.target" ];
        unitConfig.ConditionPathIsDirectory = "/image/etc";
        pathConfig.PathChanged = "/etc";
      };
      systemd.services.rach2-zone = lib.mkIf (config.time.timeZone == null) {
        description = "Keep the time zone on the root image";
        documentation = [ "man:nix-init(8)" ];
        unitConfig.ConditionPathIsSymbolicLink = "/etc/localtime";
        startLimitIntervalSec = 0;
        path = [ pkgs.coreutils ];
        serviceConfig.Type = "oneshot";
        script = ''
          sleep 1
          [ "$(readlink /etc/localtime)" != "$(readlink /image/etc/localtime)" ] || exit 0
          cp -P --remove-destination /etc/localtime /image/etc/localtime.new
          mv -fT /image/etc/localtime.new /image/etc/localtime
          sync -f /image/etc
        '';
      };
      # /etc/machine-id is a mount point at every boot, the bind of the image's
      # own file, so the unit that saves an ID systemd mounted there on a tmpfs
      # would run at every boot, find the image's file and fail. systemd mounts
      # such an ID only on a first boot, when the file says "uninitialized";
      # an empty file it fills in place.
      systemd.services.systemd-machine-id-commit.unitConfig.ConditionFirstBoot = true;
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
        # What nix-init would stop at, with a restart, at every boot: its
        # ROOT_FILE_MAX, a file where it makes a directory or the reverse, and
        # a path in a mount that it makes itself (utils/nix-init/nix-init.c);
        # and a path in /etc/rach2, where activation removes all but the
        # records.
        {
          assertion = lib.stringLength rootFile < 8192;
          message = "rach2.root.keep names too many paths: nix-init takes 8191 bytes of them, with a word and a newline for each, and these are ${toString (lib.stringLength rootFile)}";
        }
        {
          assertion = lib.all (
            f: !lib.any (p: within p f) (records ++ directories ++ lib.remove f files)
          ) files;
          message = "rach2.root.keep.files names a path that is also a directory to keep, or has one to keep below it";
        }
        {
          assertion = !lib.any (p: p == "/data" || lib.any (within p) mounts) kept;
          message = "rach2.root.keep takes no path in /proc, /sys, /dev, /image, /nix, /run or /home, and not /data, which nix-init mounts";
        }
        {
          assertion = !lib.any (p: lib.any (within p) records) kept;
          message = "rach2.root.keep takes no path in /etc/rach2, which is kept already and loses at each boot all but the records";
        }
      ];
    })
  ];
}
