# Docker and a signed-out Tailscale on the console system.
{
  imports = [
    ../../../nix/systemd/console.nix
    ../../../nix/containers
    ../../../nix/containers/fixture.nix
  ];
  rach2.containers.stateDirectory = "/data/trial/visit/containers";
  rach2.tailscale.enable = true;
}
