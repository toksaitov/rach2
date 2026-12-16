# The systems that the machine in QEMU switches to in the user test, built on
# the tester's side so that ../disk.py puts what they need on the disk:
# `nix-build systems.nix -o LINK` makes LINK, LINK-2 and so on. The machine
# then builds only what names its own files.
let
  # On the machine configuration.nix imports user-test.nix, which imports these.
  # The order of a system's lists follows that depth, and half of its units
  # would be built anew for another order.
  system =
    changes:
    (import ../../../../nix/system {
      modules = [ { imports = [ { imports = [ ./qemu.nix ] ++ changes; } ]; } ];
    }).toplevel;
in
map system [
  [ ]
  [ ../system/mines.nix ]
  [ ../system/memory.nix ]
  [ ../system/broken.nix ]
]
