# A NixOS machine that takes its packages from the Mac's cache. The module
# brings the keys; the address, which is not published, is the machine's own,
# in /etc/nix/cache.conf: the lines `substituters` and, for the private part,
# `netrc-file` that tools/nix/cache.py conf prints. Without that file the
# machine uses NixOS's cache alone.
{ lib, ... }:
let
  keys = builtins.filter (line: builtins.match "[a-z].*" line != null) (
    lib.splitString "\n" (builtins.readFile ./keys)
  );
in
{
  nix.settings = {
    trusted-public-keys = keys;
    connect-timeout = 5;
    # A connection to NixOS's cache can stop without closing; Nix's own
    # limit is five minutes.
    stalled-download-timeout = 30;
    require-sigs = true;
  };
  nix.extraOptions = "!include /etc/nix/cache.conf";
}
