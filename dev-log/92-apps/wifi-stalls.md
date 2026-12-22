# The Wi-Fi case and a host that stops its guests

[Issue #6490](https://github.com/toksaitov/rach2/issues/6490) asked why `machine.wifi.robust` failed once in the full run on i686, at `moved`: once network B had gone and the station had joined A again, the echo came back short (`cmp: EOF on /tmp/echo.in`). Either the case asked by the clock on a slow host, or the station lost a connection, an address or a name when it moved.

It was the case. The host stopped the access point's guest, the station left a network that had sent no beacon for three seconds, as it must, and `nc -w 5` gave up before Wi-Fi was back. The station lost no frame that the access point sent.

Freezing the access point to prove the repair found a fault of another kind, in wpa_supplicant 2.12: when it selects again the access point that just failed, it never tries again.

## What failed

In the full run's evidence the station had its lease, its route and the server's answer before the echo. Then its kernel recorded `wlan: wlan0: left: ...: no answer from the AP: reason 4`: 17 beacon intervals without a beacon and three polls without an answer, 3.2 s in all. It set no pairwise key again until 33 s later. The echo over the cable, half a minute later, passed because it did not use Wi-Fi.

`machine.wifi.security` failed the same evening on i686 with the station on the other access point of network A. Its console has the same line, before the forged deauthentication that the step sends.

## How it was traced

The case ran alone on the testing host (WSL 2, QEMU 10.2.1) on 2026-12-17, i686, at nice 19, with other loops' guests beside it. QEMU's `filter-dump` wrote the card that carries the radio's frames on both machines, and a sampler read the processor time of each QEMU's threads once a second.

| Run | Accelerator | Result |
| --- | --- | --- |
| 1 | KVM | failed at `joined-b`: a scan took the station from B back to A |
| 2 | KVM | passed, with busy stretches of 8 to 20 s |
| 3 | KVM | passed, with stalls of 22 and 11 s |
| 4 | KVM | failed at `silent-kept`: the same record of a silent access point, in a stall of 60 s |
| 5 | TCG | passed |

* In runs 3 and 4 each gap in the beacons the station took, up to 10.4 s, was a gap at the access point's own card too. Of some 2,400 beacons of each access point the station missed one or two.
* In the stall of run 4 every KVM guest of the host slowed at once, a desktop that took no part among them, and ran flat out in guest mode: 772 to 1,774 ms of processor time a second, where 24 to 111 was usual. A loop on the host itself kept its speed. The stall is therefore below WSL's kernel, in the nested virtualization; its trigger was not found. [loopback-timeouts.md](loopback-timeouts.md) and [two-guests.md](two-guests.md) met the same stalls.
* Run 5 had no silence, but one TCG run does not show that TCG is free of them.

## The repair of the cases

`tests/cases/machine/wifi_scenario.c` judges by the kernel's record. When a check failed and the kernel has recorded since the station was last seen with a lease that a machine stood still, the check is made again once the station is back; one that failed over a link that held is a failure as before. The echo has no time limit of its own, and each ping waits longer for its answer than the station takes to record a silence.

Run 1's failure was another fault of the case. The simulated medium gives every access point the same signal, so a scan may take the station from B back to A, which is known too. The case now gives A a lower priority before it joins B, so that the station stays on B while B is there and goes to A when it is not.

## The station that never came back

A script stopped the access point's QEMU for 28 s, longer than the 15 s for which the station keeps a lease without a link, as the echo of `moved` began, under TCG. The old case failed there with the record of the failed run. The repaired one waited for the station in vain: it had not joined 5 minutes after the access points were back, and in a second run its own `iw dev wlan0 scan` listed them while wpa_supplicant did nothing.

[upstream.md](upstream.md#wpa_supplicant-stops-trying-after-it-selects-the-access-point-that-just-failed) has the reason and [vendor/hostap](../../vendor/hostap/Readme.md#local-changes) the patch. The new row `stopped` stops the guest through QMP until the station has failed to join three times, and lets it go on. It comes after the move to B and back, since the fault needs a second known network: with one, an access point is ignored from its first failure, and the row passed with the release as it is.

| i686, TCG | wpa_supplicant | Result |
| --- | --- | --- |
| `stopped` after the move, alone | as released | failed at `stopped`: the station had not joined when the case's bound of 5 minutes stopped it |
| `moved` with the 28 s freeze, alone | patched | passed: back 21 s after the access point |
| the whole of `robust`, `moved` with the freeze, `stopped` still before the move | patched | passed, 24 assertions, in 391 s |
| the whole of `robust` as it is now | patched | passed, 24 assertions, in 374 s |
| `wpa2`, `security`, `enterprise` and `rfkill` as they are now | patched | passed, in 271 s |

These runs were all on i686 under TCG: when the repair was merged, the new cases had run neither under KVM nor on x86-64.

## The GNU root

The GNU root builds wpa_supplicant by its own recipe, `vendor/gnu/ports/wpa_supplicant.sh`, which left the patch out until [#6782](https://github.com/toksaitov/rach2/issues/6782), since a change there builds every port again. It now applies both patches of `vendor/hostap`, in the order of `build_hostap.sh`.

The row `stopped` belongs to `robust`, which boots the musl root alone, so `machine.wifi-gnu.stopped` runs it on the GNU root: the station joins network A, moves to B and back, which makes B the second known network, and then the access points' guest is stopped until the station has failed to join three times, and let go on. The runs of 2026-12-22 were under KVM on the testing host, at nice 19:

| Case | Root | wpa_supplicant | Result |
| --- | --- | --- | --- |
| `machine.wifi-gnu.stopped` | GNU, x86-64 | without `connection-failed-rescan.patch` | failed at `stopped`: after one failed try on each access point the station neither scanned nor tried again in the 5 minutes of the case's bound |
| the same | GNU, i686 | with both patches | passed, 4 assertions |
| the same | GNU, x86-64 | with both patches | passed, 4 assertions |
| `machine.wifi-gnu.joins` | GNU, i686 and x86-64 | with both patches | passed, 3 assertions: WPA2, SAE and PEAP |
| `machine.wifi.robust` | musl, i686 and x86-64 | with both patches | passed, 24 assertions, in 321 s and 292 s |

The first run without the patch stopped earlier, at `joined-b`, by a fault of the shared step: glibc's `getopt` took the priority `-1` for an option of `wpa_cli`. The step now gives it after `--`.
