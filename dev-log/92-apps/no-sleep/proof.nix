# The proof's system of task 6740, with ../../../nix/desktop/no-sleep.nix
# beside it in NIX_MODULES: the desktop of module.nix with the battery on the
# panel and no sleep state offered, as ../../../nix/system/lenovo.nix has
# them, without the LENOVO's programs, which the proof does not need.
{
  rach2.desktop.battery = true;
}
