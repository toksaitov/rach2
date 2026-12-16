# One Python interpreter for pip, pip3 and python3 -m pip.
{ pkgs, ... }:
{
  environment.systemPackages = [
    (pkgs.python3.withPackages (p: [ p.pip ]))
  ];
}
