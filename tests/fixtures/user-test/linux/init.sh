# shellcheck shell=sh
# init.sh: the first and only program of the small Linux that ../ext4.sh
# starts. default.nix puts the shell's line, PATH, MODULES and FILES before it.
#
# The kernel's line has `job=make`, which makes a volume on the first partition
# of every disk and writes files to it, or `job=look`, which mounts each as
# Linux does, writable, and then checks it. A disk's serial is its name, ext2,
# ext3 or ext4, which is also the volume's type, or `small`, an ext4 volume
# that is nearly full. The last line on the console is `linux: result: ok` or
# `linux: result: failed`.

# say TEXT: a line on the console.
say()
{
    echo "linux: $*"
}

# type_of NAME: the type of the disk's volume.
type_of()
{
    case $1 in
        small) echo ext4 ;;
        *) echo "$1" ;;
    esac
}

# make DEVICE NAME: a new volume with files that belong to the number 1001,
# `desktop`'s on the test's machine, written by Linux's own driver.
make()
{
    mke2fs -q -t "$(type_of "$2")" -L "linux-$2" -E root_owner=1001:100 "$1" &&
        mount -t "$(type_of "$2")" "$1" /mnt || return 1
    if [ "$2" = small ]; then
        free=$(df -k /mnt | awk 'END { print $4 }')
        dd if=/dev/urandom "of=/mnt/An old film.bin" bs=1024 count=$((free - 6144)) 2> /dev/null
        cp "$FILES/A letter.txt" /mnt/
    else
        cp -R "$FILES"/* /mnt/ && chmod -R u+w /mnt
        ln -s Photos/doom.png "/mnt/The newest photo.png"
        dd if=/dev/urandom of=/mnt/Film.bin bs=1M count=60 2> /dev/null
        # Enough names that ext3 and ext4 give the directory an index of
        # several blocks.
        mkdir /mnt/Notes
        i=0
        while [ $i -lt 3000 ]; do
            i=$((i + 1))
            echo "Note $i of 3000" > "/mnt/Notes/note $i.txt"
        done
    fi
    (cd /mnt && find . -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum > /tmp/sums)
    cp /tmp/sums /mnt/SHA256SUMS
    chown -R 1001:100 /mnt/*
    umount /mnt
}

# tell WORDS FILE: a file with its size and owner, and how a text begins.
tell()
{
    say "$1: $2: $(stat -c '%s bytes, %u:%g' "$2")"
    case $2 in *.txt) head -n 5 "$2" | awk '{ print "    | " $0 }' ;; esac
}

# look DEVICE NAME: what Linux finds on a disk that comes back: the names at
# its top, how many files are as Linux wrote them, the changed and the missing
# ones, the new ones, and the first lines of a changed or new text.
look()
{
    mount -t "$(type_of "$2")" "$1" /mnt || return 1
    say "$2: mounted: $(grep ' /mnt ' /proc/mounts)"
    cd /mnt || return 1
    find . -maxdepth 1 ! -name . | sort | while read -r file; do
        stat -c '    %A %u:%g %8s %n' "$file"
    done
    sha256sum -c SHA256SUMS > /tmp/checked 2> /dev/null
    say "$2: $(grep -c ': OK$' /tmp/checked) of $(wc -l < SHA256SUMS) files as Linux wrote them"
    # A sum's line is 64 digits, two blanks and the name.
    cut -c 67- SHA256SUMS | sort > /tmp/written
    find . -type f ! -name SHA256SUMS | sort > /tmp/found
    grep -v ': OK$' /tmp/checked | sed 's/: FAILED.*//' | while read -r file; do
        if [ -e "$file" ]; then tell "$2: changed" "$file"; else say "$2: gone: $file"; fi
    done
    grep -vxFf /tmp/written /tmp/found | while read -r file; do
        tell "$2: new" "$file"
    done
    cd /
    umount /mnt || return 1
    e2fsck -fn "$1"
    status=$?
    say "$2: e2fsck -fn: status $status"
    return $status
}

mkdir -p /proc /sys /dev /tmp /mnt
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t tmpfs tmpfs /tmp
for module in virtio_pci virtio_blk ext2 ext4; do
    modprobe -d "$MODULES" "$module"
done
job=
read -r line < /proc/cmdline
for word in $line; do
    case $word in job=*) job=${word#job=} ;; esac
done
result=ok
for block in /sys/block/vd*; do
    device=/dev/${block##*/}1
    name=$(cat "$block/serial")
    say "$name: $job"
    $job "$device" "$name" || {
        say "$name: $job: failed"
        result=failed
    }
done
sync
# What the driver itself had to say of the volumes.
dmesg | grep -iE 'ext[234]-fs|jbd2' | sed 's/^/linux: kernel: /'
say "result: $result"
poweroff -f
