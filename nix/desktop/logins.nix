# The development login and the console beside the desktop: root and the
# test account take the committed development keys over SSH, as every image
# of the tree does, and their development passwords at the console's login,
# which a boot with `rach2.desktop=console` gives the screen.
{ config, lib, ... }:
let
  # krffs/gen_demo_key.sh, which the build runs, writes these lists from the
  # committed keys and a clone's own extra keys; a clone that has not run it
  # gives the committed key alone.
  keys = list: committed: if builtins.pathExists list then [ list ] else [ committed ];

  # The development passwords' hashes, which krffs/gen_demo_password.sh
  # writes outside version control. They become the accounts' first
  # passwords, which passwd changes for good.
  shadow = ../../krffs/shadow;
  hashes = lib.optionalAttrs (builtins.pathExists shadow) (
    lib.listToAttrs (
      map (
        line:
        let
          fields = lib.splitString ":" line;
        in
        lib.nameValuePair (lib.elemAt fields 0) (lib.elemAt fields 1)
      ) (lib.filter (line: lib.hasInfix ":" line) (lib.splitString "\n" (builtins.readFile shadow)))
    )
  );
  # Where passwd has no say (users.mutableUsers), a switch locks an account
  # that has only a first password.
  kind = if config.users.mutableUsers then "initialHashedPassword" else "hashedPassword";
  password = name: lib.optionalAttrs (hashes ? ${name}) { ${kind} = hashes.${name}; };
in
{
  users.users.root = {
    openssh.authorizedKeys.keyFiles = keys ../../krffs/authorized_keys ../../krffs/rach2_demo_ed25519.pub;
  }
  // password "root";

  users.users.test = {
    isNormalUser = true;
    uid = 1000;
    description = "Test";
    openssh.authorizedKeys.keyFiles = keys ../../krffs/test_authorized_keys ../../krffs/rach2_test_ed25519.pub;
  }
  // password "test";

  # Root logs in over SSH by key alone, as on the GNU root.
  services.openssh.settings.PermitRootLogin = "prohibit-password";
}
