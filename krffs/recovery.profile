# Set up a recovery login and print its repair commands.

export PATH=/bin:/usr/bin:/sbin
export HOME="${HOME:-/root}"
cd "$HOME"

(
    # Print the device of the disk that recovery was booted from, or fail if
    # it cannot be identified.
    recovery_disk() {
        boot=$(awk '
            {
                for (i = 1; i <= NF; i++) {
                    if ($i == "rach2.slot=recovery") recovery = 1
                    if ($i ~ /^rach2[.]boot=/) {
                        boot = $i
                        sub(/^rach2[.]boot=/, "", boot)
                        count++
                    }
                }
            }
            END {
                if (recovery && count == 1 && boot ~ /^(GPTID|MBRID)=[0-9A-Fa-f-]+,1$/)
                    print boot
            }' /proc/cmdline)
        case "$boot" in
            GPTID=*) table=gpt ;;
            MBRID=*) table=mbr ;;
            *) return 1 ;;
        esac
        id=$(printf '%s\n' "${boot#*=}" | tr 'A-F' 'a-f')
        id=${id%,1}
        disk=
        for n in $(awk -v table="$table" '$1 == "disk" && $6 == table {print $2}' /proc/disk); do
            actual=$(diskctl id "/dev/disk$n" 2>/dev/null) || continue
            [ "$actual" = "$id" ] || continue
            [ -z "$disk" ] || return 1
            disk=$n
        done
        [ -n "$disk" ] || return 1
        printf '/dev/disk%s\n' "$disk"
    }

    # Print the device of the installed root on the disk $1, or nothing when
    # the disk has no such partition, as with a root that is an image on the
    # data partition. Fail when more than one could be it.
    recovery_root() {
        entry=$(awk -v disk="${1#/dev/disk}" '
            $1 == "disk" && $2 == disk {table = $6}
            $1 == "part" && $2 == disk &&
                ((table == "gpt" && $3 == 3) ||
                 (table == "mbr" && $6 == "mbr:83")) {entry = $3; count++}
            END {if (count > 1) exit 1; print entry}' /proc/disk) || return 1
        [ -z "$entry" ] || [ ! -e "${1}p$entry" ] || printf '%sp%s\n' "$1" "$entry"
    }

    # Print the data partition of the disk $1, which is known by the label its
    # volume has, or nothing.
    recovery_data() {
        blkid "$1"p* | sed -n 's/^\([^:]*\):.* LABEL="Rach2 data" .*/\1/p' | head -n 1
    }

    # Without a root partition the system is on the data partition.
    check=rach2-recover data=
    if disk=$(recovery_disk); then
        data=$(recovery_data "$disk")
        if root=$(recovery_root "$disk") && [ -n "${root:=$data}" ]; then
            check="/sbin/e2fsck $root"
        fi
    fi
    if [ -n "$data" ]; then
        sed "s|@CHECK@|$check|; s|@DATA@|$data|" /etc/motd
    else
        sed "s|@CHECK@|$check|; /@DATA@/d" /etc/motd
    fi
)
