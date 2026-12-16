# Run one private labwc output, D-Bus and audio server for the enrolled user.
{ writeShellScript, coreutils, dbus, labwc, pulseaudio }:
writeShellScript "rdp-xfce" ''
  set -eu
  export PATH=/run/current-system/sw/bin:"$PATH"
  for fragment in /etc/rach2/session.d/*; do
    [ -r "$fragment" ] && . "$fragment"
  done
  export XDG_CONFIG_HOME="$HOME/.config/rdp-xfce"
  export XDG_CACHE_HOME="$HOME/.cache/rdp-xfce"
  export XDG_CONFIG_DIRS="/etc/xdg/rach2-xfce:/etc/xdg"
  export XDG_DATA_DIRS="/run/current-system/sw/share"
  export XDG_CURRENT_DESKTOP=XFCE XDG_MENU_PREFIX=xfce- DESKTOP_SESSION=xfce
  export LANG="''${LANG:-C.UTF-8}"
  export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WLR_RENDERER=pixman
  export LABWC_UPDATE_ACTIVATION_ENV=0
  export PULSE_SERVER="unix:$XDG_RUNTIME_DIR/rdp-pulse" PULSE_RUNTIME_PATH="$XDG_RUNTIME_DIR"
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
          --format=s16le --rate=48000 --channels=2 --latency-msec=20
      fi
      ${coreutils}/bin/sleep 0.1
    done
    echo 'rdp-xfce: the private audio server did not start' >&2
  ) &
  exec ${dbus}/bin/dbus-run-session -- ${labwc}/bin/labwc \
    --config-dir /etc/xdg/rach2-xfce/labwc --socket rdp-wayland --session xfce4-session >&2
''
