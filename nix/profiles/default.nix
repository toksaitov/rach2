# The package manager of the installed system: Nix's daemon, which installs
# for every account into the one store, and what an account may ask of it.
# Readme.md beside this file says how a user installs, updates, returns,
# removes and collects.
{ lib, pkgs, ... }:
{
  imports = [
    ../cache/client.nix
    ../space
  ];

  # `nixpkgs#geany` and `<nixpkgs>` name the sources the system was built
  # from, which its closure holds, so that a user's install reads them from
  # the store and downloads no catalogue. The path is taken as it is: quoted,
  # it would be copied under another name.
  nixpkgs.flake.source = builtins.storePath (toString pkgs.path);

  nix = {
    channel.enable = false;
    optimise.automatic = false;
    settings = {
      experimental-features = [
        "nix-command"
        "flakes"
        "auto-allocate-uids"
        "cgroups"
      ];
      # It would keep a link to each file of the store in one directory, over
      # 100,000 entries, and a volume of ext2 searches a directory from its
      # start.
      auto-optimise-store = false;
      # Each path Nix adds reaches the disk before the database records it
      # valid. ext2 writes unsynced blocks of different files in no promised
      # order, the journal of ext3 and ext4 keeps no order between a name and
      # the bytes of another file, and the database's commits are not synced,
      # so a power cut could leave a path recorded valid whose last
      # directories never reached the disk.
      fsync-store-paths = true;
      # The daemon takes a connection from root and the accounts of people
      # alone, by the uid the kernel gives with the socket. Root alone may
      # change its settings, add unsigned paths or name other caches.
      allowed-users = [
        "root"
        "@users"
        "@wheel"
      ];
      trusted-users = lib.mkForce [ "root" ];
      # A build runs in its sandbox or not at all: an account cannot turn the
      # sandbox off, and a kernel that refused it would fail the build.
      sandbox = true;
      sandbox-fallback = false;
      # Each build takes IDs of its own from a range no account has, and a
      # group of the daemon's part of the control tree, which ends every
      # process the build leaves. A derivation that asks for `uid-range` is
      # root in its namespace, with 65,536 IDs.
      auto-allocate-uids = true;
      use-cgroups = true;
      extra-system-features = [ "uid-range" ];
    };
  };
  systemd.services.nix-daemon.serviceConfig.Delegate = "yes";

  environment.systemPackages = [
    (pkgs.runCommand "rach2-packages-page" { } ''
      install -Dm644 ${../../man/man7/packages.7} $out/share/man/man7/packages.7
    '')
  ];
}
