# How a generation becomes the one Rach2 boots: the two programs, and the one a
# switch calls. `nixos-rebuild switch` and `boot` run installBootLoader with
# the new generation's path; it is published for one trial boot, and
# ../activation records that the boot passed.
{ config, pkgs, ... }:
let
  # bootctl is the name of systemd's own tool in a NixOS system, so Rach2's is
  # rach2-bootctl here. It is built from the sources of the tree: utils, and
  # the kernel's limit of the boot line and its reader of a superblock, which
  # bootctl.c includes from there.
  src = pkgs.lib.fileset.toSource {
    root = ../..;
    fileset = pkgs.lib.fileset.unions [
      ../../utils
      ../../rach2/sys/bootline.h
      ../../rach2/sys/fs/extsuper.h
    ];
  };
  bootctl = pkgs.runCommandCC "rach2-bootctl" { inherit src; } ''
    mkdir -p $out/bin
    cd $src/utils
    $CC -O2 -Wall -D_GNU_SOURCE -o $out/bin/rach2-bootctl \
      bootctl.c bootslot.c bootverb.c grubslot.c
  '';
  generation = pkgs.writeShellApplication {
    name = "rach2-generation";
    runtimeInputs = [
      bootctl
      pkgs.coreutils
      pkgs.gnused
      pkgs.util-linux
    ];
    runtimeEnv.RACH2_BOOTCTL = "rach2-bootctl";
    # The script sets its own options, and the tree's checks have judged it.
    bashOptions = [ ];
    checkPhase = "";
    text = builtins.readFile ../activation/rach2-generation.sh;
  };
  # The pages of both, and of nix-init, which starts a generation from the
  # root image. bootctl(8) takes the program's name here, since bootctl(1) is
  # systemd's.
  manual = pkgs.runCommand "rach2-boot-manual" { } ''
    install -Dm644 ${../../man/man8/rach2-generation.8} $out/share/man/man8/rach2-generation.8
    install -Dm644 ${../../man/man8/nix-init.8} $out/share/man/man8/nix-init.8
    sed -e 's/^\.Dt BOOTCTL 8$/.Dt RACH2-BOOTCTL 8/' -e 's/^\.Nm bootctl$/.Nm rach2-bootctl/' \
      ${../../man/man8/bootctl.8} > $out/share/man/man8/rach2-bootctl.8
    grep -q '^\.Nm rach2-bootctl$' $out/share/man/man8/rach2-bootctl.8
  '';
in
{
  system.build = {
    rach2-bootctl = bootctl;
    rach2-generation = generation;
    installBootLoader = pkgs.writeShellScript "publish-generation" ''
      exec ${generation}/bin/rach2-generation publish "$1"
    '';
  };
  environment.systemPackages = [
    bootctl
    generation
    manual
  ];

  # The machine's SSH identity, in a directory that both kinds of root keep
  # (../immutable): sshd's own makes its missing keys by removing a file and
  # writing another, which a file bound from the image does not allow.
  services.openssh.hostKeys = [
    {
      type = "ed25519";
      path = "/var/lib/rach2/ssh/ssh_host_ed25519_key";
    }
    {
      type = "rsa";
      bits = 4096;
      path = "/var/lib/rach2/ssh/ssh_host_rsa_key";
    }
  ];

  assertions = [
    {
      assertion = !config.boot.initrd.enable;
      message = "Rach2 runs no initrd: boot.initrd.enable must be false";
    }
  ];
}
