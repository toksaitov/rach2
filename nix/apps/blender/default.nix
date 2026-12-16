# The upstream Blender build, with its OpenGL display path on the menu.
{ pkgs, ... }:
let
  package = import ./package.nix { inherit pkgs; };
in
{
  rach2.apps.blender = {
    inherit package;
    program = "blender";
    pages = [ ../../../man/man1/blender.1 ];
    arguments = [ "--gpu-backend" "opengl" ];
    libraries = p: [ p.libdecor p.stdenv.cc.cc.lib p.libice p.libsm p.libxinerama p.libxxf86vm p.tbb ];
    desktop = {
      desktopName = "Blender";
      icon = "${package}/blender.svg";
      categories = [ "Graphics" "3DGraphics" ];
      mimeTypes = [ "application/x-blender" ];
    };
  };
}
