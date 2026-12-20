# The programs of the user test's half in QEMU, its accounts, Docker, the
# remote desktop, Tailscale, and the Lenovo's memory settings, whose swap is
# the second disk that ../qemu.sh gives the machine. The JetBrains IDEs, of 5
# to 8 GiB each, and OBS and Zoom, which run from a GNU root that this machine
# has not, are the Lenovo half's.
# ../prepare.sh adds this file to the machine's configuration.
{
  imports = [
    ../../../../nix/apps/java
    ../../../../nix/apps/libreoffice
    ../../../../nix/apps/slack
    ../../../../nix/apps/telegram
    ../../../../nix/apps/unity
    ../../../../nix/apps/vscode
    ../../../../nix/containers
    ../../../../nix/memory
    ../../../../nix/python
    ../system/accounts.nix
    ../system/remote.nix
    ../system/tailnet.nix
  ];
}
