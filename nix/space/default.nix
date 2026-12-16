# rach2-profile, which refuses an installation into a user's profile, or an
# update of it or of the system, that the store's volume cannot hold, before
# anything is downloaded
# (../profiles/Readme.md).
{ config, pkgs, ... }:
let
  # tools/nix/space.sh, with the programs it runs.
  space = pkgs.runCommand "rach2-space" { } ''
    mkdir -p $out/libexec
    {
      echo 'PATH=${
        pkgs.lib.makeBinPath [
          config.nix.package
          pkgs.coreutils
          pkgs.curl
          pkgs.findutils
          pkgs.gawk
          pkgs.gnugrep
          pkgs.gnused
          pkgs.util-linux
          pkgs.zstd
        ]
      }:$PATH'
      cat ${../../tools/nix/space.sh}
    } > $out/libexec/space.sh
  '';
  profile = pkgs.writeShellApplication {
    name = "rach2-profile";
    runtimeInputs = [
      config.nix.package
      pkgs.coreutils
      pkgs.gawk
      pkgs.jq
    ];
    text = "space=${space}/libexec/space.sh\n" + builtins.readFile ./rach2-profile.sh;
  };
  page = pkgs.runCommand "rach2-profile-page" { } ''
    install -Dm644 ${../../man/man1/rach2-profile.1} $out/share/man/man1/rach2-profile.1
  '';
in
{
  environment.systemPackages = [
    profile
    page
  ];
}
