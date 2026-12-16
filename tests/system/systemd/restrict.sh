#!/usr/bin/env bash
# What a unit asks systemd to take from its processes or to give them: each
# is judged by what a process of the unit can then do, not by what systemd
# says it set.
# shellcheck disable=SC2016 # the units' shells expand these lines

P="/run/wrappers/bin:$B"
id -u nobody > /dev/null || echo 'bad: no user nobody'

# in_unit [PROPERTY ...] -- LINE: run a shell line as a unit with the
# properties, and print what it wrote, on one line.
in_unit() {
    local with=()
    while [ "$1" != -- ]; do with+=(-p "$1"); shift; done
    systemd-run -q --wait --pipe --collect --expand-environment=no "${with[@]}" \
        "$B/bash" -c "PATH=$P; $2" 2>&1 | tr -s '[:space:]' ' ' | sed 's/ $//'
}

# Who the process is.
is "User= and Group=" "65534 65534" "$(in_unit User=nobody Group=nogroup -- 'echo $(id -u) $(id -g)')"
is "a dropped user has no capability" 0000000000000000 \
    "$(in_unit User=nobody -- "sed -n 's/CapEff:.//p' /proc/self/status")"
is "SupplementaryGroups=" "yes" \
    "$(in_unit User=nobody SupplementaryGroups=kvm -- 'id -Gn | grep -qw kvm && echo yes')"
is "DynamicUser=" "61184 to 65519, nothing to write in /etc" \
    "$(in_unit DynamicUser=yes -- 'u=$(id -u); [ $u -ge 61184 ] && [ $u -le 65519 ] && echo "61184 to 65519,"; touch /etc/x 2>/dev/null || echo nothing to write in /etc')"
is "StateDirectory= of a dynamic user" "kept 700" \
    "$(in_unit DynamicUser=yes StateDirectory=dyn StateDirectoryMode=0700 -- 'echo kept > /var/lib/dyn/f; cat /var/lib/dyn/f; stat -L -c %a /var/lib/private/dyn 2>/dev/null || stat -L -c %a /var/lib/dyn')"
is "UMask=" 0077 "$(in_unit UMask=0077 -- umask)"

# The capabilities it keeps. Port 80 needs CAP_NET_BIND_SERVICE.
bind='perl -MIO::Socket::INET -e "print IO::Socket::INET->new(Listen => 1, LocalAddr => q(127.0.0.1:80)) ? q(bound) : qq(\$!)"'
is "port 80 without the capability" "Permission denied" "$(in_unit User=nobody -- "$bind")"
is "AmbientCapabilities=" bound \
    "$(in_unit User=nobody AmbientCapabilities=CAP_NET_BIND_SERVICE -- "$bind")"
is "CapabilityBoundingSet=" "Operation not permitted" \
    "$(in_unit CapabilityBoundingSet=~CAP_CHOWN -- 'touch /tmp/own; chown nobody /tmp/own 2>&1 | sed "s/.*: //"; rm -f /tmp/own')"
is "NoNewPrivileges= stops sudo" refused "$(in_unit User=nobody NoNewPrivileges=yes -- \
    'sudo -n true 2>&1 | grep -q "no new privileges" && echo refused')"

# A credential reaches the unit it names and no other process.
echo secret > /run/secret; chmod 600 /run/secret
is "LoadCredential=" "secret" \
    "$(in_unit User=nobody LoadCredential=key:/run/secret -- 'cat $CREDENTIALS_DIRECTORY/key')"
is "SetCredential=" "word" "$(in_unit SetCredential=k:word -- 'cat $CREDENTIALS_DIRECTORY/k')"
is "the credential's file stays closed to the user" "Permission denied" \
    "$(in_unit User=nobody -- 'cat /run/secret 2>&1 | sed "s/.*: //"')"

# The files it sees.
w() { echo "touch $1/.probe 2>/dev/null && { rm $1/.probe; echo $1; }"; }
is "ProtectSystem=strict" /dev/shm \
    "$(in_unit ProtectSystem=strict -- "$(w /etc); $(w /var/lib); $(w /run); $(w /dev/shm)")"
is "ProtectSystem=full" "/var/lib" "$(in_unit ProtectSystem=full -- "$(w /etc); $(w /var/lib)")"
is "ReadWritePaths= in a strict unit" /var/lib \
    "$(in_unit ProtectSystem=strict ReadWritePaths=/var/lib -- "$(w /etc); $(w /var/lib)")"
is "ReadOnlyPaths=" /run "$(in_unit ReadOnlyPaths=/var -- "$(w /var/lib); $(w /run)")"
is "InaccessiblePaths=" "refused" \
    "$(in_unit InaccessiblePaths=/var/log -- 'ls /var/log/journal >/dev/null 2>&1 || echo refused')"
is "TemporaryFileSystem=" 0 "$(in_unit TemporaryFileSystem=/var -- 'ls -A /var | wc -l')"
is "BindReadOnlyPaths=" "secret read-only" "$(in_unit BindReadOnlyPaths=/run/secret:/run/seen-secret -- \
    'cat /run/seen-secret; echo x 2>/dev/null > /run/seen-secret || echo read-only')"
touch /tmp/outside
is "PrivateTmp=" "0 1777" "$(in_unit PrivateTmp=yes -- 'ls /tmp | wc -l; stat -c %a /tmp')"
is "ProtectHome=" 0 "$(touch /root/kept; in_unit ProtectHome=yes -- 'ls -A /root 2>/dev/null | wc -l')"
is "ProtectHome=read-only" "refused" "$(in_unit ProtectHome=read-only -- 'touch /root/x 2>/dev/null || echo refused')"
rm -f /tmp/outside /root/kept
mkdir -p /run/over
is "PrivateMounts=" "inside, not outside" "$(in_unit PrivateMounts=yes -- \
    'mount -t tmpfs none /run/over && mountpoint -q /run/over && echo inside,') $(mountpoint -q /run/over || echo not outside)"
is "ProtectProc=invisible" 0 \
    "$(in_unit User=nobody ProtectProc=invisible -- 'ls -d /proc/1 2>/dev/null | wc -l')"
is "ProcSubset=pid" "no meminfo" "$(in_unit ProcSubset=pid -- '[ -e /proc/meminfo ] || echo no meminfo')"
is "ProtectKernelTunables=" "refused refused" "$(in_unit ProtectKernelTunables=yes -- \
    'echo 1 2>/dev/null > /proc/sys/kernel/panic || echo refused; touch /sys/kernel/x 2>/dev/null || echo refused')"
is "ProtectControlGroups=" refused \
    "$(in_unit ProtectControlGroups=yes -- 'mkdir /sys/fs/cgroup/x 2>/dev/null || echo refused')"
kmsg='(: < /dev/kmsg) 2>/dev/null && echo opens || echo refused'
is "/dev/kmsg with no restriction" opens "$(in_unit -- "$kmsg")"
is "ProtectKernelLogs=" refused "$(in_unit ProtectKernelLogs=yes -- "$kmsg")"
is "ProtectKernelModules=" "no cap_sys_module" "$(in_unit ProtectKernelModules=yes -- \
    'c=$(sed -n "s/CapBnd:.//p" /proc/self/status); [ $((0x$c >> 16 & 1)) = 0 ] && echo no cap_sys_module')"
is "ProtectClock=" refused "$(in_unit ProtectClock=yes -- 'date -s @1 2>&1 | grep -q "not permitted" && echo refused')"
is "ProtectHostname=" "refused $(hostname)" \
    "$(in_unit ProtectHostname=yes -- 'hostname other 2>/dev/null || echo refused; hostname')"

# The devices it may open.
is "PrivateDevices=" "null works, no disk" \
    "$(in_unit PrivateDevices=yes -- 'echo x > /dev/null && echo null works,; [ -e /dev/disk0 ] || echo no disk')"
is "DevicePolicy=closed" "zero opens, refused" "$(in_unit DevicePolicy=closed -- \
    "head -c1 /dev/zero >/dev/null && echo zero opens,; $kmsg")"
is "DeviceAllow= for reading" "opens, write refused" "$(in_unit DevicePolicy=closed 'DeviceAllow=/dev/kmsg r' -- \
    "$kmsg; (: > /dev/kmsg) 2>/dev/null || echo write refused" | sed 's/opens/opens,/')"

# The calls it may make.
is "SystemCallFilter=" "Operation not permitted" "$(in_unit 'SystemCallFilter=~chmod fchmodat fchmodat2' \
    SystemCallErrorNumber=EPERM -- 'touch /tmp/c; chmod 600 /tmp/c 2>&1 | sed "s/.*: //"; rm -f /tmp/c')"
unit banned.service <<X
[Service]
Type=oneshot
SystemCallFilter=~@mount
ExecStart=$B/bash -c '$B/mount -t tmpfs none /mnt; kill -l \$(( \$? - 128 ))'
X
systemctl daemon-reload; systemctl start banned
is "SystemCallFilter= without an errno" SYS "$(journalctl --sync; journalctl -u banned -o cat _TRANSPORT=stdout | tail -1)"
socket='perl -MSocket -e "for (AF_INET, AF_UNIX) { print socket(my \$s, \$_, SOCK_STREAM, 0) ? q(made ) : qq(\$! ) }"'
is "RestrictAddressFamilies=" "Address family not supported by protocol made" \
    "$(in_unit RestrictAddressFamilies=AF_UNIX -- "$socket")"
is "RestrictNamespaces=" "refused" "$(in_unit RestrictNamespaces=yes -- 'unshare -m true 2>/dev/null || echo refused')"
is "RestrictNamespaces=mnt" "made refused" "$(in_unit RestrictNamespaces=mnt -- \
    'unshare -m echo made; unshare -u true 2>/dev/null || echo refused')"
is "RestrictSUIDSGID=" "refused" "$(in_unit RestrictSUIDSGID=yes -- \
    'touch /tmp/s; chmod u+s /tmp/s 2>/dev/null || echo refused; rm -f /tmp/s')"
is "RestrictRealtime=" "refused" "$(in_unit RestrictRealtime=yes -- 'chrt -f 1 true 2>/dev/null || echo refused')"
is "LockPersonality=" "refused" "$(in_unit LockPersonality=yes -- 'setarch i686 true 2>/dev/null || echo refused')"
is "MemoryDenyWriteExecute=" "refused" "$(in_unit MemoryDenyWriteExecute=yes -- \
    'perl -e "syscall(9, 0, 4096, 7, 0x22, -1, 0) == -1 and print q(refused)"')"
is "SystemCallArchitectures=" "seccomp 2" "$(in_unit SystemCallArchitectures=native -- \
    'echo seccomp $(sed -n "s/Seccomp:.//p" /proc/self/status)')"

# The network and the other namespaces.
is "PrivateNetwork=" "lo" "$(in_unit PrivateNetwork=yes -- 'ls /sys/class/net')"
is "PrivateIPC=" different "$(in_unit PrivateIPC=yes -- 'readlink /proc/self/ns/ipc' | grep -qF "$(readlink /proc/self/ns/ipc)" || echo different)"
touch /run/other; chown 1000 /run/other
is "PrivateUsers=" "0 65534" "$(in_unit PrivateUsers=yes -- 'id -u; stat -c %u /run/other')"
is "PrivatePIDs=" 1 "$(in_unit PrivatePIDs=yes -- 'echo $$')"

# The addresses it may reach and be reached from, which packet programs of its
# group judge: one datagram to each address, and what the send answered.
to() { echo "perl -MIO::Socket::IP -e 'for (@ARGV) { \$s = IO::Socket::IP->new(Proto => q(udp), PeerHost => \$_, PeerPort => 9); print \$s && \$s->send(q(x)) ? q(sent ) : qq(\$! ) }' $*"; }
is "IPAddressDeny=any" "Operation not permitted Operation not permitted" \
    "$(in_unit IPAddressDeny=any -- "$(to 127.0.0.1 ::1)")"
is "IPAddressAllow= in a unit that denies any" "sent Operation not permitted sent" \
    "$(in_unit IPAddressDeny=any IPAddressAllow=localhost -- "$(to 127.0.0.1 10.0.2.2 ::1)")"
is "IPAddressDeny= of a prefix" "sent Operation not permitted sent" \
    "$(in_unit IPAddressDeny=10.0.0.0/8 -- "$(to 127.0.0.1 10.0.2.2 ::1)")"
is "IPAddressDeny= and what arrives" "from 127.0.0.1" "$(
    in_unit IPAddressDeny=127.0.0.2 -- "perl -MIO::Socket::INET -e '\$s = IO::Socket::INET->new(
        Proto => q(udp), LocalAddr => q(127.0.0.1:7171)); open(F, q(>/run/listens)); close F;
        \$s->recv(\$b, 9); print q(from ), \$s->peerhost'" &
    until_ok '[ -e /run/listens ]'
    for from in 127.0.0.2 127.0.0.1; do
        perl -MIO::Socket::INET -e 'IO::Socket::INET->new(Proto => q(udp), LocalAddr => $ARGV[0],
            PeerAddr => q(127.0.0.1:7171))->send(q(x))' "$from"
    done
    wait; rm -f /run/listens)"
systemd-run -q --unit=counted -p Type=oneshot -p RemainAfterExit=yes -p IPAccounting=yes \
    --expand-environment=no "$B/bash" -c "PATH=$P; $(to 127.0.0.1 127.0.0.1)" > /dev/null
is "IPAccounting=" "2 58" "$(show counted IPEgressPackets) $(show counted IPEgressBytes)"
systemctl stop counted

# Its limits, and the controllers'.
is "LimitNOFILE=" 77 "$(in_unit LimitNOFILE=77 -- 'ulimit -n')"
is "LimitCORE= and LimitNPROC=" "0 55" "$(in_unit LimitCORE=0 LimitNPROC=55 -- 'ulimit -c; ulimit -u')"
is "Nice= and OOMScoreAdjust=" "5 300" "$(in_unit Nice=5 OOMScoreAdjust=300 -- 'nice; cat /proc/self/oom_score_adj')"
is "CPUSchedulingPolicy=" "SCHED_FIFO 7" "$(in_unit CPUSchedulingPolicy=fifo CPUSchedulingPriority=7 -- \
    'chrt -p $$ | sed "s/.*: //"')"
is "CPUAffinity=" 1 "$(in_unit CPUAffinity=0 -- nproc)"
group='g=/sys/fs/cgroup$(sed s/0::// /proc/self/cgroup)'
is "TasksMax=" "9 refused" "$(in_unit TasksMax=9 -- "$group; cat \$g/pids.max; \
    for i in 1 2 3 4 5 6 7 8 9 10; do sleep 5 & done 2>&1 | grep -q 'Resource temporarily' && echo refused")"
is "MemoryMax=" "67108864 killed" "$(in_unit MemoryMax=64M MemorySwapMax=0 OOMPolicy=continue -- \
    "$group; cat \$g/memory.max; perl -e '\$x = q(x) x (128 << 20)'; [ \$? = 137 ] && echo killed" |
    sed 's/ [^ ]*bash.*Killed[^k]*/ /')"
is "CPUWeight= and CPUQuota=" "50 20000 100000" "$(in_unit CPUWeight=50 CPUQuota=20% -- "$group; cat \$g/cpu.weight \$g/cpu.max")"
rm -rf /run/secret /run/over /run/other
