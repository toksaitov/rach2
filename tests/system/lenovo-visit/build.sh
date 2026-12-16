#!/bin/sh
# Build one kernel, a registered store and one root for each Lenovo trial.
# Usage: build.sh COMMIT [ROW...]
# Run on the testing host in a checkout of COMMIT. Prints the payload
# directory and the space needed on the data partition, in KiB. With ROWs it
# builds those alone, in a directory of their own: the user test's trial on
# the Lenovo is the row user-test.

set -eu
cd "$(dirname "$0")/../../.."
[ "$#" -ge 1 ] || { echo 'usage: build.sh COMMIT [ROW...]' >&2; exit 2; }
commit=$(git rev-parse --verify "$1^{commit}")
shift
names='console services desktop rdp everyday ide graphics-apps'
suffix=
if [ "$#" -gt 0 ]; then
    names=$*
    suffix=$(printf '+%s' "$@")
fi
for name in $names; do
    case $name in
        console|services|desktop|rdp|everyday|ide|graphics-apps|user-test) ;;
        *) echo "visit: unknown row: $name" >&2; exit 2 ;;
    esac
done
[ "$commit" = "$(git rev-parse HEAD)" ] || {
    echo 'visit: check out the payload commit first' >&2
    exit 1
}
if ! git diff --quiet || ! git diff --cached --quiet; then
    echo 'visit: the payload needs a clean checkout' >&2
    exit 1
fi
out=$PWD/build/nix/lenovo-visit/$commit$suffix
if [ -f "$out/SHA256SUMS" ]; then
    (cd "$out" && sha256sum -c SHA256SUMS)
    printf 'visit: %s: %s KiB required on /data\n' "$out" "$(cat "$out/required.kib")"
    exit 0
fi

work=
trap '[ -z "$work" ] || { chmod -R u+w "$work"; rm -rf "$work"; }' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$out" build/tmp
chmod 700 "$out"
export TMPDIR="$PWD/build/tmp"
work=$(mktemp -d "$TMPDIR/rach2-visit.XXXXXX")
here=$PWD/tests/system/lenovo-visit
desktop=$PWD/tests/system/installed-desktop

# build NAME MODULE...: keep the generation and write its own root image.
build()
{
    name=$1
    shift
    modules='['
    for module do modules="$modules $module"; done
    modules="$modules ]"
    make -s ARCH=x86_64 nix-root NIX_SYSTEM="$out/$name.system" \
        NIX_ROOT_IMAGE="$work/$name.ext2" NIX_MODULES="$modules"
    readlink -f "$out/$name.system" > "$out/$name.generation"
    sha256sum "$work/$name.ext2" | cut -d ' ' -f 1 > "$out/$name.sha256"
}

make -s ARCH=x86_64 rach2
for name in $names; do
    case $name in
        console) build console "$PWD/nix/systemd/console.nix" ;;
        services) build services "$here/services.nix" ;;
        desktop) build desktop "$desktop/check.nix" "$desktop/trial.nix" ;;
        rdp) build rdp "$here/rdp.nix" ;;
        everyday) build everyday "$desktop/everyday.nix" ;;
        ide) build ide "$here/ide.nix" ;;
        graphics-apps) build graphics-apps "$here/graphics-apps.nix" ;;
        user-test) build user-test "$here/user-test.nix" ;;
    esac
done

mkdir "$work/shared"
set --
for name in $names; do set -- "$@" "$(cat "$out/$name.generation")"; done
nix --extra-experimental-features nix-command copy --no-check-sigs \
    --to "local?root=$work/shared" "$@"
# The same database and store serve every root. Each boot makes its own home.
chmod 1775 "$work/shared/nix/store"
du -sk "$work/shared/nix" | cut -f 1 > "$out/store.kib"

mkdir "$work/r"
for name in $names; do mv "$work/$name.ext2" "$work/r/$(cat "$out/$name.sha256")"; done
du -sk "$work/r" | cut -f 1 > "$out/images.kib"
# Allow inodes for files made by the proof, as well as the archived names.
files=$(find "$work/shared/nix" "$work/r" -printf . | wc -c)
echo "$((files + 16384))" > "$out/required.inodes"
# Allow 3 GiB for the container state, and leave Debian's ext2 reserve alone.
echo "$(($(cat "$out/store.kib") + $(cat "$out/images.kib") + 3145728))" > "$out/required.kib"
tar --sparse --numeric-owner --owner=0 --group=0 --mode=go-w \
    -cf "$out/store.tar" -C "$work/shared" nix
tar --sparse --numeric-owner --owner=0 --group=0 --mode=go-w \
    -cf "$out/images.tar" -C "$work" r
git -c tar.umask=0022 archive --format=tar --output="$out/checks.tar" "$commit" \
    tests/system/lenovo-visit tests/system/systemd/lib.sh \
    tests/system/containers/docker/guest.sh tests/system/containers/network/guest.sh \
    tests/system/installed-desktop/trial.sh tests/system/installed-desktop/guest.py \
    tests/native/deskprobe.py nix/apps nix/python tools/nix/space.sh
cp build/x86_64/rach2/kernel "$out/kernel"
printf '%s\n' "$commit" > "$out/commit"
(cd "$out" && sha256sum kernel store.tar images.tar checks.tar commit \
    ./*.generation ./*.sha256 ./*.kib required.inodes > SHA256SUMS.new && mv SHA256SUMS.new SHA256SUMS)
printf 'visit: %s: %s KiB required on /data\n' "$out" "$(cat "$out/required.kib")"
