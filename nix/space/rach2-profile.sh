# rach2-profile: install packages into the caller's Nix profile only when the
# store's volume holds them and its reserve, before anything is downloaded.
#
# Usage: rach2-profile [-r MIB] add INSTALLABLE...
#        rach2-profile [-r MIB] check INSTALLABLE...
#
# `add` checks, then runs `nix profile add INSTALLABLE...`; `check` only
# checks. An installable is what `nix profile add` takes, such as
# nixpkgs#geany. The check asks the caches the system names, in their order,
# what the packages' store paths and all they need take unpacked, and refuses
# what would leave the volume less than MIB MiB, or 5% of it and at least
# 1 GiB. It says which volume, what is needed and what is free.
#
# Exit status: 1 when the space does not suffice, 2 for a fault, and
# otherwise that of `nix profile add`.
#
# `space` is set before this text to tools/nix/space.sh, which does the
# counting.

usage() {
    echo "usage: rach2-profile [-r MIB] add|check INSTALLABLE..." >&2
    exit 2
}

reserve=()
while getopts r: opt; do
    case $opt in
        r) reserve=(-r "$OPTARG") ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))
[ $# -ge 2 ] || usage
verb=$1
shift
case $verb in
    add | check) ;;
    *) usage ;;
esac

printf 'space: %s: counting\n' "$*" >&2

# Nix evaluates the installables and names their store paths, without
# fetching them; what it would fetch it says on stderr, kept for a failure.
said=$(mktemp "${TMPDIR:-/tmp}/rach2-profile.XXXXXX")
trap 'rm -f "$said"' EXIT
if ! json=$(nix build --dry-run --json --no-link "$@" 2> "$said"); then
    cat "$said" >&2
    exit 2
fi
rm -f "$said"
trap - EXIT

# A store path comes as a string, a derivation as its outputs.
mapfile -t paths < <(jq -r '.[] | if type == "string" then . else .outputs[] | strings end' <<< "$json")
[ ${#paths[@]} -gt 0 ] || {
    echo "rach2-profile: $*: no store paths" >&2
    exit 2
}
printf 'space: %d requested store paths: checking references\n' "${#paths[@]}" >&2

# The caches nix.conf names, and the private part's password where the caller
# may read it.
caches=()
for url in $(nix config show substituters); do
    caches+=(-u "$url")
done
netrc=$(nix config show netrc-file)
[ ! -r "$netrc" ] || caches+=(-n "$netrc")

if [ "$verb" = check ]; then
    exec sh "$space" "${caches[@]}" "${reserve[@]}" "${paths[@]}"
fi
exec sh "$space" "${caches[@]}" "${reserve[@]}" "${paths[@]}" -- nix profile add "$@"
