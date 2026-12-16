# Select a JDK for one command or for a project's shell.
{ pkgs, ... }:
let
  inherit (import ./package.nix { inherit pkgs; }) java8 java25;
  select = version: jdk: pkgs.writeShellScriptBin "with-java${version}" ''
    export JAVA_HOME=${jdk}
    export PATH="$JAVA_HOME/bin:$PATH"
    if [ "$#" -eq 0 ]; then set -- "''${SHELL:-/bin/sh}"; fi
    exec "$@"
  '';
in
{
  environment.systemPackages = [ (select "8" java8) (select "25" java25) ];
  programs.nix-ld.libraries = [ pkgs.zlib ];
}
