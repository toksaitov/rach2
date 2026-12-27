#!/usr/bin/env python3
"""Run one Direct3D row in a private workspace; retain the named evidence directory."""
import concurrent.futures
import getopt
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
WINE_SUMMARY = r"%s: (\d+) tests executed \((\d+) marked as todo, (\d+) as flaky, (\d+) failures?\), (\d+) skipped"
# A line a Wine test prints for one of its checks, the progress of a unit
# that ends before its summary.
TEST_LINE = r"^\w+\.c:\d+: "
# The source file and line of each check that counts as a Wine test's
# failure: one that failed, or one inside a todo block that passed.
WINE_FAILED = r"^(\w+\.c:\d+): Test (?:failed|succeeded inside todo block): "
VK_SUMMARY = r"(\d+) tests executed \((\d+) failures, (\d+) successful todo, (\d+) skipped, (\d+) todo, (\d+) bugs\)"
# The source line of each check a vkd3d-proton test failed.
VK_FAILED = r"^%s:(\d+): Test failed: "
# The vkd3d-proton tests that run for many minutes, which a part starts
# first, so that its other tests run beside them: on Linux,
# test_unused_attachments_mix_and_match takes 900 s of one processor where
# the others take a few seconds each.
VK_LONG = ("test_unused_attachments_mix_and_match",)
# The vkd3d part on Venus whose units start once more when Venus's ring stops,
# and the line of Venus's driver that stops a unit for that: one wait of the
# guest's main ring for the host has reached its 32,768th step, Mesa's eighth
# "stuck" line, some 224 s into the wait by Mesa's sleeps, which Rach2 does
# not shorten. The race in Mesa 26.1.6 that leaves the host's ring thread
# asleep with commands in it (dev-log/92-apps/upstream.md) stopped this part
# once in a full run; that wait never ends. The ring's words are not read:
# /proc/PID/mem refuses its device mapping, on Rach2 as on Linux.
AGAIN_ROW = "4"
RING_STOP = b"stuck in ring seqno wait with iter at 32768\n"
# Each running command's Popen and the log its output goes to.
CHILDREN = {}
# The lines of a stopped command's log that report_running() prints.
LOG_TAIL = 30
# The units of each path that run with Wine's messages on their exceptions
# and modules, which report_traced() prints.
TRACED = {"wined3d": ("d3d11:d3d11",), "wined3dvk": ("d3d9:device",)}


def report_running(proc, log):
    """Print to stderr where a command that a stop ends had got to.

    For each thread of the command's process group it prints the state,
    wait channel and system call that /proc gives, and then the last
    LOG_TAIL lines of its log, so that a case stopped past its bound shows
    what its unit waited on: the log goes with the guest's temporary files.
    """
    lines = ["d3d: stopped: running: %s, process group %d" % (log.name, proc.pid)]
    for entry in Path("/proc").iterdir():
        try:
            if not entry.name.isdigit():
                continue
            # The fields after the command's name: state, parent, group.
            if int((entry / "stat").read_text().rpartition(")")[2].split()[2]) != proc.pid:
                continue
            for task in sorted((entry / "task").iterdir(), key=lambda t: int(t.name)):
                state = (task / "stat").read_text().rpartition(")")[2].split()[0]
                lines.append("d3d: stopped: thread %s of %s %s: state %s, wchan %s, syscall %s" % (
                    task.name, entry.name, (task / "comm").read_text().strip(), state,
                    (task / "wchan").read_text().strip() or "0", (task / "syscall").read_text().strip()))
        except (OSError, ValueError, IndexError):
            continue
    try:
        tail = log.read_text(errors="replace").splitlines()[-LOG_TAIL:]
    except OSError:
        tail = []
    lines += ["d3d: stopped: log: " + line for line in tail]
    sys.stderr.write("\n".join(lines) + "\n")
    sys.stderr.flush()


def interrupted(signum, _frame):
    """Report and stop owned command groups before unwinding the workspace cleanup."""
    for proc, log in list(CHILDREN.items()):
        report_running(proc, log)
    for proc in list(CHILDREN):
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
    raise SystemExit(128 + signum)


# Wine's word that a process has no desktop, which run_proton() runs again.
LOST = b'"The explorer process failed to start."'
STALL = "dxgi.c:8040: Test marked todo: d3d10: test 2: Got unexpected present count 1, expected 2."
# Each Vulkan device's ICDs and the Linux references taken on it, of the
# x86-64 programs and of the i386 ones. `host` is the machine's own GPU
# through the system's drivers, on the X display the caller gives, with no
# reference: a probe there passes on its own pixels.
ADAPTERS = {"lavapipe": ("lvp_icd*.json", "linux.json", "linux32.json"),
            "venus": ("venus_icd*.json", "venus.json", "venus32.json"),
            "host": (None, None, None)}
# Each mode of an i386 probe, Proton's WoW64 or its default, and the Unix
# half of Wine that its process must have: WoW64 runs an i386 program in an
# x86-64 process of the x86-64 Wine, the default in an i386 one of the i386
# Wine.
MODES = {"wow64": "x86_64", "i386": "i386"}
# Each Wine path's DLL overrides, native or builtin, and WineD3D's renderer.
PATHS = {"proton": ("n", "gl"), "wined3d": ("b", "gl"), "wined3dvk": ("b", "vulkan")}


def stall_of(expected):
    """Return the line and its count at which Linux's run of a unit stalled, or None.

    A reference's progress is a dict of the line and the count, or, in
    linux.json, the text of WineD3D's DXGI stall, whose line is STALL once.
    """
    progress = expected.get("progress")
    if isinstance(progress, dict):
        return progress["line"], progress["count"]
    return (STALL, 1) if progress else None


def report_traced(text):
    """Print to stderr what Wine said of a TRACED unit that did not match.

    TEXT is the unit's log. Its loaddll lines give the address of each
    module, and its dispatch_exception lines the code and address of each
    exception, so that an address names a module once the guest and its
    files are gone.
    """
    for line in text.splitlines():
        if ":loaddll:" in line or ":seh:dispatch_exception " in line:
            print("d3d: traced: " + line, file=sys.stderr, flush=True)


def run_command(argv, env, log, stop=None, lost=(), ring=None):
    """Wait for the command itself, retaining output even if a descendant keeps it open.

    stop is a line and a count: the command is stopped when its output has
    had the line that many times, where Linux's run of it stalled. lost
    names the files besides the log in which LOST, Wine's word that it has
    no desktop, stops the command too. ring is the bytes RING_STOP: when the
    output has them, the command's threads and log tail are reported and it
    is stopped. Returns the exit, whether stop stopped it, whether LOST did
    and whether ring did.
    """
    stopped = gone = waited = False
    with log.open("wb") as dest:
        proc = subprocess.Popen(argv, env=env, stdout=dest,
                                stderr=subprocess.STDOUT, start_new_session=True)
        CHILDREN[proc] = log
        try:
            if stop or lost or ring:
                marker = stop[0].encode() if stop else None
                pending = held = b""
                seen = 0
                watched = {path: 0 for path in (log,) + tuple(lost)}
                with log.open("rb") as source:
                    while proc.poll() is None:
                        data = source.read() if marker or ring else b""
                        if marker:
                            pending = pending + data
                            seen += pending.count(marker)
                            if seen >= stop[1]:
                                stopped = True
                                os.killpg(proc.pid, signal.SIGKILL)
                                break
                            # Too short to hold a line already counted.
                            pending = pending[-(len(marker) - 1):]
                        if ring:
                            held = held + data
                            if ring in held:
                                waited = True
                                report_running(proc, log)
                                os.killpg(proc.pid, signal.SIGKILL)
                                break
                            held = held[-(len(ring) - 1):]
                        if lost and any(LOST in tail for tail in tails(watched)):
                            gone = True
                            os.killpg(proc.pid, signal.SIGKILL)
                            break
                        # Poll output; elapsed time decides no verdict.
                        time.sleep(0.02)
            proc.wait()
            (log.with_suffix(log.suffix + ".exit.json")).write_text(
                json.dumps({"pid": proc.pid, "exit": proc.returncode,
                            "progress": stopped, "lost": gone, "ring": waited}) + "\n")
            return proc.returncode, stopped, gone, waited
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait()
            CHILDREN.pop(proc, None)


def tails(watched):
    """Yield what each watched file has gained since its last read, with a line's overlap.

    watched maps a path to the offset read to.
    """
    for path in watched:
        start = max(0, watched[path] - len(LOST))
        try:
            with path.open("rb") as source:
                source.seek(start)
                data = source.read()
        except FileNotFoundError:
            continue
        watched[path] = start + len(data)
        yield data


def run_proton(argv, env, log, out, work, stop=None):
    """Run a Proton command, starting it again when Wine loses its desktop.

    Wine starts explorer.exe for its desktop and waits 10 s for its window;
    explorer later than that leaves the command's process with no display
    driver, logging LOST, and Proton's steam.exe waiting for ever. A command
    so lost, its stderr in the log or in Proton's log in out, is stopped,
    its Wine server ended and its prefix, when it was making one, removed,
    and it runs again, three times at most. Returns run_command's exit and
    stop.
    """
    making = "WINEPREFIX" not in env
    steam = out / ("steam-%s.log" % env["SteamGameId"])
    for attempt in range(1, 4):
        # Proton removes its log at each launch; removed here first, what
        # the file then holds is this launch's.
        if steam.exists():
            steam.unlink()
        rc, stopped, gone, _ = run_command(argv, env, log, stop, (steam,))
        if not gone:
            return rc, stopped
        print("d3d: desktop: lost on try %d; explorer.exe was late" % attempt, flush=True)
        for kept in (log, steam):
            if kept.exists():
                shutil.copy(kept, kept.with_suffix(kept.suffix + ".lost%d" % attempt))
        clean = env.copy()
        clean["WINEPREFIX"] = str(work / "compat/pfx")
        subprocess.run([str(Path(env.get("D3D_PROTON", "/opt/proton")) / "files/bin/wineserver"), "-k"],
                       env=clean, check=False)
        if making:
            shutil.rmtree(work / "compat")
            (work / "compat").mkdir()
    raise RuntimeError("Wine lost its desktop three times")


def watch_hold(pixel, go, exe, stop, seen):
    """Read a held probe's process, then let the probe go on.

    The probe prints hold to pixel and waits for the file go, which its
    PROBE_HOLD names; Wine's server opens a file for its clients, so the
    probe cannot read its own map. The process is the one named exe whose
    environment has that PROBE_HOLD. seen gets "unix", i386 or x86_64 by the
    Unix ntdll.so its map has, and "elf", 32 or 64, its executable's ELF
    class; each is None when no such process was found. Returns at once when
    stop is set before the probe holds.
    """
    marker = b"PROBE_HOLD=Z:" + str(go).encode()
    seen.update(unix=None, elf=None)
    while not stop.is_set():
        if pixel.exists() and "hold" in pixel.read_text(errors="replace").splitlines():
            break
        # Poll output; elapsed time decides no verdict.
        time.sleep(0.02)
    else:
        return
    for proc in Path("/proc").iterdir():
        try:
            if not proc.name.isdigit() or (proc / "comm").read_text().strip() != exe[:15]:
                continue
            if marker not in (proc / "environ").read_bytes().split(b"\0"):
                continue
            maps = (proc / "maps").read_text()
            with (proc / "exe").open("rb") as image:
                head = image.read(5)
        except OSError:
            continue
        seen["elf"] = {b"\x7fELF\x01": 32, b"\x7fELF\x02": 64}.get(head)
        seen["unix"] = next((side for side in MODES.values() if "/%s-unix/ntdll.so" % side in maps), None)
        break
    go.touch()


def summaries(text, expression):
    """Sum a unit's own and child summaries, returning None when no summary was written."""
    found = re.findall(expression, text)
    return [sum(int(row[i]) for row in found) for i in range(len(found[0]))] if found else None


def wine_log(text):
    """Remove DXVK diagnostics, joining the pieces of any record they interrupted."""
    return re.sub(r"(?:info:  |warn:  |err:   )[^\n]*\n", "", text)


def wine_failures(failures, text, expected):
    """Return whether a Wine unit's failures are ones Linux's runs allow.

    FAILURES is the count of the unit's summaries and TEXT its log. A unit
    whose runs on Linux counted different failures has the source lines its
    failures were on in any of them, `varying_lines`: each failure here must
    be on one of those lines, and the log must print as many failures as the
    summaries count. Any other unit's count must equal Linux's `failures`.
    """
    varying = expected.get("varying_lines")
    if not varying:
        return failures == expected["failures"]
    failed = re.findall(WINE_FAILED, text, re.M)
    return len(failed) == failures and set(failed) <= set(varying)


def fault_place(raw):
    """Return the text before a TRACED unit's last access violation, and its place.

    The place is the first frame of the backtrace that the faulting thread
    then prints, a module and an offset in it as Wine writes them. Both are
    None when RAW has no such exception or it ends before that frame.
    """
    faults = list(re.finditer(r"^([0-9a-f]{4}):trace:seh:dispatch_exception code=c0000005 ", raw, re.M))
    if not faults:
        return None, None
    frame = re.compile("^" + faults[-1].group(1) + r":warn:seh:virtual_unwind backtrace: [0-9A-F]{16}: (.*)$", re.M)
    found = frame.search(raw, faults[-1].end())
    return (raw[:faults[-1].start()], found.group(1)) if found else (None, None)


def wine_result(raw, rc, stopped, name, expected, record):
    """Judge a Wine unit's saved log and exit against its own Linux reference."""
    text = wine_log(raw)
    counts = summaries(text, WINE_SUMMARY % re.escape(name))
    lines = len(re.findall(TEST_LINE, text, re.M))
    actual = {"exit": rc, "summary": counts, "progress": stopped, "lines": lines}
    crash = expected.get("crash")
    if crash and not stopped and counts is None and rc == crash["exit"]:
        if "place" in crash:
            before, sign = fault_place(raw)
        else:
            before, sign, _ = ("\n" + raw + "\n").rpartition("\n" + crash["message"] + "\n")
            sign = sign.strip("\n")
        if sign and sign == crash.get("place", crash.get("message")):
            records = re.findall(TEST_LINE + ".*", wine_log(before), re.M)
            if len(records) >= crash["min_lines"] and crash["after"] in records:
                actual["linux_crash"] = sign

    # A null exit is one that Linux's runs did not agree on.
    actual["matched"] = record or "linux_crash" in actual or (
        (stopped or counts is not None) if stall_of(expected) else (
            expected["exit"] in (None, rc) and (counts is not None) == expected["summary"] and
            (lines >= expected.get("min_lines", 0) if counts is None else
             (wine_failures(counts[3], text, expected) and
              counts[0] >= expected["min_checks"] and counts[4] <= expected["max_skipped"]))))
    return actual


def adapter_name(text):
    """Return the adapter a probe named, up to its vendor ID, or None when it named none."""
    found = re.search(r"^adapter: (.*?) vendor 0x", text, re.M)
    return found.group(1) if found else None


def main():
    """Run FAMILY ROW in OUT and compare each unit with the recorded Linux outcomes.

    -a names the Vulkan device, lavapipe (the default) or venus, whose ICD
    alone the loader sees and whose Linux reference judges the row, or host,
    which runs a probe on the system's drivers and the X display DISPLAY
    names, as on the Lenovo's GPU through Xwayland. A probe's ROW is
    [PATH/]N[-MODE]: the Direct3D N probe on the Wine path PATH, its x86-64
    build, or with MODE its i386 build in that mode of MODES, judged by the
    adapter's reference of i386 programs, which must have the row. -R runs
    the row with no reference and records each unit, as the references are
    taken; it fails only when a unit cannot be run.
    """
    usage = "usage: run.py [-a lavapipe|venus|host] [-R] probe|wine|vkd3d|private ROW OUT"
    try:
        opts, args = getopt.getopt(sys.argv[1:], "a:R")
    except getopt.GetoptError:
        raise SystemExit(usage)
    adapter = "lavapipe"
    record = False
    for opt, value in opts:
        if opt == "-a":
            adapter = value
        else:
            record = True
    if len(args) != 3 or adapter not in ADAPTERS:
        raise SystemExit(usage)
    family, row, output = args
    mode = row.rpartition("/")[2].partition("-")[2] if family == "probe" else ""
    if mode and mode not in MODES:
        raise SystemExit(usage)
    if adapter == "host" and (family != "probe" or not os.environ.get("DISPLAY")):
        raise SystemExit("d3d: the host adapter runs a probe on the display DISPLAY names")
    if os.geteuid() == 0:
        raise SystemExit("d3d: run as an ordinary user")
    out = Path(output).resolve()
    out.mkdir(parents=True, exist_ok=False)
    if family == "private" and row == "files":
        # /tmp is a tmpfs, as /dev/shm is; /var/tmp is on the root's ext2.
        status, _, _, _ = run_command([str(HERE / "privatefilemusl"), "/var/tmp"],
                                   os.environ.copy(), out / "private.log")
        for line in (out / "private.log").read_text(errors="replace").splitlines():
            if not line.startswith("@etude "):
                print(line, flush=True)
        if status:
            raise SystemExit(status)
        print("D3DROW OK private files", flush=True)
        return
    pattern, reference64, reference32 = ADAPTERS[adapter]
    reference = reference32 if mode else reference64
    tests = list(json.loads((HERE / "ref" / "linux.json").read_text())["vkd3d"])
    ref = {} if record or reference is None else json.loads((HERE / "ref" / reference).read_text())
    env = os.environ.copy()
    for key in ("PROBE_HOLD", "DXVK_CONFIG", "PROTON_USE_WINED3D", "VKD3D_TEST_FILTER", "VKD3D_TEST_EXCLUDE", "VKD3D_TEST_MATCH", "VKD3D_FEATURE_LEVEL", "VKD3D_SHADER_MODEL"):
        env.pop(key, None)
    if adapter != "host":
        env.update(GALLIUM_DRIVER="llvmpipe", LIBGL_ALWAYS_SOFTWARE="1")
    env.update(WINEDEBUG="-all,err+all,warn+winstation", DXVK_LOG_LEVEL="info", VKD3D_DEBUG="info",
               MESA_VK_IGNORE_CONFORMANCE_WARNING="1", PROTON_USE_WOW64="1",
               SteamGameId="2693", DXVK_LOG_PATH=str(out),
               PROTON_LOG="0" if family == "wine" else "1",
               PROTON_LOG_DIR=str(out))
    if mode == "i386":
        # Proton's default mode runs an i386 program on its i386 Wine.
        del env["PROTON_USE_WOW64"]
    if family == "probe":
        # DXVK takes a submission still running after 5 s for a lost device;
        # this option alone lifts that limit (tests/graphics/Readme.md).
        env["DXVK_CONFIG"] = "d3d9.reproducibleCommandStream = True; d3d11.reproducibleCommandStream = True"
    if pattern:
        icds = sorted(Path("/usr/share/vulkan/icd.d").glob(pattern))
        files = [p for p in icds if "i686" not in p.name]
        if len(files) != 1:
            raise SystemExit("d3d: expected one x86-64 %s ICD" % adapter)
        if mode == "i386":
            # The i386 loader passes over the x86-64 ICD and loads the i686
            # one; lavapipe has none, its ICD naming its library for both.
            files += [p for p in icds if "i686" in p.name]
            if len(files) > 2:
                raise SystemExit("d3d: expected one i686 %s ICD at most" % adapter)
        env["VK_DRIVER_FILES"] = ":".join(str(p) for p in files)
        env["VK_ICD_FILENAMES"] = env["VK_DRIVER_FILES"]
    env.pop("MESA_VK_WSI_DEBUG", None)
    if adapter == "venus":
        # Mesa's X11 WSI presents a GPU's images only over DRI3, which Xvfb
        # lacks; sw presents through the CPU, as it does for lavapipe.
        env["MESA_VK_WSI_DEBUG"] = "sw"
        if family == "vkd3d":
            # Venus aborts a wait on the host past 895 s (Mesa 26.1.6,
            # vn_relax); a cold or loaded host's lavapipe can take that long
            # for one wait of test_unused_attachments_mix_and_match. A ring
            # the host marks fatal still aborts.
            env["VN_DEBUG"] = "no_abort"
            # Venus writes "stuck in ring seqno wait with iter at N", and the
            # like for its other waits, at debug level only; a stopped unit's
            # log tail then names the wait.
            env["MESA_LOG_LEVEL"] = "debug"
    work = None
    xvfb = None
    server = None
    results = {}
    try:
        work = Path(tempfile.mkdtemp(prefix="d3d-", dir=os.environ.get("TMPDIR", "/tmp")))
        env["MESA_SHADER_CACHE_DIR"] = str(work / "shader-cache")
        env["XDG_RUNTIME_DIR"] = str(work / "runtime")
        (work / "runtime").mkdir(mode=0o700)
        env["STEAM_COMPAT_CLIENT_INSTALL_PATH"] = str(work / "steam")
        env["STEAM_COMPAT_DATA_PATH"] = str(work / "compat")
        (work / "steam").mkdir()
        (work / "compat").mkdir()
        # The host adapter draws on the caller's display; the others on Xvfb.
        if adapter != "host":
            rd, wr = os.pipe()
            try:
                xenv = env.copy()
                xenv["LD_LIBRARY_PATH"] = str(HERE / "xvfb/lib")
                with (out / "xvfb.log").open("wb") as log:
                    xvfb = subprocess.Popen([str(HERE / "xvfb/Xvfb"), "-displayfd", str(wr), "-noreset",
                                             "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
                                            pass_fds=(wr,), stdout=log, stderr=log, env=xenv)
                os.close(wr)
                wr = None
                with os.fdopen(rd) as ready:
                    display = ready.readline().strip()
                if not display.isdigit():
                    raise RuntimeError("Xvfb did not announce a display")
                env["DISPLAY"] = ":" + display
            finally:
                if wr is not None:
                    os.close(wr)
        cpus = int(env.get("GRAPHICS_CPUS", os.cpu_count()))
        env["LP_NUM_THREADS"] = "0" if family == "wine" else str(cpus)
        context = {
            "uname": list(os.uname()), "family": family, "row": row,
            "adapter": adapter, "mode": mode or None, "reference": None if record else reference,
            "environment": {k: v for k, v in env.items() if k.startswith((
                "VK", "VN_", "DXVK", "PROTON", "LP_", "MESA_", "GALLIUM", "GRAPHICS"))},
            "display": ("the caller's " + env["DISPLAY"] if adapter == "host" else
                        "Xvfb -noreset 1280x800x24"), "cache": "empty private directory",
            "iommu": Path("/proc/cmdline").read_text(),
        }
        (out / "environment.json").write_text(json.dumps(context, indent=2) + "\n")
        print("d3d: environment: " + json.dumps(context), flush=True)
        proton = Path(env.get("D3D_PROTON", "/opt/proton"))
        launch = [sys.executable, str(proton / "proton")]
        if family in ("probe", "wine"):
            server = proton / "files/bin/wineserver"
            print("d3d: prefix: creating", flush=True)
            status, _ = run_proton(launch + ["run", "c:\\windows\\system32\\cmd.exe", "/c", "exit", "0"],
                                   env, out / "prefix.log", out, work)
            if status:
                raise RuntimeError("Proton prefix creation failed: %s" % status)
            print("d3d: prefix: ready", flush=True)
            env["WINEPREFIX"] = str(work / "compat/pfx")
            # A probe's row is [PATH/]N[-MODE], on Proton without PATH; a
            # unit's PATH/EXE:NAME.
            path, _, tail = row.rpartition("/") if family == "probe" else row.partition("/")
            path = path or "proton"
            if path not in PATHS:
                raise RuntimeError("unknown Wine path")
            kind, renderer = PATHS[path]
            env["WINEDLLOVERRIDES"] = ";".join(
                name + "=" + kind for name in ("d3d9", "d3d10core", "d3d11", "dxgi", "d3d12", "d3d12core"))
            env["WINE_D3D_CONFIG"] = "renderer=" + renderer
            if family == "probe":
                n = tail.partition("-")[0]
                if n not in ("9", "11", "12"):
                    raise RuntimeError("unknown probe")
                expected = ref.get("probe", {}).get(row, {})
                if mode and not record and not expected:
                    raise RuntimeError("%s has no row %s, which Linux did not run" % (reference, row))
                pixel = out / "pixels.txt"
                env["PROBE_OUT"] = "Z:" + str(pixel)
                exe = "d3d" + n + ("-32" if mode else "") + ".exe"
                seen, stop, watcher = {}, threading.Event(), None
                if mode:
                    # An i386 probe holds while its process is read.
                    env["PROBE_HOLD"] = "Z:" + str(out / "go")
                    watcher = threading.Thread(target=watch_hold, args=(pixel, out / "go", exe, stop, seen))
                    watcher.start()
                try:
                    rc, _ = run_proton(launch + ["runinprefix", str(HERE / "probes" / exe)],
                                       env, out / "probe.log", out, work)
                finally:
                    stop.set()
                    if watcher:
                        watcher.join()
                text = pixel.read_text() if pixel.exists() else ""
                named = adapter_name(text)
                # An i386 probe runs on the Unix half its mode gives.
                side = not mode or (seen["unix"] == MODES[mode] and seen["elf"] == (32 if mode == "i386" else 64))
                # A reference that names the adapter requires the same one here.
                results[row] = {"exit": rc, "pixels": text, "adapter": named,
                                "matched": record or (rc == 0 and ("D3D" + n + " OK") in text.splitlines() and
                                                      side and expected.get("adapter", named) == named)}
                if mode:
                    results[row].update(unix=seen["unix"], elf=seen["elf"])
            else:
                unit = tail
                expected = {} if record else ref["wine"][path][unit]
                exe, name = unit.split(":")
                # Recording stops WineD3D's DXGI unit where it stalls on GL.
                stop = stall_of(expected)
                if record and path != "proton" and unit == "dxgi:dxgi":
                    stop = (STALL, 1)
                if unit in TRACED.get(path, ()):
                    env["WINEDEBUG"] += "".join(",%s_test.exe:+%s" % (exe, channel) for channel in ("seh", "loaddll"))
                rc, stopped = run_proton(launch + ["runinprefix", str(HERE / "wine" / (exe + "_test.exe")), name],
                                         env, out / "unit.log", out, work, stop)
                text = (out / "unit.log").read_text(errors="replace")
                # The case's evidence keeps this output, not the unit's log.
                for line in wine_log(text).splitlines():
                    if re.match(WINE_FAILED, line):
                        print("d3d: failure: " + line, flush=True)
                actual = wine_result(text, rc, stopped, name, expected, record)
                if not actual["matched"]:
                    if unit in TRACED.get(path, ()):
                        report_traced(text)
                    for line in text.splitlines()[-LOG_TAIL:]:
                        print("d3d: unmatched: " + line, file=sys.stderr, flush=True)
                results[unit] = actual
        elif family == "vkd3d":
            env["LD_LIBRARY_PATH"] = str(HERE / "vkd3d") + ":" + env.get("LD_LIBRARY_PATH", "")
            names = tests
            if row.isdigit() and int(row) < 8:
                part = int(row)
                names = (["test_create_device"] if part == 0 else
                         [n for n in names if n != "test_create_device"][part - 1::7])
            elif row in names:
                names = [row]
            else:
                raise RuntimeError("unknown vkd3d part or test")
            names = sorted(names, key=lambda n: n not in VK_LONG)
            jobs = min(4, cpus)
            # Each unit's begin and end, in seconds of the guest's monotonic
            # clock from the part's start, are printed for the record; the
            # count of ended units on the line `d3d: done: N of M` is the
            # case's progress, so that its gap bound times the wait between
            # two units' ends.
            lock = threading.Lock()
            began = time.monotonic()
            ended_units = []
            # The units Venus's ring stopped, of which the first alone starts
            # again; AGAIN_ROW's alone are watched.
            ring_stops = []
            ring = RING_STOP if adapter == "venus" and row == AGAIN_ROW and not record else None
            print("d3d: units: %d" % len(names), flush=True)
            def report(name, result):
                with lock:
                    ended_units.append(name)
                    print("d3d: unit: %s %s" % (name, json.dumps(result)), flush=True)
                    print("d3d: done: %d of %d" % (len(ended_units), len(names)), flush=True)
            def unit(name):
                unit_env = env.copy()
                unit_env["VKD3D_TEST_MATCH"] = name
                unit_env["VKD3D_SHADER_CACHE_PATH"] = "0"
                unit_env["VKD3D_TEST_DEBUG"] = "1"
                expected = {} if record else ref["vkd3d"][name]
                stop = stall_of(expected)
                start = round(time.monotonic() - began, 3)
                with lock:
                    print("d3d: begin: %s %.3f" % (name, start), flush=True)
                log = out / (name + ".log")
                rc, stopped, _, waited = run_command([str(HERE / "vkd3d/d3d12")], unit_env, log, stop, ring=ring)
                again = None
                if waited:
                    with lock:
                        ring_stops.append(name)
                        first = len(ring_stops) == 1
                    at = round(time.monotonic() - began, 3)
                    if first:
                        # The first run's log stays beside the second's.
                        shutil.copy(log, log.with_suffix(".again.log"))
                        again = {"ring_stop_s": at}
                        line = ("d3d: again: %s: Venus's ring seqno wait reached step 32768 at %.3f s,"
                                " the run's first ring stop; the unit starts again" % (name, at))
                        print(line, flush=True)
                        print(line, file=sys.stderr, flush=True)
                        rc, stopped, _, waited = run_command([str(HERE / "vkd3d/d3d12")], unit_env, log, stop,
                                                             ring=ring)
                        if waited:
                            with lock:
                                ring_stops.append(name)
                            at = round(time.monotonic() - began, 3)
                    if waited:
                        with lock:
                            stops = len(ring_stops)
                        line = ("d3d: ring stop: %s: Venus's ring seqno wait reached step 32768 at %.3f s,"
                                " the run's stop %d of this kind; the unit fails" % (name, at, stops))
                        print(line, flush=True)
                        print(line, file=sys.stderr, flush=True)
                times = {"begin_s": start, "end_s": round(time.monotonic() - began, 3)}
                text = (out / (name + ".log")).read_text(errors="replace")
                counts = summaries(text, VK_SUMMARY)
                if record:
                    result = {"exit": rc, "summary": counts, "begun": name + " begin" in text,
                              "ended": name + " end" in text, "matched": True}
                    result.update(times)
                    report(name, result)
                    return name, result
                # The discovery's SIGKILLs are memory exhaustion, never flakes.
                flake = (rc in (-signal.SIGSEGV, 128 + signal.SIGSEGV) and
                         name in ref["flakes"] and name + " begin" in text)
                # Running to its end where Linux stalled is no worse.
                ended = counts is not None and name + " end" in text
                # A test that placement names is judged by its checks alone:
                # its failure count follows where mmap put the driver's
                # memory, as mkref.py records, so it has no fixed count. A
                # test whose failures Linux's runs counted differently fails
                # checks on the lines they failed on, as many as its run gives.
                placed = name in ref.get("placement", ())
                varying = expected.get("varying_lines")
                # A unit Linux stalled in has no counts to compare.
                failed = [int(n) for n in re.findall(VK_FAILED % re.escape(name), text, re.M)]
                count = not stop and counts is not None and (
                    placed or (len(failed) == counts[1] and set(failed) <= set(varying) if varying else
                               counts[1] in expected["failures"]))
                matched = (stopped or ended) if stop else flake or (counts is not None and name + " begin" in text and
                                    name + " end" in text and rc in (0, 1) and count and
                                    counts[0] >= expected["min_checks"] and
                                    counts[3] <= expected["max_skipped"] and (rc == 0) == (counts[1] == 0))
                result = {"exit": rc, "summary": counts, "linux_flake": flake, "progress": stopped,
                          "matched": matched and not waited}
                if again:
                    result["again"] = again
                if waited:
                    result["ring_stop"] = True
                result.update(times)
                report(name, result)
                return name, result
            with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
                results.update(pool.map(unit, names))
            restarted = [n for n, r in results.items() if "again" in r]
            if restarted:
                # Not a clean pass: the record counts these lines.
                print("d3d: again: %d started again after Venus's ring stopped: %s" % (
                    len(restarted), " ".join(restarted)), flush=True)
        else:
            raise RuntimeError("unknown family")
        (out / "results.json").write_text(json.dumps(results, indent=2) + "\n")
        for name, result in results.items():
            if family != "vkd3d":
                print("d3d: unit: %s %s" % (name, json.dumps(result)), flush=True)
        if not results or not all(v["matched"] for v in results.values()):
            return 1
        print("D3DROW %s %s %s" % ("RECORDED" if record else "OK", family, row), flush=True)
        return 0
    finally:
        if server and work:
            clean = env.copy()
            clean["WINEPREFIX"] = str(work / "compat/pfx")
            subprocess.run([str(server), "-k"], env=clean, check=False)
            subprocess.run([str(server), "-w"], env=clean, check=False)
        if xvfb:
            xvfb.terminate()
            xvfb.wait()
        if work:
            shutil.rmtree(work)


if __name__ == "__main__":
    for stop_signal in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM):
        signal.signal(stop_signal, interrupted)
    sys.exit(main())
