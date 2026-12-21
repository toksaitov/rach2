# No suspend, hibernation or hybrid sleep anywhere the desktop offers them,
# since Rach2's suspend is suspend-to-idle alone, the lid has no driver and
# hibernation is not written. ../system/lenovo.nix imports it.
{ pkgs, ... }:
{
  # The panel's action buttons of a new account show none of the three, and
  # each session runs no-sleep, which hides them on a panel made before and
  # retargets Power Manager's saved actions that name one.
  rach2.desktop.sleep = false;
  environment.etc."xdg/rach2-xfce/no-sleep".source = pkgs.writeShellScript "rach2-no-sleep" ''
    exec ${pkgs.runtimeShell} ${./no-sleep}
  '';

  # logind answers na to CanSuspend, CanHibernate, CanHybridSleep and
  # CanSuspendThenHibernate, and refuses each, so that the logout dialog,
  # Power Manager's settings and the panel offer none of them, and systemctl
  # suspend fails at once. It answers na for a state the kernel lacks: no
  # kernel offers one named none, and Rach2's offers no disk, which
  # hibernation needs. AllowSuspend=no would have it answer no, which Xfce
  # takes for a state the user may not enter, and Power Manager's idle action
  # still lists Suspend.
  systemd.sleep.settings.Sleep.SuspendState = "none";
  # The lid and the sleep keys do nothing in logind: at the machine Power
  # Manager takes them, and locks the screen at the lid. The power key keeps
  # logind's poweroff.
  services.logind.settings.Login = {
    HandleLidSwitch = "ignore";
    HandleLidSwitchExternalPower = "ignore";
    HandleLidSwitchDocked = "ignore";
    HandleSuspendKey = "ignore";
    HandleSuspendKeyLongPress = "ignore";
    HandleHibernateKey = "ignore";
    HandleHibernateKeyLongPress = "ignore";
  };
  # upower's action at a critical battery is HybridSleep, and else Hibernate;
  # it would fall to PowerOff when both are refused, which this says at once.
  services.upower.criticalPowerAction = "PowerOff";
}
