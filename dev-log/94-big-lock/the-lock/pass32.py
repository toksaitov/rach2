"""pass32.py TREE KERNEL W: the i686 system of TREE's os-real.krffs on KERNEL, once: a login on the console,
then over SSH the usual programs, each type of file system, the lock checker's state and a power off. W has
the volumes of disks.sh in vols/ and gets the console's record."""
import http.server, os, re, socket, subprocess, sys, tempfile, threading, time
here = os.path.dirname(os.path.abspath(__file__)); land, kernel, work = map(os.path.realpath, sys.argv[1:4])
image, out = land + "/build/images/os-real.krffs", work + "/pass32.console"
class Quiet(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200); self.send_header("Content-Length", "6"); self.end_headers(); self.wfile.write(b"hello\n")
    def log_message(self, *a): pass
web = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Quiet); threading.Thread(target=web.serve_forever, daemon=True).start()
s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
tmp = tempfile.mkdtemp(prefix="pass32.", dir=work); log = open(out, "wb")
key = tmp + "/key"; open(key, "wb").write(open(land + "/krffs/rach2_demo_ed25519", "rb").read()); os.chmod(key, 0o600)
drives = []
for v in ("ext2", "vfat", "exfat", "krffs"):
    subprocess.run(["cp", "--sparse=always", f"{work}/vols/{v}", f"{tmp}/{v}"], check=True)
    drives += ["-drive", f"file={tmp}/{v},format=raw,if=virtio,cache=unsafe"]
q = subprocess.Popen(["timeout", "240", "qemu-system-x86_64", "-nodefaults", "-enable-kvm", "-cpu", "host", "-smp", "4", "-m", "1024", "-kernel", kernel, "-initrd", image,
    "-vga", "std", "-display", "none", "-no-reboot", "-device", "intel-hda", "-audiodev", "none,id=a", "-device", "hda-duplex,audiodev=a", "-device", "qemu-xhci", "-device", "usb-kbd",
    "-device", "virtio-rng-pci", "-nic", f"user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:{port}-:22", "-serial", "stdio", *drives], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
got = bytearray()
def reader():
    while True:
        b = q.stdout.read1(65536)
        if not b: break
        got.extend(b); log.write(b); log.flush()
threading.Thread(target=reader, daemon=True).start()
def expect(p, start, limit=90):
    end = time.time() + limit
    while time.time() < end and q.poll() is None:
        m = re.search(p, bytes(got[start:]))
        if m: return start + m.end()
        time.sleep(0.05)
    print("no", p, bytes(got[-400:]).decode(errors="replace")); q.kill(); sys.exit(1)
t0 = time.time(); at = expect(rb"login: ", 0); print(f"login prompt {time.time()-t0:.1f} s")
q.stdin.write(b"root\n"); q.stdin.flush(); at = expect(rb"assword: ", at)
q.stdin.write(open(land + "/krffs/rach2_demo_password", "rb").read().strip() + b"\n"); q.stdin.flush(); at = expect(rb"[#$] ", at); print("logged in")
q.stdin.write(b"id; tty\n"); q.stdin.flush(); at = expect(rb"uid=0", at)
def ssh(cmd, data=None, limit=120):
    r = subprocess.run(["ssh", "-i", key, "-o", "StrictHostKeyChecking=no", "-o", f"UserKnownHostsFile={tmp}/kh", "-o", "LogLevel=ERROR", "-o", "IdentitiesOnly=yes", "-o", "ConnectTimeout=20", "-p", str(port), "root@127.0.0.1", cmd],
        input=data, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=limit)
    print(r.stdout.decode(errors="replace").rstrip()); return r.returncode
def con(cmd, limit=60):
    global at
    n = con.n = getattr(con, "n", 0) + 1
    q.stdin.write(f"{cmd}; echo do''ne{n}\n".encode()); q.stdin.flush(); b = at; at = expect(b"done%d" % n, at, limit); return bytes(got[b:at]).decode(errors="replace")
print(con("ls /etc/udhcpc* /usr/share/udhcpc 2>&1 | head -4; udhcpc -i eth0 -n -q 2>&1 | tail -3; ifconfig eth0 | grep inet; dropbearmulti dropbear -R 2>&1; sleep 1; netstat -ltn"))
for _ in range(8):
    if subprocess.run(["sh", "-c", f"ssh-keyscan -T 3 -p {port} 127.0.0.1 2>/dev/null | grep -q ssh"]).returncode == 0: break
    time.sleep(0.5)
print(f"ssh answers {time.time()-t0:.1f} s")
for f in [here + "/fs.sh", here + "/use32.sh"]:
    ssh(f"cat >/tmp/{os.path.basename(f)}; chmod 755 /tmp/{os.path.basename(f)}", open(f, "rb").read())
ssh(f"PORT={web.server_address[1]} sh /tmp/use32.sh")
ssh("DISKS='/dev/disk0 /dev/disk1 /dev/disk2 /dev/disk3' sh /tmp/fs.sh")
ssh("cat /proc/lockdep_stats; grep window_free /proc/meminfo /proc/stat /proc/vmstat; grep -c . /proc/lockdep; ls /sys/kernel/debug 2>/dev/null; dmesg | grep -aE 'lockdep|panic|BUG|lockup|stall' | head -40")
ssh("poweroff -f")
try: q.wait(60)
except subprocess.TimeoutExpired: print("no power off"); q.kill()
print("qemu exit", q.returncode, f"{time.time()-t0:.0f} s"); subprocess.run(["rm", "-rf", tmp])
