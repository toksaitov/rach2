# release_check.py --real: a system whose init cannot start systemd.
{
  boot.systemdExecutable = "/gone";
}
