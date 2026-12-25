# QEMU for x86 guests, with the requests of its main loop's ring submitted by
# the processor's thread that prepares them, without which a machine may never
# power off; qemu-submit-rearm.patch says why.
{ pkgs }:
pkgs.qemu_kvm.overrideAttrs (old: {
  pname = "rach2-qemu";
  patches = (old.patches or [ ]) ++ [ ./qemu-submit-rearm.patch ];
})
