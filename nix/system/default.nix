# The system Rach2 starts, as NixOS builds it from the pinned nixpkgs:
# `nix-build nix/system -A toplevel`. `modules` adds more of it.
{
  modules ? [ ],
}:
let
  nixpkgs = import ../lock;
  lib = import "${nixpkgs}/lib";
  rdp = import ../rdp-server/sources.nix lib;
  tree = lib.fileset.toSource {
    root = ../..;
    fileset = lib.fileset.unions [
      # A check run in the clone leaves Python's cache beside its script, which
      # would give the same commit another store path.
      (lib.fileset.difference ../. (lib.fileset.fileFilter (file: file.hasExt "pyc") ../.))
      (lib.fileset.maybeMissing ../../krffs/authorized_keys)
      (lib.fileset.maybeMissing ../../krffs/machine_authorized_keys)
      (lib.fileset.maybeMissing ../../krffs/shadow)
      (lib.fileset.maybeMissing ../../krffs/test_authorized_keys)
      ../../man/man1/0ad.1
      ../../man/man1/agy.1
      ../../man/man1/blender.1
      ../../man/man1/chatgpt.1
      ../../man/man1/chromium.1
      ../../man/man1/claude-desktop.1
      ../../man/man1/claude.1
      ../../man/man1/clion.1
      ../../man/man1/code.1
      ../../man/man1/codex.1
      ../../man/man1/gh.1
      ../../man/man1/git-lfs.1
      ../../man/man1/git.1
      ../../man/man1/glmark2-wayland.1
      ../../man/man1/htop.1
      ../../man/man1/idea.1
      ../../man/man1/libreoffice.1
      ../../man/man1/muse.1
      ../../man/man1/obs.1
      ../../man/man1/opencode.1
      ../../man/man1/prism-appimage.1
      ../../man/man1/prismlauncher.1
      ../../man/man1/rach2-disk-notice.1
      ../../man/man1/rach2-game.1
      ../../man/man1/rach2-labwc-settings.1
      ../../man/man1/rach2-language.1
      ../../man/man1/rach2-profile.1
      ../../man/man1/rider.1
      ../../man/man1/slack.1
      ../../man/man1/supertuxkart.1
      ../../man/man1/tailscale.1
      ../../man/man1/telegram-desktop.1
      ../../man/man1/unityhub.1
      ../../man/man1/vkcube.1
      ../../man/man1/vlc.1
      ../../man/man1/with-java25.1
      ../../man/man1/with-java8.1
      ../../man/man1/zoom.1
      ../../man/man7/packages.7
      ../../man/man8/bootctl.8
      ../../man/man8/nix-init.8
      ../../man/man8/rach2-containers.8
      ../../man/man8/rach2-generation.8
      ../../man/man8/rach2-read-ahead.8
      ../../man/man8/tailscaled.8
      ../../rach2/sys/bootline.h
      ../../rach2/sys/fs/extsuper.h
      ../../tests/fixtures/user-test
      ../../tests/system/rdp/clients/blender.nix
      ../../tests/system/rdp/clients/lock.nix
      ../../tests/system/rdp/clients/memory.nix
      ../../tests/system/rdp/clients/xfce.nix
      ../../tests/system/installed-desktop/check.nix
      ../../tests/system/installed-desktop/everyday.nix
      ../../tests/system/installed-desktop/trial.nix
      (lib.fileset.fileFilter (file: file.hasExt "nix") ../../tests/system/lenovo-visit)
      ../../tools/nix/space.sh
      ../../utils
      ../../vendor/e2fsprogs/patches
      ../../vendor/gnu/desktop
      ../../vendor/gnu/desktops/xfce
      ../../vendor/gnu/apps/root/etc/skel/.config/zoomus.conf
      ../../vendor/gnu/games/crysis-installers.sha256
      ../../vendor/gnu/games/crysis.sh
      ../../vendor/gnu/games/game.sha256
      ../../vendor/gnu/games/rach2-game.sh
      ../../vendor/gnu/proton/dinput-shutdown.patch
      ../../vendor/gnu/proton/prepare_dinput.py
      ../../vendor/gnu/proton/sources.txt
      ../../vendor/gnu/proton/wined3d-constant-table.patch
      ../../vendor/gnu/proton/wined3d-depth-range.patch
      ../../vendor/gnu/sources-extra.txt
      ../../vendor/tailscale/LICENSE
      ../../vendor/tailscale/PATENTS
      ../../vendor/tailscale/third-party.txt
      rdp.pins
      rdp.freerdp
      rdp.server
    ];
  };
  modulePath =
    module:
    let
      root = toString ../.. + "/";
      path = toString module;
      archived = "${tree}/${lib.removePrefix root path}";
    in
    if lib.hasPrefix root path && builtins.pathExists archived then archived else "${module}";
  quoteModule = module: builtins.replaceStrings [ "\${" ] [ "\\\${" ] (builtins.toJSON (modulePath module));
  release = builtins.toFile "release.nix" (
    "# The modules this system was installed with. Each release replaces this file.\n"
    + "{\n  imports = [\n"
    + lib.concatMapStrings (module: "    ${quoteModule module}\n") modules
    + "  ];\n}\n"
  );
in
# Programmatic generations can use module functions that have no source path.
if lib.all builtins.isPath modules then
  import "${tree}/nix/system/installed.nix" { inherit nixpkgs release tree; }
else
  import ./eval.nix { inherit nixpkgs modules; }
