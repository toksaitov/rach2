# The desktop of the installed system: Xfce 4.20 on the labwc Wayland
# compositor, as the GNU root has it, with D-Bus, PipeWire, WirePlumber, the
# portals and a login window. Rach2 has no virtual terminals, which every
# display manager of NixOS needs, so the login is this module's own: a
# greeter on seat0 and a service of root's that checks its password.
{
  config,
  options,
  lib,
  pkgs,
  ...
}:
let
  cfg = config.rach2.desktop;

  # The GNU root's Xfce, whose defaults this desktop shares.
  gnuXfce = ../../vendor/gnu/desktops/xfce;
  gnuDesktop = ../../vendor/gnu/desktop/root;
  defaults = "${gnuXfce}/root/etc/xdg/rach2-xfce";

  python = pkgs.python3.withPackages (ps: [
    ps.pygobject3
    ps.python-pam
  ]);
  # The libraries the login window's GTK reaches through introspection.
  typelibs = lib.makeSearchPath "lib/girepository-1.0" (
    map lib.getLib [
      pkgs.at-spi2-core
      pkgs.gdk-pixbuf
      pkgs.glib
      pkgs.gobject-introspection
      pkgs.gtk3
      pkgs.harfbuzz
      pkgs.pango
    ]
  );

  # The six wallpapers of the GNU root and the links Xfce's selector lists.
  wallpapers = pkgs.runCommand "rach2-wallpapers" { } ''
    mkdir -p $out/share/backgrounds/xfce
    cp -r ${gnuDesktop + "/usr/share/backgrounds/rach2"} $out/share/backgrounds/rach2
    cp -P ${gnuDesktop + "/usr/share/backgrounds/xfce"}/rach2-*.jpg $out/share/backgrounds/xfce/
    for picture in $out/share/backgrounds/xfce/rach2-*.jpg; do
        test -f "$picture"
    done
  '';

  # The theme Rach2: Greybird's dark theme with its blue turned to the
  # wallpapers' terracotta, made by the GNU root's own script in a tree laid
  # out as that root, and labwc's frames of the same colours.
  theme = pkgs.runCommand "rach2-theme" { nativeBuildInputs = [ pkgs.python3 ]; } ''
    tree=$TMPDIR/tree
    mkdir -p $tree/usr/bin $tree/usr/share/themes
    touch $tree/usr/bin/xfce4-session
    cp -r ${pkgs.greybird}/share/themes/Greybird-dark $tree/usr/share/themes/
    chmod -R u+w $tree
    sh ${gnuXfce + "/install.sh"} $tree
    mkdir -p $out/share/themes
    cp -r $tree/usr/share/themes/Rach2 $out/share/themes/
    cp -r ${gnuXfce + "/root/usr/share/themes/Rach2"}/. $out/share/themes/Rach2/

    # The icon theme Rach2: Adwaita, and the full-colour icons that Adwaita
    # moved to AdwaitaLegacy, such as the menu's categories. GTK looks for
    # every name of an icon, its symbolic one too, in each theme of the chain
    # in turn, so for a name that Adwaita keeps only as symbolic it finds
    # Adwaita's before AdwaitaLegacy's; the menu and Thunar's side pane draw
    # such an icon as it is, dark on the dark theme. So Rach2 holds itself
    # AdwaitaLegacy's icon of each name that Adwaita has no colour icon for.
    adwaita=${pkgs.adwaita-icon-theme}/share/icons/Adwaita
    legacy=${pkgs.adwaita-icon-theme-legacy}/share/icons/AdwaitaLegacy
    icons=$out/share/icons/Rach2
    find $adwaita \( -name '*.png' -o -name '*.svg' \) ! -name '*-symbolic.*' |
        sed 's|.*/||; s|\.[^.]*$||' | sort -u > $TMPDIR/colour
    # The directories that AdwaitaLegacy's index names; GTK skips the rest.
    for dir in $(sed -n 's/^Directories=//p' $legacy/index.theme | tr , ' '); do
        for f in $legacy/$dir/*.png; do
            n=''${f##*/}
            [ -e "$f" ] || continue
            grep -qxF "''${n%.png}" $TMPDIR/colour && continue
            mkdir -p $icons/$dir
            ln -s $f $icons/$dir/
        done
    done
    test -e $icons/32x32/legacy/preferences-desktop-locale.png
    test ! -e $icons/32x32/places/user-home.png
    dirs=$(cd $icons && find . -mindepth 2 -type d | sed 's|^\./||' | sort | paste -sd, -)
    {
        printf '%s\n' '[Icon Theme]' 'Name=Rach2' \
            'Comment=Adwaita with its legacy full-colour icons' \
            'Inherits=Adwaita,AdwaitaLegacy,hicolor' "Directories=$dirs" ""
        # The sections of AdwaitaLegacy's directories, which name their sizes.
        awk '/^\[/ { p = $0 != "[Icon Theme]" } p' $legacy/index.theme
    } > $icons/index.theme
  '';

  # The library of the desktop's menus, which watches the links to the
  # programs' entries, so that a program installed or removed while a session
  # is open comes into its menus or goes; garcon-links.patch says why. The
  # panel loads the Whisker Menu in its own process, where the library of one
  # name is loaded once, so each package that uses it there gets this one, and
  # so does xfdesktop, for the menu of the desktop's background.
  garcon = pkgs.garcon.overrideAttrs (old: {
    pname = "rach2-garcon";
    patches = (old.patches or [ ]) ++ [ ./garcon-links.patch ];
  });
  # xfdesktop draws its own default, Xfce's picture, on a display or a workspace
  # that has no wallpaper set, so that default is Rach2's.
  xfdesktop = (pkgs.xfdesktop.override { inherit garcon; }).overrideAttrs (old: {
    pname = "rach2-xfdesktop";
    configureFlags = (old.configureFlags or [ ]) ++ [
      "--with-default-backdrop-filename=/usr/share/backgrounds/rach2/6-hills.jpg"
    ];
  });
  whiskerMenu =
    (pkgs.xfce4-whiskermenu-plugin.override {
      inherit garcon;
      xfce4-panel = xfcePanel;
    }).overrideAttrs
      (old: {
        pname = "rach2-xfce4-whiskermenu-plugin";
        patches = (old.patches or [ ]) ++ [ ./whisker-icons.patch ];
      });

  # The Wayland panel leaves the keyboard with the active window, restarts
  # in its own process once it has let go of its name on the bus, escapes
  # the window titles of its menus, and gives a tray icon's program the token
  # that lets it raise its window; the patches say why.
  # Its package replaces NixOS's panel and provides the panel's library
  # to its plugins. The cache serves this build under its own name.
  xfcePanel = (pkgs.xfce4-panel.override { inherit garcon; }).overrideAttrs (old: {
    pname = "rach2-xfce4-panel";
    patches = (old.patches or [ ]) ++ [
      ./panel-keyboard.patch
      ./panel-launcher-translations.patch
      ./panel-restart.patch
      ./panel-markup.patch
      ./panel-tray-activation.patch
    ];
  });
  # Xfce's screenshot program, which captures the active window under
  # Wayland too, as screenshooter-window.patch says. Its panel plugin is
  # built against the patched panel's library, as the Whisker Menu is.
  screenshooter =
    (pkgs.xfce4-screenshooter.override { xfce4-panel = xfcePanel; }).overrideAttrs
      (old: {
        pname = "rach2-xfce4-screenshooter";
        patches = (old.patches or [ ]) ++ [ ./screenshooter-window.patch ];
      });
  pulsePlugin = pkgs.xfce4-pulseaudio-plugin.overrideAttrs (old: {
    pname = "rach2-xfce4-pulseaudio-plugin";
    patches = (old.patches or [ ]) ++ [ ./panel-rdp-playback.patch ];
  });
  # The power manager, whose panel plugin shows the battery: the panel loads
  # it in its own process, so it is built against the patched panel's library.
  # Under Wayland the plugin is the power manager's only icon.
  powerManager = (pkgs.xfce4-power-manager.override { xfce4-panel = xfcePanel; }).overrideAttrs {
    pname = "rach2-xfce4-power-manager";
  };
  # Clipman, whose plugin keeps the clipboard's history, and the notification
  # daemon, whose plugin shows the notifications it held and switches Do Not
  # Disturb, are built against the patched panel's library for the same
  # reason.
  clipman = (pkgs.xfce4-clipman-plugin.override { xfce4-panel = xfcePanel; }).overrideAttrs {
    pname = "rach2-xfce4-clipman-plugin";
  };
  notifyd = (pkgs.xfce4-notifyd.override { xfce4-panel = xfcePanel; }).overrideAttrs {
    pname = "rach2-xfce4-notifyd";
  };

  # The panel's mark of the keyboard layout in use, which a click moves to the
  # next; keyboard.c says from whom it learns the layout. It runs in the
  # patched panel's process, against whose library it is built.
  keyboardMark =
    pkgs.runCommandCC "rach2-xfce4-keyboard-plugin"
      {
        nativeBuildInputs = [ pkgs.pkg-config ];
        buildInputs = [
          xfcePanel
          pkgs.gtk3
          pkgs.wayland
        ];
      }
      ''
        plugins=$out/lib/xfce4/panel/plugins
        mkdir -p $plugins $out/share/xfce4/panel/plugins
        $CC -shared -fPIC -O2 -Wall -Wextra -Werror -o $plugins/librach2-keyboard.so \
            ${./keyboard.c} \
            $(pkg-config --cflags --libs libxfce4panel-2.0 gtk+-wayland-3.0 wayland-client)
        cp ${./rach2-keyboard.desktop} $out/share/xfce4/panel/plugins/rach2-keyboard.desktop
      '';

  # labwc that moves its keyboards to the next layout on SIGUSR1, which the
  # panel's mark sends at the machine, gives a program it starts no
  # protection from the OOM killer, and sends relative motion for an absolute
  # pointer, the remote desktop's and a tablet's, which a program that locks
  # the pointer reads, on a wlroots that brings back an output without a
  # fixed mode, shows an X11 window whose picture came before its pairing and
  # leaves no X11 event in xcb's queue, and starts its programs without a copy
  # of its memory map; the patches say why. It takes the place of NixOS's
  # everywhere, the remote desktop's and the login window's too. wlroots
  # 0.20.3 needs wlroots-queued-events.patch alone.
  # xfce4-session, which also takes NixOS's place everywhere, gives the
  # programs it starts no protection either, and Mousepad, the text editor,
  # leaves a file as it was when a save fails, as on a full disk.
  labwcPatched = final: prev: {
    labwc = (prev.labwc.override {
      wlroots_0_20 = prev.wlroots_0_20.overrideAttrs (old: {
        patches = (old.patches or [ ]) ++ [
          ./wlroots-mode-clients.patch
          ./wlroots-first-buffer.patch
          ./wlroots-queued-events.patch
        ];
      });
    }).overrideAttrs (old: {
      pname = "rach2-labwc";
      patches = (old.patches or [ ]) ++ [
        ./labwc-layout.patch
        ./labwc-oom.patch
        ./labwc-absolute.patch
        ./labwc-vfork.patch
      ];
    });
    xfce4-session = prev.xfce4-session.overrideAttrs (old: {
      pname = "rach2-xfce4-session";
      patches = (old.patches or [ ]) ++ [ ./session-oom.patch ];
    });
    mousepad = prev.mousepad.overrideAttrs (old: {
      pname = "rach2-mousepad";
      patches = (old.patches or [ ]) ++ [ ./mousepad-failed-save.patch ];
    });
  };

  # The GNU root's panel with the keyboard's mark between the volume and the
  # clock, in the place of the root's Wi-Fi button, and with the user menu's
  # Switch User hidden, since no display manager serves it. With `clipboard`
  # Clipman's plugin comes right before the tray, as plugin 23; with `battery`
  # the power manager's plugin right after the volume, as plugin 22; and with
  # `notifications` the notification plugin right after those, as plugin 24.
  # The network's icon, where the system has it, is in the tray, which every
  # panel has before the volume. The menu's items are the actions plugin's
  # defaults of Xfce 4.20, in their order.
  actions = lib.concatMapStrings (item: ''\n        <value type="string" value="${item}"/>'') [
    "+lock-screen"
    "-switch-user"
    "+separator"
    # Hidden where rach2.desktop.sleep is off.
    (if cfg.sleep then "+suspend" else "-suspend")
    "-hibernate"
    "-hybrid-sleep"
    "-separator"
    "+shutdown"
    "-restart"
    "+separator"
    "+logout"
  ];
  # The step of panelWith that puts plugin `id` of `type` on panel-1 right
  # before or after plugin `next`, as `place` says, and fails unless it is.
  panelPut =
    {
      id,
      type,
      place,
      next,
    }:
    let
      line = n: ''<value type="int" value="${toString n}"/>'';
      pair = if place == "after" then [ next id ] else [ id next ];
    in
    ''
      sed -e 's|^        ${line next}$|${
        if place == "after" then "&\\n        ${line id}" else "        ${line id}\\n&"
      }|' \
          -e 's|^    <property name="plugin-19" type="string" value="pulseaudio"/>$|&\n    <property name="plugin-${toString id}" type="string" value="${type}"/>|' \
          panel.xml > next.xml
      mv next.xml panel.xml
      grep -A 1 '${line (lib.head pair)}' panel.xml | grep -q '${line (lib.last pair)}'
      grep -q '<property name="plugin-${toString id}" type="string" value="${type}"/>' panel.xml
    '';
  panelWith =
    {
      battery,
      clipboard,
      notifications,
    }:
    pkgs.runCommand "rach2-xfce-panel.xml" { } (
      ''
        sed -e '/<property name="plugin-20"/,/^    <\/property>/c\    <property name="plugin-20" type="string" value="rach2-keyboard"/>' \
            -e 's|^\(    <property name="plugin-10" type="string" value="actions"\)/>$|\1>\n      <property name="items" type="array">${actions}\n      </property>\n    </property>|' \
            ${defaults + "/xfce4/panel/default.xml"} > panel.xml
        if grep -q 'rach2-wifi' panel.xml; then exit 1; fi
        grep -q '<value type="int" value="20"/>' panel.xml
        grep -q '<property name="plugin-20" type="string" value="rach2-keyboard"/>' panel.xml
      ''
      + lib.optionalString clipboard (panelPut {
        id = 23;
        type = "xfce4-clipman-plugin";
        place = "before";
        next = 6;
      })
      + lib.optionalString battery (panelPut {
        id = 22;
        type = "power-manager-plugin";
        place = "after";
        next = 19;
      })
      + lib.optionalString notifications (panelPut {
        id = 24;
        type = "notification-plugin";
        place = "after";
        next = if battery then 22 else 19;
      })
      + ''
        cp panel.xml $out
        for plugin in ${
          lib.escapeShellArgs (
            lib.optional (!clipboard) "xfce4-clipman-plugin"
            ++ lib.optional (!battery) "power-manager-plugin"
            ++ lib.optional (!notifications) "notification-plugin"
          )
        }; do
            if grep -q "value=\"$plugin\"" $out; then exit 1; fi
        done
        grep -q '"-switch-user"' $out
      ''
    );

  # The GNU root's labwc settings with the four workspaces named by their
  # numbers, which the panel's pager shows on its buttons: the names labwc
  # gives, Workspace 1 to Workspace 4, leave the panel no room at 1366x768.
  # The volume and brightness keys keep labwc's own bindings, which run pactl
  # and brightnessctl, but for the step down in brightness, which stops at a
  # twentieth of the maximum, as the GNU root's acpid action does, since
  # labwc's reaches 0 and turns the panel off. Print, Alt+Print and
  # Shift+Print run xfce4-screenshooter for the whole screen, the active window
  # and a region, as Xfce's keyboard shortcuts do under X11, which labwc does
  # not read. For keyboards with no Print key, Super+Shift+S takes a region,
  # as on Windows, and Super+Shift+3 and 4 the screen and a region, as on
  # macOS. labwc finds a key of the remote desktop's virtual keyboard by the
  # symbol of the layout in use alone, so S is bound by its Russian and
  # Kyrgyz symbol too; the digits are the same in every layout the system
  # offers. The GNU root's own rc.xml and this one without the step down,
  # without the screenshot keys or with Print's alone count among the former
  # defaults, so a home that an earlier generation gave any of them takes this
  # one. A change of the GNU root's rc.xml lists the digest of this one in its
  # rc.xml.former too.
  labwcConfig = pkgs.runCommand "rach2-xfce-labwc" { } ''
    mkdir -p $out
    sed 's|^  <desktops number="4"/>$|  <desktops number="4">\n    <names>\n      <name>1</name>\n      <name>2</name>\n      <name>3</name>\n      <name>4</name>\n    </names>\n  </desktops>|' \
        ${defaults + "/labwc/rc.xml"} > named.xml
    grep -q '^      <name>4</name>$' named.xml
    sed 's|^  </keyboard>$|    <keybind key="XF86MonBrightnessDown">\n      <action name="Execute" command="sh -c '"'"'brightnessctl --min-value=$(($(brightnessctl max) / 20)) set 10%-'"'"'"/>\n    </keybind>\n  </keyboard>|' \
        named.xml > bright.xml
    grep -q 'brightnessctl --min-value' bright.xml
    sed 's|^  </keyboard>$|    <keybind key="Print">\n      <action name="Execute" command="xfce4-screenshooter -f"/>\n    </keybind>\n    <keybind key="A-Print">\n      <action name="Execute" command="xfce4-screenshooter -w"/>\n    </keybind>\n    <keybind key="S-Print">\n      <action name="Execute" command="xfce4-screenshooter -r"/>\n    </keybind>\n  </keyboard>|' \
        bright.xml > print.xml
    grep -q 'xfce4-screenshooter -r' print.xml
    sed 's|^  </keyboard>$|    <keybind key="W-S-s">\n      <action name="Execute" command="xfce4-screenshooter -r"/>\n    </keybind>\n    <keybind key="W-S-Cyrillic_yeru">\n      <action name="Execute" command="xfce4-screenshooter -r"/>\n    </keybind>\n    <keybind key="W-S-3">\n      <action name="Execute" command="xfce4-screenshooter -f"/>\n    </keybind>\n    <keybind key="W-S-4">\n      <action name="Execute" command="xfce4-screenshooter -r"/>\n    </keybind>\n  </keyboard>|' \
        print.xml > $out/rc.xml
    grep -q 'key="W-S-4"' $out/rc.xml
    {
        cat ${defaults + "/labwc/rc.xml.former"}
        sum=$(sha256sum < ${defaults + "/labwc/rc.xml"})
        echo "''${sum%% *} the GNU root's, with labwc's names of the workspaces"
        sum=$(sha256sum < named.xml)
        echo "''${sum%% *} the system's, with labwc's step down in brightness"
        sum=$(sha256sum < bright.xml)
        echo "''${sum%% *} the system's, with no screenshot keys"
        sum=$(sha256sum < print.xml)
        echo "''${sum%% *} the system's, with Print's screenshot keys alone"
    } > $out/rc.xml.former
  '';

  # pactl alone, for labwc's bindings of the volume keys, which reach
  # PipeWire's PulseAudio server at the machine and the private one over the
  # remote desktop. PulseAudio's whole package would also start its own server
  # at each login, by its entry in /etc/xdg/autostart.
  pactl = pkgs.runCommand "rach2-pactl" { } ''
    mkdir -p $out/bin $out/share/man/man1
    ln -s ${pkgs.pulseaudio}/bin/pactl $out/bin/pactl
    ln -s ${pkgs.pulseaudio}/share/man/man1/pactl.1.gz $out/share/man/man1/pactl.1.gz
  '';

  # What comes first in the session's XDG_DATA_DIRS: menu entries marked
  # hidden, each of which takes the place of a package's by its id. The
  # system has no mail reader. Xfce's settings of the keyboard, the mouse and
  # accessibility work on X11 alone and open nothing in this Wayland session.
  # Foot's client needs its server, which has no window of its own. Clipman's
  # Clipboard Manager is its icon for an X11 tray, which ends at once under
  # Wayland; its panel plugin serves here.
  hidden = [
    "foot-server"
    "footclient"
    "xfce-keyboard-settings"
    "xfce-mouse-settings"
    "xfce4-accessibility-settings"
  ]
  ++ lib.optional cfg.clipboard "xfce4-clipman";
  data = pkgs.runCommand "rach2-xfce-data" { } ''
    mkdir -p $out/share/applications
    cp ${gnuDesktop + "/usr/share/rach2-desktop/applications/xfce4-mail-reader.desktop"} \
        $out/share/applications/xfce4-mail-reader.desktop
    for id in ${lib.escapeShellArgs hidden}; do
        printf '%s\n' '[Desktop Entry]' 'Type=Application' "Name=$id" 'Exec=false' \
            'Hidden=true' > $out/share/applications/$id.desktop
    done
  '';
  # The Settings Manager's wrapper puts xfce4-settings' own entries before
  # the session's, so it lists them all; it takes this menu, its own less
  # the hidden entries in each of its submenus, from XDG_CONFIG_DIRS first.
  settingsMenu =
    let
      files = lib.concatMapStrings (id: "<Filename>${id}.desktop</Filename>") hidden;
    in
    pkgs.runCommand "xfce-settings-manager.menu" { } ''
      sed 's|</Menu>|<Exclude>${files}</Exclude></Menu>|' \
          ${pkgs.xfce4-settings}/etc/xdg/menus/xfce-settings-manager.menu > $out
      test "$(grep -c '<Exclude><Filename>' $out)" = "$(grep -c '<Menu>' $out)"
    '';

  launcher = pkgs.writeShellScript "rach2-xfce" ''
    export XDG_DATA_DIRS="${data}/share:/usr/share''${XDG_DATA_DIRS:+:$XDG_DATA_DIRS}"
    exec ${pkgs.runtimeShell} ${./rach2-xfce} "$@"
  '';

  # The step of every Xfce session, at the machine and over the remote
  # desktop, that marks a dark theme as dark for the portals.
  darkScheme = pkgs.writeShellScript "rach2-dark-scheme" ''
    exec ${pkgs.runtimeShell} ${./dark-scheme}
  '';
  # And the one that puts the keyboard's mark on a panel made without it.
  keyboardStep = pkgs.writeShellScript "rach2-keyboard-mark" ''
    exec ${pkgs.runtimeShell} ${./keyboard-mark}
  '';
  # And the one of a session at the machine that puts the network's, the
  # battery's, the clipboard's and the notifications' items there.
  items =
    lib.optional cfg.networkTray "network"
    ++ lib.optional cfg.battery "battery"
    ++ lib.optional cfg.clipboard "clipboard"
    ++ lib.optional cfg.notifications "notifications";
  itemsStep = pkgs.writeShellScript "rach2-panel-items" ''
    exec ${pkgs.runtimeShell} ${./panel-items} ${lib.escapeShellArgs items}
  '';
  # What xfce4-session starts in the panel's place in every session, which
  # starts the panel again when it dies.
  panelKeeper = pkgs.writeShellScript "rach2-panel-keeper" ''
    exec ${pkgs.runtimeShell} ${./panel-keeper}
  '';
  # Lines of the settings where rach2.desktop.sleep is off, each followed by
  # the indent of the line after it: the logout dialog's buttons of sleep
  # states hidden, and Power Manager's idle action.
  hiddenSleep = lib.concatMapStrings (line: "${line}\n  ") (
    lib.optionals (!cfg.sleep) [
      ''<property name="shutdown" type="empty">''
      "  <property name=\"ShowSuspend\" type=\"bool\" value=\"false\"/>"
      "  <property name=\"ShowHibernate\" type=\"bool\" value=\"false\"/>"
      "  <property name=\"ShowHybridSleep\" type=\"bool\" value=\"false\"/>"
      ''</property>''
    ]
  );
  idleShutdown = lib.concatMapStrings (
    power: "  <property name=\"inactivity-sleep-mode-on-${power}\" type=\"uint\" value=\"4\"/>\n  "
  ) (lib.optionals (!cfg.sleep) [ "ac" "battery" ]);
  # xfce4-session's settings, which replace the command of the failsafe
  # session's Client1 under Wayland. The build fails unless that client of
  # xfce4-session's own is the panel.
  sessionSettings = pkgs.runCommand "rach2-xfce4-session.xml" { } ''
    sed -n '/name="FailsafeWayland"/,/name="Client2_Command"/p' \
        ${pkgs.xfce4-session}/etc/xdg/xfce4/xfconf/xfce-perchannel-xml/xfce4-session.xml |
        grep -A1 'name="Client1_Command"' | grep -q 'value="xfce4-panel"'
    cat > $out << 'EOF'
    <?xml version="1.0" encoding="UTF-8"?>
    <!-- A logout runs nothing
         of Xfce's own, whose default has the session's programs killed
         together, the compositor among them, before rach2-xfce has stopped
         the portals. The failsafe session under Wayland, which every session
         runs, starts the panel through panel-keeper, which starts it again
         when it dies, as xfce4-session does under X11 alone. The logout
         dialog shows no sleep state where rach2.desktop.sleep is off. -->
    <channel name="xfce4-session" version="1.0">
      <property name="general" type="empty">
        <property name="WaylandLogoutCommand" type="string" value="true"/>
        ${lib.optionalString (!(cfg.screensaver or false)) ''<property name="LockCommand" type="string" value="swaylock -f -c 121729"/>''}
      </property>
      ${hiddenSleep}<property name="sessions" type="empty">
        <property name="FailsafeWayland" type="empty">
          <property name="Client1_Command" type="array">
            <value type="string" value="/etc/xdg/rach2-xfce/panel-keeper"/>
          </property>
        </property>
      </property>
    </channel>
    EOF
  '';

  # Labwc for the login window: one client, no menu, no key that starts a
  # program, and the desktop's theme and cursor.
  greeterConfig = pkgs.runCommand "rach2-greeter-labwc" { } ''
    mkdir -p $out
    cp ${gnuDesktop + "/etc/xdg/rach2-greeter/rc.xml"} $out/rc.xml
    cp ${gnuDesktop + "/etc/xdg/rach2-greeter/environment"} $out/environment
  '';
  greeter = pkgs.writeShellScript "rach2-greeter" ''
    export GI_TYPELIB_PATH=${typelibs}
    export PYTHONPATH=${gnuDesktop + "/usr/lib/rach2"}
    export RACH2_GREETER_BACKGROUND=${wallpapers}/share/backgrounds/rach2/4-night.jpg
    exec ${python}/bin/python3 ${./greeter.py}
  '';

  # The players of a video or a sound: VLC where its module is added, and
  # else mpv, the first that is installed being taken.
  players = [
    "vlc.desktop"
    "mpv.desktop"
  ];
  editor = "org.xfce.mousepad.desktop";

  # What pam_systemd reads to make a graphical session on seat0, with no
  # virtual terminal.
  seat = class: {
    XDG_SEAT = "seat0";
    XDG_SESSION_CLASS = class;
    XDG_SESSION_TYPE = "wayland";
  };
  # The console's boot, `rach2.desktop=console`, leaves the screen to the
  # console's login and starts no graphical login of its own.
  notConsole = "!rach2.desktop=console";
  graphical = [
    "dbus.socket"
    "systemd-logind.service"
    "systemd-user-sessions.service"
  ];

  loginctl = "${config.systemd.package}/bin/loginctl";
  systemctl = "${config.systemd.package}/bin/systemctl";

  # What seat0 shows at boot: the login window, or the session of the
  # automatic login. A switch starts every unit that graphical.target wants
  # and that does not run, and a session and the login window each stop the
  # other; so graphical.target wants this script, which starts one of them
  # only while neither runs.
  first =
    if cfg.autologin == null then
      "desktop-greeter.service"
    else
      "desktop-session@${cfg.autologin}.service";
  seatStart = pkgs.writeShellScript "rach2-desktop-seat" ''
    busy=$(${systemctl} list-units --plain --no-legend \
        --state=active,activating,reloading \
        desktop-greeter.service 'desktop-session@*.service')
    [ -n "$busy" ] || exec ${systemctl} start --no-block ${first}
  '';

  # sessionEnd ACCOUNT: end the logind sessions that desktop-session@ACCOUNT
  # made, unless its launcher returned 0, which a logout gives. pam_systemd
  # moves the launcher and every program of the session into the session's
  # scope, out of the service, so a stop of the service, or a launcher that
  # fails, leaves them running on the account's bus, where the next login's
  # xfce4-session finds the old one and ends at once. It waits until each
  # session's programs are gone, so that the next login finds none of them.
  # First it clears the count of the login window's starts, whose limit is for
  # a window that fails itself: without that, five sessions that end within a
  # minute would be the last the window gives.
  sessionEnd = pkgs.writeShellScript "rach2-desktop-session-end" ''
    ${systemctl} reset-failed desktop-greeter.service 2> /dev/null || true
    [ "''${EXIT_CODE-}" = exited ] && [ "''${EXIT_STATUS-}" = 0 ] && exit 0
    for id in $(${loginctl} show-user "$1" -p Sessions --value 2> /dev/null); do
        [ "$(${loginctl} show-session "$id" -p Service --value)" = desktop-session ] || continue
        scope=$(${loginctl} show-session "$id" -p Scope --value)
        ${loginctl} terminate-session "$id"
        # Wait for the scope's stop, which logind has begun.
        [ -z "$scope" ] || ${systemctl} stop "$scope" 2> /dev/null || true
    done
  '';
in
{
  options.rach2.desktop = {
    enable = lib.mkEnableOption "the desktop and its login window" // {
      default = true;
    };
    autologin = lib.mkOption {
      type = lib.types.nullOr lib.types.str;
      default = null;
      example = "desktop";
      description = ''
        The account whose session starts at boot with no password asked.
        The login window comes when it logs out. Null, the default, shows
        the login window at boot.
      '';
    };
    networkTray = lib.mkEnableOption ''
      the network's icon in the panel's tray in place of the Wi-Fi window's
      button: the defaults have no button, and a session at the machine takes
      the button off a panel made before, once, and puts the tray on it if no
      panel has one. The module that starts the icon sets it'';
    battery = lib.mkEnableOption ''
      the power manager's plugin, which shows the battery, on the top panel
      after the volume, in the sessions at the machine; a session at the
      machine puts it on a panel made before, once, and the remote desktop's
      panel has none. ../system/lenovo.nix sets it'';
    clipboard = lib.mkEnableOption ''
      Clipman's plugin, the clipboard's history, on the top panel before the
      tray, in every session; a session at the machine puts it on a panel
      made before, once. Its history stays in the panel's memory unless the
      user has it saved, so that each session keeps its own and nothing
      copied is written to disk. ./standard.nix sets it'';
    notifications = lib.mkEnableOption ''
      the notification daemon's plugin on the top panel after the volume and
      the battery, in every session, which switches Do Not Disturb and lists
      the notifications it held; a session at the machine puts it on a panel
      made before, once. ./standard.nix sets it'';
    sleep = lib.mkEnableOption ''
      Suspend on the panel's action buttons of a new account, as Xfce has it.
      Off, the logout dialog shows no sleep state either, and the panel's
      Suspend is hidden; ./no-sleep.nix turns it off'' // {
      default = true;
    };
    oomScoreAdjust = lib.mkOption {
      type = lib.types.ints.between (-1000) 1000;
      default = 0;
      example = -500;
      description = ''
        The oom_score_adj of each session's compositor, Xwayland and session
        manager, at the machine and over the remote desktop. The programs
        they start, the panel's and the autostart's among them, begin at 0
        when it is below 0. ../memory sets it.
      '';
    };
  };

  config = lib.mkIf cfg.enable (
    lib.mkMerge [
      {
        assertions = [
          {
            assertion = cfg.battery -> config.powerManagement.enable;
            message = "rach2.desktop.battery needs powerManagement.enable, which installs the power manager and upower";
          }
        ];
        services.xserver.desktopManager.xfce = {
          enable = true;
          enableWaylandSession = true;
          # Labwc serves as the window manager.
          enableXfwm = false;
          enableScreensaver = lib.mkDefault false;
        };
        environment.xfce.excludePackages = [
          pkgs.garcon
          pkgs.xfce4-panel
          pkgs.xfce4-pulseaudio-plugin
          pkgs.xfce4-power-manager
          pkgs.xfce4-screenshooter
          pkgs.xfdesktop
          # Its picture and its controls are two windows under Wayland; mpv,
          # below, plays in one.
          pkgs.parole
        ]
        ++ lib.optional cfg.notifications pkgs.xfce4-notifyd;
        # GTK's package, which the Xfce module adds for gtk-update-icon-cache,
        # brings the menu entries of three demonstrations whose programs are
        # in another output. The menus hide them, but MenuLibre warns at every
        # start of each entry whose program is missing.
        environment.extraSetup = lib.mkBefore ''
          rm $out/share/applications/gtk3-demo.desktop \
              $out/share/applications/gtk3-icon-browser.desktop \
              $out/share/applications/gtk3-widget-factory.desktop
        '';
        # The daemon's user unit, from the package that takes NixOS's place.
        systemd.packages = lib.optional cfg.notifications notifyd;
        programs.labwc.enable = true;
        nixpkgs.overlays = [ labwcPatched ];
        programs.xwayland.enable = true;
        programs.firefox = {
          enable = true;
          # After a change of the network, such as a bridge of Docker's,
          # Firefox closes each HTTP/1 connection that stays silent for this
          # many seconds, 5 by default. One still in its TLS handshake it closes
          # without a word to the request that waits on it, and such a request
          # of the add-on check keeps Firefox from quitting. 60 is past the 30
          # seconds after which a handshake ends with an error.
          # dev-log/92-apps/upstream.md has the fault.
          policies.Preferences."network.http.network-changed.timeout" = {
            Value = 60;
            Status = "default";
          };
        };
        hardware.graphics.enable = true;

        services.pipewire = {
          enable = true;
          alsa.enable = true;
          pulse.enable = true;
          wireplumber.enable = true;
        };
        security.rtkit.enable = true;

        # XApp's portal, which nixpkgs' Xfce adds, ends with the session as the
        # others do; its own unit does not say so.
        systemd.user.services.xdg-desktop-portal-xapp = {
          overrideStrategy = "asDropin";
          partOf = [ "graphical-session.target" ];
          after = [ "graphical-session.target" ];
        };

        # The GNU root's choice: the gtk backend, and portal-wlr for the screen,
        # which asks with slurp which output to share.
        xdg.portal.config.xfce = {
          default = [ "gtk" ];
          "org.freedesktop.impl.portal.ScreenCast" = [ "wlr" ];
          "org.freedesktop.impl.portal.Screenshot" = [ "wlr" ];
        };

        # nixpkgs starts portal-wlr on a file of its own, empty here, in place
        # of the GNU root's below. With no chooser named, portal-wlr runs slurp
        # only for a request of a screen alone; one of a screen or a window, as
        # OBS's screen capture makes, falls to wofi and the other menus, which
        # the system lacks, and shares nothing.
        systemd.user.services.xdg-desktop-portal-wlr.serviceConfig.ExecStart = lib.mkForce [
          ""
          "${pkgs.xdg-desktop-portal-wlr}/libexec/xdg-desktop-portal-wlr --config=${
            config.environment.etc."xdg/xdg-desktop-portal-wlr/XFCE".source
          }"
        ];

        environment.systemPackages = [
          pkgs.adwaita-icon-theme-legacy
          pkgs.brightnessctl
          pkgs.file-roller
          pkgs.foot
          # Without yt-dlp, which the wrapped mpv brings with 250 MB.
          pkgs.mpv-unwrapped
          pkgs.slurp
          pkgs.swaylock
          pkgs.xdg-utils
          garcon
          keyboardMark
          pactl
          pulsePlugin
          screenshooter
          theme
          wallpapers
          whiskerMenu
          xfcePanel
          xfdesktop
        ]
        # In the place of NixOS's, which its Xfce adds with power management.
        ++ lib.optional config.powerManagement.enable powerManager
        ++ lib.optional cfg.clipboard clipman
        # In the place of NixOS's, which its Xfce adds.
        ++ lib.optional cfg.notifications notifyd;
        security.pam.services.swaylock = { };

        # What a double click opens where more than one program names the type,
        # since the choice then falls to the order of their entries' names, or
        # where none does, as for a PDF, whose Firefox says nothing of it. NixOS
        # writes a line for each type that a pattern matches in shared-mime-info.
        # Every type that descends from text/plain comes to the text editor
        # unless a program names that type itself, as LibreOffice names CSV; the
        # scripts below descend from application/x-executable alone. Every type
        # that descends from application/zip comes to File Roller unless a
        # program names it, as LibreOffice names its documents.
        xdg.mime = {
          defaultApplications = {
            "application/mxf" = players;
            "application/ogg" = players;
            "application/pdf" = "firefox.desktop";
            # Media that mpv names outside audio/ and video/: playlists, cue
            # sheets, streams and Matroska's generic type.
            "application/sdp" = players;
            "application/smil+xml" = players;
            "application/vnd.apple.mpegurl" = players;
            "application/vnd.ms-asf" = players;
            "application/vnd.rn-realmedia" = players;
            "application/x-cue" = players;
            "application/x-matroska" = players;
            "application/x-shorten" = players;
            "application/zip" = "org.gnome.FileRoller.desktop";
            "audio/*" = players;
            "inode/directory" = "thunar.desktop";
            "text/plain" = editor;
            "text/x-*awk" = editor;
            "text/x-csh" = editor;
            "text/x-sed" = editor;
            "text/x-shellscript" = editor;
            "video/*" = players;
          };
          # Firefox among the programs that Open With recommends.
          addedAssociations."application/pdf" = "firefox.desktop";
        };

        environment.etc = {
          "xdg/rach2-xfce/labwc/rc.xml".source = labwcConfig + "/rc.xml";
          "xdg/rach2-xfce/labwc/rc.xml.former".source = labwcConfig + "/rc.xml.former";
          "xdg/rach2-xfce/labwc/environment".source = defaults + "/labwc/environment";
          "xdg/rach2-xfce/labwc/autostart".source = defaults + "/labwc/autostart";
          "xdg/rach2-xfce/xfce4/panel/default.xml".source = panelWith {
            inherit (cfg) battery clipboard notifications;
          };
          # rdp-xfce reads this directory before rach2-xfce's, so that a panel
          # made over the remote desktop has no battery.
          "xdg/rach2-xfce-remote/xfce4/panel/default.xml".source = panelWith {
            inherit (cfg) clipboard notifications;
            battery = false;
          };
          "xdg/rach2-xfce/xfce4/whiskermenu/defaults.rc".source = defaults + "/xfce4/whiskermenu/defaults.rc";
          "xdg/rach2-xfce/menus/xfce-settings-manager.menu".source = settingsMenu;
          "xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/xfce4-desktop.xml".source =
            defaults + "/xfce4/xfconf/xfce-perchannel-xml/xfce4-desktop.xml";
          "xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/xfce4-terminal.xml".text = ''
            <?xml version="1.0" encoding="UTF-8"?>
            <!-- Lighten both blues for contrast on the terminal's black background. -->
            <channel name="xfce4-terminal" version="1.0">
              <property name="color-palette" type="string" value="#000000;#aa0000;#00aa00;#aa5500;#5c85d6;#aa00aa;#00aaaa;#aaaaaa;#555555;#ff5555;#55ff55;#ffff55;#8bb5ff;#ff55ff;#55ffff;#ffffff"/>
            </channel>
          '';
          "xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/xsettings.xml".text = ''
            <?xml version="1.0" encoding="UTF-8"?>
            <!-- The theme of a new account: Rach2, which the GNU root's
                 install.sh makes from Greybird's dark theme, and Adwaita's
                 icons with their legacy full-colour ones. -->
            <channel name="xsettings" version="1.0">
              <property name="Net" type="empty">
                <property name="ThemeName" type="string" value="Rach2"/>
                <property name="IconThemeName" type="string" value="Rach2"/>
              </property>
            </channel>
          '';
          "xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/xfce4-session.xml".source = sessionSettings;
          "xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/xfce4-power-manager.xml".text = ''
            <?xml version="1.0" encoding="UTF-8"?>
            <!-- logind powers the machine off at a press of the power
                 button. The power manager takes the key from logind unless
                 told not to, and under Wayland never sees it. Where
                 rach2.desktop.sleep is off, an idle time shuts the machine
                 down, the one action that its settings then list. -->
            <channel name="xfce4-power-manager" version="1.0">
              <property name="xfce4-power-manager" type="empty">
                <property name="logind-handle-power-key" type="bool" value="true"/>
              ${idleShutdown}</property>
            </channel>
          '';
          "xdg/rach2-xfce/xfce4/helpers.rc".source = gnuDesktop + "/etc/xdg/rach2-desktop/xfce4/helpers.rc";
          "xdg/rach2-xfce/dark-scheme".source = darkScheme;
          "xdg/rach2-xfce/keyboard-mark".source = keyboardStep;
          "xdg/rach2-xfce/panel-keeper".source = panelKeeper;
          # What rdp-xfce gives the remote desktop's compositor and session
          # manager, which desktop-session@ gives those at the machine.
          "xdg/rach2-xfce/oom-score-adj".text = ''
            ${toString cfg.oomScoreAdjust}
          '';
          "xdg/xdg-desktop-portal-wlr/XFCE".source = gnuXfce + "/root/etc/xdg/xdg-desktop-portal-wlr/XFCE";
          # Mesa otherwise keeps each shader in a file of its own, written
          # beside its place and renamed into it. Some fifty of them at an
          # account's first login each cost a flush of the disk while the
          # desktop's other programs wait for theirs.
          "rach2/session.d/30-mesa".text = ''
            export MESA_DISK_CACHE_DATABASE=true
          '';
          # mpv refuses a renderer in software, Mesa's llvmpipe and lavapipe,
          # unless told, and then shows a black picture on a machine with no
          # GPU, as the reference and a QEMU guest are.
          "mpv/mpv.conf".text = ''
            gpu-sw=yes
          '';
        }
        // lib.optionalAttrs (items != [ ]) {
          "xdg/rach2-xfce/panel-items".source = itemsStep;
        }
        // lib.optionalAttrs cfg.clipboard {
          # The defaults of every account's panel settings, which the user's
          # own come before: Clipman writes no history to disk when the
          # session ends, so that a password copied stays in memory, and the
          # sessions at the machine and over the remote desktop, which share
          # the account's files, keep histories of their own.
          "xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/xfce4-panel.xml".text = ''
            <?xml version="1.0" encoding="UTF-8"?>
            <channel name="xfce4-panel" version="1.0">
              <property name="plugins" type="empty">
                <property name="clipman" type="empty">
                  <property name="settings" type="empty">
                    <property name="save-on-quit" type="bool" value="false"/>
                  </property>
                </property>
              </property>
            </channel>
          '';
        }
        // lib.optionalAttrs cfg.notifications {
          # The daemon logs, by its default level, the notifications that it
          # did not show whole, as those that come under Do Not Disturb, and
          # the panel's plugin lists them.
          "xdg/rach2-xfce/xfce4/xfconf/xfce-perchannel-xml/xfce4-notifyd.xml".text = ''
            <?xml version="1.0" encoding="UTF-8"?>
            <channel name="xfce4-notifyd" version="1.0">
              <property name="notification-log" type="bool" value="true"/>
            </channel>
          '';
        };
        # The defaults and the selector save paths that survive a generation switch.
        systemd.tmpfiles.settings.rach2-desktop = {
          "/usr/share/backgrounds/rach2"."L+".argument = "${wallpapers}/share/backgrounds/rach2";
          "/usr/share/backgrounds/xfce"."L+".argument = "${wallpapers}/share/backgrounds/xfce";
        };

        users.users.desktop = {
          isNormalUser = true;
          uid = 1001;
          description = "Desktop";
          # The GNU root's groups for it; kvm reaches udmabuf, which lends a
          # memfd's pages to the GPU.
          extraGroups = [
            "audio"
            "input"
            "kvm"
            "render"
            "video"
          ];
        };
        # The login window's account, which owns nothing of a user's.
        users.users.greeter = {
          isSystemUser = true;
          group = "greeter";
          home = "/var/lib/rach2-greeter";
          createHome = true;
          extraGroups = [
            "input"
            "render"
            "video"
          ];
        };
        users.groups.greeter = { };

        security.pam.services = {
          desktop-session.startSession = true;
          desktop-greeter.startSession = true;
          # The stack that checks a password at the login window.
          desktop-login = { };
          # The stack through which the login service gives that password to
          # the account's gnome-keyring-daemon: pam_unix checks it again and
          # makes it the token that pam_gnome_keyring passes on.
          desktop-keyring.text =
            let
              unix = "${config.security.pam.package}/lib/security/pam_unix.so";
            in
            ''
              account required ${unix}
              auth requisite ${unix}
              auth required ${pkgs.gnome-keyring}/lib/security/pam_gnome_keyring.so
            '';
          # The stack of the session in which the login service sets up that
          # keyring: pam_unix checks the password again, and pam_systemd opens
          # a logind session of class background, for which logind starts the
          # account's service manager and keeps the account.
          desktop-keyring-session.text =
            let
              unix = "${config.security.pam.package}/lib/security/pam_unix.so";
            in
            ''
              account required ${unix}
              auth requisite ${unix}
              session required ${config.systemd.package}/lib/security/pam_systemd.so
            '';
        };

        # An account's session: a login on seat0, as the account, that ends when
        # the user logs out, and then gives the seat back to the login window.
        systemd.services."desktop-session@" = {
          description = "Xfce session of %i";
          wants = [ "dbus.socket" ];
          after = graphical ++ [
            "accounts-daemon.service"
            "desktop-greeter.service"
          ];
          conflicts = [ "desktop-greeter.service" ];
          unitConfig = {
            ConditionKernelCommandLine = notConsole;
            OnSuccess = "desktop-greeter.service";
            OnFailure = "desktop-greeter.service";
          };
          environment = seat "user" // {
            XDG_SESSION_DESKTOP = "xfce";
            XDG_CURRENT_DESKTOP = "XFCE";
          };
          serviceConfig = {
            Type = "exec";
            User = "%i";
            PAMName = "desktop-session";
            WorkingDirectory = "~";
            # pam_systemd gives a session on a seat the ambient capability
            # CAP_WAKE_ALARM, which every program of the session would hold
            # and with which bubblewrap refuses to start; its option for the
            # set takes no empty list, so the session gives it up here. The
            # login shell gives the session the environment of a login.
            ExecStart = "${pkgs.util-linux}/bin/setpriv --inh-caps=-all --ambient-caps=-all -- ${pkgs.runtimeShell} -lc 'exec ${launcher}'";
            # What the session prints, by the launcher's name, not setpriv's.
            SyslogIdentifier = "rach2-xfce";
            # Set as root, so that the session's programs may come back to it
            # after going to 0.
            OOMScoreAdjust = cfg.oomScoreAdjust;
            # As root, which may end any session.
            ExecStopPost = "+${sessionEnd} %i";
          };
          restartIfChanged = false;
        };

        systemd.services.desktop-seat = {
          description = "Login window or automatic login at boot";
          wantedBy = [ "graphical.target" ];
          unitConfig.ConditionKernelCommandLine = notConsole;
          serviceConfig = {
            Type = "oneshot";
            ExecStart = seatStart;
          };
        };

        # A login on the console, which logind puts on seat0 in front of the
        # login window or the desktop, gives the seat back to them; front.py
        # says why and to which session.
        systemd.services.desktop-front = {
          description = "Login window or desktop kept in front of seat0";
          wantedBy = [ "graphical.target" ];
          wants = [ "dbus.socket" ];
          after = graphical;
          before = [ "desktop-seat.service" ];
          unitConfig.ConditionKernelCommandLine = notConsole;
          environment.GI_TYPELIB_PATH = typelibs;
          serviceConfig = {
            ExecStart = "${python}/bin/python3 ${./front.py}";
            Restart = "always";
          };
        };

        # The login window, alone on a labwc that starts nothing else.
        systemd.services.desktop-greeter = {
          description = "Login window";
          wants = [ "dbus.socket" ];
          after = graphical ++ [ "desktop-login.socket" ];
          startLimitIntervalSec = 60;
          startLimitBurst = 5;
          unitConfig.ConditionKernelCommandLine = notConsole;
          environment = seat "greeter" // {
            XDG_SESSION_DESKTOP = "rach2-greeter";
          };
          serviceConfig = {
            User = "greeter";
            PAMName = "desktop-greeter";
            WorkingDirectory = "~";
            ExecStart = "${pkgs.runtimeShell} -lc 'exec labwc --config-dir ${greeterConfig} --session ${greeter}'";
            Restart = "always";
            RestartSec = 2;
          };
          restartIfChanged = false;
        };

        systemd.sockets.desktop-login = {
          description = "Login service of the login window";
          wantedBy = [ "sockets.target" ];
          listenStreams = [ "/run/rach2-login/control" ];
          socketConfig = {
            Accept = true;
            SocketGroup = "greeter";
            SocketMode = "0660";
            RemoveOnStop = true;
          };
        };
        systemd.services."desktop-login@" = {
          description = "Login check of the login window";
          path = [ config.systemd.package ];
          environment.RACH2_GREETER = "greeter";
          serviceConfig = {
            ExecStart = "${python}/bin/python3 ${./login.py}";
            StandardInput = "socket";
            StandardOutput = "journal";
            StandardError = "journal";
          };
        };

        systemd.defaultUnit = "graphical.target";
      }
      # The reference on Linux has no health checks to add to.
      (lib.optionalAttrs (options ? rach2.health) {
          # A boot is good only while the session in front of seat0 is the
          # login window's or a desktop's, as desktop-seat starts one, and has
          # left the mark that its window is on the screen: the file
          # rach2-shown.ID, ID being the session's, in its account's runtime
          # directory. The login window leaves it once it has drawn itself
          # (greeter.py), and a desktop once its panel has loaded (rach2-xfce).
          # A boot whose line asks for the console, or a machine whose cards
          # have no connector for a screen, has no such session: the kernel
          # always makes vgem's card, which has none.
          rach2.health.checks.desktop = ''
            grep -qw rach2.desktop=console /proc/cmdline && return 0
            set -- /sys/class/drm/card*-*
            [ -e "$1" ] || return 0
            s=$(loginctl show-seat seat0 --property=ActiveSession --value) || return 1
            [ -n "$s" ] || { echo "seat0 shows no session"; return 1; }
            service=$(loginctl show-session "$s" --property=Service --value) || return 1
            case $service in
              desktop-greeter) what="the login window" ;;
              desktop-session) what="the desktop" ;;
              *)
                echo "seat0 shows session $s of $service, neither the login window nor a desktop"
                return 1
                ;;
            esac
            uid=$(loginctl show-session "$s" --property=User --value) || return 1
            [ -e "/run/user/$uid/rach2-shown.$s" ] || {
              echo "$what, session $s in front of seat0, has not shown its window"
              return 1
            }
          '';
      })
    ]
  );
}
