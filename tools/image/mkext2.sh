#!/usr/bin/env sh

#
# mkext2.sh: build one ext2, ext3 or ext4 image out of tree from a manifest.
#
# stageimage.krffs materialises the manifest into a fresh directory and lists
# every node with its mode and owner; mke2fs writes the volume from that
# directory with the features of the image's type (extprofile.sh); debugfs
# then sets each node's owner, mode and set-id bits, because a build that is
# not root cannot make a root-owned set-id file on the host and mke2fs takes
# what the host directory says; e2fsck must find the volume clean; and the
# set-id guard reads the finished image with its own reader. The image is
# built under a temporary name and renamed into place only after every step
# passes, so no unchecked image ever exists under the target's name.
#
# Usage: ./mkext2.sh [--type TYPE] [--overlay PROGRAM] <manifest> <output>
#                    [size_mb] [blocks_per_group] [bytes_per_inode]
#
# The type is ext2 unless --type names ext3 or ext4, whose journal takes its
# room from the size: 4 MiB below 128 MiB, and 16 MiB below 1 GiB.
#
# The default size is 1024 MiB, the size of the sealed disk's third partition;
# the file is sparse on the host. The group size and the inode ratio are
# mke2fs's for the size unless given. A grow keeps the number of inodes in a
# group and writes a zeroed inode table for every group it adds, so the ratio
# sets what a grow to a large disk writes. Run from anywhere; the manifest's
# `build/...` host paths resolve because this cd's to the repo root first, and
# so does PROGRAM's.
#
# --overlay runs PROGRAM with the staged directory as its one argument, after
# the manifest is staged and before the volume is written, for a system that
# a manifest cannot describe, such as one with links (vendor/gnu's
# install_root.sh). What it adds is root's, with the image's instant as
# its times and the mode it has in the directory less the group's and
# others' write bits, so that only root may write it. PROGRAM may copy what
# an earlier build made under that build's umask, and a umask of 002 leaves
# a directory writable by its group; the volume is the same whatever write
# bits the umask left, though a read or search bit the umask took away is
# not put back. A set-id bit the program leaves would be root's, and the
# set-id guard, which reads the finished volume, refuses it. A node the
# manifest staged keeps the owner and mode the manifest gives it, so only
# the manifest makes a node that others may write, and one the program
# removed fails the build.
#
# Every node's times, and the volume's own, are one instant: the date of the
# checkout's last commit of anything but nix/ and dev-log/, which give an
# image nothing, so that a commit of those alone makes the same image; or
# SOURCE_DATE_EPOCH when it is set, or 1 outside a checkout. The inodes are
# 256 bytes, whose extra fields keep nanoseconds and times past 2038; the
# nanoseconds are zero.
#

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../.." && pwd)"
STAGEIMAGE="$REPO/build/krffs/stageimage.krffs"
SETIDCHECK="$REPO/build/tools/inspect/setidcheck"

OVERLAY=
TYPE=ext2
while :; do
    case "$1" in
        --overlay) OVERLAY="$2" ;;
        --type) TYPE="$2" ;;
        *) break ;;
    esac
    shift 2
done
MANIFEST="$1"
OUT="$2"
SIZE="${3:-1024}"
GROUP_BLOCKS="${4:-}"
INODE_BYTES="${5:-}"

if [ -z "$MANIFEST" ] || [ -z "$OUT" ]; then
    echo "usage: mkext2.sh [--type TYPE] [--overlay PROGRAM] <manifest> <output> [size_mb] [blocks_per_group] [bytes_per_inode]" >&2
    exit 2
fi
set --
if [ -n "$GROUP_BLOCKS" ]; then
    case "$GROUP_BLOCKS" in
        *[!0-9]*) echo "mkext2: invalid blocks per group: $GROUP_BLOCKS" >&2; exit 2 ;;
    esac
    GROUP_BLOCKS=$(awk -v n="$GROUP_BLOCKS" 'BEGIN {
        if (n < 256 || n > 32768 || n % 8) exit 1
        printf "%.0f", n
    }') || {
        echo "mkext2: blocks per group must be a multiple of 8 from 256 to 32768" >&2
        exit 2
    }
    set -- -g "$GROUP_BLOCKS"
fi
if [ -n "$INODE_BYTES" ]; then
    case "$INODE_BYTES" in
        *[!0-9]*) echo "mkext2: invalid bytes per inode: $INODE_BYTES" >&2; exit 2 ;;
    esac
    INODE_BYTES=$(awk -v n="$INODE_BYTES" 'BEGIN {
        if (n < 4096 || n > 67108864 || n % 4096) exit 1
        printf "%.0f", n
    }') || {
        echo "mkext2: bytes per inode must be a multiple of 4096 from 4096 to 67108864" >&2
        exit 2
    }
    set -- "$@" -i "$INODE_BYTES"
fi
if [ ! -x "$STAGEIMAGE" ]; then
    echo "mkext2: $STAGEIMAGE is missing; run 'make -C krffs' first" >&2
    exit 1
fi

. "$REPO/tools/image/extprofile.sh"
WORDS=$(ext_words "$TYPE") || { echo "mkext2: $TYPE is not ext2, ext3 or ext4" >&2; exit 2; }

# e2fsprogs, on the path or where a package manager keeps it.
. "$REPO/tools/setup/e2fsprogs_path.sh"
for t in mke2fs debugfs e2fsck; do
    command -v "$t" >/dev/null 2>&1 || { echo "mkext2: $t is missing; install e2fsprogs" >&2; exit 1; }
done

cd "$REPO"
if [ -n "$OVERLAY" ] && [ ! -x "$OVERLAY" ]; then
    echo "mkext2: the overlay $OVERLAY is not an executable file" >&2
    exit 1
fi
mkdir -p "$(dirname "$OUT")"

# An image of 8 GiB or more, such as the GNU roots, needs room for its staged
# tree and its volume at once while it is built, so such images in one
# directory are built one at a time: parallel builds of three of them filled
# Windows' build volume. flock(1) frees the lock when the build ends,
# however it ends.
case "$SIZE" in
    *[!0-9]* | '') ;;
    *)
        if [ "$SIZE" -ge 8192 ] && command -v flock >/dev/null 2>&1; then
            exec 9>"$(dirname "$OUT")/.mkext2-large.lock"
            flock 9
        fi ;;
esac

# Every intermediate lives in a directory of this run's own, so that two
# builds of one output never share a path and nothing here follows a name
# somebody else made; the image reaches its name by one rename at the end.
# An overlay may leave a directory there that its owner cannot write, so the
# cleanup makes the directory writable before it removes it.
WORK=
trap '[ -z "$WORK" ] || { chmod -R u+w "$WORK"; rm -rf "$WORK"; }' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
WORK=$(mktemp -d "$(dirname "$OUT")/.mkext2.XXXXXX") || exit 1
# The old image goes now, once make has chosen to build it again, so that it
# and the new one never fill the disk together; a stopped build leaves no image,
# which the next make builds again.
rm -f "$OUT"
STAMP="${SOURCE_DATE_EPOCH:-$(git -C "$REPO" log -1 --format=%ct HEAD -- . ':!nix' ':!dev-log' 2>/dev/null || true)}"
case "$STAMP" in
    '' | *[!0-9]*) STAMP=1 ;;
esac
TMP="$WORK/image"
TREE="$WORK/tree"
NODES="$WORK/nodes"
SCRIPT="$WORK/debugfs"
FSCK="$WORK/fsck.log"
MKLOG="$WORK/mke2fs.log"
ADDED="$WORK/added"

"$STAGEIMAGE" "$MANIFEST" --tree "$TREE" > "$NODES"
: > "$ADDED"
if [ -n "$OVERLAY" ]; then
    "$OVERLAY" "$TREE"
    # The nodes the program added are the paths of the directory the node
    # list does not have; the list has a directory twice when a line
    # makes it as a parent before its own line. debugfs splits a command's
    # words at spaces outside double quotes, so each name added is given to
    # it quoted, and a name with a quote, a backslash or a tab, which the
    # quotes do not carry, is refused.
    awk '$1 == "node" { print $5 }' "$NODES" | LC_ALL=C sort -u > "$WORK/staged"
    (cd "$TREE" && find . -mindepth 1) | sed 's|^\.||' | LC_ALL=C sort > "$WORK/paths"
    LC_ALL=C comm -23 "$WORK/staged" "$WORK/paths" > "$WORK/removed"
    if [ -s "$WORK/removed" ]; then
        echo "mkext2: $OVERLAY removed what the manifest staged:" >&2
        head -n 5 "$WORK/removed" >&2
        exit 1
    fi
    LC_ALL=C comm -13 "$WORK/staged" "$WORK/paths" > "$ADDED"
    BAD="[\"\\\\$(printf '\t')]"
    if grep -q "$BAD" "$ADDED"; then
        echo "mkext2: $OVERLAY added a name with a quote, a backslash or a tab:" >&2
        grep "$BAD" "$ADDED" | head -n 3 >&2
        exit 1
    fi
    # The group's and others' write bits come off every node but a link,
    # since chmod follows a link to its target. debugfs gives each staged
    # node the manifest's mode below, so this changes only what the program
    # added.
    find "$TREE" ! -type l \( -perm -020 -o -perm -002 \) -exec chmod go-w {} +
fi

# No image lets in the holder of a key that anyone has (utils/published-keys).
for list in "$TREE"/root/.ssh/authorized_keys* "$TREE"/home/*/.ssh/authorized_keys*; do
    [ -f "$list" ] || continue
    published=0
    sh utils/published-keys "$list" >&2 || published=$?
    [ "$published" -eq 1 ] || {
        echo "mkext2: $OUT: ${list#"$TREE"} lets in a key that anyone has" >&2
        exit 1
    }
done

# The profile: revision 1, 4 KiB blocks, 256-byte inodes and the type's
# features, none of them left to mke2fs's configuration file. The times, the
# identifier and the directory hash seed, which mke2fs draws at random even
# without dir_index, are fixed, so that one manifest makes one image; so is
# whether the inode tables and the journal are written, which mke2fs would take
# from the host's kernel.
: > "$TMP"
MKSTATUS=0
# shellcheck disable=SC2046 # the profile is several words
E2FSPROGS_FAKE_TIME="$STAMP" mke2fs -q -F $(ext_profile "$TYPE") "$@" \
    -E hash_seed=52616368-3200-4578-7432-000000000002,lazy_itable_init=0,lazy_journal_init=0 \
    -U 52616368-3200-4578-7432-000000000001 -L rach2 -d "$TREE" "$TMP" "${SIZE}M" \
    > "$MKLOG" 2>&1 || MKSTATUS=$?
cat "$MKLOG" >&2
[ "$MKSTATUS" -eq 0 ] || { echo "mkext2: mke2fs failed with status $MKSTATUS" >&2; exit 1; }

# Read the superblock back: the magic, the revision, the block size, the
# inode size and the three feature words must be the profile's, whatever
# mke2fs's configuration said. sb OFFSET and sb16 OFFSET print in decimal the
# 32-bit and the 16-bit field at byte OFFSET of the superblock.
sb() { od -A n -t u4 -j "$((1024 + $1))" -N 4 "$TMP" | tr -d ' '; }
sb16() { od -A n -t u2 -j "$((1024 + $1))" -N 2 "$TMP" | tr -d ' '; }
[ "$(sb16 56)" = "61267" ] || { echo "mkext2: no ext2 magic in the image" >&2; exit 1; }
[ "$(sb 76)" = "1" ] || { echo "mkext2: revision $(sb 76), not 1" >&2; exit 1; }
[ "$(sb 24)" = "2" ] || { echo "mkext2: block size log $(sb 24), not 2 (4096)" >&2; exit 1; }
if [ -n "$GROUP_BLOCKS" ] && [ "$(sb 32)" != "$GROUP_BLOCKS" ]; then
    echo "mkext2: blocks per group $(sb 32), expected $GROUP_BLOCKS" >&2
    exit 1
fi
# mke2fs divides the bytes by the ratio, dropping the remainder, and rounds
# each group's inodes up to whole blocks of the table, 16 inodes of 256 bytes
# to a 4 KiB block, so the count may pass the quotient by less than a block's
# worth a group.
if [ -n "$INODE_BYTES" ] && ! awk -v inodes="$(sb 0)" -v blocks="$(sb 4)" -v bpg="$(sb 32)" \
    -v ratio="$INODE_BYTES" 'BEGIN {
        want = int(blocks * 4096 / ratio)
        groups = int((blocks + bpg - 1) / bpg)
        exit !(inodes >= want && inodes < want + groups * 16)
    }'; then
    echo "mkext2: $(sb 0) inodes in $(sb 4) blocks, not one for each $INODE_BYTES bytes" >&2
    exit 1
fi
[ "$(sb16 88)" = "256" ] || { echo "mkext2: inode size $(sb16 88), not 256" >&2; exit 1; }
[ "$(sb 92) $(sb 96) $(sb 100)" = "$WORDS" ] || {
    echo "mkext2: features $(sb 92) $(sb 96) $(sb 100), not the $WORDS of $TYPE" >&2
    exit 1
}

# The owners, modes and set-id bits from the manifest, one debugfs command
# each, with the type bits kept: `mode` is the whole i_mode. Then the four
# times, which mke2fs copies from the staged tree with their nanoseconds,
# the change time being one no builder can set there, and the creation
# time, which mke2fs takes from the clock: every node, the root and
# lost+found among them, has the image's instant as each, with no
# nanoseconds, so that one manifest and one commit make one image. The
# superblock's write time, which debugfs takes from its clock, is that
# instant too. What an overlay added is root's.
awk -v t="$STAMP" -v added="$ADDED" '
function times(p,   i, f) {
    split("atime mtime ctime crtime", f, " ");
    for (i = 1; i <= 4; i++) {
        printf "set_inode_field %s %s @%s\n", p, f[i], t;
        printf "set_inode_field %s %s_extra 0\n", p, f[i];
    }
}
BEGIN {
    printf "set_current_time @%s\n", t;
    printf "set_super_value wtime @%s\n", t;
}
$1 == "node" {
    printf "set_inode_field %s mode %s\n", $5, $2;
    printf "set_inode_field %s uid %s\n", $5, $3;
    printf "set_inode_field %s gid %s\n", $5, $4;
    times($5);
}
END {
    while ((getline name < added) > 0) {
        printf "set_inode_field \"%s\" uid 0\n", name;
        printf "set_inode_field \"%s\" gid 0\n", name;
        times("\"" name "\"");
    }
    times("/");
    times("/lost+found");
}' "$NODES" > "$SCRIPT"
# What debugfs prints for commands it carried out.
DONE='^debugfs|^Setting current time to '
DBSTATUS=0
debugfs -w -f "$SCRIPT" "$TMP" > "$WORK/debugfs.log" 2>&1 || DBSTATUS=$?
if [ "$DBSTATUS" -ne 0 ] || grep -Ev "$DONE" "$WORK/debugfs.log" | grep -q .; then
    echo "mkext2: debugfs refused a command (status $DBSTATUS):" >&2
    grep -Ev "$DONE" "$WORK/debugfs.log" | head -3 >&2
    exit 1
fi

# The two checks: e2fsck for the structure, then setidcheck for the policy.
e2fsck -fn "$TMP" > "$FSCK" 2>&1 || { cat "$FSCK" >&2; exit 1; }
make -s -C "$REPO" build/tools/inspect/setidcheck || exit 1
"$SETIDCHECK" "$MANIFEST"
"$SETIDCHECK" --ext2 "$TMP" --manifest "$MANIFEST"

mv "$TMP" "$OUT"
ADDED_NOTE=
[ -z "$OVERLAY" ] || ADDED_NOTE=" and $(wc -l < "$ADDED" | tr -d ' ') from $OVERLAY"
echo "mkext2: wrote $OUT from $MANIFEST ($(grep -c '^node ' "$NODES") nodes$ADDED_NOTE, ${SIZE} MiB)"
