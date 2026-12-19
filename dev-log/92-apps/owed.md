# What milestone 92's release owes

The owner ordered the fixes of 18 and 19 December released at once, without the end's review and full runs. Master moved from f1b57725c9 to e9fa873865 on 19 December at 10:04 (UTC+6). The Lenovo's installed system is af6bf17e5d, which differs from e9fa873865 only in `tests/lenovoacpi.c`, `tests/loopdevprobe.c`, `tests/native/Readme.md` and `tools/flow/machines`. The next release owes what this one skipped:

* Codex's review of the 37 commits from 225f84568c to e9fa873865.
* The full suites on WSL. The last full run was 225f84568c's; since then only the power-cut rounds at 992f516aa6, the SMP suite at af6bf17e5d and the loop-device suite ran, and they passed.
* The GNU root's native run on the Lenovo. The run of 19 December was stopped at 05:59 after four failures: `loopdevprobe` on ext2, krffs and vfat, a race with udevd that 1c185cc78b fixes, and `lenovoacpi`, a blanked console that e9fa873865 fixes. The `lenovoacpi` fix passed on the Lenovo's GNU root at 08:27; the `loopdevprobe` fix has not run on the Lenovo.
* The GNU root's commit. Partition 3 holds the GNU root of af6bf17e5d, written by `rach2-install --update` and not committed. The fallback slot holds af6bf17e5d's kernel.

The new system passed its own release steps on the Lenovo: its trial boot, its native cases, its workloads, its commit and the reboot check. The release record is `build/flow/release/30-af6bf17e-1219-013211` on the Mac.
