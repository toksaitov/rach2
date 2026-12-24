# NixOS's Linux kernel, the reference's, with an initrd that starts an
# installed Rach2 disk as Rach2's kernel does, so that one disk runs on either
# kernel: `nix-build nix/reference/installed.nix -o DIR` makes DIR/bzImage and
# DIR/initrd. Linux's line needs the words of the menu's entry that Rach2's
# kernel reads: `rach2.rootimage=SPEC,N:/PATH` and `rach2.boot=SPEC,M`, with
# the disk as `disk` here. The initrd mounts partition N at /data and the image
# PATH from it by a loop device, both with Linux's ext4, which writes ext2,
# ext3 and ext4 and keeps the format of each; its ext2 refuses to write a
# volume with extra_isize. It
# links /dev/bootpart to partition M for bootctl, mounts what Rach2's kernel
# mounts before process 1, and gives way to the image's /sbin/init, nix-init,
# which starts the generation. The generation has no kernel of its own, so the
# initrd also puts the kernel's modules on a tmpfs at /lib/modules of the root
# and names the store's modprobe to the kernel, for udev and the kernel's own
# requests.
{
  disk ? "/dev/vda",
}:
let
  reference = import ./. { };
  inherit (reference) pkgs config;
  kernel = config.boot.kernelPackages.kernel;
  modules = config.system.modulesTree;
  version = kernel.modDirVersion;
  bin = "${pkgs.busybox}/bin";
  init = pkgs.writeScript "init" ''
    #!${bin}/sh
    export PATH=${bin}
    fail()
    {
        echo "installed: $*; powering off" > /dev/console
        sleep 5
        poweroff -f
    }
    mkdir -p /proc /sys /dev /data /root /tmp
    mount -t proc proc /proc
    mount -t sysfs sysfs /sys
    mount -t devtmpfs devtmpfs /dev
    data= image= boot=
    for word in $(cat /proc/cmdline); do
        case $word in
            rach2.rootimage=*,*:/*)
                spec=''${word#rach2.rootimage=}
                image=/''${spec#*:/}
                spec=''${spec%%:/*}
                data=${disk}''${spec##*,}
                ;;
            rach2.boot=*,*) boot=${disk}''${word##*,} ;;
        esac
    done
    [ -n "$data" ] || fail "no rach2.rootimage=SPEC,N:/PATH on the line"
    ${pkgs.kmod}/bin/modprobe -d ${modules} -a virtio_pci virtio_blk ext4 loop ||
        fail "the modules do not load"
    i=0
    until [ -b "$data" ]; do
        i=$((i + 1))
        [ $i -le 100 ] || fail "no $data"
        sleep 0.1
    done
    [ -z "$boot" ] || ln -s "$boot" /dev/bootpart
    mount -t ext4 "$data" /data || fail "$data does not mount"
    mount -t ext4 -o loop "/data$image" /root || fail "/data$image does not mount"
    mkdir -p /root/lib/modules
    mount -t tmpfs -o mode=755 modules /root/lib/modules
    cp -rL ${modules}/lib/modules/${version} /root/lib/modules/ ||
        fail "the modules do not copy"
    mount -o remount,ro /root/lib/modules
    echo ${pkgs.kmod}/bin/modprobe > /proc/sys/kernel/modprobe
    mount --move /data /root/data
    mount --move /dev /root/dev
    mount --move /sys /root/sys
    mount --move /proc /root/proc
    mkdir -p /root/dev/pts /root/dev/shm
    mount -t devpts -o gid=3,mode=620,ptmxmode=666 devpts /root/dev/pts
    mount -t tmpfs -o mode=1777 shm /root/dev/shm
    exec switch_root /root /sbin/init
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
pkgs.runCommand "rach2-installed-linux-${version}" { } ''
  mkdir $out
  ln -s ${kernel}/bzImage $out/bzImage
  ln -s ${initrd}/initrd $out/initrd
  echo ${version} > $out/version
''
