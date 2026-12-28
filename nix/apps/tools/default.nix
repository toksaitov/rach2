# The command-line programs that a teacher and developer uses, nixpkgs' builds
# as packages.nix lists them, and the coding agents: Claude Code, Codex and
# OpenCode of nixpkgs, and Google's and Meta's own builds of Antigravity CLI
# and Muse Code. None updates itself, since the store is read only.
{ pkgs, ... }:
let
  agy = pkgs.stdenv.mkDerivation {
    pname = "agy";
    version = "1.6.4";
    src = pkgs.fetchurl {
      url = "https://storage.googleapis.com/antigravity-public/antigravity-cli/1.6.4-4620199824064512/linux-x64/cli_linux_x64.tar.gz";
      sha512 = "ec5844c3130cd78b9ccdb10ec9bf6f6ec960933b4cc3efe7c23c6a80b4635591d2a4b3cc9d8e25c5afe0b60adddca3452cbea67112bade42f09240ad5e1d3272";
    };
    nativeBuildInputs = [ pkgs.autoPatchelfHook ];
    buildInputs = [ pkgs.stdenv.cc.cc.lib ];
    sourceRoot = ".";
    dontStrip = true;
    installPhase = "install -Dm755 antigravity $out/bin/agy";
  };

  # A static program, which carries its own data after its sections.
  muse = pkgs.runCommand "muse-1.5.5-R11585.1" {
    src = pkgs.fetchurl {
      name = "muse-x86-linux";
      url = "https://lookaside.facebook.com/lookaside/muse/download/?channel=muse&version=1.5.5-R11585.1&file=muse-x86-linux";
      sha256 = "cd34211ca3e22a1847108c0ea2631a54f5e682b5c4ccda2312443685cde409af";
    };
  } "install -Dm755 $src $out/bin/muse";

  # PACKAGE's program NAME, with its page and the variables that turn its
  # updater off.
  agent = name: package: environment: {
    inherit package environment;
    program = "bin/${name}";
    pages = [ (../../../man/man1 + "/${name}.1") ];
    desktop = null;
  };
in
{
  nixpkgs.config.allowUnfreePackages = [ "claude-code" ];

  # Codex takes its update check from this file alone.
  environment.etc."codex/config.toml".text = "check_for_update_on_startup = false\n";

  environment.systemPackages = import ./packages.nix { inherit pkgs; };

  rach2.apps = {
    agy = agent "agy" agy { AGY_CLI_DISABLE_AUTO_UPDATE = "true"; };
    claude = agent "claude" pkgs.claude-code { DISABLE_AUTOUPDATER = "1"; };
    codex = agent "codex" pkgs.codex { };
    muse = agent "muse" muse { };
    opencode = agent "opencode" pkgs.opencode { OPENCODE_DISABLE_AUTOUPDATE = "true"; };
  };
}
