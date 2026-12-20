# What programs built for other distributions expect of the system: a loader
# at the usual path with the common libraries behind it, 32-bit graphics
# drivers, keymaps under /usr/share, FUSE's helper in /usr/bin by both of its
# names, and `rach2.apps`, the one interface through which a vendor's program
# is installed with its launcher and its menu entry.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  inherit (lib) mkOption types;

  # The libraries that programs for a desktop load by name, beside nix-ld's
  # own short list.
  desktopLibraries = with pkgs; [
    alsa-lib
    at-spi2-core
    cairo
    cups
    dbus
    expat
    fontconfig
    freetype
    fribidi
    gdk-pixbuf
    glib
    gtk3
    harfbuzz
    libdrm
    libgbm
    libGL
    libgpg-error
    libnotify
    libpulseaudio
    libsecret
    libx11
    libxcb
    libxcomposite
    libxcursor
    libxdamage
    libxext
    libxfixes
    libxi
    libxkbcommon
    libxkbfile
    libxrandr
    libxrender
    libxscrnsaver
    libxshmfence
    libxtst
    nspr
    nss
    pango
    pipewire
    vulkan-loader
    wayland
  ];

  # What a 32-bit program finds in its file system: the libraries of
  # sound, windows and graphics that NixOS's cache has for i686.
  i386Libraries =
    p: with p; [
      alsa-lib
      libdrm
      libGL
      libpulseaudio
      libx11
      libxcb
      libxext
      libxkbcommon
      vulkan-loader
      wayland
    ];

  app =
    { name, config, ... }:
    {
      options = {
        package = mkOption {
          type = types.package;
          description = "The vendor's build, unpacked as it comes, with nothing patched.";
        };
        program = mkOption {
          type = types.str;
          example = "Telegram/Telegram";
          description = "The program to run, as a path inside `package`.";
        };
        arguments = mkOption {
          type = types.listOf types.str;
          default = [ ];
          description = "Words put before the user's arguments.";
        };
        argv0 = mkOption {
          type = types.nullOr types.str;
          default = null;
          example = "telegram-desktop";
          description = ''
            The name the program is started under, its `argv[0]`, for a
            program that writes that name into the menu entries and handlers
            it makes. Null, the default, gives it the program's path.
          '';
        };
        environment = mkOption {
          type = types.attrsOf types.str;
          default = { };
          description = "Variables the launcher sets for the program.";
        };
        prepare = mkOption {
          type = types.lines;
          default = "";
          example = "rm -f \"$HOME/.config/example/broken.conf\"";
          description = ''
            Shell text the launcher runs as the user before it sets
            `environment` and starts the program: a repair of what the
            program left in the user's files and cannot repair itself. The
            program starts whatever its status.
          '';
        };
        locales = mkOption {
          type = types.listOf types.str;
          default = [ ];
          example = [
            "en_US.UTF-8"
            "ru_RU.UTF-8"
          ];
          description = ''
            A locale for each language of the program's menus, for a program
            that shows the language of LC_MESSAGES and reads no LANGUAGE: the
            launcher sets LC_MESSAGES to the first of these whose language
            LANGUAGE lists, in LANGUAGE's order, so that a session whose first
            language the program lacks gets its next one. Empty, the default,
            leaves LC_MESSAGES as it is.
          '';
        };
        libraries = mkOption {
          type = types.functionTo (types.listOf types.package);
          default = p: [ ];
          example = lib.literalExpression "p: [ p.libxaw p.libxmu ]";
          description = ''
            The libraries the program needs beyond the common set, from the
            package set given, which is the 32-bit one too for an `i386`
            program. Without `fhs` they join every program's through nix-ld.
          '';
        };
        fhs = mkOption {
          type = types.bool;
          default = config.i386 || config.opt != { };
          defaultText = "i386 || opt != { }";
          description = ''
            Run the program in a file system laid out as other distributions
            lay theirs out, /usr/lib and /lib64 with the common libraries and
            `libraries`, through bubblewrap, in place of nix-ld.
          '';
        };
        i386 = mkOption {
          type = types.bool;
          default = false;
          description = ''
            Give the program the 32-bit libraries too, in /lib32 and
            /usr/lib32 of its file system; this implies `fhs`.
          '';
        };
        opt = mkOption {
          type = types.attrsOf types.package;
          default = { };
          example = lib.literalExpression "{ proton = pkgs.example-proton; }";
          description = ''
            Trees that the program finds read-only at /opt/NAME of its file
            system, for a program that names its own path there. The program's
            /opt holds these alone, hiding the machine's. This implies `fhs`.
          '';
        };
        desktop = mkOption {
          type = types.nullOr (types.attrsOf types.anything);
          default = { };
          example = {
            desktopName = "Telegram";
            icon = "telegram";
            categories = [ "Network" ];
            mimeTypes = [ "x-scheme-handler/tg" ];
          };
          description = ''
            The menu entry, as `pkgs.makeDesktopItem` takes it; its `exec`
            runs the launcher, and its `name`, the entry's file, is the
            launcher's, unless given. Null makes none. A scheme handler in
            `mimeTypes` is how a browser hands a sign-in back.
          '';
        };
        pages = mkOption {
          type = types.listOf types.path;
          default = [ ];
          example = lib.literalExpression "[ ../../../man/man1/vlc.1 ]";
          description = ''
            Rach2's pages of the launcher, from `man/`, which its package
            installs under `share/man` in the section each file's name ends
            in, so that `man NAME` finds them where the program runs.
          '';
        };
        launcher = mkOption {
          type = types.package;
          readOnly = true;
          description = ''
            The launcher, `bin/NAME`, its pages and the menu entry, made from
            the rest. Its build fails when the launcher or a page is missing.
          '';
        };
      };

      config.launcher =
        let
          target = "${config.package}/${config.program}";
          run = lib.optionalString (config.argv0 != null) "-a ${lib.escapeShellArg config.argv0} "
            + lib.escapeShellArg target;
          words = lib.escapeShellArgs config.arguments;
          # One case for each locale: its language, alone or with a region.
          cases = lib.concatMapStringsSep "\n        " (
            locale:
            let
              language = lib.head (lib.splitString "_" (lib.head (lib.splitString "." locale)));
            in
            "${language} | ${language}_*) export LC_MESSAGES=${lib.escapeShellArg locale}; break ;;"
          ) config.locales;
          # GTK ends a program whose file dialog finds no settings schemas. A
          # program of NixOS's own names them in its wrapper; a vendor's gets
          # those of the GTK it runs with here, also when it is started by what
          # has no such wrapper around it, as the user's systemd.
          exports =
            ''
              export XDG_DATA_DIRS="''${XDG_DATA_DIRS:-/usr/local/share:/usr/share}:${pkgs.glib.getSchemaDataDirPath pkgs.gtk3}"
            ''
            + lib.concatStrings (
              lib.mapAttrsToList (k: v: "export ${k}=${lib.escapeShellArg v}\n") config.environment
            )
            + lib.optionalString (config.locales != [ ]) ''
              rest=''${LANGUAGE-}
              while [ -n "$rest" ]; do
                  case ''${rest%%:*} in
                      ${cases}
                  esac
                  case $rest in
                      *:*) rest=''${rest#*:} ;;
                      *) rest= ;;
                  esac
              done
            '';
          prepare = lib.optionalString (config.prepare != "") "${config.prepare}\n";
          direct = pkgs.writeShellScriptBin name ''
            ${prepare}${exports}exec ${run} ${words} "$@"
          '';
          # A program without `opt` gets no extraBwrapArgs at all, since even
          # an empty list would change its environment's derivation.
          fhs = pkgs.buildFHSEnv (
            {
              inherit name;
              targetPkgs = p: desktopLibraries;
              multiPkgs = p: lib.optionals config.i386 (i386Libraries p) ++ config.libraries p;
              multiArch = config.i386;
              profile = prepare + exports;
              runScript = pkgs.writeShellScript "${name}-run" ''
                exec ${run} ${words} "$@"
              '';
              # Java names the time zone by the text of the /etc/localtime
              # link after zoneinfo/, or else by the identical file under
              # /usr/share/zoneinfo, and takes GMT without either. nixpkgs
              # links the root's /etc/localtime to /.host-etc/localtime and
              # gives the root no /usr/share/zoneinfo, so the root gets the
              # system's link, into the system's /etc/zoneinfo that nixpkgs
              # links there too. This text runs before nixpkgs' bwrap script
              # links /etc's entries, and sets two of its arrays: the entries
              # it leaves out, and the links bwrap makes.
              extraPreBwrapCmds = ''
                zone=$(${pkgs.coreutils}/bin/readlink /etc/localtime) || zone=
                case $zone in
                    */zoneinfo/?*)
                        zone=''${zone##*/zoneinfo/}
                        if [[ -f /etc/zoneinfo/$zone ]]; then
                            etc_ignored+=(/etc/localtime)
                            symlinks+=(--symlink "/etc/zoneinfo/$zone" /etc/localtime)
                        fi
                        ;;
                esac
              '';
            }
            // lib.optionalAttrs (config.opt != { }) {
              extraBwrapArgs = [
                "--tmpfs"
                "/opt"
              ]
              ++ lib.concatLists (
                lib.mapAttrsToList (n: p: [
                  "--ro-bind"
                  "${p}"
                  "/opt/${n}"
                ]) config.opt
              );
            }
          );
          bin = if config.fhs then fhs else direct;
          item = pkgs.makeDesktopItem (
            {
              inherit name;
              exec = "${name} %U";
            }
            // config.desktop
          );
          install = page: ''
            install -Dm644 ${page} "$out/share/man/man${lib.last (lib.splitString "." (baseNameOf page))}/${baseNameOf page}"
          '';
        in
        pkgs.symlinkJoin {
          name = "${name}-launcher";
          paths = [ bin ] ++ lib.optional (config.desktop != null) item;
          postBuild = lib.concatMapStrings install config.pages + ''
            test -x "$out/bin/${name}"
          '';
        };
    };

  apps = lib.attrValues config.rach2.apps;
in
{
  options.rach2.apps = mkOption {
    type = types.attrsOf (types.submodule app);
    default = { };
    description = ''
      The vendors' programs, each by the name of its launcher. A module of
      `nix/apps/` sets one entry and nothing else of the system.
    '';
  };

  config = {
    # A program built for another distribution asks for
    # /lib64/ld-linux-x86-64.so.2, which nix-ld supplies.
    programs.nix-ld = {
      enable = true;
      libraries = desktopLibraries ++ lib.concatMap (a: lib.optionals (!a.fhs) (a.libraries pkgs)) apps;
    };

    # Mesa's 32-bit drivers, for a 32-bit program in its file system.
    hardware.graphics.enable32Bit = true;

    # An AppImage carries its own FUSE library, which runs the helper that
    # mounts the image. Prism's looks for it in /usr/bin alone, and opens it
    # for reading to see whether it is there; others run `fusermount` from
    # PATH. NixOS has `fusermount3` alone, in PATH, for users to execute but
    # not to read.
    programs.fuse.enable = true;
    security.wrappers = {
      fusermount3.permissions = "a+rx";
      fusermount = {
        inherit (config.security.wrappers.fusermount3)
          source
          owner
          group
          setuid
          permissions
          ;
      };
    };

    environment.systemPackages = map (a: a.launcher) apps;

    systemd.tmpfiles.settings.rach2-compat = {
      "/usr/bin/fusermount"."L+".argument = "${config.security.wrapperDir}/fusermount";
      "/usr/bin/fusermount3"."L+".argument = "${config.security.wrapperDir}/fusermount3";

      # A program that carries its own libxkbcommon looks for the keymaps where
      # its distribution keeps them: without them Telegram's build ends on a
      # null pointer as its window opens.
      "/usr/share/X11/xkb"."L+".argument = "${pkgs.xkeyboard-config}/share/X11/xkb";
    };
  };
}
