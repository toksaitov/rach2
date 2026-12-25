# A small Linux for the user test's USB disks: Linux's kernel with BusyBox and
# e2fsprogs in memory, from the pinned nixpkgs. `nix-build` gives a directory
# with bzImage and initrd, which ../ext4.sh starts in QEMU. init beside this
# file does the one job that the kernel's line names, and switches off.
let
  pkgs = import (import ../../../../nix/lock) { system = "x86_64-linux"; };
  modules = pkgs.makeModulesClosure {
    kernel = pkgs.linux.modules or pkgs.linux;
    firmware = pkgs.emptyDirectory;
    rootModules = [
      "virtio_pci"
      "virtio_blk"
      "ext2"
      "ext4"
    ];
  };
  # What Linux copies onto the disks, beside the files that init makes.
  files = pkgs.runCommand "user-test-files" { } ''
    mkdir -p "$out/Photos" "$out/Документы"
    cp ${../../../../.github/media/desktop.png} $out/Photos/desktop.png
    cp ${../../../../.github/media/crysis.jpg} $out/Photos/crysis.jpg
    cp ${../../../../.github/media/doom.png} $out/Photos/doom.png
    cp ${../note.txt} "$out/A letter.txt"
    cp ${../text.utf8} "$out/Документы/Отчёт.txt"
  '';
  init = pkgs.writeScript "init" ''
    #!${pkgs.busybox}/bin/sh
    export PATH=${pkgs.kmod}/bin:${pkgs.e2fsprogs.bin}/bin:${pkgs.busybox}/bin
    MODULES=${modules}
    FILES=${files}
    ${builtins.readFile ./init.sh}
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
pkgs.runCommand "user-test-linux" { } ''
  mkdir $out
  ln -s ${pkgs.linux}/bzImage $out/bzImage
  ln -s ${initrd}/initrd $out/initrd
''
