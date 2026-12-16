# release_check.py --real: the system of gone.nix, but the machine stays up.
{
  imports = [ ./gone.nix ];
  rach2.health.restart = false;
}
