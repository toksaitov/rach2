# NixOS's kernel has virtual terminals and Rach2 does not. Their nodes and
# their entries in sysfs are hidden before udev and logind start, so that both
# find what they would on a kernel without them, as kernel-novt.nix confirms.
{ pkgs, ... }:
{
  systemd.services.hide-virtual-terminals = {
    description = "Hide the kernel's virtual terminals";
    unitConfig.DefaultDependencies = false;
    wantedBy = [ "sysinit.target" ];
    before = [
      "sysinit.target"
      "systemd-tmpfiles-setup-dev-early.service"
      "systemd-udev-trigger.service"
      "systemd-udevd.service"
    ];
    path = [ pkgs.util-linux ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
    };
    script = ''
      mkdir -p /run/hide-vt/tty /run/hide-vt/none
      cp -P /sys/class/tty/* /run/hide-vt/tty/
      rm -f /run/hide-vt/tty/tty[0-9]*
      mount --bind -o ro /run/hide-vt/tty /sys/class/tty
      for vt in /sys/devices/virtual/tty/tty[0-9]* /sys/class/vc /sys/class/vtconsole
      do
          mount --bind -o ro /run/hide-vt/none "$vt"
      done
      rm -f /dev/tty[0-9]* /dev/vcs*
    '';
  };
}
