# The one program of a catalogue (default.nix), which prints its version.
{ pkgs, version }:
pkgs.runCommand "greet-${version}" { } ''
  mkdir -p $out/bin
  printf '#!%s\necho greet ${version}\n' ${pkgs.runtimeShell} > $out/bin/greet
  chmod +x $out/bin/greet
''
