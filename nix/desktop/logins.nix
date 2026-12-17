# The development login and the console beside the desktop: root and the
# test account take the keys of the clone that built the system over SSH, as
# every image of the tree does, and their development passwords at the
# console's login, which a boot with `rach2.desktop=console` gives the screen.
# A real machine's system adds ../system/owner.nix.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  # krffs/gen_demo_key.sh, which the build runs, writes these lists from the
  # clone's own keys and the extra ones beside them; a clone that has not run
  # it lets nobody in over SSH.
  keys = list: lib.optional (builtins.pathExists list) list;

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
    openssh.authorizedKeys.keyFiles = keys ../../krffs/authorized_keys;
  }
  // password "root";

  users.users.test = {
    isNormalUser = true;
    uid = 1000;
    description = "Test";
    openssh.authorizedKeys.keyFiles = keys ../../krffs/test_authorized_keys;
  }
  // password "test";

  # Root logs in over SSH by key alone, as on the GNU root.
  services.openssh.settings.PermitRootLogin = "prohibit-password";

  # No system is built that lets in a key whose private half anyone has.
  system.checks = [
    (pkgs.runCommand "no-published-keys" { } ''
      echo > none
      found=0
      sh ${../../utils/published-keys} none ${
        lib.escapeShellArgs (
          lib.mapAttrsToList (_: file: file.source) (
            lib.filterAttrs (name: _: lib.hasPrefix "ssh/authorized_keys.d/" name) config.environment.etc
          )
        )
      } || found=$?
      if [ "$found" -ne 1 ]; then
        echo "an account takes a key whose private half is public" >&2
        exit 1
      fi
      touch $out
    '')
  ];
}
