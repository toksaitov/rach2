#!/bin/sh
# names.sh TREE OUT LINUX FIRST SEEDS TURNS WHOLE TAG...: turns.sh with names.c
# as the guests' process 1: mounts on a file with several names, on Linux and
# on each kernel OUT/k/TAG.64 and OUT/k/TAG.32. The scenes written out in
# names.c always run, as the seeds below FIRST; SEEDS more are drawn. With
# WHOLE 1, first.py shows where a console parts from Linux's. APART=1 is the
# control, in which every name is a file of its own: a kernel that takes a
# mount to be on the file then answers as Linux does.
PROG=names exec sh "$(dirname "$0")/turns.sh" "$@"
