# The programs of the user test's half on the Lenovo, its accounts, Docker,
# the remote desktop and Tailscale.
# The modules of IDEA, Rider and CLion bring what each builds with. ../prepare.sh
# adds this file to the machine's configuration.
{
  imports = [
    ../../../../nix/apps/blender
    ../../../../nix/apps/chatgpt
    ../../../../nix/apps/claude
    ../../../../nix/apps/clion
    ../../../../nix/apps/idea
    ../../../../nix/apps/prism
    ../../../../nix/apps/rider
    ../../../../nix/apps/steam
    ../../../../nix/apps/unity
    ../../../../nix/apps/vlc
    ../../../../nix/containers
    ../system/accounts.nix
    ../system/remote.nix
  ];

  # The GPU encodes the remote desktop, and the owner may approve the machine
  # on the tailnet.
  rach2.rdp.renderNode = "/dev/dri/renderD128";
  rach2.tailscale.enable = true;
}
