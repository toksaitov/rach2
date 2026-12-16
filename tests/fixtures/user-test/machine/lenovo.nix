# The programs of the user test's half on the Lenovo, its accounts and Docker.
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
  ];
}
