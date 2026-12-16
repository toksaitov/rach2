# The Document Foundation's amd64 release and Russian language pack.
{ pkgs, ... }:
let
  version = "26.8.3";
  name = "LibreOffice_${version}_Linux_x86-64_deb";
  base = "https://download.documentfoundation.org/libreoffice/stable/${version}/deb/x86_64";
  package = pkgs.runCommand "libreoffice-${version}-upstream" {
    srcs = [
      (pkgs.fetchurl {
        url = "${base}/${name}.tar.gz";
        sha256 = "e7cd3538e85818ff9dd9bb65386769fde927011242aace5a144989f4000dcabf";
      })
      (pkgs.fetchurl {
        url = "${base}/${name}_langpack_ru.tar.gz";
        sha256 = "bd272a153232dcfe7fadeffea235087939bce072458441d59285e70b0232b84e";
      })
    ];
    nativeBuildInputs = [ pkgs.dpkg ];
  } ''
    for src in $srcs; do
      tar -xf "$src"
    done
    mkdir -p "$out"
    for deb in LibreOffice_*/DEBS/*.deb; do
      dpkg-deb --fsys-tarfile "$deb" | tar -x -C "$out" --no-same-owner --no-same-permissions
    done
    test -x "$out/opt/libreoffice26.8/program/soffice"
  '';
  # The vendor's entries of the six programs, which name every type each one
  # opens, Microsoft's among them, with this launcher and the icon's own path.
  entries = pkgs.runCommand "libreoffice-entries" { } ''
    mkdir -p "$out/share/applications"
    for app in writer calc impress draw math base; do
      icon="${package}/usr/share/icons/hicolor/128x128/apps/libreoffice26.8-$app.png"
      test -e "$icon"
      sed -e 's/^Exec=libreoffice26\.8 /Exec=libreoffice /' \
          -e 's/^\(Name.*\)LibreOffice 26\.8 /\1LibreOffice /' \
          -e "s|^Icon=libreoffice26\.8-.*|Icon=$icon|" \
          "${package}/opt/libreoffice26.8/share/xdg/$app.desktop" \
          > "$out/share/applications/libreoffice-$app.desktop"
      grep -q "^Exec=libreoffice --$app %U" "$out/share/applications/libreoffice-$app.desktop"
    done
  '';
in
{
  rach2.apps.libreoffice = {
    inherit package;
    program = "opt/libreoffice26.8/program/soffice";
    pages = [ ../../../man/man1/libreoffice.1 ];
    # LibreOffice shows the language of LC_MESSAGES and reads no LANGUAGE,
    # so a Kyrgyz session, with no Kyrgyz pack, would give it English.
    locales = [
      "en_US.UTF-8"
      "ru_RU.UTF-8"
    ];
    libraries = p: [
      p.libice
      p.libsm
      p.libxinerama
      p.stdenv.cc.cc.lib
      p.zlib
    ];
    desktop = {
      desktopName = "LibreOffice";
      icon = "${package}/usr/share/icons/hicolor/128x128/apps/libreoffice26.8-startcenter.png";
      categories = [ "Office" ];
    };
  };

  environment.systemPackages = [ entries ];
}
