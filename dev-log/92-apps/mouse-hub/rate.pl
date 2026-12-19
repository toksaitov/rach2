#!/usr/bin/perl
# rate.pl: hold the camera of the xHCI thread's camera reader at MJPG
# 1280x720 and a constant 30 frames a second (camfix.h). Reads the output of
# xhci-thread/camera.pl on stdin and writes the changed program on stdout;
# build it with -I for this directory. The load records what the camera took
# as its `camera fixed:` line, before the reader's `camera` line.
use strict;
use warnings;

local $/;
my $s = <STDIN>;

$s =~ s{(#include <unistd\.h>\n)}{$1#include "camfix.h"\n}
    or die "rate.pl: no unistd.h include\n";

my $fix = <<'EOF';
    {
        char what[192];

        record("camera fixed: %s%s", camfix(fd, what, sizeof(what)) == 0 ? "" : "NOT HELD: ",
               what);
    }
EOF
$s =~ s{(    check\(fd >= 0, "/dev/video0"\);\n)}{$1$fix}
    or die "rate.pl: no open of /dev/video0\n";

print $s;
