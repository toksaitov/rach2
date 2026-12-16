#!/bin/sh
# Start the installed GNU system's tailnet node under init.

umask 077
state=/var/lib/tailscale
run=/var/run/tailscale
mkdir -p "$state" "$run" && chmod 700 "$state" && chmod 755 "$run" || exit 1
export TS_DEBUG_FIREWALL_MODE=nftables TS_NO_LOGS_NO_SUPPORT=true

# A daemon killed before it could close the tunnel can leave DNS and rules.
/sbin/tailscaled --cleanup --tun=tailscale0
exec /sbin/tailscaled --tun=tailscale0 --state="$state/tailscaled.state" \
	--socket="$run/tailscaled.sock" --port=41641
