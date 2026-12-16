# The Telegram Desktop project's Linux x64 release.
{ pkgs, ... }:
let
  version = "7.5.2";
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
  '';
in
{
  rach2.apps.telegram-desktop = {
    inherit package;
    program = "Telegram/Telegram";
    arguments = [ "-noupdate" ];
    environment.DESKTOPINTEGRATION = "1";
    libraries = p: [
      p.libxcb-cursor
      p.libxcb-keysyms
      p.libxcb-render-util
      p.libxcb-util
      p.libxcb-wm
      p.stdenv.cc.cc.lib
    ];
    desktop = {
      desktopName = "Telegram Desktop";
      icon = "${package}/Telegram/telegram.png";
      startupWMClass = "TelegramDesktop";
      categories = [ "Network" "InstantMessaging" ];
      mimeTypes = [ "x-scheme-handler/tg" ];
    };
  };
}
