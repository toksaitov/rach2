# The checks a boot must pass before its generation counts as good. The boot
# entry marks each boot failed before it loads the kernel; rach2-health tries
# the store, the services, a login and a login over SSH, and then has
# rach2-generation adopt the generation and clear the mark. A boot that fails
# them keeps its mark, so the next one starts what ran before, or the fallback
# system (../Readme.md).
{
  config,
  lib,
  pkgs,
  ...
}:
let
  cfg = config.rach2.health;
  sshd = config.services.openssh;
  user = "rach2-health";
  dir = "/run/rach2-health";

  check = pkgs.writeShellApplication {
    name = "rach2-health";
    excludeShellChecks = [ "SC2329" ]; # the checks are called by their names
    runtimeInputs = [
      config.nix.package
      config.programs.ssh.package
      config.systemd.package
      pkgs.coreutils
      pkgs.gawk
      pkgs.util-linux
    ];
    text = ''
      # Each check is a function that is run until it passes, for the seconds
      # cfg.timeout gives all of them, since a service may still be starting.
      end=$((SECONDS + ${toString cfg.timeout}))

      # The disk takes a write where the system keeps what must last.
      storage() {
        for d in /etc/rach2 /nix/var /home; do
          [ -d "$d" ] || continue
          f=$(mktemp "$d/.rach2-health.XXXXXX") || return 1
          { echo ok > "$f" && sync "$f"; } || { rm -f "$f"; return 1; }
          rm -f "$f"
        done
      }

      # The daemon answers, and the database knows the running system.
      store() {
        nix-store --store daemon --query --hash "$(readlink -f /run/current-system)" > /dev/null
      }

      services() {
        for u in ${lib.escapeShellArgs cfg.units}; do
          systemctl is-active --quiet "$u" || { echo "$u is not active"; return 1; }
        done
      }

      # A session of an ordinary account, by PAM, as a login makes it.
      login() {
        systemd-run --quiet --wait --pipe --collect --property=User=${user} \
          --property=PAMName=login true
      }

      # The same account over SSH, by a key that lives as long as this boot,
      # from this machine, against the host key the machine shows others.
      over_ssh() {
        key=${dir}/private/key
        if [ ! -f "$key" ]; then
          install -d -m 755 ${dir}
          install -d -m 700 ${dir}/private
          ssh-keygen -q -t ed25519 -N "" -C rach2-health -f "$key"
          echo "from=\"127.0.0.1,::1\",restrict $(cat "$key.pub")" > ${dir}/authorized_keys
        fi
        for k in ${lib.escapeShellArgs (map (k: k.path) sshd.hostKeys)}; do
          awk '{ print "rach2", $1, $2 }' "$k.pub"
        done > ${dir}/private/known_hosts
        ssh -F none -i "$key" -p ${toString (lib.head sshd.ports)} \
          -o IdentitiesOnly=yes -o BatchMode=yes -o ConnectTimeout=10 \
          -o StrictHostKeyChecking=yes -o HostKeyAlias=rach2 \
          -o UserKnownHostsFile=${dir}/private/known_hosts ${user}@127.0.0.1
      }

      ${lib.concatStrings (
        lib.mapAttrsToList (name: text: ''
          extra_${name}() {
            ${text}
          }
        '') cfg.checks
      )}

      failed=
      for c in ${
        toString (
          [
            "storage"
            "store"
            "services"
            "login"
            "over_ssh"
          ]
          ++ map (n: "extra_" + n) (lib.attrNames cfg.checks)
        )
      }; do
        until why=$("$c" 2>&1); do
          if [ "$SECONDS" -ge "$end" ]; then
            echo "rach2-health: $c: ''${why:-failed}" >&2
            failed="$failed $c"
            continue 2
          fi
          sleep 1
        done
        echo "rach2-health: $c: ok"
      done
      rm -rf ${dir}

      if [ -z "$failed" ]; then
        # A system that did not come from a root image has no records.
        if grep -q 'rach2\.rootimage=' /proc/cmdline; then
          exec ${config.system.build.rach2-generation}/bin/rach2-generation healthy
        fi
        echo "rach2-health: no root image; nothing is recorded"
        exit 0
      fi
      echo "rach2-health: this boot stays marked as failed:$failed" >&2
      ${lib.optionalString cfg.restart ''
        # The account of somebody who is signed in, if anybody is: a session
        # whose class begins with user, as user and user-early do. The login
        # window and its manager have sessions of other classes, and the
        # checks' own account, whose sessions may still be closing, is nobody.
        person() {
          for s in $(loginctl list-sessions --no-legend | awk '{ print $1 }'); do
            class=$(loginctl show-session "$s" --property=Class --value) || continue
            name=$(loginctl show-session "$s" --property=Name --value) || continue
            case $class in
              user*)
                if [ "$name" != ${user} ]; then
                  echo "$name"
                  return
                fi
                ;;
            esac
          done
        }

        # Somebody who is signed in can work, and may be mending it.
        someone=$(person)
        if [ -z "$someone" ]; then
          echo "rach2-health: nobody is signed in; restarting" >&2
          systemctl reboot
        else
          echo "rach2-health: $someone is signed in; the machine stays up" >&2
        fi
      ''}
      exit 1
    '';
  };
in
{
  options.rach2.health = {
    units = lib.mkOption {
      type = lib.types.listOf lib.types.str;
      description = "The units that must be active for a boot to count as good.";
    };
    timeout = lib.mkOption {
      type = lib.types.ints.positive;
      default = 180;
      description = "The seconds the checks have together, from the end of the boot.";
    };
    checks = lib.mkOption {
      type = lib.types.attrsOf lib.types.lines;
      default = { };
      example = {
        desktop = "systemctl is-active display-manager.service";
      };
      description = ''
        More checks: shell text that succeeds when the part it names works. It
        is run again each second until it succeeds or the time is over.
      '';
    };
    restart = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = ''
        Whether a boot that fails the checks restarts the machine when nobody
        is signed in, so that what ran before comes back unattended.
      '';
    };
  };

  config = {
    rach2.health.units = [
      "dbus.socket"
      "nix-daemon.socket"
      "systemd-logind.service"
      (if sshd.startWhenNeeded then "sshd.socket" else "sshd.service")
    ];

    systemd.services.rach2-health = {
      description = "Checks of this boot";
      documentation = [ "man:rach2-generation(8)" ];
      wantedBy = [ "multi-user.target" ];
      after = [ "multi-user.target" ];
      # A switch must not judge the generation that booted a second time.
      restartIfChanged = false;
      path = [ pkgs.gnugrep ];
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
        ExecStart = "${check}/bin/rach2-health";
      };
    };

    users.users.${user} = {
      isSystemUser = true;
      group = user;
      description = "Checks of a boot";
      shell = pkgs.bashInteractive;
    };
    users.groups.${user} = { };

    # Last in the file, since a Match block lasts until the next.
    services.openssh.extraConfig = lib.mkOrder 5000 ''
      Match User ${user}
        AuthorizedKeysFile ${dir}/authorized_keys
        PasswordAuthentication no
        KbdInteractiveAuthentication no
        ForceCommand ${pkgs.coreutils}/bin/true
      Match all
    '';
  };
}
