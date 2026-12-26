# rach2-profile: install and update packages in the caller's Nix profile, and
# the system, only when the store's volume holds them and its reserve, before
# anything is downloaded.
#
# Usage: rach2-profile [-r MIB] add INSTALLABLE...
#        rach2-profile [-r MIB] check INSTALLABLE...
#        rach2-profile [-r MIB] upgrade --all | NAME...
#        rach2-profile [-r MIB] system build|boot|switch
#
# `add` and `upgrade` check, fetch, then run `nix profile add INSTALLABLE...`
# or `nix profile upgrade`; `check` only checks. An installable is what `nix
# profile add` takes, such as nixpkgs#geany, and a NAME is one that `nix
# profile list` gives. The check asks the caches the system names, in their
# order, what the packages' store paths and all they need take unpacked, and
# refuses what would leave the volume less than MIB MiB, or 5% of it and at
# least 1 GiB. It says which volume, what is needed and what is free.
#
# Nix evaluates an installable again when it changes the profile, and a file
# or a registry may have changed since the count. So the store paths that were
# counted are fetched by name, under the check's lock, and the profile is
# changed with no cache and no builder to ask: it takes those paths or fails,
# and then what it wants now is counted.
#
# `system`, root's, does the same for /etc/nixos/system.nix, then runs
# `nixos-rebuild` with the system it built; `build` only leaves a link to it,
# ./result. The system without the repairs of ../repairs comes first, since Nix
# reads it from the store to evaluate the one with them. What is built here has
# no size beforehand, so the reserve is checked again before the system is
# published.
#
# Exit status: 1 when the space does not suffice, 2 for a fault, and
# otherwise that of Nix or of nixos-rebuild.
#
# `space` is set before this text to tools/nix/space.sh, which does the
# counting.

usage() {
    {
        echo "usage: rach2-profile [-r MIB] add|check INSTALLABLE..."
        echo "       rach2-profile [-r MIB] upgrade --all|NAME..."
        echo "       rach2-profile [-r MIB] system build|boot|switch"
    } >&2
    exit 2
}

fail() {
    echo "rach2-profile: $*" >&2
    exit 2
}

# admit PATH... [-- COMMAND...]: refuse PATHs that do not fit, or run COMMAND
# under the check's lock.
admit() {
    sh "$space" "${caches[@]}" "${reserve[@]}" "$@"
}

# evaluate INSTALLABLE...: put the store paths of the installables in `paths`.
# Nix names them without fetching them; what it would fetch it says on stderr,
# kept for a failure.
evaluate() {
    if ! nix build --dry-run --json --no-link "$@" > "$work/built" 2> "$work/said"; then
        cat "$work/said" >&2
        exit 2
    fi
    # A store path comes as a string, a derivation as its outputs.
    jq -r '.[] | if type == "string" then . else .outputs[] | strings end' \
        "$work/built" > "$work/paths" || exit 2
    mapfile -t paths < "$work/paths"
    [ ${#paths[@]} -gt 0 ] || fail "$*: no store paths"
}

# installed NAME...: put in `wanted` the installables that the profile's
# elements came from, all of them for --all. One added as a store path came
# from none, and Nix leaves it as it is.
installed() {
    local name all=false
    nix profile list --json > "$work/profile" || exit 2
    for name; do
        case $name in
            --all) all=true ;;
            -*) usage ;;
            *)
                jq -e --arg name "$name" '.elements | has($name)' "$work/profile" > /dev/null ||
                    fail "the profile has no $name"
                ;;
        esac
    done
    printf '%s\n' "$@" | jq -R . | jq -s . > "$work/names" || exit 2
    # A leading dot has Nix take the attribute's path as it is.
    jq -r --argjson all "$all" --slurpfile names "$work/names" '
        .elements | to_entries[] | .key as $key
        | select($all or ($names[0] | index($key) != null)) | .value
        | select(.originalUrl != null and .attrPath != null)
        | .originalUrl + "#." + .attrPath
          + (if .outputs then "^" + (.outputs | join(",")) else "" end)' \
        "$work/profile" > "$work/wanted" || exit 2
    mapfile -t wanted < "$work/wanted"
}

# change VERB ARGUMENT...: fetch what `wanted` needs, if it fits, and run
# `nix profile VERB ARGUMENT...` on it.
change() {
    local counted status
    for _ in 1 2 3; do
        counted=${paths[*]}
        admit "${paths[@]}" -- nix build --no-link "${paths[@]}" || exit $?
        status=0
        nix profile "$@" --option substituters '' --option builders '' --max-jobs 0 || status=$?
        [ "$status" -ne 0 ] || exit 0
        evaluate "${wanted[@]}"
        [ "${paths[*]}" != "$counted" ] || exit "$status"
        echo 'space: the packages changed while they were fetched: counting again' >&2
    done
    fail 'the packages change each time they are fetched'
}

# realise PART: build the PART of `configuration`, a name of what the file
# gives, if what it fetches fits, and link `$work/system` to it.
realise() {
    local drv
    drv=$(nix-instantiate "$configuration" -A "$1" --add-root "$work/$1.drv") || exit 2
    nix-store --realise --dry-run "$drv" 2> "$work/said" > "$work/built" || {
        cat "$work/said" >&2
        exit 2
    }
    # Nix lists what it would build and what it would fetch, each under a line
    # of its own. The running system stands for an empty list.
    awk '/^[^ ]/ { fetched = / will be fetched / } fetched && /^  \/nix\/store\// { print $1 }' \
        "$work/said" > "$work/paths"
    readlink -f /run/current-system >> "$work/paths"
    mapfile -t paths < "$work/paths"
    admit "${paths[@]}" -- nix-store --realise "$drv" --add-root "$work/system" \
        > "$work/built" || exit $?
}

# system ACTION: build the system of /etc/nixos, if what it fetches fits. Leave
# it as ./result for `build`, as nixos-rebuild does, and otherwise have
# nixos-rebuild take ACTION with it.
system() {
    local out
    [ "$(id -u)" -eq 0 ] || fail 'only root may change the system'
    printf 'space: %s: counting\n' "$configuration" >&2
    realise base
    realise toplevel
    out=$(readlink -f "$work/system")
    if [ "$1" = build ]; then
        nix-store --realise "$out" --add-root "$PWD/result"
        return
    fi
    admit "$out" || exit $?
    nixos-rebuild "$1" --store-path "$out"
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

configuration=/etc/nixos/system.nix
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-profile.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# The caches nix.conf names, and the private part's password where the caller
# may read it.
caches=()
for url in $(nix config show substituters); do
    caches+=(-u "$url")
done
netrc=$(nix config show netrc-file)
[ ! -r "$netrc" ] || caches+=(-n "$netrc")

case $verb in
    add | check)
        wanted=("$@")
        ;;
    upgrade)
        installed "$@"
        [ ${#wanted[@]} -gt 0 ] || fail 'the profile has nothing to upgrade'
        ;;
    system)
        case "$# $1" in "1 build" | "1 boot" | "1 switch") ;; *) usage ;; esac
        system "$1"
        exit
        ;;
    *) usage ;;
esac
printf 'space: %s: counting\n' "$*" >&2
evaluate "${wanted[@]}"
printf 'space: %d requested store paths: checking references\n' "${#paths[@]}" >&2
if [ "$verb" = check ]; then
    admit "${paths[@]}"
else
    change "$verb" "$@"
fi
