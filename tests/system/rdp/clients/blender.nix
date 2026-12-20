# The private Xfce desktop of xfce.nix with Blender, whose cube the case
# `blender` grabs, turns and scales with the pointer.
{ ... }:
{
  imports = [
    ./xfce.nix
    ../../../../nix/apps/blender
  ];
}
