# NetworkManager trial

Task 6733 adds `extra_network` to the installed system's health checks. The check runs before `rach2-generation healthy`, so a candidate that fails remains a candidate and the next boot takes the former running record. The check takes its peers from the root image, as `nix/Readme.md` describes. No address or peer name is built into the generation.

## QEMU, December 21

The new case is `make ARCH=x86_64 NIX_CASES=network-trial nix-tailscale-check` on the Linux testing host. It uses the generations and the real isolated tailnet of `tests/system/tailscale/installed`. The run built both generations with the check of 477e191b0f and the case of ce4462ebc9, on the kernel of f5cad935c8. It enrolled the old system, committed it, and published the new one with NetworkManager disabled. The console said:

```
[  158.536012] rach2-health[413]: rach2-health: extra_network: NetworkManager is not active
[  158.554904] rach2-health[413]: rach2-health: this boot stays marked as failed: extra_network
[  158.789477] rach2-health[413]: rach2-health: nobody is signed in; restarting
```

The old generation then started. The case read the failed candidate in its health record, found the candidate record gone, and pinged the named tailnet peer from the old system. Its output was `network-trial: failed candidate fell back with its network`.

The second trial enabled NetworkManager. Its unit failed to start repeatedly. The other checks passed, then the console said:

```
[  180.802138] rach2-health[495]: rach2-health: extra_network: NetworkManager is not active
[  180.818260] rach2-health[495]: rach2-health: this boot stays marked as failed: extra_network
[  181.133466] rach2-health[495]: rach2-health: nobody is signed in; restarting
```

The run was stopped after it began restarting. The case now stops on the failed verdict and the unit's startup timeout is bounded so its start job cannot hold up the health check for ten minutes.

## QEMU, December 22

The run at 73ff473b0e, with task 6730's kernel fixes, again passed the unattended fallback. NetworkManager started in the enabled candidate and the LAN peer answered, but `extra_network` failed with `the tailnet peer did not answer`. The candidate's journal showed `dns: no upstream resolvers in OS base config; not taking over DNS` from tailscaled. The case's minimal NetworkManager configuration lacked `device.keep-configuration=no`, which the Lenovo's module sets so NetworkManager runs DHCP even on a card whose address the kernel has set. The case now uses that setting as well.

The run at bb0e510393 passed the fallback and printed `rach2-health: extra_network: ok` in the enabled candidate. The login prompt had already been printed before the health verdict. The case asks for a fresh prompt before checking the adoption record, as the generation cases do.

The same case at 183a2a134e passed on the testing host. The failed candidate restarted on its own and the enabled candidate printed `rach2-health: extra_network: ok` at 31.534881 seconds of guest uptime. The case checked the running, candidate and fallback records and pinged the tailnet peer again. Its output was:

```
network-trial: failed candidate fell back with its network
network-trial: both peers answered and the candidate was adopted
tailscale-installed: network-trial: pass
```

The Lenovo's check is part of the coordinated NetworkManager trial; the peers file must be put on that root first, using the real peers as described in `nix/Readme.md`.
