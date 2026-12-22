# The source files a generation keeps so it can rebuild its RDP package.
lib:
{
  pins = ../../vendor/gnu/sources-extra.txt;
  freerdp = ../../vendor/freerdp;
  server = lib.fileset.unions [
    ../../rdp
    ../../mk
    ../../term
    ../../tools/font/mkunifont.c
    ../../vendor/unifont/unifont_all-18.0.01.hex.gz
    ../../man/man8/rdpd.8
    ../../man/man8/rdp-cred.8
    ../../tests/system/rdp/graphics/damage.c
    ../../tests/system/rdp/graphics/encoder.c
    ../../tests/system/rdp/tcp/gfx-case.c
    ../../tests/system/rdp/tcp/ntlm-case.c
    ../../tests/system/rdp/tcp/probe.h
    ../../tests/system/rdp/tcp/probe-clip.c
    ../../tests/system/rdp/tcp/rdp-probe.c
    ../../tests/system/rdp/tcp/rdp-relay.c
  ];
}
