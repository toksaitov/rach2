# The remote desktop of U8, with the certificate that ../prepare.sh makes.
{ pkgs, ... }:
{
  rach2.rdp = {
    enable = true;
    openFirewall = true;
  };
  environment.systemPackages = [ pkgs.openssl ];
}
