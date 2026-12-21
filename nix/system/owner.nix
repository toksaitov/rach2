# Who signs in to a real machine: over SSH its owner and the team, as root,
# and nobody by a key of the clone that built the system; at the screen only
# the accounts its owner made. tools/flow/machines names this file beside
# lenovo.nix, release.sh writes the owner's public keys to
# krffs/machine_authorized_keys before the build, and team_authorized_keys
# holds the team's, each taken only from Tailscale's addresses.
{ config, lib, ... }:
let
  owner = ../../krffs/machine_authorized_keys;

  # The accounts that the desktop and the development logins give every other
  # system, a demonstration's and the tests'. A test that needs one on this
  # machine makes it for its run and removes it.
  gone = [
    "desktop"
    "test"
  ];
  greeter = config.users.users.greeter.home or "/var/lib/rach2-greeter";

  # The owner's account, which the owner makes with useradd (../Readme.md).
  # No generation declares it, so that NixOS leaves its password, home and
  # shell as the owner set them.
  account = "toksaitov";
in
{
  # The owner's account is in wheel, whose sudo asks the account's own
  # password and whose members Nix's daemon serves, in Docker's group, and in
  # networkmanager, whose members polkit lets change every connection.
  # Every switch and boot writes these members to /etc/group, whatever was
  # changed there by hand; a member added by hand outlasts a switch only while
  # users.mutableUsers is on.
  users.groups = lib.mkMerge [
    { wheel.members = [ account ]; }
    (lib.mkIf config.virtualisation.docker.enable { docker.members = [ account ]; })
    (lib.mkIf config.networking.networkmanager.enable { networkmanager.members = [ account ]; })
  ];

  users.users = {
    root.openssh.authorizedKeys.keyFiles = lib.mkForce [
      (
        if builtins.pathExists owner then
          owner
        else
          throw "krffs/machine_authorized_keys, the public keys of the machine's owner, is missing"
      )
      ./team_authorized_keys
    ];
  }
  // lib.genAttrs gone (_: {
    enable = false;
  });

  # A generation that declared one of them made it, and NixOS removes such an
  # account from the account files when a later generation drops it, but
  # leaves its home and what the system kept of it. This removes those once
  # the account is gone, at the activation of each boot and switch, and an
  # earlier generation's activation makes the account and its home again.
  # The login window's remembered name goes too when it is one of them, so
  # that the window does not offer it.
  system.activationScripts.rach2-gone-accounts = {
    deps = [ "users" ];
    text = ''
      for name in ${lib.escapeShellArgs gone}; do
        ! grep -q "^$name:" /etc/passwd || continue
        if [ -d "/home/$name" ] && [ ! -L "/home/$name" ]; then
          rm -rf --one-file-system "/home/$name"
          echo "rach2: removed /home/$name, the home of the account $name, which this system has not"
        fi
        rm -f "/var/lib/AccountsService/users/$name" "/var/lib/AccountsService/icons/$name"
        last=${lib.escapeShellArg greeter}/.cache/rach2-greeter/last
        if [ -f "$last" ] && [ "$(head -n 1 "$last")" = "$name" ]; then
          rm -f "$last"
        fi
      done
    '';
  };
}
