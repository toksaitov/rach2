# The systems that release_check.py --real installs, each the console's
# system of ../systemd and a module of its own: an attribute set of modules,
# named for the kind, of which the check gives one to `make nix-root` with
# ../systemd/console.nix.
#
#   good   passes its checks and its native cases
#   good2  good with more packages: the generation of a later release
#   dead   its init cannot start systemd
#   sick   one of its checks never passes, and the machine stays up
#   gone   the same, and the machine restarts itself, as it does by default
#   case   its checks pass and some of its native cases cannot
#   once   it comes up once, and every later boot restarts the machine
let
  mark = kind: { environment.etc.rach2-test.text = kind + "\n"; };
  broken = kind: {
    imports = [ (mark kind) ];
    rach2.health.checks.broken = "echo made to fail; false";
    rach2.health.timeout = 30;
  };
in
{
  good = mark "good";

  good2 =
    { pkgs, ... }:
    {
      imports = [ (mark "good2") ];
      environment.systemPackages = [ pkgs.hello ];
    };

  dead = {
    imports = [ (mark "dead") ];
    boot.systemdExecutable = "/gone";
  };

  sick = {
    imports = [ (broken "sick") ];
    rach2.health.restart = false;
  };

  gone = broken "gone";

  # No process can make a user namespace once the boot's checks have passed,
  # which musl/mountapimusl and a few more of the cases tools/flow/machines
  # names do, and the runner does not.
  case = {
    imports = [ (mark "case") ];
    systemd.services.rach2-test-userns = {
      description = "No more user namespaces";
      wantedBy = [ "multi-user.target" ];
      after = [ "multi-user.target" "rach2-health.service" ];
      serviceConfig.Type = "oneshot";
      script = "echo 0 > /proc/sys/user/max_user_namespaces";
    };
  };

  once = {
    imports = [ (mark "once") ];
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
  };
}
