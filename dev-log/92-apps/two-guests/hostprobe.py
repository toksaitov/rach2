"""hostprobe.py DIR MARKPORT...: watch the host and the line beside the guests.

Separate processes keep, in memory, one line per event with the host's wall
time, and write it to DIR when sent SIGTERM, so that no write to a stalled
disk delays them:
  gaps   WALL SECONDS: a sleep of 20 ms that took over 200 ms.
  conn   WALL HOST ADDR SECONDS|fail SECONDS: every connect to port 443 of
         HOST, twice a second for each of two of the guests' servers.
  mark   WALL MARKPORT LPORT: a connect to a guest's forwarded port,
         twice a second for each guest, by the local port that the guest's
         card then shows."""
import os, signal, socket, sys, time
from multiprocessing import Process

SERVERS = ("ciscobinary.openh264.org", "aus5.mozilla.org")


def keep(path):
    lines = []

    def dump(*_):
        with open(path, "a") as f:
            f.write("".join(lines))
        os._exit(0)
    signal.signal(signal.SIGTERM, dump)
    return lines


def gaps(d):
    out = keep(os.path.join(d, "gaps"))
    p = time.monotonic()
    while True:
        time.sleep(0.02)
        t = time.monotonic()
        if t - p > 0.2:
            out.append("%.6f %.6f\n" % (time.time(), t - p))
        p = t


def resolve(host):
    try:
        return socket.getaddrinfo(host, 443, socket.AF_INET, socket.SOCK_STREAM)[0][4][0]
    except OSError:
        return None


def conn(d, host):
    out = keep(os.path.join(d, "conn.%s" % host))
    addr, since, nxt = None, 0, time.monotonic()
    while True:
        if addr is None or time.monotonic() - since > 60:
            addr, since = resolve(host) or addr, time.monotonic()
        nxt = max(nxt + 0.5, time.monotonic())
        w, t = time.time(), time.monotonic()
        try:
            s = socket.create_connection((addr, 443), timeout=15)
            s.close()
            r = "%.6f" % (time.monotonic() - t)
        except (OSError, TypeError):
            r = "fail %.6f" % (time.monotonic() - t)
        out.append("%.6f %s %s %s\n" % (w, host, addr, r))
        time.sleep(max(0, nxt - time.monotonic()))


def mark(d, port):
    out = keep(os.path.join(d, "mark.%d" % port))
    nxt = time.monotonic()
    while True:
        nxt = max(nxt + 0.5, time.monotonic())
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        lport = s.getsockname()[1]
        w = time.time()
        try:
            s.connect(("127.0.0.1", port))
            out.append("%.6f %d %d\n" % (w, port, lport))
        except OSError as e:
            out.append("%.6f %d %d fail %s\n" % (w, port, lport, e.errno))
        s.close()
        time.sleep(max(0, nxt - time.monotonic()))


def main():
    d, ports = sys.argv[1], [int(p) for p in sys.argv[2:]]
    ps = [Process(target=gaps, args=(d,))]
    ps += [Process(target=conn, args=(d, h)) for h in SERVERS]
    ps += [Process(target=mark, args=(d, p)) for p in ports]
    for p in ps:
        p.start()

    def stop(*_):
        for p in ps:
            p.terminate()
        for p in ps:
            p.join()
        os._exit(0)
    signal.signal(signal.SIGTERM, stop)
    for p in ps:
        p.join()


if __name__ == "__main__":
    main()
