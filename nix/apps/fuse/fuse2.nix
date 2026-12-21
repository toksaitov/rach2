# libfuse 2.9.9, FUSE 2's library, headers and fuse.pc, built from libfuse's
# tag with the pinned toolchain, since nixpkgs has removed FUSE 2.
{ pkgs }:
pkgs.stdenv.mkDerivation (finalAttrs: {
  pname = "fuse";
  version = "2.9.9";

  src = pkgs.fetchFromGitHub {
    owner = "libfuse";
    repo = "libfuse";
    tag = "fuse-${finalAttrs.version}";
    hash = "sha256-dgjM6M7xk5MHi9xPyCyvF0vq0KM8UCsEYBcMhkrdvfs=";
  };

  outputs = [
    "out"
    "dev"
  ];

  # AM_ICONV comes from gettext, which also has the config.rpath it needs.
  nativeBuildInputs = [
    pkgs.autoreconfHook
    pkgs.gettext
  ];
  preAutoreconf = "cp ${pkgs.gettext}/share/gettext/config.rpath .";

  # The library alone: the system's fusermount is FUSE 3's set-user-ID
  # wrapper, and libfuse 2 runs it by FUSERMOUNT_DIR, in place of the bindir
  # that lib/Makefile.am names.
  configureFlags = [
    "--disable-util"
    "--disable-example"
  ];
  env.NIX_CFLAGS_COMPILE = ''-DFUSERMOUNT_DIR="/run/wrappers/bin"'';
  postPatch = ''
    substituteInPlace lib/Makefile.am \
      --replace-fail '-DFUSERMOUNT_DIR=\"$(bindir)\" ' ""
    substituteInPlace lib/mount_util.c \
      --replace-fail '"/bin/mount"' '"${pkgs.util-linuxMinimal.bin}/bin/mount"' \
      --replace-fail '"/bin/umount"' '"${pkgs.util-linuxMinimal.bin}/bin/umount"'
  '';

  # The pages are fusermount's, mount.fuse's and ulockmgr_server's, which
  # --disable-util leaves out.
  postInstall = ''
    rm -r $out/share/man
    rmdir $out/share
  '';

  meta = {
    description = "FUSE 2's library, which programs written for FUSE_USE_VERSION 26 link";
    homepage = "https://github.com/libfuse/libfuse";
    license = with pkgs.lib.licenses; [
      gpl2Only
      lgpl21Only
    ];
    platforms = pkgs.lib.platforms.linux;
  };
})
