"""capture.py QMP FILE: capture the user network's card of the QEMU whose QMP
socket is QMP into FILE, a pcap file or a FIFO, by a filter-dump on its
netdev, both directions and 160 bytes of each frame."""
import json
import re
import socket
import sys


def main():
    path, out = sys.argv[1], sys.argv[2]
    s = socket.socket(socket.AF_UNIX)
    s.connect(path)
    f = s.makefile("rw")
    f.readline()

    def ask(cmd, args=None):
        m = {"execute": cmd}
        if args:
            m["arguments"] = args
        f.write(json.dumps(m) + "\n")
        f.flush()
        while True:
            r = json.loads(f.readline())
            if "return" in r or "error" in r:
                return r
    ask("qmp_capabilities")
    net = ask("human-monitor-command", {"command-line": "info network"})["return"]
    m = re.search(r"\\ (\S+): index=\d+,type=user", net)
    if not m:
        sys.exit("capture: no user network in: " + net)
    r = ask("object-add", {"qom-type": "filter-dump", "id": "cap", "netdev": m.group(1),
                           "file": out, "maxlen": 160})
    print("capture:", m.group(1), r)
    sys.exit(0 if "return" in r else 1)


main()
