# The programs of the user test's half in QEMU, its accounts and Docker.
# ../prepare.sh adds this file to the machine's configuration.
{
  imports = [
    ../../../../nix/apps/java
    ../../../../nix/apps/libreoffice
    ../../../../nix/apps/slack
    ../../../../nix/apps/telegram
    ../../../../nix/apps/vscode
    ../../../../nix/containers
    ../../../../nix/python
    ../system/accounts.nix
  ];
}
