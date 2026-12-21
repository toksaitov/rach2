# No Suspend or Hibernate on the LENOVO's desktop

Task 6740 hides Suspend, Hibernate and Hybrid Sleep wherever the LENOVO's system offered them, since Rach2's suspend is suspend-to-idle alone, the lid has no driver and hibernation is not written. [nix/desktop/no-sleep.nix](../../nix/desktop/no-sleep.nix) and [nix/desktop/no-sleep](../../nix/desktop/no-sleep) do it, and nix/Readme.md says how. Proved on 21 December 2026 in QEMU on the testing host, on Rach2's x86-64 kernel at the task's head, with the system of `make ARCH=x86_64 nix-desktop NIX_MODULES='[ TREE/nix/desktop/no-sleep.nix TREE/dev-log/92-apps/no-sleep/proof.nix ]'`: module.nix's desktop with the battery on the panel and no sleep state, as lenovo.nix has them, without the LENOVO's programs.

## The places

| Place | Before | After |
|---|---|---|
| logind | CanSuspend yes; the lid and the sleep keys suspend | every Can of a sleep state answers na, and each is refused; the lid and the suspend and hibernate keys are ignored; the power key keeps poweroff |
| upower at a critical battery | HybridSleep | PowerOff |
| The panel's user menu (the action buttons plugin) | Suspend | Lock Screen, Shut Down, Log Out |
| The logout dialog | Suspend where logind allows it | Log Out, Restart, Shut Down |
| Power Manager's lid, button and critical-battery actions | Suspend where logind allows it | not listed: those lists need a state that logind allows |
| Power Manager's idle action | Suspend | Shutdown alone, with the idle time Never |
| The login window | Restart, Shut Down | unchanged |
| The Whisker Menu | Suspend and Hibernate off by default | unchanged |
| labwc | no menu with a sleep state | unchanged |

logind answers `no` to a state that sleep.conf's `AllowSuspend=no` disables, and libxfce4util takes `no` for a state the user may not enter, which Power Manager's idle action still lists: the first build, with the four `Allow` keys off, showed Suspend there. `SuspendState=none`, a state no kernel offers, makes logind answer `na`, as it does for hibernation and hybrid sleep on a kernel without `disk`; read in the guest, all four Can calls answered `na` and `systemctl suspend`, `hibernate`, `hybrid-sleep` and `suspend-then-hibernate` each failed with "not configured or configuration is not supported by kernel".

## An account made before

The account `test` was given, before its first login, saved settings of an earlier generation: the system's panel with `+suspend` and `+hibernate` in the action buttons' items, and Power Manager's lid actions 1 and 2, the sleep button's 1, the critical battery's 5 and the idle action 1 on AC with 30 minutes. After the login its saved files held `-suspend`, `-hibernate` and `-hybrid-sleep`; lid actions 3, lock the screen; the sleep button 0, nothing; the critical battery 4, shut down; the idle action 4 with the idle time 0, never; and the note `rach2-no-sleep`. A run of the step on the testing host under a private xfconfd, with a second actions plugin that had no saved items, gave the same and wrote the plugin's defaults with Suspend hidden; run again with the note removed it changed nothing, and run with no xfconfd it wrote no note.

## Pictures

In build/proof/6740 of the main clone, account toksaitov-s on the testing host. The first three are of a new account on the first build; the panel's defaults and the logout dialog's settings did not change after it.

| Picture | What it shows |
|---|---|
| `desktop.png` | the desktop of a new account |
| `user-menu.png` | the user menu of a new account: Lock Screen, Shut Down, Log Out |
| `logout-dialog.png` | its logout dialog: Log Out, Restart, Shut Down |
| `power-sleep-mode.png` | Power Manager's idle action open, Shutdown alone, with logind answering na |
| `existing-user-menu.png` | the user menu of the account made before, on the last build |
| `existing-logout.png` | its logout dialog, on the last build |
| `existing-power.png` | its Power Manager's idle action, on the last build |

## On the LENOVO

The change runs on the LENOVO in the plan's one trial of the new system. There, with the lid left open, as root, read logind's answers, the system's settings and the note of each account that has logged in since, and nothing else of an account's:

```
for m in CanSuspend CanHibernate CanHybridSleep CanSuspendThenHibernate; do
    busctl call org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager $m
done
for p in HandleLidSwitch HandleLidSwitchExternalPower HandleSuspendKey HandleHibernateKey HandlePowerKey; do
    busctl get-property org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager $p
done
cat /etc/systemd/sleep.conf; grep CriticalPowerAction= /etc/UPower/UPower.conf
grep -o 'value="[+-]suspend"' /etc/xdg/rach2-xfce/xfce4/panel/default.xml
grep -c 'Show[A-Za-z]* type="bool" value="false"' /etc/xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/xfce4-session.xml
ls /data/home/*/.config/xfce4/panel/rach2-no-sleep
```

What passes: `na` four times; `ignore` four times and `poweroff`; `SuspendState=none`; `CriticalPowerAction=PowerOff`; `value="-suspend"`; 3. The dialogs, the user menu, the logout dialog and Power Manager's System page, are read in the session of an account of the trial's own, as above, which takes the screen and is announced as the machine skill says.

## Left out

QEMU has no lid and no battery under Rach2 here, so Power Manager showed neither the lid's lists nor the critical battery's; the lists' code adds a sleep state only when logind allows it, which the four `na` answers rule out. The remote desktop's session runs the same step; its script was read from the build.
