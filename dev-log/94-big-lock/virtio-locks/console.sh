#!/bin/sh
# console.sh TAG [KIND...]: consolerace.c with host.py on TAG's kernels of
# build.sh; with BITS set, once with each protection of BITS left out, on
# kernels that consoleoff.py patched. ROUNDS is the length.
S=$(cd "$(dirname "$0")" && pwd)
L=$S/../last-reads
tag=$1; shift
port() { echo "-chardev socket,id=$1,path=@O@.$1,server=on,wait=off -device $2,chardev=$1,$3"; }
DEVICES="$EXTRA -device virtio-serial-pci,id=a,addr=0x12,max_ports=8 -device virtio-serial-pci,id=b,addr=0x13,max_ports=4 -device virtio-serial-pci,id=c,addr=0x14,max_ports=4 $(port echo virtserialport bus=a.0,nr=1,name=echo) $(port end virtserialport bus=a.0,nr=2,name=end) $(port swap virtserialport bus=a.0,nr=3,name=swap,id=s) $(port sink virtserialport bus=b.0,nr=1,name=sink) $(port hvc virtconsole bus=b.0,nr=2,name=hvc) $(port cin virtserialport bus=c.0,nr=1,name=cin)"
line="panic=-1 console=ttyS0 console=vport2p1"
export DEVICES PROGS="$S" BESIDE="$S/host.py"
if [ -n "$BITS" ]; then
    MORE="$line $MORE" sh "$L/offs.sh" consolerace "$tag" "$@"
else
    WORDS="rounds=${ROUNDS:-200} $line $MORE" sh "$L/guest.sh" consolerace "$tag" "$@"
fi
