# Run one private labwc output, D-Bus and audio server for the enrolled user.
{ writeShellScript, writeTextDir, coreutils, dbus, gnused, labwc, pulseaudio }:
let
  # What a remote desktop has otherwise than one at the machine: no power
  # manager. Its timers switch an idle desktop's output off and put the machine
  # to sleep, and it acts on the lid and the power button, which belong to
  # whoever is at the machine. An entry of the account's own autostart list
  # comes first, since the session shares the settings of the machine's.
  # /etc/xdg/rach2-xfce-remote holds a panel without the battery, and hides
  # the network's applet, for an account whose first panel is made here, since
  # the battery is watched, and the network changed, at the machine alone.
  remote = writeTextDir "autostart/xfce4-power-manager.desktop" ''
    [Desktop Entry]
    Type=Application
    Name=Power Manager
    Hidden=true
  '';
  session = writeShellScript "rdp-xfce-session" ''
    # `rdp-xfce show` finds this bus by the file.
    echo "$DBUS_SESSION_BUS_ADDRESS" > "$XDG_RUNTIME_DIR/rdp-bus"
    ${dbus}/bin/dbus-update-activation-environment WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP
    # rdp-login opened the login keyring in a gnome-keyring-daemon that waits
    # for this bus, and quits if nothing asks for the Secret Service within two
    # minutes. Asked now, it comes onto the bus with the keyring open before
    # any program wants a secret.
    if [ -S "$XDG_RUNTIME_DIR/keyring/control" ]; then
      ${dbus}/bin/dbus-send --session --print-reply=literal --reply-timeout=10000 \
        --dest=org.freedesktop.DBus / org.freedesktop.DBus.StartServiceByName \
        string:org.freedesktop.secrets uint32:0 > /dev/null ||
        echo 'rdp-xfce: the keyring did not come onto the bus' >&2
    fi
    # Programs learn from the portals of this bus that the theme is dark, as
    # at the machine.
    /etc/xdg/rach2-xfce/dark-scheme
    [ ! -x /etc/xdg/rach2-xfce/screensaver-migrate ] || /etc/xdg/rach2-xfce/screensaver-migrate
    # The keyboard's mark, on a panel made before it, as at the machine.
    /etc/xdg/rach2-xfce/keyboard-mark
    # And the sleep states hidden in the saved settings, where the system
    # refuses them, as at the machine.
    [ ! -x /etc/xdg/rach2-xfce/no-sleep ] || /etc/xdg/rach2-xfce/no-sleep
    exec xfce4-session
  '';
in
writeShellScript "rdp-xfce" ''
  set -eu
  # rdp-session runs `rdp-xfce show` when a client takes the desktop: a screen
  # saver that hides it then shows the lock's prompt, or the desktop when it
  # is not locked. The call is no input to the compositor, whose idle count
  # locks the desktop. A saver that does not run is not started by it, as a
  # call to its name would, since the account may have turned it off.
  if [ "''${1-}" = show ]; then
    [ -r "$XDG_RUNTIME_DIR/rdp-bus" ] || exit 0
    read -r DBUS_SESSION_BUS_ADDRESS < "$XDG_RUNTIME_DIR/rdp-bus"
    export DBUS_SESSION_BUS_ADDRESS
    runs=$(${dbus}/bin/dbus-send --session --print-reply=literal --reply-timeout=10000 \
      --dest=org.freedesktop.DBus / org.freedesktop.DBus.NameHasOwner \
      string:org.xfce.ScreenSaver)
    case $runs in *true*) ;; *) exit 0 ;; esac
    exec ${dbus}/bin/dbus-send --session --print-reply=literal --reply-timeout=10000 \
      --dest=org.xfce.ScreenSaver /org/xfce/ScreenSaver \
      org.xfce.ScreenSaver.SimulateUserActivity > /dev/null
  fi
  if [ "$#" -eq 0 ]; then
    # rdpd's protection from the OOM killer ends here: the session's bus, its
    # sound and what they start begin at 0, as at the machine.
    read -r adj < /proc/self/oom_score_adj
    [ "$adj" -ge 0 ] || echo 0 > /proc/self/oom_score_adj
    export XDG_STATE_HOME="$HOME/.local/state"
    export TERM=dumb
    . /etc/set-environment
    for fragment in /etc/rach2/session.d/*; do
      [ -r "$fragment" ] && . "$fragment"
    done
    # The settings and caches of the desktop at the machine, so that a program
    # finds its sign-ins and settings whichever of the two the user opens.
    export XDG_CONFIG_HOME="$HOME/.config"
    export XDG_CACHE_HOME="$HOME/.cache"
    export XDG_CONFIG_DIRS="${remote}:/etc/xdg/rach2-xfce-remote:/etc/xdg/rach2-xfce:$XDG_CONFIG_DIRS"
    export XDG_CURRENT_DESKTOP=XFCE XDG_MENU_PREFIX=xfce- DESKTOP_SESSION=xfce
    export GDK_BACKEND=wayland,x11 QT_QPA_PLATFORM=wayland
    export PULSE_SERVER="unix:$XDG_RUNTIME_DIR/rdp-pulse" PULSE_RUNTIME_PATH="$XDG_RUNTIME_DIR"
    # The file manager shows the client's files beside the home directory.
    bookmarks=$XDG_CONFIG_HOME/gtk-3.0/bookmarks
    {
      ${coreutils}/bin/mkdir -p "''${bookmarks%/*}" &&
        ${coreutils}/bin/touch "$bookmarks" &&
        ${gnused}/bin/sed -i '\,/rdp-[0-9]*/client Client$,d' "$bookmarks" &&
        echo "file://$XDG_RUNTIME_DIR/client Client" >> "$bookmarks"
    } || echo 'rdp-xfce: no bookmark of the client' >&2
    exec ${dbus}/bin/dbus-run-session -- "$0" session
  fi
  export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1
  # The compositor draws on the GPU that rdpd codes on, so that it takes the
  # GPU buffers of programs that draw with Vulkan or OpenGL: on Pixman it
  # offers none, Vulkan finds no queue that can present to it, and the
  # window of such a program, Telegram's among them, never maps. wlroots
  # chooses GLES2 on that node, then Vulkan, and Pixman when neither starts.
  case ''${RDP_RENDER_NODE:-} in
  /dev/dri/*) export WLR_RENDER_DRM_DEVICE="$RDP_RENDER_NODE" ;;
  *) export WLR_RENDERER=pixman ;;
  esac
  unset RDP_RENDER_NODE
  export LABWC_UPDATE_ACTIVATION_ENV=0
  # PulseAudio's config does not expand environment variables.
  umask 077
  ${coreutils}/bin/printf '%s\n' \
    "load-module module-native-protocol-unix socket=$XDG_RUNTIME_DIR/rdp-pulse" \
    'load-module module-null-sink sink_name=rdp rate=48000 channels=2' \
    'set-default-sink rdp' > "$XDG_RUNTIME_DIR/rdp-pulse.pa"
  ${pulseaudio}/bin/pulseaudio -nF "$XDG_RUNTIME_DIR/rdp-pulse.pa" \
    --daemonize=no --use-pid-file=no --exit-idle-time=-1 >&2 &
  (
    for attempt in $(${coreutils}/bin/seq 50); do
      if ${pulseaudio}/bin/pactl info >/dev/null 2>&1; then
        exec ${pulseaudio}/bin/parec --device=rdp.monitor --raw \
          --property=application.id=org.rach2.rdp.playback \
          --format=s16le --rate=48000 --channels=2 --latency-msec=20
      fi
      ${coreutils}/bin/sleep 0.1
    done
    echo 'rdp-xfce: the private audio server did not start' >&2
  ) &
  # The compositor, Xwayland and the session manager take the protection
  # that desktop-session@ gives them at the machine; the programs they start
  # go back to 0.
  { read -r adj < /etc/xdg/rach2-xfce/oom-score-adj &&
      echo "$adj" > /proc/self/oom_score_adj; } ||
    echo 'rdp-xfce: oom-score-adj: not given to the compositor' >&2
  exec ${labwc}/bin/labwc \
    --config-dir /etc/xdg/rach2-xfce/labwc --session ${session} >&2
''
