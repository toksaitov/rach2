#!/usr/bin/env python3
"""OpenSSH and ordinary sockets on an installed Rach2 tailnet node.

Usage: python3 -I check.py --prepare DIR
       python3 -I check.py [--patient] DIR relay | direct | gnu | network-trial

The first form has Nix build the generation of default.nix and makes in DIR
the installed disk that the cases relay and direct start from, unless DIR has
that of the same generation. The case gnu starts from the GNU test disk. The
last line of a case is its verdict, `tailscale-installed: CASE: pass` or
`tailscale-installed: CASE: fail: WHY`, which names the directory kept. A
machine that says nothing for generations.SILENCE seconds fails its case, and
the enrolment and the connections to the node have limits of their own,
unless --patient leaves the end of a stuck case to whoever runs the script.
"""

import base64
import json
import os
import re
from pathlib import Path
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(HERE.parents[1] / "generations"))
import check as generations  # noqa: E402

TAILNET = REPO / "build/tests/system/tailscale/tailnet"
SITE_LOOKUP = "getent ahostsv4 site.test | grep -q '^192\\.0\\.2\\.5 '"
# The site's one name server is the case's dnsmasq. Tailscale's forwarder asks
# every server of the site at once and passes on the first answer, and QEMU's
# own, which the lease names, answers site.test NXDOMAIN from the host's
# resolver when the network is not restricted. The guest drops what it sends
# there, as the relay case's restricted network does.
SITE_ONLY = ("nft add table ip rach2-test && "
             "nft add chain ip rach2-test out '{ type filter hook output priority 0; }' && "
             "nft add rule ip rach2-test out ip daddr 10.0.2.3 drop")
BOOT_ID = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")
# A line of the kernel's log on the console, which a command's output may
# have among its lines.
KERNEL_LINE = re.compile(r"(?m)^<[0-9]+>\[ *[0-9]+\.[0-9]+\] .*\n?")


class Machine(generations.Machine):
    """The installed disk with an isolated connection to the test tailnet."""

    def network(self):
        """Reach the control server and the relay alone, or, for the direct
        path, the host too."""
        control, relay, _, _, _ = self.ports
        net = "user,model=virtio-net-pci,restrict=" + ("off" if self.direct else "on")
        for guest, host in ((443, control), (8443, relay)):
            net += f",guestfwd=tcp:10.0.2.100:{guest}-cmd:{TAILNET} pipe {host}"
        return net

    def kernel(self):
        """Boot the GNU root, whose disk has no GRUB, from the kernel's file."""
        return ["-kernel", f"{generations.BUILD}/rach2/kernel", "-append",
                "rach2.root=ext2 rach2.desktop=console"] if self.gnu else []

    def do(self, line, status=0):
        """Run a line as generations.Machine.do does; returns what it printed
        without the kernel's lines among it."""
        return KERNEL_LINE.sub("", super().do(line, status)).strip("\n")

    def put(self, path, content):
        """Write bytes to a guest file owned by root."""
        encoded = base64.b64encode(content).decode("ascii")
        self.do(f"(umask 077; echo {shlex.quote(encoded)} | base64 -d > {shlex.quote(path)})")


def output(*args):
    """Run a host command and return its output."""
    return subprocess.check_output(args, text=True).strip()


def require(condition, detail):
    """Report an assertion with the value that failed it."""
    if not condition:
        raise generations.Failed(detail)


def limit(*words):
    """Return `words`, a program's own limit on a wait, unless --patient
    leaves the end of a stuck case to whoever runs the script."""
    return words if Machine.silence is not None else ()


def boot_id(said, where):
    """Return the boot ID that `said` is, whole, from `where`."""
    require(BOOT_ID.fullmatch(said.strip()), f"{where} gave the boot ID {said!r}")
    return said.strip()


def reject_other_interface(machine):
    """Check that a tailnet source arriving on a site link hits the drop rule."""
    rule = "nft list chain ip filter ts-input"
    count = r"ip saddr 100\.64\.0\.0/10.*counter packets (\d+).*drop"
    before = re.search(count, machine.do(rule))
    require(before, "missing the tailnet source drop rule")
    machine.do("unshare -n sh -c 'echo ready >/run/tailnet-site-pid; exec sleep infinity' & "
               "site=$!; until test -s /run/tailnet-site-pid; do kill -0 $site || break; sleep 1; done; "
               "test -s /run/tailnet-site-pid")
    try:
        machine.do("ip link add site-in address 02:00:00:00:00:01 type veth peer name site-out && "
                   "ip link set site-out netns $site && "
                   "ip addr add 192.0.2.1/24 dev site-in && ip link set site-in up")
        machine.do("nsenter -t $site -n ip addr add 100.65.0.1/32 dev site-out && "
                   "nsenter -t $site -n ip link set site-out up && "
                   "nsenter -t $site -n ip route add 192.0.2.1/32 dev site-out && "
                   "nsenter -t $site -n ip neigh add 192.0.2.1 lladdr 02:00:00:00:00:01 "
                   "nud permanent dev site-out")
        send = ("import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); "
                "s.sendto(b'site', ('192.0.2.1', 5333))")
        machine.do("nsenter -t $site -n python3 -c " + shlex.quote(send))
        after = re.search(count, machine.do(rule))
        require(after and int(after[1]) == int(before[1]) + 1,
                "the tailnet source did not hit the site link drop rule")
    finally:
        machine.do("ip link del site-in; kill $site; wait $site; rm -f /run/tailnet-site-pid", None)


def literal(text):
    """Return an extended regular expression that matches `text` alone."""
    return "".join(c if c.isalnum() or c == ":" else f"[{c}]" for c in text)


def endpoint(address):
    """Return an extended regular expression for `address` and a port, as
    Tailscale's filter writes them in a record of a packet."""
    return literal(f"[{address}]" if ":" in address else address) + ":"


def denial(machine, node):
    """Return a command that waits for tailscaled's record of its filter
    dropping a TCP packet of the denied peer to port 22 of the node, the
    address the tailnet dials, among the records after this call."""
    status = json.loads(machine.reply("tailscale status --json"))
    sources = [address for peer in (status.get("Peer") or {}).values()
               if peer.get("HostName") == "denied" for address in peer.get("TailscaleIPs") or ()]
    require(sources, f"the node has no address of the denied peer: {status.get('Peer')}")
    target = node.splitlines()[-1].split()[1]
    shown = machine.do("journalctl -b -u tailscaled -n 1 --show-cursor --no-pager")
    cursor = re.search(r"(?m)^-- cursor: (\S+)$", shown)
    require(cursor, f"tailscaled's journal gave no cursor: {shown}")
    record = ("Drop: TCP[{](" + "|".join(endpoint(a) for a in sources) + ")[0-9]+ > " +
              endpoint(target) + "22[}] [0-9]+ no rules matched")
    return (f"until journalctl -u tailscaled --after-cursor={shlex.quote(cursor[1])} --no-pager | "
            f"grep -qE {shlex.quote(record)}; do sleep 1; done")


def ready(machine, peer):
    """Wait for the enrolled node or open a connection on the direct-only path."""
    if machine.direct:
        machine.do(f"until ip -color=never route get {peer} | grep -q 'dev tailscale0'; do sleep 1; done")
        machine.do(f"curl -fsS {' '.join(limit('--connect-timeout', '20'))} http://{peer}/ | "
                   "grep -Fx 'hello from the tailnet'")
    else:
        machine.do("tailscale wait")


def check(machine, work):
    """Enroll, reach the node and check its identity and shutdown."""
    machine.start()
    machine.metal()
    machine.type(f"bootctl fallback && bootctl image {generations.SPEC}:{generations.IMAGE} && "
                 "bootctl trial candidate && reboot")
    machine.up()
    machine.login()
    machine.do("python3 -I /etc/rach2-test/udp-errors.py")
    print("tailscale-installed: UDP error queues", flush=True)
    machine.do('test "$(stat -c %a /var/lib/tailscale)" = 700')
    machine.do(SITE_ONLY)
    machine.do("systemctl start dnsmasq && systemctl is-active dnsmasq && "
               "printf 'nameserver 127.0.0.1\\n' | resolvconf -m 0 -a test-site")
    machine.do(SITE_LOOKUP)
    print("tailscale-installed: site resolver before enrolment", flush=True)
    machine.put("/var/lib/tailscale/test-ca.pem", (work / "ca.pem").read_bytes())
    machine.put("/run/authkey", (work / "authkey").read_bytes())
    machine.do("systemctl restart tailscaled")
    machine.do("tailscale up --login-server=https://10.0.2.100 --auth-key=file:/run/authkey "
               f"--hostname=installed {' '.join(limit('--timeout=30s'))}; result=$?; "
               "rm -f /run/authkey; (exit \"$result\")")
    print("tailscale-installed: enrolled", flush=True)
    _, _, admin, allowed, denied = machine.ports
    peer = output(TAILNET, "ask", str(admin), "/peer")
    node = output(TAILNET, "ask", str(admin), "/nodes")
    for family in ("-4", "-6"):
        routes = machine.do(f"ip -color=never {family} route show table 52")
        require("dev tailscale0" in routes, f"{family} table 52: {routes}")
        rules = machine.do(f"ip -color=never {family} rule show")
        require("lookup 52" in rules and "fwmark 0x80000/0xff0000" in rules, f"{family} rules: {rules}")
    machine.do(f"ip -color=never route get {peer} | grep -q 'dev tailscale0'")
    machine.do(f"ip -color=never route get {peer} mark 0x80000 | grep -q 'dev eth0'")
    machine.do(SITE_LOOKUP)
    machine.do(f"curl -fsS http://{peer}/ | grep -Fx 'hello from the tailnet'")
    machine.do("getent ahostsv4 allowed.tailnet.test")
    machine.do("curl -fsS http://allowed.tailnet.test/ | grep -Fx 'hello from the tailnet'")
    if machine.direct:
        transport = machine.do("tailscale ping --c=20 --until-direct=true allowed.tailnet.test")
        endpoint = rf" via (?:\[[^\]]+\]|[0-9.]+):{machine.udp_port}\b"
        require(re.search(endpoint, transport), transport)
        output(TAILNET, "ask", str(admin), "/stop-relay")
        print("tailscale-installed: relay closed", flush=True)
    else:
        transport = machine.do("tailscale ping --c=1 --until-direct=false allowed.tailnet.test")
        require("via DERP(test)" in transport, transport)
    key = work / "ssh"
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", key], check=True)
    machine.do("install -d -m 700 /root/.ssh")
    machine.put("/root/.ssh/authorized_keys", key.with_suffix(".pub").read_bytes())
    machine.do("systemctl restart sshd")
    host_key = machine.do("cat /var/lib/rach2/ssh/ssh_host_ed25519_key.pub")
    key_line = re.search(r"(?m)^ssh-ed25519 [A-Za-z0-9+/=]+", host_key)
    require(key_line, host_key)
    (work / "known_hosts").write_text(f"installed {key_line.group()}\n")
    ssh = ["ssh", "-F", "/dev/null", "-i", key, "-o", "BatchMode=yes", "-o",
           "StrictHostKeyChecking=yes", "-o", "HostKeyAlias=installed",
           *limit("-o", "ConnectTimeout=15"), "-o", f"UserKnownHostsFile={work / 'known_hosts'}"]
    boot_cmd = "cat /proc/sys/kernel/random/boot_id"
    remote = [*ssh, "-p", str(allowed), "root@127.0.0.1", boot_cmd]
    boot = boot_id(output(*remote), "SSH")
    require(boot_id(machine.reply(boot_cmd), "the console") == boot, "SSH read another boot ID")
    print("tailscale-installed: SSH from the allowed peer", flush=True)
    if not machine.direct:
        dropped = denial(machine, node)
        refused = subprocess.run([*ssh, "-p", str(denied), "root@127.0.0.1", boot_cmd],
                                 capture_output=True, text=True, check=False)
        require(refused.returncode != 0 and not refused.stdout.strip(),
                f"SSH accepted the denied peer: {refused.stdout}")
        # The node's own word that its filter dropped this connection.
        machine.do(dropped)
        reject_other_interface(machine)
        print("tailscale-installed: denied peer and site-link source", flush=True)
    machine.do("ip link set eth0 down && ip -4 addr flush dev eth0 scope global && "
               "! ip -4 addr show dev eth0 scope global | grep -q 'inet '")
    machine.do("ip link set eth0 up && systemctl restart dhcpcd")
    machine.do(f"tailscale ping --c=20 --until-direct=false {peer}")
    machine.do(SITE_LOOKUP + " && getent ahostsv4 allowed.tailnet.test")
    require(output(*remote) == boot, "SSH failed after reacquiring the lease")
    print("tailscale-installed: lease reacquired", flush=True)
    machine.do("systemctl restart tailscaled")
    ready(machine, peer)
    require(output(TAILNET, "ask", str(admin), "/nodes") == node, "the node identity changed")
    require(output(*remote) == boot, "SSH failed after daemon restart")
    print("tailscale-installed: original node after daemon restart", flush=True)
    machine.checked()
    machine.do("rach2-bootctl commit")
    machine.reboot()
    machine.up()
    machine.login()
    ready(machine, peer)
    reboot = boot_id(output(*remote), "SSH after the reboot")
    require(reboot != boot, "SSH read the boot ID of the boot before")
    require(boot_id(machine.reply(boot_cmd), "the console after the reboot") == reboot,
            "SSH read another boot ID after the reboot")
    require(output(TAILNET, "ask", str(admin), "/nodes") == node, "the node identity changed on reboot")
    machine.do("printf 'nameserver 127.0.0.1\\n' | resolvconf -m 0 -a test-site; systemctl stop tailscaled")
    machine.do("! ip link show tailscale0 && ! ip -4 rule show | grep -q 'lookup 52' && "
               "! ip -6 rule show | grep -q 'lookup 52' && ! grep -q 100.100.100.100 /etc/resolv.conf && "
               + SITE_LOOKUP)
    machine.off()


def check_network_trial(machine, work):
    """The network check holds a failed candidate back and keeps a good one."""
    machine.start()
    machine.metal()
    machine.type(f"bootctl fallback && bootctl env saved_entry fallback && "
                 f"bootctl image {generations.SPEC}:{generations.IMAGE} && "
                 "bootctl trial candidate && reboot")
    require(machine.up() == "installed", "the old system did not start")
    machine.login()
    machine.checked()
    machine.do("rach2-bootctl commit")
    machine.put("/var/lib/tailscale/test-ca.pem", (work / "ca.pem").read_bytes())
    machine.put("/run/authkey", (work / "authkey").read_bytes())
    machine.do("systemctl restart tailscaled")
    machine.do("tailscale up --login-server=https://10.0.2.100 --auth-key=file:/run/authkey "
               "--hostname=installed; result=$?; rm -f /run/authkey; (exit \"$result\")")
    ping = "tailscale ping --c=5 --until-direct=false allowed.tailnet.test"
    machine.do(ping)
    state = "/var/lib/rach2-network-trial"
    machine.do(f"install -d -m 700 {state}; printf '10.0.2.2 allowed.tailnet.test\\n' > {state}/peers; "
               f"touch {state}/disable")
    publish = "rach2-generation publish " + machine.gens["networkTrial"]
    machine.do(publish)
    machine.reboot()
    require(machine.up() == "networkTrial", "the broken trial did not start")
    machine.expect("rach2-health: extra_network: .*NetworkManager is not active")
    machine.expect("rach2-health: nobody is signed in; restarting")
    require(machine.up() == "installed", "the failed trial did not fall back")
    machine.login()
    said = machine.checked()
    require("failed " + machine.gens["networkTrial"] in said, said)
    machine.status(running="installed", candidate="none")
    machine.do(ping)
    print("network-trial: failed candidate fell back with its network", flush=True)
    machine.do(f"rm {state}/disable; " + publish)
    machine.reboot()
    require(machine.up() == "networkTrial", "the repaired trial did not start")
    machine.expect("rach2-health: extra_network: ok", "rach2-health: this boot stays marked as failed")
    # The login prompt may have come before what the checks said.
    machine.type("")
    machine.login()
    machine.checked()
    machine.status(running="networkTrial", candidate="none", fallback="installed")
    machine.do(ping)
    print("network-trial: both peers answered and the candidate was adopted", flush=True)
    machine.off()


def check_gnu(machine, work):
    """Exercise the GNU service switch and its lease scripts on the GNU root."""
    machine.start()
    machine.metal()
    machine.type("exec env -i PATH=$PATH TERM=dumb HOME=/root PS1= bash --norc --noediting")
    machine.type("stty -echo; echo REA''DY")
    machine.expect("READY\n")
    machine.put("/run/test-ca.pem", (work / "ca.pem").read_bytes())
    machine.put("/run/authkey", (work / "authkey").read_bytes())
    machine.do("cat /run/test-ca.pem >> /etc/ssl/certs/ca-certificates.crt && "
               "touch /etc/rach2/tailscaled.enable")
    machine.do("until tailscale status --json >/run/tailscale-status; do sleep 1; done")
    machine.do('test "$(stat -c %a /var/lib/tailscale)" = 700')
    machine.do("printf 'site.test 192.0.2.5\\n' >/run/tailnet-site; "
               "busybox dnsd -i 127.0.0.1 -c /run/tailnet-site >/run/tailnet-dns.log 2>&1 &")
    lease = "printf 'nameserver 127.0.0.1\\n' | /usr/share/udhcpc/resolv.script eth0.dhcp"
    machine.do(lease)
    machine.do(SITE_LOOKUP)
    machine.do("tailscale up --login-server=https://10.0.2.100 --auth-key=file:/run/authkey "
               f"--hostname=installed-gnu {' '.join(limit('--timeout=30s'))}; result=$?; "
               "rm -f /run/authkey; (exit \"$result\")")
    machine.do("cp /etc/resolv.conf /run/resolv-on && " + lease +
               " && cmp /run/resolv-on /etc/resolv.conf")
    machine.do("printf 'nameserver 127.0.0.1\\nsearch changed.test\\n' | "
               "/usr/share/udhcpc/resolv.script eth0.dhcp; "
               "until grep -q '^search changed.test' /etc/resolv.pre-tailscale-backup.conf && "
               "grep -q '100.100.100.100' /etc/resolv.conf; do sleep 1; done")
    machine.do(SITE_LOOKUP + " && getent ahostsv4 allowed.tailnet.test")
    machine.do("rm /etc/rach2/tailscaled.enable && killall -TERM tailscaled && "
               "while pidof tailscaled >/dev/null; do sleep 1; done")
    machine.do("! ip link show tailscale0 && ! grep -q 100.100.100.100 /etc/resolv.conf && "
               "grep -q '^search changed.test' /etc/resolv.conf && " + SITE_LOOKUP)
    machine.type("poweroff -f")
    machine.expect("Stopping the system. Goodbye!")
    machine.qemu.wait()


def prepare(top):
    """Build the generation, and the installed disk in `top` unless its record
    names the same one."""
    top.mkdir(parents=True, exist_ok=True)
    link = top / "generation"
    subprocess.run(["nix-build", HERE, "-o", link], check=True)
    candidate = top / "networkTrial"
    subprocess.run(["nix-build", HERE, "--arg", "networkTrial", "true", "-o", candidate], check=True)
    made = {"generations": {"installed": str(link.resolve()),
                            "networkTrial": str(candidate.resolve())}}
    if generations.prepared(top, made, ("installed",)):
        print("tailscale-installed: prepared: unchanged")
        return
    generations.build_disk(str(top), made["generations"], "installed", ("networkTrial",))
    generations.write_record(top, made)
    print(f"tailscale-installed: prepared: {top}")


def tell(machine):
    """Add to a failed machine's console what its resolver and daemon say."""
    if machine.qemu is None or machine.qemu.poll() is not None or "READY\n" not in machine.text:
        return
    log = "journalctl -b -u dnsmasq -u tailscaled --no-pager -n 40"
    if machine.gnu:
        log = "tail -n 40 /var/log/services"
    try:
        machine.do("cat /etc/resolv.conf; " + log, None)
    except generations.Failed as err:
        print(f"tailscale-installed: no logs: {err}", file=sys.stderr)


def run_case(case, top, work):
    """Run one case in the directory `work`; return why it failed, or None."""
    gens = {}
    disk = Path(generations.BUILD) / "images/gnu-test.disk"
    if case != "gnu":
        gens = json.loads((top / generations.RECORD).read_text(encoding="ascii"))["generations"]
        disk = top / "installed.disk"
    command = [TAILNET, "serve", work, "0", "0", "0", "0", "0"]
    udp_port = 0
    if case == "direct":
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            udp.bind(("127.0.0.1", 0))
            udp_port = udp.getsockname()[1]
            command.append(str(udp_port))
    machine = None
    with (work / "tailnet.log").open("w") as log, \
            subprocess.Popen(command, stdout=subprocess.PIPE, stderr=log, text=True,
                             env=dict(os.environ, RACH2_TAILNET_MAGICDNS="1")) as fixture:
        try:
            require(fixture.stdout.readline().strip() == "tailnet: ready", "tailnet did not start")
            machine = Machine(str(work), str(disk), gens, None)
            machine.ports = [int(port) for port in (work / "ports").read_text().split()]
            machine.direct = case in ("direct", "network-trial")
            machine.udp_port = udp_port
            machine.gnu = case == "gnu"
            if case == "network-trial":
                check_network_trial(machine, work)
            else:
                (check_gnu if machine.gnu else check)(machine, work)
            return None
        except (generations.Failed, subprocess.CalledProcessError) as err:
            # The trial case waits without logging in, so its console already
            # holds the health verdict and may be back at a login prompt.
            if machine and case != "network-trial":
                tell(machine)
            return str(err)
        finally:
            if machine:
                machine.cut()
            fixture.terminate()


def main(args):
    """Prepare a directory or run one case; return the exit status."""
    if "--patient" in args:
        args.remove("--patient")
        Machine.silence = None
    if len(args) == 2 and args[0] == "--prepare":
        prepare(Path(args[1]).resolve())
        return 0
    if len(args) != 2 or args[1] not in ("relay", "direct", "gnu", "network-trial"):
        print("usage: check.py --prepare DIR | [--patient] DIR relay | direct | gnu | network-trial",
              file=sys.stderr)
        return 2
    work = Path(tempfile.mkdtemp(prefix="rach2-tailscale.", dir=os.environ.get("TMPDIR")))
    why = "stopped"
    try:
        why = run_case(args[1], Path(args[0]).resolve(), work)
    finally:
        if why is None:
            shutil.rmtree(work)
            print(f"tailscale-installed: {args[1]}: pass", flush=True)
        else:
            print(f"tailscale-installed: {args[1]}: fail: {' '.join(why.split())} ({work})",
                  flush=True)
    return 0 if why is None else 1


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda number, frame: sys.exit(128 + number))
    sys.exit(main(sys.argv[1:]))
