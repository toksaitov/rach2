# The system that a release installs on the Lenovo: the desktop of module.nix
# with every program of this milestone, Docker, Tailscale, the remote desktop
# and pip. tools/flow/machines names this file, and beside it the commands and
# the units that the release looks for on the machine once it runs.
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
    ../apps/blender
    ../apps/chatgpt
    ../apps/claude
    ../apps/clion
    ../apps/idea
    ../apps/java
    ../apps/libreoffice
    ../apps/prism
    ../apps/rider
    ../apps/slack
    ../apps/steam
    ../apps/telegram
    ../apps/unity
    ../apps/vlc
    ../apps/vscode
    ../containers
    ../python
  ];

  rach2.tailscale.enable = true;
  rach2.rdp = {
    enable = true;
    openFirewall = true;
    # The HD 4400 encodes; a machine without this node encodes in software.
    renderNode = lib.mkDefault "/dev/dri/renderD128";
  };

  # To read the certificate's fingerprint.
  environment.systemPackages = [ pkgs.openssl ];

  # rdpd starts only with a certificate, and an installation has none, so the
  # first boot makes one, which clients pin by its fingerprint. One that root
  # put there stays.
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
    script = ''
      openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \
        -subj ${lib.escapeShellArg "/CN=${config.networking.hostName}"} \
        -keyout ${lib.escapeShellArg rdp.key} -out ${lib.escapeShellArg "${rdp.certificate}.new"}
      sync
      mv ${lib.escapeShellArg "${rdp.certificate}.new"} ${lib.escapeShellArg rdp.certificate}
    '';
  };
}
