# deps.sh: the Debian packages that cc.sh compiles against.
# shellcheck shell=sh
SCREENCAST_DEPS='pkg-config libwayland-dev wayland-protocols libpipewire-0.3-dev
libglib2.0-dev libegl-dev libgles-dev libgbm-dev'
SCREENCAST_DEPS=$(printf '%s' "$SCREENCAST_DEPS" | tr '\n' ' ')
