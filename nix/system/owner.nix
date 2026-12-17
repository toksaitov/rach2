# Who signs in to a real machine over SSH: its owner, as root, and nobody by a
# key of the clone that built the system. tools/flow/machines names this file
# beside lenovo.nix, and release.sh writes the owner's public keys to
# krffs/machine_authorized_keys before the build.
{ lib, ... }:
let
  owner = ../../krffs/machine_authorized_keys;
in
{
  users.users.root.openssh.authorizedKeys.keyFiles = lib.mkForce [
    (
      if builtins.pathExists owner then
        owner
      else
        throw "krffs/machine_authorized_keys, the public keys of the machine's owner, is missing"
    )
  ];
  # The test account keeps its password, which only the screen's logins take.
  # Its number leaves 1000 to the owner's account, which has that number on
  # the machine's other system and shares its home there on the data
  # partition; `useradd -u 1000` makes it, since useradd alone gives one more
  # than the highest number in use.
  users.users.test = {
    openssh.authorizedKeys.keyFiles = lib.mkForce [ ];
    uid = lib.mkForce 1099;
  };
}
