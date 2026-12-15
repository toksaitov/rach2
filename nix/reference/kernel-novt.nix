# NixOS's kernel built without virtual terminals, to check hide-vt.nix
# against. No cache has it, so it is built from source.
{ lib, ... }:
{
  boot.kernelPatches = [
    {
      name = "no-virtual-terminals";
      patch = null;
      structuredExtraConfig = {
        VT = lib.mkForce lib.kernel.no;
        # VT selects it; without, it would become a module, and RC_CORE cannot
        # be built in beside that.
        INPUT = lib.kernel.yes;
        # These exist only with VT, and the kernel's build stops on an option
        # it cannot set.
        FRAMEBUFFER_CONSOLE = lib.mkForce lib.kernel.unset;
        FRAMEBUFFER_CONSOLE_DEFERRED_TAKEOVER = lib.mkForce lib.kernel.unset;
        FRAMEBUFFER_CONSOLE_DETECT_PRIMARY = lib.mkForce lib.kernel.unset;
        FRAMEBUFFER_CONSOLE_ROTATION = lib.mkForce lib.kernel.unset;
      };
    }
  ];
}
