# Install the local image fixture and the tools used by the ordinary-use case.
{ pkgs, ... }:
{
  environment.systemPackages = [
    pkgs.curl
    pkgs.iproute2
    pkgs.nftables
    pkgs.python3
  ];

  environment.etc."rach2/docker-fixture/busybox".source = "${pkgs.pkgsStatic.busybox}/bin/busybox";
  environment.etc."rach2/docker-fixture/digest".text =
    "sha256:e75cc81bd1874a176b763c68a7db40f9d7b8cbe3e61569425aeff406650541ed\n";
  environment.etc."rach2/docker-fixture/registry.py".source = ./registry.py;
  environment.etc."rach2/docker-fixture/prove.sh".source = ./prove.sh;
}
