# Eclipse Temurin's Linux x64 JDKs, with each distribution kept whole.
{ pkgs }:
let
  unpack = version: url: sha256: pkgs.runCommand "temurin-${version}" {
    src = pkgs.fetchurl { inherit url sha256; };
  } ''
    mkdir -p "$out"
    tar -xzf "$src" -C "$out" --strip-components=1
    test -x "$out/bin/javac"
  '';
in
{
  java8 = unpack "8u514-b01"
    "https://github.com/adoptium/temurin8-binaries/releases/download/jdk8u514-b01/OpenJDK8U-jdk_x64_linux_hotspot_8u514b01.tar.gz"
    "27eda854481d20806d918b30cdd417c6bed4fd15882e24f3595dc8ae7fb5d095";
  java25 = unpack "25.0.5.1+2"
    "https://github.com/adoptium/temurin25-binaries/releases/download/jdk-25.0.5.1%2B2/OpenJDK25U-jdk_x64_linux_hotspot_25.0.5.1_2.tar.gz"
    "760f91b22c3efc9bd1b64ff950598231be82928cc807e30691a0e7a2995a62c0";
}
