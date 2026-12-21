# The reference with the battery on the panel, and a battery and an AC adapter
# of the test SSDT battery.asl, since QEMU has no device of either.
{ pkgs, ... }:
let
  aml = pkgs.runCommand "rach2-battery-test.aml" { nativeBuildInputs = [ pkgs.acpica-tools ]; } ''
    cp ${./battery.asl} battery.asl
    iasl -p battery battery.asl
    cp battery.aml $out
  '';
in
{
  rach2.desktop.battery = true;
  virtualisation.qemu.options = [ "-acpitable file=${aml}" ];
}
