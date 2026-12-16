# release_check.py --real: a system whose checks pass and some of whose native
# cases cannot. No process can make a user namespace once the boot's checks have
# passed, which musl/mountapimusl and a few more of the cases that
# tools/flow/machines names do, and the runner does not.
{
  systemd.services.rach2-test-userns = {
    description = "No more user namespaces";
    wantedBy = [ "multi-user.target" ];
    after = [ "multi-user.target" "rach2-health.service" ];
    serviceConfig.Type = "oneshot";
    script = "echo 0 > /proc/sys/user/max_user_namespaces";
  };
}
