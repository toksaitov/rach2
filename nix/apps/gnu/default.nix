# Programs of the GNU root in the installed system's desktop: the root's
# partition read only at /run/rach2-gnu, where every account reaches it, and
# `rach2.gnu.program`, which makes the package of a program of that root for
# `rach2.apps`, a launcher that runs it there in bubblewrap. A module of
# nix/apps imports this file and sets one entry of `rach2.apps`.
{
  lib,
  pkgs,
  ...
}:
let
  # The GNU root's partition, the third of the first disk, by the kernel's name.
  partition = "/dev/disk0p3";
  root = "/run/rach2-gnu";

  run = pkgs.runCommand "rach2-gnu-run" { } ''
    install -Dm755 ${./run.sh} $out/libexec/rach2-gnu/run.sh
    substituteInPlace $out/libexec/rach2-gnu/run.sh \
      --replace-fail @bwrap@ ${pkgs.bubblewrap}/bin/bwrap \
      --replace-fail @coreutils@ ${pkgs.coreutils}/bin \
      --replace-fail @notify@ ${pkgs.libnotify}/bin/notify-send
    patchShebangs $out/libexec/rach2-gnu/run.sh
    ${pkgs.bash}/bin/bash -n $out/libexec/rach2-gnu/run.sh
  '';
in
{
  options.rach2.gnu.program = lib.mkOption {
    type = lib.types.functionTo (lib.types.functionTo lib.types.package);
    readOnly = true;
    description = ''
      A function of a name and a path in the GNU root, such as
      `"obs"` and `"/usr/bin/obs"`, that gives a package whose `bin/NAME`
      runs that program of the root, for the `package` of `rach2.apps`.
    '';
  };

  config = {
    rach2.gnu.program =
      name: program:
      pkgs.writeShellScriptBin name ''
        exec ${run}/libexec/rach2-gnu/run.sh ${lib.escapeShellArg program} "$@"
      '';

    # The kernel refuses a second mount of a partition, so a mount of it
    # that root or another unit made first is bound here.
    # A partition that holds no GNU root is left alone. Its unmount is lazy:
    # a service that starts meanwhile has a copy of the mount in its own
    # namespace, on which systemd opens a descriptor to make it read-only, and
    # a plain umount is refused as busy while one is open, as on Linux.
    systemd.services.rach2-gnu = {
      description = "The GNU root, read only, for its programs";
      wantedBy = [ "multi-user.target" ];
      unitConfig.ConditionPathExists = partition;
      path = [
        pkgs.coreutils
        pkgs.gnugrep
        pkgs.util-linux
      ];
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
      };
      script = ''
        install -d -m 0755 ${root}
        grep -q ' ${root} ' /proc/mounts && exit 0
        at=$(grep '^${partition} ' /proc/mounts | head -n 1 | cut -d ' ' -f 2)
        if [ -n "$at" ]; then
          mount --bind "$at" ${root} &&
            mount -o remount,bind,ro,nosuid,nodev ${root}
        else
          mount -t ext2 -o ro,nosuid,nodev ${partition} ${root}
        fi || {
          echo "rach2-gnu: ${partition}: not mounted" >&2
          exit 0
        }
        loader=${root}/lib64/ld-linux-x86-64.so.2
        if [ ! -d ${root}/usr/bin ] || { [ ! -e $loader ] && [ ! -L $loader ]; }; then
          echo "rach2-gnu: ${partition}: no GNU root; not mounted" >&2
          umount -l ${root}
        fi
      '';
    };
  };
}
