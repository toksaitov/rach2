#!/bin/sh
# Build the console system with Docker and containerd and boot the check of
# Docker's networks, from the top of the tree. Needs Nix; the system is x86-64.

set -eu
exec sh tests/system/containers/docker/run.sh --name network "$@"
