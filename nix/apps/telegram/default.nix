# The Telegram Desktop project's Linux x64 release.
{ pkgs, ... }:
let
  version = "7.5.2";
  # The vendor's build updates itself unless a file of its
  # externalupdater.d names its path, as a distribution's package does. With
  # its updater off it gives its window the id org.telegram.desktop, makes no
  # menu entry of its own, and registers its links with the name it is
  # started under.
  package = pkgs.runCommand "telegram-desktop-${version}-upstream" {
    src = pkgs.fetchurl {
      url = "https://github.com/telegramdesktop/tdesktop/releases/download/v${version}/td-setup-linux-x64-${version}.tar.xz";
      sha256 = "c7a750dab53ae250e778d7b9ed2980fc81c78b5e5330ba1343c121e98fc0406b";
    };
    license = pkgs.fetchurl {
      url = "https://raw.githubusercontent.com/telegramdesktop/tdesktop/v${version}/LICENSE";
      sha256 = "a728b65d02eeaf6b50c075a33b76107c652c3e5a12ff67f53682c83d47a23e1e";
    };
    icon = pkgs.fetchurl {
      url = "https://raw.githubusercontent.com/telegramdesktop/tdesktop/v${version}/Telegram/Resources/art/icon256.png";
      sha256 = "3fb1400c7dc9bbc3b5cb3ffedcbf4a9b09c53e28b57a7ff33a8a6b9048864090";
    };
    nativeBuildInputs = [ pkgs.xz ];
  } ''
    mkdir -p "$out"
    tar -xJf "$src" -C "$out"
    test -x "$out/Telegram/Telegram"
    install -m 644 "$license" "$out/Telegram/LICENSE"
    install -m 644 "$icon" "$out/Telegram/telegram.png"
    mkdir "$out/Telegram/externalupdater.d"
    echo "$out/Telegram/Telegram" > "$out/Telegram/externalupdater.d/rach2.conf"
  '';
in
{
  rach2.apps.telegram-desktop = {
    inherit package;
    program = "Telegram/Telegram";
    pages = [ ../../../man/man1/telegram-desktop.1 ];
    argv0 = "telegram-desktop";
    libraries = p: [
      p.libxcb-cursor
      p.libxcb-keysyms
      p.libxcb-render-util
      p.libxcb-util
      p.libxcb-wm
      p.stdenv.cc.cc.lib
    ];
    # Named by the window's id, so that the panel's list of windows finds
    # its icon, and run as Telegram registers its links, so that it finds
    # this entry their handler and writes none of its own.
    desktop = {
      name = "org.telegram.desktop";
      exec = "telegram-desktop -- %u";
      desktopName = "Telegram Desktop";
      icon = "${package}/Telegram/telegram.png";
      startupWMClass = "TelegramDesktop";
      categories = [ "Network" "InstantMessaging" ];
      mimeTypes = [
        "x-scheme-handler/tg"
        "x-scheme-handler/ton"
        "x-scheme-handler/tonsite"
      ];
    };
  };
}
