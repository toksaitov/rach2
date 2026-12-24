# Microsoft's Stable build and its browser callback entry.
{ config, lib, pkgs, ... }:
let
  version = "1.150.0";
  package = pkgs.runCommand "vscode-${version}-upstream" {
    src = pkgs.fetchurl {
      name = "code_${version}-1796795979_amd64.deb";
      url = "https://update.code.visualstudio.com/${version}/linux-deb-x64/stable";
      sha256 = "62f0f3444fd6da00b5cbb5112e35c32d974913be7d19aa9c3b42eafc20dd706e";
    };
    nativeBuildInputs = [ pkgs.dpkg ];
  } ''
    test "$(dpkg-deb -f "$src" Version)" = "${version}-1796795979"
    mkdir -p "$out"
    dpkg-deb --fsys-tarfile "$src" | tar -x -C "$out" --no-same-owner --no-same-permissions
    test -x "$out/usr/share/code/bin/code"
  '';

  # What Unity's package for Code reads: from /usr/local/bin/code it follows
  # one link, and takes the version from resources/app/package.json beside the
  # bin/ that the link leads into.
  found = pkgs.runCommand "code-usr-local" { } ''
    mkdir -p "$out/bin" "$out/resources/app"
    ln -s ${config.rach2.apps.code.launcher}/bin/code "$out/bin/code"
    ln -s ${package}/usr/share/code/resources/app/package.json "$out/resources/app/package.json"
    test -x "$out/bin/code"
    test -f "$out/resources/app/package.json"
  '';
in
{
  fonts.fontconfig.confPackages = lib.mkIf config.fonts.fontconfig.enable [
    (import ./font-cache.nix {
      inherit pkgs package;
      fonts = config.fonts.packages;
    })
  ];

  rach2.apps.code = {
    inherit package;
    program = "usr/share/code/bin/code";
    pages = [ ../../../man/man1/code.1 ];
    libraries = p: [ p.curl p.stdenv.cc.cc.lib ];
    desktop = {
      desktopName = "Visual Studio Code";
      icon = "${package}/usr/share/pixmaps/vscode.png";
      startupWMClass = "Code";
      categories = [ "Development" "IDE" ];
      mimeTypes = [ "text/plain" "inode/directory" ];
    };
  };

  # For programs that look in fixed places and not along PATH, as Unity's
  # editor does. It tries /usr/bin/code and /bin/code too, which are one file
  # here, since /bin is a link to usr/bin, and would list Code twice.
  systemd.tmpfiles.settings.rach2-vscode."/usr/local/bin/code"."L+".argument = "${found}/bin/code";

  environment.etc."rach2/vscode-language-pack-ru.vsix".source = pkgs.fetchurl {
    name = "vscode-language-pack-ru-1.148.2026121217.vsix";
    url = "https://MS-CEINTL.gallerycdn.vsassets.io/extensions/ms-ceintl/vscode-language-pack-ru/1.148.2026121217/1797096296811/Microsoft.VisualStudio.Services.VSIXPackage";
    sha256 = "18151ec2d5061bb39bab5dc9caef619fc5f95c07d9e00cce4671f60eff4f5a56";
  };

  environment.systemPackages = [
    (pkgs.makeDesktopItem {
      name = "code-url-handler";
      desktopName = "Visual Studio Code URL Handler";
      exec = "code --open-url %U";
      noDisplay = true;
      mimeTypes = [ "x-scheme-handler/vscode" ];
    })
  ];
}
