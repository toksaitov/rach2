# release_check.py --real: a system that comes up once, and whose every later
# boot restarts the machine.
{
  systemd.services.rach2-test-once = {
    description = "A restart at every boot but the first";
    wantedBy = [ "multi-user.target" ];
    before = [ "multi-user.target" ];
    serviceConfig = {
      Type = "oneshot";
      StateDirectory = "rach2-test";
    };
    script = ''
      echo x >> /var/lib/rach2-test/boots
      sync
      if [ "$(wc -l < /var/lib/rach2-test/boots)" -gt 1 ]; then
        systemctl reboot --force --force
      fi
    '';
  };
}
