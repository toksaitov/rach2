# How a generation becomes the one Rach2 boots: the two programs, and the one a
# switch calls. `nixos-rebuild switch` and `boot` run installBootLoader with
# the new generation's path; it is published for one trial boot, and
# ../activation/health.nix records that the boot passed.
{ config, pkgs, ... }:
let
  # bootctl is the name of systemd's own tool in a NixOS system, so Rach2's is
  # rach2-bootctl here. It is built from the sources of the tree.
  bootctl = pkgs.runCommandCC "rach2-bootctl" { src = ../../utils; } ''
    mkdir -p $out/bin
    cd $src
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
