#!/bin/sh
# rdp_certificate_check.sh: run the script of the remote desktop's
# first-certificate service, from MODULE or lenovo.nix, on files in scratch:
# with neither file it makes a key and its certificate, and with a key and no
# certificate it signs one with that key and keeps the key.
#
# Usage: sh nix/system/rdp_certificate_check.sh [MODULE], from the top of the
# tree, with nix and openssl on the PATH. Exit 0 when both cases pass.

module=$(realpath "${1:-nix/system/lenovo.nix}") || exit 2
d=$(mktemp -d "${TMPDIR:-/tmp}/rdp-certificate.XXXXXX") || exit 2
trap 'rm -rf "$d"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

script=$(nix eval --raw --impure --expr "
    (import ./nix/system/eval.nix {
      nixpkgs = import ./nix/lock;
      modules = [ $module { rach2.rdp.key = \"$d/key.pem\"; rach2.rdp.certificate = \"$d/cert.pem\"; } ];
    }).config.systemd.services.rdp-certificate.script") || {
    echo "rdp_certificate_check: the service's script did not evaluate" >&2
    exit 2
}

# signed: succeed when cert.pem holds the public key of key.pem.
signed()
{
    [ "$(openssl x509 -in "$d/cert.pem" -noout -pubkey 2> /dev/null)" = \
        "$(openssl pkey -in "$d/key.pem" -pubout 2> /dev/null)" ]
}

status=0
( cd "$d" && sh -e -c "$script" ) > "$d/log" 2>&1
if [ -s "$d/key.pem" ] && signed && [ ! -e "$d/key.pem.new" ] && [ ! -e "$d/cert.pem.new" ]; then
    echo "rdp_certificate_check: neither: pass"
else
    echo "rdp_certificate_check: neither: fail: no key and certificate of one pair: $(tail -n 1 "$d/log")"
    status=1
fi

rm -f "$d/cert.pem"
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$d/key.pem" 2> /dev/null || exit 2
was=$(sha256sum < "$d/key.pem")
( cd "$d" && sh -e -c "$script" ) > "$d/log" 2>&1
if [ "$(sha256sum < "$d/key.pem")" != "$was" ]; then
    echo "rdp_certificate_check: key: fail: the key that was there has been replaced"
    status=1
elif ! signed; then
    echo "rdp_certificate_check: key: fail: the certificate is not the key's: $(tail -n 1 "$d/log")"
    status=1
else
    echo "rdp_certificate_check: key: pass"
fi
exit $status
