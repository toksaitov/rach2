# A second GPU for the reference guest (nix/reference/run.sh), virtio-gpu-gl
# under QEMU's egl-headless display on the host's llvmpipe, so that editor.sh
# can be tried there on a render node whose OpenGL is virgl's.
{ lib, pkgs, ... }:
let
  mesa = pkgs.mesa;
  # QEMU's EGL is libglvnd's, which finds Mesa only through these variables on
  # a host that is not NixOS.
  qemu = pkgs.symlinkJoin {
    name = "qemu-egl";
    paths = [ (import ../tools/qemu.nix { inherit pkgs; }) ];
    nativeBuildInputs = [ pkgs.makeWrapper ];
    postBuild = ''
      wrapProgram $out/bin/qemu-system-x86_64 \
        --set __EGL_VENDOR_LIBRARY_FILENAMES ${mesa}/share/glvnd/egl_vendor.d/50_mesa.json \
        --set GBM_BACKENDS_PATH ${mesa}/lib/gbm \
        --set LIBGL_DRIVERS_PATH ${mesa}/lib/dri \
        --set GALLIUM_DRIVER llvmpipe
    '';
  };
in
{
  virtualisation.qemu.package = qemu;
  # The last -display is QEMU's, and the reference's own is `none`.
  virtualisation.qemu.options = lib.mkAfter [
    "-device virtio-gpu-gl-pci"
    "-display egl-headless,rendernode=/dev/dri/renderD128"
  ];
  environment.systemPackages = [ pkgs.mesa-demos ];
}
