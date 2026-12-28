# The static programs and notices also staged by vendor/tailscale.
{ stdenvNoCC, fetchurl }:

stdenvNoCC.mkDerivation rec {
  pname = "tailscale-static";
  version = "1.106.6";
  src = fetchurl {
    url = "https://pkgs.tailscale.com/stable/tailscale_${version}_amd64.tgz";
    sha256 = "c5913f5e0ffe507759df6bdc318c6668b808dd798dd48ccdb085403c3b702eb7";
  };
  installPhase = ''
    runHook preInstall
    install -Dm755 tailscale "$out/bin/tailscale"
    install -Dm755 tailscaled "$out/bin/tailscaled"
    install -Dm644 ${../../man/man1/tailscale.1} "$out/share/man/man1/tailscale.1"
    install -Dm644 ${../../man/man8/tailscaled.8} "$out/share/man/man8/tailscaled.8"
    install -Dm644 ${../../vendor/tailscale/LICENSE} "$out/share/tailscale/LICENSE"
    install -Dm644 ${../../vendor/tailscale/PATENTS} "$out/share/tailscale/PATENTS"
    install -Dm644 ${../../vendor/tailscale/third-party.txt} "$out/share/tailscale/third-party.txt"
    runHook postInstall
  '';
  dontStrip = true;
  dontPatchELF = true;
  meta.platforms = [ "x86_64-linux" ];
}
