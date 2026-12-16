# The loopback listener with the private Xfce session and the Intel encoder.
{
  imports = [ ../rdp/clients/xfce.nix ];
  rach2.rdp.renderNode = "/dev/dri/renderD128";
}
