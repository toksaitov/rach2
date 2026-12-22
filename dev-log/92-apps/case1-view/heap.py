# heap.py: run in a guest as root: fill the kernel heap's region as programs
# do, and print what the heap, the buffer cache and kswapd make of it.
#
# The buffer cache is filled first by writing FILE, of the region's size, and
# then empty files are made in a tmpfs, whose nodes the heap holds, in steps
# of 5,000: a load of FILES files, and more until the region is full to its
# reserve but for ROOM pages and the cache gives nothing more, or until the
# heap refuses. A line follows each tenth step: the files made, the buffers'
# pages, the heap's pages, free memory in MiB, the refusals so far, and the
# files that could not be made. Then kswapd's processor time is read over a
# minute, with the heap short and nothing to give.
#
# usage: python3 heap.py FILE REGION-PAGES FILES
import os
import subprocess
import sys
import time

filler, region, load = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
RESERVE = 4096
ROOM = region // 20
top = "/run/heapfill"


def meminfo():
    with open("/proc/meminfo") as f:
        return {l.split(":")[0]: int(l.split()[1]) for l in f}


def log():
    return subprocess.run(["dmesg"], capture_output=True, text=True).stdout


def refused():
    """The refusals logged, those held back among them."""
    n = 0
    for l in log().splitlines():
        if "no room or no" in l:
            n += 1
        elif "lines of refusals suppressed" in l:
            n += int(l.split("kheap: ")[1].split()[0])
    return n


def lock():
    """mem_lock's line on reclaim."""
    with open("/sys/kernel/debug/mem_lock") as f:
        return [l.strip() for l in f if l.startswith(("work", "reclaim"))]


def kswapd():
    """kswapd0's processor time in ticks of a hundredth of a second."""
    for p in filter(str.isdigit, os.listdir("/proc")):
        try:
            s = open("/proc/%s/stat" % p).read()
        except OSError:
            continue
        if "(kswapd0)" in s:
            w = s.rsplit(")", 1)[1].split()
            return int(w[11]) + int(w[12])


def show(files, errors, m=None):
    m = m or meminfo()
    print("files %7d buffers %6d heap %6d free %5d MiB refused %d, creations failed %d" % (
        files, m["Buffers"] // 4, m["HeapPages"], m["MemFree"] // 1024, refused(), errors), flush=True)
    return m


os.makedirs(top, exist_ok=True)
subprocess.run(["mount", "-t", "tmpfs", "-o", "size=90%,nr_inodes=0", "tmpfs", top], check=True)
with open(filler, "wb", buffering=0) as f:
    for _ in range(region * 4096 >> 20):
        f.write(bytes(1 << 20))
    os.fsync(f.fileno())
print("\n".join(lock()))
files = errors = 0
show(files, errors)
before = -1
while True:
    for i in range(files, files + 5000):
        if i % 1000 == 0:
            os.makedirs("%s/%d" % (top, i // 1000), exist_ok=True)
        try:
            os.close(os.open("%s/%d/%d" % (top, i // 1000, i), os.O_CREAT | os.O_WRONLY))
        except OSError:
            errors += 1
    files += 5000
    time.sleep(0.3)
    m = meminfo()
    if files == load:
        print("the load is made:")
    if files == load or files % 50000 == 0:
        show(files, errors, m)
    if errors > 1000:
        print("the heap refuses:")
        break
    buffers = m["Buffers"] // 4
    if files >= load and m["HeapPages"] + RESERVE + ROOM >= region and buffers == before:
        print("the cache gives nothing more:")
        break
    before = buffers
show(files, errors)
print("\n".join(lock()))
t = kswapd()
time.sleep(60)
print("kswapd0 over a minute: %d hundredths of a second" % (kswapd() - t))
show(files, errors)
subprocess.run(["umount", top], check=True)
os.unlink(filler)
time.sleep(1)
show(0, errors)
