# The reference: the system that Rach2 runs, on NixOS's own Linux kernel in a
# QEMU guest. run.sh builds `vm` and starts it. `modules` adds to the guest.
# `vm-novt` runs a kernel built without virtual terminals, which no cache has.
{
  modules ? [ ],
}:
let
  reference =
    extra:
    import "${import ../lock}/nixos/lib/eval-config.nix" {
      system = "x86_64-linux";
      modules = [
        ../system/module.nix
        ./module.nix
        ./session.nix
      ]
      ++ extra
      ++ modules;
    };
  stock = reference [ ./hide-vt.nix ];
in
{
  inherit (stock) config options pkgs;
  inherit (stock.config.system.build) vm toplevel;
  vm-novt = (reference [ ./kernel-novt.nix ]).config.system.build.vm;
}
