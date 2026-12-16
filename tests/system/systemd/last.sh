#!/usr/bin/env bash
# What a shutdown has to end: a service that writes as it stops, one that does
# not heed SIGTERM, and mounts that hold a file open.

unit writes.service <<X
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=$B/rm -f /var/lib/last.stopped
ExecStop=$B/bash -c 'echo in order > /var/lib/last.stopped'
X
unit deaf.service <<X
[Service]
Type=notify
NotifyAccess=all
TimeoutStopSec=1s
ExecStart=$B/bash -c 'trap "" TERM; $B/systemd-notify --ready; while :; do $B/sleep 1; done'
X
unit holds.service <<X
[Unit]
RequiresMountsFor=/run/held
[Service]
WorkingDirectory=/run/held
ExecStart=$B/sleep 1030
X
mkdir -p /run/held
mount -t tmpfs none /run/held
mkdir -p /run/seen
mount --bind /var/lib /run/seen
systemctl daemon-reload
is "the services of the shutdown start" 0 "$(systemctl start writes deaf holds; echo $?)"
