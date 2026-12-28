# The devices the desktop uses and how its users reach them. systemd's udev
# enumerates the devices at boot and follows their changes; logind gives the
# account of the session in front of seat0 the card, the render node, the
# input devices and the sound device, through the uaccess tag of systemd's own
# rules, and takes them back when another session becomes the active one.
# What is here is what the Lenovo's hardware adds to that.
{ pkgs, ... }:
let
  drivers =
    mesa:
    mesa.overrideAttrs (old: {
      patches = (old.patches or [ ]) ++ [ ./crocus-viewport.patch ];
    });
in
{
  # The Lenovo's HD 4400 is a Haswell: Mesa draws on it with crocus and
  # renders Vulkan with hasvk, both in Mesa's default build, and Intel's
  # older VA-API driver encodes and decodes video on it. The patch makes
  # crocus draw every pixel of a viewport whose edges lie between pixels; only
  # the drivers are built with it, since programs find them at run time.
  hardware.graphics = {
    package = drivers pkgs.mesa;
    package32 = drivers pkgs.pkgsi686Linux.mesa;
    extraPackages = [ pkgs.intel-vaapi-driver ];
    extraPackages32 = [ pkgs.pkgsi686Linux.intel-vaapi-driver ];
  };
  environment.sessionVariables.LIBVA_DRIVER_NAME = "i965";
}
