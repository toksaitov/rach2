# The programs of the user test's half in QEMU, its accounts, Docker, the
# remote desktop, Tailscale, and the Lenovo's memory settings, whose swap is
# the second disk that ../qemu.sh gives the machine.
# ../prepare.sh adds this file to the machine's configuration.
{
  imports = [
    ../../../../nix/apps/java
    ../../../../nix/apps/libreoffice
    ../../../../nix/apps/slack
    ../../../../nix/apps/telegram
    ../../../../nix/apps/vscode
    ../../../../nix/containers
    ../../../../nix/memory
    ../../../../nix/python
    ../system/accounts.nix
    ../system/remote.nix
    ../system/tailnet.nix
  ];
}
