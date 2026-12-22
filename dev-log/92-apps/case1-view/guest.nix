# The guest of task 6778's proof, beside nix/memory, nix/python,
# memaccept-trial/dryrun.nix and nix/apps/steam: xterm, whose window the
# stand-ins of standin.py show. They themselves are in the made-up home, in
# its Nix profile, whose programs come before the system's in a session's
# PATH; an empty home has no profile, so Steam there is the system's.
{ pkgs, ... }:
{
  environment.systemPackages = [ pkgs.xterm ];
}
