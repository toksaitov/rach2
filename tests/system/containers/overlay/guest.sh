#!/usr/bin/env bash
# Compare containerd's writable snapshots after extracting the same two layers.
# Kill a writer after its copy is visible in work, restart, and retry the copy.

set -euo pipefail
work=
active=
namespace=overlay-proof-$$
image=docker.io/library/overlay-proof:latest
ctr_test() {
    ctr --namespace "$namespace" "$@"
}
cleanup() {
    if [ -n "$active" ]; then
        ctr_test tasks kill --signal SIGKILL "$active" >/dev/null 2>&1 || :
        ctr_test tasks delete --force "$active" >/dev/null 2>&1 || :
        ctr_test containers delete "$active" >/dev/null 2>&1 || :
    fi
    ctr_test images delete "$image" >/dev/null 2>&1 || :
    ctr namespaces remove "$namespace" >/dev/null 2>&1 || :
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
work=$(mktemp -d "${TMPDIR:-/run}/overlay-proof.XXXXXX")
python3 - "$work/image.tar" <<'PY'
import hashlib
import io
import json
import os
import sys
import tarfile
from pathlib import Path

def member(tar, name, body, mode=0o644):
    entry = tarfile.TarInfo(name)
    entry.mode, entry.size = mode, len(body)
    tar.addfile(entry, io.BytesIO(body))

def layer(entries):
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w") as tar:
        for entry in entries:
            member(tar, *entry)
    return data.getvalue()

def digest(data):
    return "sha256:" + hashlib.sha256(data).hexdigest()

binary = Path("/etc/rach2/docker-fixture/busybox").read_bytes()
payload = os.urandom(32 << 20)
layers = [
    layer([("bin/busybox", binary, 0o755), ("big", payload),
           ("gone", b"hide"), ("kept", b"base"), ("opaque/hidden", b"hide")]),
    layer([(".wh.gone", b""), ("opaque/.wh..wh..opq", b""), ("opaque/visible", b"new")]),
]
config = {
    "architecture": "amd64", "os": "linux", "config": {"Cmd": ["/bin/busybox", "true"]},
    "rootfs": {"type": "layers", "diff_ids": [digest(data) for data in layers]},
}
paths = ["%s/layer.tar" % digest(data)[7:] for data in layers]
manifest = [{"Config": "config.json", "RepoTags": ["overlay-proof:latest"], "Layers": paths}]
with tarfile.open(sys.argv[1], mode="w") as tar:
    member(tar, "config.json", json.dumps(config).encode())
    member(tar, "manifest.json", json.dumps(manifest).encode())
    for name, data in zip(paths, layers):
        member(tar, name, data)
Path(sys.argv[1]).with_suffix(".sha256").write_text(hashlib.sha256(payload).hexdigest())
PY

start() {
    active="overlay-proof-$1"
    ctr_test run --detach --snapshotter "$1" "$image" "$active" /bin/busybox sleep 3600
}
inspect() {
    # shellcheck disable=SC2016 # the container's shell expands it
    ctr_test tasks exec --exec-id inspect "$active" /bin/busybox sh -ec '
        test ! -e /gone
        test ! -e /opaque/hidden
        test "$( /bin/busybox cat /opaque/visible )" = new
        test "$( /bin/busybox cat /kept )" = base
        test "$( /bin/busybox stat -c %s /big )" = 33554432
    '
}
stop() {
    ctr_test tasks kill --signal SIGKILL "$active"
    ctr_test tasks delete --force "$active"
    ctr_test containers delete "$active"
    active=
}
interrupt() {
    pid=$(ctr_test tasks ls | awk -v id="$active" '$1 == id { print $2 }')
    root=/proc/$pid/root
    python3 - "$root/big" "$work/image.sha256" <<'PYTHON'
import hashlib
import os
import signal
import sys
from pathlib import Path

path, checksum = map(Path, sys.argv[1:])
snapshots = Path("/data/containers/containerd/io.containerd.snapshotter.v1.overlayfs/snapshots")
size = path.stat().st_size
child = os.fork()
if child == 0:
    try:
        os.close(os.open(path, os.O_WRONLY))
    finally:
        os._exit(0)
try:
    while True:
        pid, status = os.waitpid(child, os.WNOHANG)
        if pid:
            child = 0
            raise SystemExit("overlay-proof: copy ended before interruption")
        for staged in snapshots.glob("*/work/rach2-*"):
            try:
                copied = staged.stat().st_size
            except FileNotFoundError:
                continue
            if 0 < copied < size:
                break
        else:
            os.sched_yield()
            continue
        os.kill(child, signal.SIGKILL)
        _, status = os.waitpid(child, 0)
        child = 0
        assert os.WIFSIGNALED(status) and os.WTERMSIG(status) == signal.SIGKILL
        upper = staged.parent.parent / "fs/big"
        assert not upper.exists()
        print(f"measure: killed copy after observing {copied} of {size} bytes", flush=True)
        break
finally:
    if child:
        os.kill(child, signal.SIGKILL)
        os.waitpid(child, 0)
assert hashlib.sha256(path.read_bytes()).hexdigest() == checksum.read_text()
PYTHON
    systemctl restart containerd
    inspect
    test "$(ctr_test tasks exec --exec-id digest "$active" /bin/busybox sha256sum /big | awk '{print $1}')" = "$(cat "$work/image.sha256")"
    # shellcheck disable=SC2016 # the container's shell expands it
    ctr_test tasks exec --exec-id retry "$active" /bin/busybox sh -ec '
        : >> /big
        /bin/busybox mv /kept /moved
        test ! -e /kept
        test "$( /bin/busybox cat /moved )" = base
    '
    test "$(ctr_test tasks exec --exec-id copied "$active" /bin/busybox sha256sum /big | awk '{print $1}')" = "$(cat "$work/image.sha256")"
    echo "measure: restart and copy retry kept the full payload"
}
for mode in native overlayfs; do
    echo "overlay-proof: importing on $mode"
    ctr_test images import --local --platform linux/amd64 --snapshotter "$mode" "$work/image.tar"
    start "$mode"
    inspect
    usage=$(ctr_test snapshots --snapshotter "$mode" usage "$active")
    printf '%s\n' "$usage" | sed "s/^/measure: $mode /"
    if [ "$mode" = overlayfs ]; then
        interrupt
    fi
    stop
done
start overlayfs
inspect
stop
echo "measure: a fresh overlay container still sees the original image"
