# The system that a release installs on the Lenovo: the desktop of module.nix
# with every program of this milestone and the GNU root's command-line tools,
# FUSE's libraries for programs built there, Docker, Tailscale, the remote
# desktop, pip, NetworkManager with its applet, the battery on the panel, the
# screen saver, the Settings Manager's dialogs of labwc, removable media, the
# standard desktop's small programs, the notice of a full disk, no sleep state
# offered anywhere, the reading ahead of the slowest programs' files and the
# memory settings.
# tools/flow/machines names this file, and beside it the commands and the
# units that the release looks for on the machine once it runs.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  rdp = config.rach2.rdp;
in
{
  imports = [
    ../activation/network-trial.nix
    ../apps/blender
    ../apps/chatgpt
    ../apps/claude
    ../apps/clion
    ../apps/fuse
    ../apps/games
    ../apps/git
    ../apps/gnu-programs
    ../apps/htop
    ../apps/idea
    ../apps/java
    ../apps/libreoffice
    ../apps/obs
    ../apps/prism
    ../apps/rider
    ../apps/slack
    ../apps/steam
    ../apps/telegram
    ../apps/tools
    ../apps/unity
    ../apps/vlc
    ../apps/vscode
    ../apps/zoom
    ../containers
    ../desktop/disk-notice
    ../desktop/labwc-settings
    ../desktop/no-sleep.nix
    ../desktop/removable-media.nix
    ../desktop/screensaver.nix
    ../desktop/standard.nix
    ../memory
    ../network
    ../network/nm-import.nix
    ../python
    ../read-ahead
  ];

  rach2.tailscale.enable = true;
  # The laptop's battery on the top panel.
  rach2.desktop.battery = true;
  rach2.desktop.screensaver = true;
  # The machine's own configuration may say false.
  rach2.desktop.readAhead = lib.mkDefault true;
  rach2.rdp = {
    enable = true;
    openFirewall = true;
    # The HD 4400 encodes; a machine without this node encodes in software.
    renderNode = lib.mkDefault "/dev/dri/renderD128";
  };

  # The disk is small, and the machine takes its systems from releases.
  rach2.repairs.keepBase = false;

  # The volume of the games, Steam's library and Crysis among them, on a
  # partition of its own. The system starts without it. The kernel checks the
  # volume as it mounts it and lets no program write the partition's blocks,
  # so systemd's e2fsck, which writes them, has no part in it.
  fileSystems."/data/games" = {
    device = "/dev/disk/by-label/rach2-games";
    fsType = "ext4";
    noCheck = true;
    options = [
      "nofail"
      "x-systemd.device-timeout=10s"
    ];
  };

  # To read the certificate's fingerprint.
  environment.systemPackages = [ pkgs.openssl ];

  # rdpd starts only with a certificate, and an installation has none, so the
  # first boot makes one, which clients pin by its fingerprint. One that root
  # put there stays, and so does a key without its certificate, which signs
  # the new certificate in place of a key made here.
  systemd.services.rdp-certificate = {
    description = "The remote desktop's first certificate";
    wantedBy = [ "rdpd.service" ];
    before = [ "rdpd.service" ];
    unitConfig.ConditionPathExists = "!${rdp.certificate}";
    path = [ pkgs.openssl ];
    serviceConfig = {
      Type = "oneshot";
      StateDirectory = "rdp";
      StateDirectoryMode = "0700";
      UMask = "0077";
    };
    script =
      let
        key = lib.escapeShellArg rdp.key;
        newkey = lib.escapeShellArg "${rdp.key}.new";
        cert = lib.escapeShellArg rdp.certificate;
        newcert = lib.escapeShellArg "${rdp.certificate}.new";
        subject = lib.escapeShellArg "/CN=${config.networking.hostName}";
      in
      ''
        if [ -e ${key} ]; then
          openssl req -x509 -new -key ${key} -days 3650 \
            -subj ${subject} -out ${newcert}
        else
          openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
            -subj ${subject} -keyout ${newkey} -out ${newcert}
          sync
          mv ${newkey} ${key}
        fi
        sync
        mv ${newcert} ${cert}
      '';
  };
}
