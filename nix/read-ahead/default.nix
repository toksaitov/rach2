# The reading ahead of the desktop's slowest programs to start: after a login,
# rach2-read-ahead reads the parts of their files that a start reads, by the
# lists of ./lists, while nothing else uses the disk. The Readme beside this
# file says how the lists are made; ../system/lenovo.nix turns it on.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  # The programs in the order they are read, each with whether the system has
  # it.
  programs = [
    {
      name = "firefox";
      has = config.programs.firefox.enable;
    }
    {
      name = "chromium";
      has = config.rach2.apps ? chromium;
    }
    {
      name = "code";
      has = config.rach2.apps ? code;
    }
    {
      name = "idea";
      has = config.rach2.apps ? idea;
    }
    {
      name = "steam";
      has = config.programs.steam.enable;
    }
    {
      name = "blender";
      has = config.rach2.apps ? blender;
    }
  ];
  names = map (p: p.name) (lib.filter (p: p.has) programs);

  reader = pkgs.runCommandCC "rach2-read-ahead" { } ''
    mkdir -p $out/bin
    $CC -O2 -Wall -Wextra -Werror -o $out/bin/rach2-read-ahead ${./read-ahead.c}
    install -Dm644 ${../../man/man8/rach2-read-ahead.8} $out/share/man/man8/rach2-read-ahead.8
  '';

  # A session over the remote desktop has a bus and a runtime directory of its
  # own, where systemctl finds no manager, so the account's are named.
  start = pkgs.writeShellScript "rach2-read-ahead-start" ''
    unset DBUS_SESSION_BUS_ADDRESS
    export XDG_RUNTIME_DIR=/run/user/$UID
    exec ${pkgs.systemd}/bin/systemctl --user --no-block start rach2-read-ahead.service
  '';

  # Every session of Xfce starts it, at the machine and over the remote desktop,
  # whose sessions reach no target of the account's manager.
  autostart = pkgs.makeDesktopItem {
    name = "rach2-read-ahead";
    desktopName = "Reading Ahead";
    comment = "Read the files of large programs into memory for their first start";
    exec = "${start}";
    icon = "drive-harddisk";
    onlyShowIn = [ "XFCE" ];
  };

  # Each list with the paths of this system's store.
  lists =
    pkgs.runCommand "rach2-read-ahead-lists"
      {
        nativeBuildInputs = [ pkgs.python3Minimal ];
        paths = pkgs.closureInfo {
          rootPaths = [
            config.system.path
            config.hardware.graphics.package
          ];
        };
      }
      ''
        mkdir $out
        python3 ${./lists.py} $paths/store-paths $out ${
          lib.concatMapStringsSep " " (name: "${./lists}/${name}") names
        }
      '';
in
{
  options.rach2.desktop.readAhead = lib.mkEnableOption ''
    the reading ahead, after a login, of the files that Firefox, Chromium,
    Visual Studio Code, IntelliJ IDEA, Steam and Blender read as they start,
    of those the system has. ../system/lenovo.nix sets it'';

  config = lib.mkIf (config.rach2.desktop.enable && config.rach2.desktop.readAhead && names != [ ]) {
    environment.systemPackages = [ reader ];

    environment.etc."xdg/autostart/rach2-read-ahead.desktop".source =
      "${autostart}/share/applications/rach2-read-ahead.desktop";

    systemd.tmpfiles.rules = [ "f /run/rach2-read-ahead.lock 0444 root root -" ];

    # A service of the account's manager, since it needs no right that the
    # account lacks. Rach2's disk queue keeps an I/O class and does not order
    # by it, so the program itself gives way to others' reads.
    systemd.user.services.rach2-read-ahead = {
      description = "Reading ahead of the programs' files";
      documentation = [ "man:rach2-read-ahead(8)" ];
      serviceConfig = {
        ExecStart = "${reader}/bin/rach2-read-ahead ${
          lib.concatMapStringsSep " " (name: "${lists}/${name}") names
        }";
        CPUSchedulingPolicy = "idle";
        IOSchedulingClass = "idle";
        Environment = "RACH2_READ_AHEAD_LOCK=1";
        RuntimeMaxSec = "2min";
        TimeoutStopSec = "5s";
      };
    };
  };
}
