# The root in memory, made again at each start. The accounts' passwords are
# the configuration's then, so the tester first writes the hash of each one
# that passwd(1) set into a file of /root, which lasts.
{ lib, ... }:
{
  rach2.root.inMemory = true;
  users.users = lib.genAttrs [ "desktop" "second" "test" ] (name: {
    hashedPassword = lib.mkForce null;
    hashedPasswordFile = "/root/user-test/${name}";
  });
}
