"""analyze.py DIR G OTHER FROM TO: read guest G's capture beside the probes.

DIR is drive.sh's: G.pcap, the card of G captured in both directions; host/,
the host's probes; G.gaps and OTHER.gaps, each guest's own stalls, with
G.clock0, its clock less the host's; and markports. FROM and TO bound, in the
host's epoch seconds, the minutes whose connections count. It prints the
connections the guest opened and every segment it sent again, by kind, each
IPv4 one with what the host saw then, the delays of QEMU's markers, the
guest's stalls over 1 s with what QEMU, the host and the other guest did
meanwhile, and the gaps of both directions over 1 s in which the guest was
owed an answer."""
import collections
import glob
import os
import struct
import sys

# QEMU's default address of the first card; slirp's own differs.
GUEST_MAC = bytes.fromhex("525400123456")


def packets(path):
    """Yield (time, frame) from the pcap file at PATH, as filter-dump writes it."""
    with open(path, "rb") as f:
        data = f.read()
    off = 24
    while off + 16 <= len(data):
        sec, usec, incl, _ = struct.unpack_from("<IIII", data, off)
        off += 16
        if off + incl > len(data):
            break
        yield sec + usec / 1e6, data[off:off + incl]
        off += incl


def parse(frame):
    """Return (version, source, destination, protocol, the transport's bytes,
    whether the guest sent it) of an IP frame, or None."""
    if len(frame) < 14:
        return None
    out = frame[6:12] == GUEST_MAC
    kind = struct.unpack_from(">H", frame, 12)[0]
    p = frame[14:]
    if kind == 0x0800 and len(p) >= 20:
        return 4, p[12:16], p[16:20], p[9], p[(p[0] & 15) * 4:], out
    if kind == 0x86DD and len(p) >= 40:
        return 6, p[8:24], p[24:40], p[6], p[40:], out
    return None


def addr(ver, a):
    """The text of address A of IP version VER."""
    if ver == 4:
        return ".".join(str(b) for b in a)
    return ":".join("%x" % int.from_bytes(a[i:i + 2], "big") for i in range(0, 16, 2))


def rel(seq, base):
    """Sequence number SEQ relative to BASE."""
    return (seq - base) & 0xFFFFFFFF


class Flow:
    """One TCP connection of the guest's, as its card saw it. Sequence
    numbers are relative to the guest's and the remote's first."""

    def __init__(self, key, t, outbound):
        self.key = key            # (version, guest, port, remote, port)
        self.first = t
        self.outbound = outbound  # the guest sent the first SYN
        self.isn = None
        self.risn = None
        self.snd_max = 0          # the end of the guest's data sent
        self.una = 0              # the remote's highest acknowledgement
        self.acks = []            # (time, una) each time una grew
        self.sent = {}            # the end of each first copy: its time
        self.syns = []            # the times of the guest's SYN or SYN-ACK
        self.synack = None        # the time of the answer to the guest's SYN
        self.synack_reset = False  # the guest reset that answer
        self.icmp = None          # the time of an ICMP error about it
        self.closed = None        # the time of a reset
        self.retx = []            # (time, kind, answered before, since first)
        self.rretx = 0            # segments the remote sent again
        self.rsnd_max = 0
        self.keepalives = 0


def lines(d, name):
    """The lines of the probe's file NAME in DIR/host, and of each NAME.*."""
    for p in sorted(glob.glob(os.path.join(d, "host", name)) +
                    glob.glob(os.path.join(d, "host", name + ".*"))):
        yield from open(p)


def marks_of(d, port):
    """The host's connects to the guest's marker PORT: by local port, the
    times of each."""
    marks = collections.defaultdict(list)
    for line in lines(d, "mark"):
        w = line.split()
        if len(w) == 3 and int(w[1]) == port:
            marks[int(w[2])].append(float(w[0]))
    return marks


def clock_offset(seen):
    """Return the capture's clock less the host's, and the markers matched
    each to one connect, from SEEN, the markers as (capture time, the host's
    connect times from the same local port). filter-dump stamps a packet with
    QEMU's virtual clock from the whole second at which it started, so the
    offset is constant: the most common difference to 10 ms, refined to the
    least within 50 ms of it, which is the least delay."""
    hist = collections.Counter()
    for pt, hws in seen:
        for hw in hws:
            hist[round(pt - hw, 2)] += 1
    if not hist:
        return 0.0, []
    mode = max(hist.items(), key=lambda kv: (kv[1], -kv[0]))[0]
    best = min(pt - hw for pt, hws in seen for hw in hws if abs(pt - hw - mode) < 0.05)
    matched = []
    for pt, hws in seen:
        # The connect is the latest one before the SYN on the host's clock.
        cand = [hw for hw in hws if pt - best - hw >= -0.001]
        if cand:
            matched.append((pt, max(cand)))
    return best, matched


def stalls(d, g):
    """Guest G's own stalls as (start, end) in the host's time."""
    res = []
    try:
        clock = float(open(os.path.join(d, g + ".clock0")).read().split()[0])
        for line in open(os.path.join(d, g + ".gaps")):
            w = line.split()
            if len(w) == 2:
                end = int(w[0]) / 1e6 - clock
                res.append((end - int(w[1]) / 1e6, end))
    except OSError:
        pass
    return res


def acked_by(f, e, t):
    """Whether flow F's remote had acknowledged sequence E by time T."""
    for ta, a in f.acks:
        if ta > t:
            return False
        if a >= e:
            return True
    return False


def owed_at(flows, t):
    """The flows that waited at time T for an answer owed to the guest: a SYN
    the guest still wanted, with no answer and no ICMP error yet, or data
    that was not acknowledged. A SYN sent once and never answered, or whose
    answer the guest reset, belonged to a socket already closed."""
    res = []
    for f in flows.values():
        if f.first > t or (f.closed is not None and f.closed <= t) or (f.icmp is not None and f.icmp <= t):
            continue
        if f.outbound and f.syns and (f.synack is None or f.synack > t):
            if not (f.synack_reset or (f.synack is None and f.closed is None and len(f.syns) == 1)):
                res.append("syn%d %s:%d" % (f.key[0], f.key[3], f.key[4]))
            continue
        for e, ts in f.sent.items():
            if ts <= t and not acked_by(f, e, t):
                res.append("data%d %s:%d" % (f.key[0], f.key[3], f.key[4]))
                break
    return res


def read_capture(path, marks):
    """Read the capture at PATH: return the flows by key, the events (time,
    whether it is traffic of the guest's), the markers seen as (time, the
    connects from their port) and the counts of ICMP errors by version."""
    flows, events, seen, isns = {}, [], [], set()
    icmp = collections.Counter()
    for t, frame in packets(path):
        r = parse(frame)
        if r is None:
            events.append(t)
            continue
        ver, src, dst, proto, l4, out = r
        if (proto == 58 and l4[:1] == b"\x01") or (proto == 1 and l4[:1] == b"\x03"):
            # An unreachable error, quoting a segment of the guest's.
            q, key = l4[8:], None
            if ver == 6 and len(q) >= 44 and q[6] == 6:
                key = (6, addr(6, q[8:24]), struct.unpack_from(">H", q, 40)[0],
                       addr(6, q[24:40]), struct.unpack_from(">H", q, 42)[0])
            elif ver == 4 and len(q) >= 24 and q[9] == 6:
                h = (q[0] & 15) * 4
                key = (4, addr(4, q[12:16]), struct.unpack_from(">H", q, h)[0],
                       addr(4, q[16:20]), struct.unpack_from(">H", q, h + 2)[0])
            if key:
                icmp[ver] += 1
                if key in flows and flows[key].icmp is None:
                    flows[key].icmp = t
            events.append(t)
            continue
        if proto != 6 or len(l4) < 20:
            events.append(t)
            continue
        sp, dp, seq, ack = struct.unpack_from(">HHII", l4)
        fl = l4[13]
        syn, fin, rst, ackf = fl & 2, fl & 1, fl & 4, fl & 16
        p = frame[14:]
        if ver == 4:
            plen = struct.unpack_from(">H", p, 2)[0] - (p[0] & 15) * 4 - (l4[12] >> 4) * 4
        else:
            plen = struct.unpack_from(">H", p, 4)[0] - (l4[12] >> 4) * 4
        if not out and ver == 4 and dp == 9 and addr(4, src) == "10.0.2.2":
            # A marker. The guest's firewall drops it and slirp sends it
            # again: only the first copy marks the connect, and none is the
            # guest's traffic.
            if syn and sp in marks and (sp, seq) not in isns:
                isns.add((sp, seq))
                seen.append((t, marks[sp]))
            continue
        events.append(t)
        if out:
            key = (ver, addr(ver, src), sp, addr(ver, dst), dp)
        else:
            key = (ver, addr(ver, dst), dp, addr(ver, src), sp)
        f = flows.get(key)
        if f is not None and syn and not ackf and (f.closed is not None or
                                                   (out and f.isn is not None and seq != f.isn) or
                                                   (not out and f.risn is not None and seq != f.risn)):
            f = None  # a port used again
        if f is None:
            if not syn:
                continue
            f = flows[key] = Flow(key, t, out and not ackf)
        if out:
            guest_sent(f, t, seq, plen, syn, fin, rst)
        else:
            remote_sent(f, t, seq, ack, plen, syn, fin, rst, ackf)
    return flows, events, seen, icmp


def guest_sent(f, t, seq, plen, syn, fin, rst):
    """Take a segment the guest sent on flow F at time T."""
    if syn:
        if f.isn is None:
            f.isn = seq
        f.syns.append(t)
        if len(f.syns) > 1:
            answered = f.synack is not None if f.outbound else f.una >= 1
            f.retx.append((t, "syn" if f.outbound else "synack", answered, t - f.syns[0]))
        return
    if f.isn is None:
        return
    if rst:
        if f.outbound and f.synack is not None and f.snd_max == 0 and not f.acks:
            f.synack_reset = True
        f.closed = t
        return
    s = rel(seq, f.isn)
    e = s + plen + (1 if fin else 0)
    if e <= s:
        return
    if plen == 1 and e == f.una:
        f.keepalives += 1  # one byte below what was acknowledged
    elif e <= f.snd_max:
        first = f.sent.get(e)
        f.retx.append((t, "fin" if plen == 0 else "data", f.una >= e, t - first if first else 0))
    else:
        f.snd_max = e
        f.sent[e] = t


def remote_sent(f, t, seq, ack, plen, syn, fin, rst, ackf):
    """Take a segment slirp sent to the guest on flow F at time T."""
    if rst:
        f.closed = t
        return
    if syn:
        if f.risn is None:
            f.risn = seq
        if f.outbound and ackf and f.synack is None:
            f.synack = t
        return
    if ackf and f.isn is not None:
        a = rel(ack, f.isn)
        if f.una < a <= 0x7FFFFFFF:
            f.una = a
            f.acks.append((t, a))
    if f.risn is not None:
        e = rel(seq, f.risn) + plen + (1 if fin else 0)
        if e > rel(seq, f.risn):
            if e <= f.rsnd_max:
                f.rretx += 1
            else:
                f.rsnd_max = e


def main():
    d, g, other = sys.argv[1], sys.argv[2], sys.argv[3]
    t_from, t_to = float(sys.argv[4]), float(sys.argv[5])
    ports = dict(zip(("g1", "g2"), map(int, open(os.path.join(d, "markports")).read().split())))
    flows, events, seen, icmp = read_capture(os.path.join(d, g + ".pcap"), marks_of(d, ports[g]))
    off, seen = clock_offset(seen)
    lat = sorted(pt - off - hw for pt, hw in seen)

    def wall(pt):
        return pt - off

    def within(f):
        return t_from <= wall(f.first) <= t_to

    hgaps = [tuple(map(float, x.split()[:2])) for x in lines(d, "gaps")]
    hconn = []
    for line in lines(d, "conn"):
        w = line.split()
        hconn.append((float(w[0]), w[1], float(w[-1]), w[3] == "fail"))

    # Connections and segments sent again. Segments sent again within 50 ms
    # of each other on one connection are one timeout.
    conns, rows, keep = collections.Counter(), collections.Counter(), 0
    late = []
    for f in flows.values():
        if not within(f):
            continue
        kind = "out" if f.outbound else "in"
        conns[(kind, f.key[0])] += 1
        keep += f.keepalives
        rows[(kind, f.key[0], "remote sent again", "")] += f.rretx
        last = None
        for t, what, answered, since in f.retx:
            if last is not None and t - last < 0.05 and what not in ("syn", "synack"):
                rows[(kind, f.key[0], what, "same timeout")] += 1
                last = t
                continue
            last = t
            refused = f.icmp is not None and f.icmp < t
            rows[(kind, f.key[0], what, "refused before" if refused else
                  "answered before" if answered else "unanswered")] += 1
            late.append((wall(t), f, what, since))
    print("== %s: capture offset %.6f s" % (g, off))
    print("connections (who opened, IP):", dict(sorted(conns.items())))
    print("ICMP unreachable errors about TCP: IPv6 %d, IPv4 %d" % (icmp[6], icmp[4]))
    for ver in (4, 6):
        fs = [f for f in flows.values() if f.outbound and f.key[0] == ver and within(f)]
        print("IPv%d connects: %d, answered by SYN-ACK %d, by ICMP %d, SYNs sent after the ICMP %d" % (
            ver, len(fs), sum(1 for f in fs if f.synack), sum(1 for f in fs if f.icmp),
            sum(sum(1 for s in f.syns if f.icmp is not None and s > f.icmp) for f in fs)))
    print("keepalive probes: %d" % keep)
    print("sent again (who opened, IP, kind, the answer at the card before it):")
    for k in sorted(rows):
        if rows[k]:
            print("  %-48s %d" % (k, rows[k]))
    print("IPv4 timeouts, each with its connection and the host's probe:")
    for w, f, what, since in sorted((x for x in late if x[1].key[0] == 4), key=lambda x: x[0]):
        ans = wall(f.synack) - wall(f.syns[0]) if f.synack else None
        a0 = wall(f.syns[0]) if f.syns else w
        hc = [c for c in hconn if c[0] <= w + 1 and c[0] + c[2] >= a0 - 1 and (c[2] > 1 or c[3])]
        print("  %.3f %s:%d %s, %.2f s after the first copy; answered %s; the host's slow connects: %s" % (
            w, f.key[3], f.key[4], what, since, "after %.2f s" % ans if ans is not None else "never",
            ["%s %.2f%s at %.1f" % (c[1], c[2], " failed" if c[3] else "", c[0]) for c in hc] or "none"))

    # QEMU's markers: the time from the host's connect to the SYN at the card.
    if lat:
        print("markers %d, delay ms: least %.2f, median %.2f, 99th percentile %.2f, most %.2f" % (
            len(lat), 1000 * lat[0], 1000 * lat[len(lat) // 2], 1000 * lat[int(len(lat) * 0.99)], 1000 * lat[-1]))
    for pt, hw in seen:
        if pt - off - hw > 0.2:
            print("  marker at %.3f delayed %.3f s" % (hw, pt - off - hw))
    print("host: sleeps over 200 ms %d; connects %d, over 1 s or failed %d" % (
        len(hgaps), len(hconn), sum(1 for c in hconn if c[2] > 1 or c[3])))

    # The guest's own stalls over 1 s, merged where they touch.
    own, theirs = stalls(d, g), stalls(d, other)
    merged = []
    for a, b in sorted(own):
        if merged and a - merged[-1][1] < 0.1:
            merged[-1][1] = max(merged[-1][1], b)
        else:
            merged.append([a, b])
    long_ = [(a, b) for a, b in merged if b - a > 1 and t_from <= a <= t_to]
    print("stalls of the guest over 1 s: %d, %.1f s in all (start, length | markers then | "
          "the host's sleeps | the other guest's stall within it):" % (len(long_), sum(b - a for a, b in long_)))
    for a, b in long_:
        ms = [pt - off - hw for pt, hw in seen if a <= hw <= b]
        hs = [x for x in hgaps if x[0] - x[1] <= b and x[0] >= a]
        ov = sum(max(0, min(b, y) - max(a, x)) for x, y in theirs)
        print("  %.3f %.2f s | %d, the latest %.1f ms | %s | %.2f s" % (
            a, b - a, len(ms), 1000 * max(ms) if ms else -1, ["%.2f" % x[1] for x in hs] or "none", ov))

    # Gaps of both directions over 1 s, markers left out, with an answer owed.
    events.sort()
    n = 0
    print("gaps of both directions over 1 s with an answer owed:")
    for t0, t1 in zip(events, events[1:]):
        if t1 - t0 <= 1.0 or not t_from <= wall(t0) <= t_to:
            continue
        owed = owed_at(flows, t0)
        if not owed:
            continue
        n += 1
        w0, w1 = wall(t0), wall(t1)
        hs = [x for x in hgaps if x[0] - x[1] <= w1 and x[0] >= w0]
        hc = [c for c in hconn if c[0] <= w1 and c[0] + c[2] >= w0 and (c[2] > 1 or c[3])]
        gs = [x for x in own if x[0] <= w1 and x[1] >= w0]
        ms = [pt - off - hw for pt, hw in seen if w0 - 0.5 <= hw <= w1]
        print("  %.3f %.3f s, owed %s | the host's sleeps %s, slow connects %s | own stall %s | markers %s" % (
            w0, w1 - w0, ",".join(sorted(set(owed)))[:200], ["%.2f" % x[1] for x in hs] or "none",
            ["%s %.2f" % (c[1], c[2]) for c in hc] or "none", ["%.2f" % (y - x) for x, y in gs] or "none",
            ["%.3f" % m for m in ms] or "none"))
    print("gaps with an answer owed: %d" % n)


if __name__ == "__main__":
    main()
