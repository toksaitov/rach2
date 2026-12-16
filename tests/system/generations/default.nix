# The generations that check.py installs, switches between and rolls back:
# the console's system of ../../../nix/systemd with a mark of each one's name
# in /etc/rach2-test, built from the same nixpkgs as the installed system.
#
#   g1  what the disk is installed with
#   g2  g1 with more packages, so that a switch to it fetches store paths
#   g3  g2 whose checks never pass, so that its boot is marked as failed,
#       with a login window, and, when a case says so, somebody signed in, a
#       check that never ends or no logind
#   g4  g1 with its root in memory, made again at each boot
#   l1  g1 for a trial on the Lenovo, which goes back to the GNU root by
#       itself once its checks have passed
#   l3  g3 without its sessions, for the same trial
#
# `nix-build tests/system/generations -A g2` builds one.
let
  generation =
    name: more:
    (import ../../../nix/system {
      modules = [
        ../../../nix/systemd/console.nix
        ../../../nix/cache/client.nix
        (
          { lib, pkgs, ... }:
          lib.mkMerge [
            {
              environment.etc.rach2-test.text = name + "\n";
              # A case holds a boot's checks back while this file is there,
              # so that it can record the boot itself, step by step.
              rach2.health.checks.held = "[ ! -e /var/lib/rach2-test/hold ]";
              rach2.health.timeout = 900;
            }
            (more { inherit lib pkgs; })
          ]
        )
      ];
    }).toplevel;
  more =
    { pkgs, ... }:
    {
      environment.systemPackages = [
        pkgs.hello
        pkgs.jq
        pkgs.tree
        pkgs.python3Minimal
      ];
    };
  # On the Lenovo nobody is at the console, the console's system has no
  # address, and until the image is committed every boot but a trial starts
  # the GNU root. So a boot that passed its checks appends rach2-generation's
  # status and the memory to /data/trial/nixos-result, which the GNU root
  # reads, publishes the generation that /data/trial/nixos-next names, if that
  # file is there, and restarts a minute later.
  trial =
    { pkgs, ... }:
    {
      systemd.services.rach2-test-return = {
        description = "Return of a trial to the GNU root";
        # The checks run after multi-user.target, so the target cannot want
        # this unit, which runs after them.
        wantedBy = [ "rach2-health.service" ];
        after = [ "rach2-health.service" ];
        requires = [ "rach2-health.service" ];
        path = [
          pkgs.coreutils
          pkgs.systemd
        ];
        serviceConfig.Type = "oneshot";
        script = ''
          tool=/run/current-system/sw/bin/rach2-generation
          mkdir -p /data/trial
          {
            echo "boot $(date -u +%Y-%m-%dT%H:%M:%SZ) $(cat /etc/rach2-test)"
            $tool status
            head -n 3 /proc/meminfo
          } >> /data/trial/nixos-result
          if [ -f /data/trial/nixos-next ]; then
            next=$(cat /data/trial/nixos-next)
            rm /data/trial/nixos-next
            $tool publish "$next" >> /data/trial/nixos-result 2>&1
          fi
          sync
          sleep 60
          systemctl --no-block reboot
        '';
      };
    };
  broken =
    args:
    (more args)
    // {
      rach2.health.checks.broken = "[ ! -e /var/lib/rach2-test/hang ] || sleep infinity; false";
      rach2.health.timeout = args.lib.mkForce 30;
    };
  # The sessions that wait when the checks of g3 fail: the desktop's login
  # window, a session of class greeter, which is nobody signed in; and, while
  # /var/lib/rach2-test/signed-in is there, a session of `test`, who is. Each
  # is a unit's PAM session, as a login makes one. The checks also say on the
  # console what they did, so that a case reads it without a login of its own,
  # which would count as somebody signed in.
  sessions =
    { pkgs, ... }:
    let
      session = user: class: {
        description = "A session of class ${class}";
        wantedBy = [ "multi-user.target" ];
        after = [ "systemd-user-sessions.service" ];
        environment.XDG_SESSION_CLASS = class;
        serviceConfig = {
          Type = "exec";
          User = user;
          PAMName = "login";
          ExecStart = "${pkgs.coreutils}/bin/sleep infinity";
        };
      };
    in
    {
      users.users.greeter = {
        isSystemUser = true;
        group = "greeter";
      };
      users.groups.greeter = { };
      systemd.services.rach2-test-greeter = session "greeter" "greeter";
      systemd.services.rach2-test-person = session "test" "user" // {
        unitConfig.ConditionPathExists = "/var/lib/rach2-test/signed-in";
      };
      systemd.services.systemd-logind.unitConfig.ConditionPathExists = "!/var/lib/rach2-test/no-logind";
      systemd.services.rach2-health.serviceConfig.StandardError = "journal+console";
    };
in
{
  g1 = generation "g1" (_: { });
  g2 = generation "g2" more;
  g3 = generation "g3" (
    args:
    args.lib.mkMerge [
      (broken args)
      (sessions args)
    ]
  );
  g4 = generation "g4" (_: {
    rach2.root.inMemory = true;
    rach2.root.keep.directories = [ "/var/lib/rach2-test" ];
  });
  l1 = generation "l1" trial;
  l3 = generation "l3" (args: (broken args) // (trial args));
}
