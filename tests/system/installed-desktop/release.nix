# The programs that a release's checks use on the new system's trial boot and
# that the system itself does not have: trial.sh and guest.py with what
# trial.nix and check.nix give them, FFmpeg for the video engine, v4l2-ctl for
# the camera's native case and mkpasswd for the test account's password of the
# check. `nix-build tests/system/installed-desktop/release.nix`; the release
# copies its store paths beside the system's, selects none of them, and links
# the result at /run/rach2-checks for that boot alone (tools/flow/release.sh).
let
  pkgs = import (import ../../../nix/lock) { system = "x86_64-linux"; };
  scripts = pkgs.runCommandLocal "rach2-trial-scripts" { } ''
    mkdir -p $out/share/rach2-checks
    cp ${./trial.sh} $out/share/rach2-checks/trial.sh
    cp ${./guest.py} $out/share/rach2-checks/guest.py
  '';
in
pkgs.buildEnv {
  name = "rach2-release-checks";
  paths = [
    (pkgs.writeShellScriptBin "guest-python" ''
      export GI_TYPELIB_PATH=${pkgs.glib.out}/lib/girepository-1.0
      exec ${pkgs.python3.withPackages (p: [ p.pygobject3 ])}/bin/python3 "$@"
    '')
    pkgs.ffmpeg-headless
    pkgs.grim
    pkgs.libva-utils
    pkgs.mesa-demos
    pkgs.mkpasswd
    (pkgs.v4l-utils.override { withGUI = false; })
    pkgs.vulkan-tools
    pkgs.wtype
    scripts
  ];
  pathsToLink = [
    "/bin"
    "/share/rach2-checks"
  ];
}
