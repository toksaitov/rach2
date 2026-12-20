# wgconf.sh: the shell function conf, which wg.sh's two ends source.
#
# conf SOCKET PRIVATE PORT PEER [ENDPOINT]: give wireguard-go's interface its
# private key, UDP port and one peer, keys in hex, through its control socket
# (WireGuard's cross-platform userspace API), and print the answer, which is
# `errno=0` when the interface took them.
conf()
{
    {
        printf 'set=1\nprivate_key=%s\nlisten_port=%s\nreplace_peers=true\npublic_key=%s\n' "$2" "$3" "$4"
        [ -z "${5:-}" ] || printf 'endpoint=%s\n' "$5"
        printf 'replace_allowed_ips=true\nallowed_ip=0.0.0.0/0\n\n'
    } | python3 -I -c '
import socket, sys
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
s.sendall(sys.stdin.buffer.read())
print(s.recv(4096).decode().strip())' "$1"
}
