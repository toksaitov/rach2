# NixOS's Linux kernel, the one of nix/reference, with an initrd that starts an
# installed Rach2 disk and writes nothing to it: `nix-build
# dev-log/92-apps/start-profile/linux.nix -o DIR` makes DIR/bzImage and
# DIR/initrd. Linux's line needs the words of the menu's entry that Rach2's
# kernel reads, `rach2.rootimage=SPEC,N:/PATH` among them, and with them
#
#   start.data=UUID       the data partition's file system
#   start.gnu=UUID        the GNU root's, mounted at /run/rach2-gnu
#   start.system=PATH     a system of the store to start in place of the one
#                         that the root image's record names
#   start.limit=SECONDS   when the machine goes off, whatever runs, 5400
#                         without it; its clock starts it again 2 min later
#
# Every disk is set read-only before anything reads it, and the file systems
# are mounted with `ro,noload`, so that neither a journal nor the time of the
# last mount is written. What the system writes to its root image, to /data and
# to the homes goes to a tmpfs above them. The store is the partition's own,
# with nothing above it, so that a program's files are read as on Rach2. The
# initrd does the work of nix-init, whose mounts have no place for this, and
# lowers the panel before anything draws. No swap is used: the line has
# `systemd.swap=no`.
let
  reference = import ../../../nix/reference { };
  inherit (reference) pkgs config;
  kernel = config.boot.kernelPackages.kernel;
  modules = config.system.modulesTree;
  version = kernel.modDirVersion;
  bin = "${pkgs.busybox}/bin";
  modprobe = "${pkgs.kmod}/bin/modprobe";
  # The network card's own patches; it runs without them too.
  firmware = pkgs.runCommand "rtl-nic" { } ''
    mkdir -p $out/rtl_nic
    cp -L ${pkgs.linux-firmware}/lib/firmware/rtl_nic/rtl8168g-* $out/rtl_nic/
  '';
  init = pkgs.writeScript "init" ''
    #!${bin}/sh
    export PATH=${bin}
    mkdir -p /proc /sys /dev /lower /mem /root /lib
    mount -t proc proc /proc
    mount -t sysfs sysfs /sys
    mount -t devtmpfs devtmpfs /dev
    exec > /dev/console 2>&1
    data= gnu= image= system= limit=5400 address=
    for word in $(cat /proc/cmdline); do
        case $word in
            rach2.rootimage=*:/*) image=/''${word#*:/} ;;
            rach2.ifaddr=*) address=''${word#*=} ;;
            start.data=*) data=''${word#*=} ;;
            start.gnu=*) gnu=''${word#*=} ;;
            start.system=*) system=''${word#*=} ;;
            start.limit=*) limit=''${word#*=} ;;
        esac
    done
    ln -s ${firmware} /lib/firmware
    ${modprobe} -d ${modules} -a rtc_cmos ahci sd_mod ext4 loop overlay

    # off: have the clock start the machine in 2 min, and switch it off. The
    # LENOVO's firmware once did not come up after a warm restart from Linux.
    off()
    {
        echo 0 > /sys/class/rtc/rtc0/wakealarm
        echo +120 > /sys/class/rtc/rtc0/wakealarm
        poweroff -f
    }
    fail()
    {
        echo "start: $*; going off"
        sleep 5
        off
    }
    # What ends the whole start at its limit: a shell that needs no file once it
    # waits, since the files of this initrd go when the system starts.
    mkfifo /never
    (
        exec 3<> /never 4> /proc/sysrq-trigger 5> /sys/class/rtc/rtc0/wakealarm
        read -t "$limit" -r _ <&3
        echo "start: the limit of $limit s is over; going off" > /dev/kmsg
        echo 0 >&5
        echo +120 >&5
        echo o >&4
    ) &

    # The panel, at its lowest before the console or the desktop draws on it.
    ${modprobe} -d ${modules} -q i915
    for b in /sys/class/backlight/*/brightness; do
        [ ! -e "$b" ] || echo 1 > "$b"
    done

    [ -n "$data" ] && [ -n "$image" ] || fail "no start.data= or rach2.rootimage= on the line"
    i=0
    until part=$(findfs "UUID=$data" 2> /dev/null); do
        i=$((i + 1))
        [ $i -le 100 ] || fail "no file system $data"
        sleep 0.1
    done
    for d in /dev/sd* /dev/vd* /dev/nvme*n*; do
        [ ! -b "$d" ] || blockdev --setro "$d" || fail "$d is not read-only"
    done
    [ "$(blockdev --getro "$part")" = 1 ] || fail "$part is not read-only"

    mkdir -p /lower/data /lower/image /lower/gnu
    mount -t ext4 -o ro,noload "$part" /lower/data || fail "$part does not mount"
    loop=$(losetup -f)
    losetup -r "$loop" "/lower/data$image" || fail "$image has no loop device"
    mount -t ext4 -o ro,noload "$loop" /lower/image || fail "$image does not mount"

    # over LOWER TARGET NAME: mount LOWER on TARGET with a tmpfs above it.
    over()
    {
        mkdir -p "/mem/$3/upper" "/mem/$3/work"
        mount -t overlay -o "lowerdir=$1,upperdir=/mem/$3/upper,workdir=/mem/$3/work,redirect_dir=on,index=off,metacopy=off,xino=off" \
            "over-$3" "$2" || fail "$1 does not mount below a tmpfs"
    }
    mount -t tmpfs -o mode=755,size=60% memory /mem
    over /lower/image /root image
    [ -n "$system" ] || system=$(cat /root/etc/rach2/generation)
    mkdir -p /root/data /root/nix /root/home /root/run /root/lib/modules /root/lib/firmware
    over /lower/data /root/data data
    [ -x "/lower/data$system/init" ] || fail "$system is not in the store"
    mount --bind /lower/data/nix /root/nix
    mount --bind /root/data/nix/var /root/nix/var
    mount --bind /root/data/home /root/home
    mount -t tmpfs -o nosuid,nodev,mode=755,size=25% run /root/run
    mkdir -p /root/run/keys /root/run/rach2-gnu
    mount -t tmpfs -o nosuid,nodev,mode=750 keys /root/run/keys
    if [ -n "$gnu" ]; then
        part=$(findfs "UUID=$gnu") || fail "no file system $gnu"
        mount -t ext4 -o ro,noload,nosuid,nodev "$part" /root/run/rach2-gnu ||
            fail "$part does not mount"
    fi

    # The kernel's modules, for udev and for the kernel's own requests.
    mount -t tmpfs -o mode=755 modules /root/lib/modules
    cp -rL ${modules}/lib/modules/${version} /root/lib/modules/ || fail "the modules do not copy"
    cp -r ${firmware}/. /root/lib/firmware/
    for m in /lower/data/nix/store/*-kmod-*/bin/modprobe; do
        [ ! -x "$m" ] || echo "''${m#/lower/data}" > /proc/sys/kernel/modprobe
    done

    # The virtual terminals, which Rach2 does not have, hidden as
    # nix/reference/hide-vt.nix hides them.
    mkdir -p /mem/tty /mem/none
    cp -P /sys/class/tty/* /mem/tty/
    rm -f /mem/tty/tty[0-9]*
    mount --bind /mem/tty /sys/class/tty
    for vt in /sys/devices/virtual/tty/tty[0-9]* /sys/class/vc /sys/class/vtconsole; do
        mount --bind /mem/none "$vt"
    done
    rm -f /dev/tty[0-9]* /dev/vcs*

    # The wired address that Rach2's line gives: MAC,ADDRESS/PREFIX[,GATEWAY].
    if [ -n "$address" ]; then
        ${modprobe} -d ${modules} -q -a r8169 virtio_net
        rest=''${address#*,}
        for n in /sys/class/net/*; do
            [ "$(cat "$n/address")" = "''${address%%,*}" ] || continue
            ip link set "''${n##*/}" up
            ip addr add "''${rest%%,*}" dev "''${n##*/}"
            [ "$rest" = "''${rest#*,}" ] || ip route add default via "''${rest#*,}"
        done
    fi

    echo "start: $system on Linux ${version}, with nothing written to a disk"
    for m in dev sys proc; do
        mkdir -p /root/$m
        mount --move /$m /root/$m
    done
    mkdir -p /root/dev/pts /root/dev/shm
    mount -t devpts -o gid=3,mode=620,ptmxmode=666 devpts /root/dev/pts
    mount -t tmpfs -o nosuid,nodev,mode=1777 shm /root/dev/shm
    exec switch_root /root "$system/init"
  '';
  initrd = pkgs.makeInitrd {
    contents = [
      {
        object = init;
        symlink = "/init";
      }
    ];
  };
in
pkgs.runCommand "rach2-start-linux-${version}" { } ''
  mkdir $out
  cp ${kernel}/bzImage $out/bzImage
  cp ${initrd}/initrd $out/initrd
  echo ${version} > $out/version
''
