# shellcheck shell=sh disable=SC2034 # fetch_agents.sh -l apps reads them
# obs, OBS Studio, a Qt 6 program that records and streams the screen, a
# window or a camera with sound. Debian packages it, so the recipe downloads
# and stages nothing: obs.list pins Debian's obs-studio and obs-plugins at
# VERSION, which fetch_agents.sh checks, and the desktops closure installs
# them with what they depend on, each package's copyright file among them,
# from the snapshot the Debian layer pins and verifies.
VERSION=30.2.3+dfsg-3
LICENSE=GPL-2.0-or-later
DEBIAN="obs-studio obs-plugins"
