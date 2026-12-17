# release_check.py --real: a system that lacks a service which
# tools/flow/machines names from its second boot on, and whose checks pass.
{
  systemd.services.tailscaled.unitConfig.ConditionPathExists = "!/var/lib/rach2-test/late";
  systemd.services.rach2-test-late = {
    description = "No tailscaled from the next boot on";
    wantedBy = [ "multi-user.target" ];
    after = [ "tailscaled.service" ];
    serviceConfig = {
      Type = "oneshot";
      StateDirectory = "rach2-test";
    };
    script = ''
      touch /var/lib/rach2-test/late
      sync
    '';
  };
}
