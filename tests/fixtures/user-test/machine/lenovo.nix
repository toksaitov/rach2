# The system of the user test's half on the Lenovo: what a release installs
# there, and the test's second account. ../prepare.sh adds this file to the
# configuration of a machine that has none of it yet.
{
  imports = [
    ../../../../nix/system/lenovo.nix
    ../system/accounts.nix
  ];
}
