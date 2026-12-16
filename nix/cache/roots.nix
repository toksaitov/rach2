# The free packages the cache is filled with: for each name, the store paths
# that an installation of it takes. tools/nix/roots.sh writes them to the
# file roots beside this one. The two systems stand for the packages of a
# machine without a desktop and of one with Xfce; what their configuration
# itself builds is not NixOS's and comes by tools/nix/cache.py pull.
let
  source = import ../lock;
  system = "x86_64-linux";
  pkgs = import source {
    inherit system;
    config = { };
    overlays = [ ];
  };
  outputs = p: map (name: p.${name}.outPath) (p.meta.outputsToInstall or [ p.outputName ]);
  packagesOf =
    module:
    let
      inherit
        (import (source + "/nixos") {
          inherit system;
          configuration = {
            imports = [ module ];
            boot.isContainer = true;
            services.openssh.enable = true;
            networking.networkmanager.enable = true;
            system.stateVersion = "27.05";
          };
        })
        config
        ;
    in
    config.environment.systemPackages
    ++ config.systemd.packages
    ++ config.services.udev.packages
    ++ config.services.dbus.packages
    ++ config.fonts.packages;
  # A package that a configuration makes for itself, such as a wrapper or
  # a generated file, is built where it is used.
  fromNixos = p: p ? meta && p.meta ? position && p.allowSubstitutes or true && !(p.preferLocalBuild or false);
  systemRoots =
    module:
    pkgs.lib.unique (pkgs.lib.concatMap outputs (builtins.filter fromNixos (packagesOf module)));
  names = [
    "blender"
    "docker"
    "file-roller"
    "firefox"
    "freerdp"
    "gcc"
    "git"
    "gnumake"
    "jdk25"
    "jdk8"
    "labwc"
    "libreoffice"
    "mesa"
    "mpv-unwrapped"
    "nix"
    "nix-ld"
    "noto-fonts"
    "pipewire"
    "prismlauncher"
    "python3"
    "sshfs"
    "systemd"
    "tailscale"
    "telegram-desktop"
    "virtiofsd"
    "vlc"
    "weston"
  ];
in
pkgs.lib.genAttrs names (name: outputs pkgs.${name})
// {
  system-core = systemRoots { };
  system-xfce = systemRoots {
    services.xserver.enable = true;
    services.xserver.desktopManager.xfce.enable = true;
    services.pipewire.enable = true;
  };
}
