# release_check.py --real: a system one of whose checks never passes, so that it
# restarts the machine, as it does by default.
{
  rach2.health.checks.broken = "echo made to fail; false";
  rach2.health.timeout = 30;
}
