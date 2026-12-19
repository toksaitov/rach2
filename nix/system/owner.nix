# Who signs in to a real machine over SSH: its owner and the team, as root,
# and nobody by a key of the clone that built the system. tools/flow/machines
# names this file beside lenovo.nix, release.sh writes the owner's public keys
# to krffs/machine_authorized_keys before the build, and team_authorized_keys
# holds the team's, each taken only from Tailscale's addresses.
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
    ./team_authorized_keys
  ];
  # The test account keeps its password, which only the screen's logins take.
  # Its number leaves 1000 to the owner's account, which has that number on
  # the machine's other system, with which this one shares /data; `useradd -u
  # 1000` makes it, since useradd alone gives one more than the highest
  # number in use.
  users.users.test = {
    openssh.authorizedKeys.keyFiles = lib.mkForce [ ];
    uid = lib.mkForce 1099;
  };
}
