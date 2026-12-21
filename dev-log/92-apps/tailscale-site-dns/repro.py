"""Force the race of the site's two name servers behind Tailscale's forwarder
in the direct case of tests/system/tailscale/installed: boot, enrol, read the
servers, and look up site.test while dnsmasq is stopped for 3 s.

Usage: python3 -B repro.py TREE build/nix/tailscale WORK [--fixed]

--fixed first adds the case's rule that drops what the guest sends to QEMU's
name server. The guest powers off at the end; WORK keeps its console."""
import importlib.util
import sys
from pathlib import Path

TREE = Path(sys.argv[1]).resolve()
spec = importlib.util.spec_from_file_location(
    "installed", TREE / "tests/system/tailscale/installed/check.py")
installed = importlib.util.module_from_spec(spec)
spec.loader.exec_module(installed)
generations = installed.generations
HERE = Path(__file__).resolve().parent


def probe(machine, work):
    """Enrol as check() does, then read and force the site resolvers."""
    machine.start()
    machine.metal()
    machine.type(f"bootctl fallback && bootctl image {generations.SPEC}:{generations.IMAGE} && "
                 "bootctl trial candidate && reboot")
    machine.up()
    machine.login()
    if "--fixed" in sys.argv:
        machine.do(installed.SITE_ONLY)
    machine.do("systemctl start dnsmasq && systemctl is-active dnsmasq && "
               "printf 'nameserver 127.0.0.1\\n' | resolvconf -m 0 -a test-site")
    machine.do(installed.SITE_LOOKUP)
    machine.put("/var/lib/tailscale/test-ca.pem", (work / "ca.pem").read_bytes())
    machine.put("/run/authkey", (work / "authkey").read_bytes())
    machine.put("/run/dnsq.py", (HERE / "dnsq.py").read_bytes())
    machine.do("systemctl restart tailscaled")
    machine.do("tailscale up --login-server=https://10.0.2.100 --auth-key=file:/run/authkey "
               "--hostname=installed --timeout=30s; result=$?; rm -f /run/authkey; (exit \"$result\")")
    print("repro: enrolled", flush=True)
    for line in ("resolvconf -i; echo; resolvconf -l; echo; cat /etc/resolv.conf",
                 "tailscale dns status --all | sed -n '/System DNS/,$p'",
                 "python3 /run/dnsq.py 10.0.2.3 site.test 1", "nft list table ip rach2-test",
                 "python3 /run/dnsq.py 127.0.0.1 site.test 5",
                 "python3 /run/dnsq.py 100.100.100.100 site.test 200",
                 "pid=$(systemctl show -p MainPID --value dnsmasq); kill -STOP $pid; "
                 "(sleep 3; kill -CONT $pid) & getent ahostsv4 site.test; echo getent=$?; wait",
                 "pid=$(systemctl show -p MainPID --value dnsmasq); kill -STOP $pid; "
                 "(sleep 3; kill -CONT $pid) & python3 /run/dnsq.py 100.100.100.100 site.test 1; wait"):
        print("repro: $ " + line, flush=True)
        print(machine.do(line, None), flush=True)
    machine.off()


installed.check = probe
work = Path(sys.argv[3]).resolve()
work.mkdir(parents=True, exist_ok=True)
why = installed.run_case("direct", Path(sys.argv[2]).resolve(), work)
print("repro: " + ("done" if why is None else "fail: " + why), flush=True)
