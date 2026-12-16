# Tailscale, with the test's own control server beside the owner's: the daemon
# trusts the certificate that the tester puts at this path, where there is one.
{
  rach2.tailscale.enable = true;
  systemd.services.tailscaled.environment.SSL_CERT_FILE = "/var/lib/tailscale/test-ca.pem";
}
