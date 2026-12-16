# Select a JDK for one command or for a project's shell.
{ pkgs, ... }:
let
  inherit (import ./package.nix { inherit pkgs; }) java8 java25;
  # The selector and its page, in one package whose build fails without
  # either.
  select =
    version: jdk:
    let
      name = "with-java${version}";
      script = pkgs.writeShellScriptBin name ''
        export JAVA_HOME=${jdk}
        export PATH="$JAVA_HOME/bin:$PATH"
        if [ "$#" -eq 0 ]; then set -- "''${SHELL:-/bin/sh}"; fi
        exec "$@"
      '';
    in
    pkgs.symlinkJoin {
      inherit name;
      paths = [ script ];
      postBuild = ''
        install -Dm644 ${../../../man/man1 + "/${name}.1"} "$out/share/man/man1/${name}.1"
        test -x "$out/bin/${name}"
      '';
    };
in
{
  environment.systemPackages = [ (select "8" java8) (select "25" java25) ];
  programs.nix-ld.libraries = [ pkgs.zlib ];
}
