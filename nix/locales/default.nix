# The system's languages: English, Russian and Kyrgyz, their UTF-8 locales,
# fonts with every Cyrillic letter the two need, the three keyboards, the
# choice of a user's language, which their next login shows, and Firefox in
# that language.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  xkb = config.services.xserver.xkb;

  language = pkgs.runCommand "rach2-language" { } ''
    mkdir -p $out/bin $out/share/applications
    cp ${./rach2-language} $out/bin/rach2-language
    chmod +x $out/bin/rach2-language
    sed -i '2i PATH=${
      lib.makeBinPath [
        pkgs.coreutils
        pkgs.gnused
        pkgs.systemd
        pkgs.zenity
      ]
    }:$PATH' $out/bin/rach2-language
    cp ${./rach2-language.desktop} $out/share/applications/rach2-language.desktop
    install -Dm644 ${../../man/man1/rach2-language.1} $out/share/man/man1/rach2-language.1
  '';

  # Mozilla's Russian language pack for this Firefox; Mozilla makes none in
  # Kyrgyz. A pack serves one release alone, so its name holds the version:
  # another Firefox fetches its own pack, which this hash then refuses.
  firefox = pkgs.firefox;
  russian = pkgs.fetchurl {
    name = "firefox-${firefox.version}-ru.xpi";
    url = "https://releases.mozilla.org/pub/firefox/releases/${firefox.version}/linux-x86_64/xpi/ru.xpi";
    hash = "sha256-0z/zcZmxU94IRutISFBLoLumXbzZ7znTz1UB5niGoNo=";
  };
in
{
  i18n = {
    defaultLocale = lib.mkDefault "en_US.UTF-8";
    # glibc defines Kyrgyz in UTF-8 alone, under the name ky_KG; localedef
    # gives it ky_KG.utf8 too, which ky_KG.UTF-8 finds.
    extraLocales = [
      "ru_RU.UTF-8/UTF-8"
      "ky_KG/UTF-8"
    ];
  };

  # US, Russian and Kyrgyz, switched by Alt+Shift, as on Windows, whose
  # users in both countries know it.
  services.xserver.xkb = {
    layout = lib.mkDefault "us,ru,kg";
    options = lib.mkDefault "grp:alt_shift_toggle";
  };

  fonts = {
    enableDefaultPackages = true;
    packages = [
      pkgs.dejavu_fonts
      pkgs.noto-fonts
    ];
    fontconfig.defaultFonts = {
      sansSerif = [
        "Noto Sans"
        "DejaVu Sans"
      ];
      serif = [
        "Noto Serif"
        "DejaVu Serif"
      ];
      monospace = [ "DejaVu Sans Mono" ];
    };
  };

  # AccountsService keeps each account's language, as display managers read
  # it; a user sets their own through it without a password.
  services.accounts-daemon.enable = true;
  environment.systemPackages = [ language ];

  # Firefox in the session's language, which firefox.js asks for. As it
  # starts, before its first window, Firefox copies into the profile, new or
  # old, a pack it finds in distribution/extensions/locale-LANG of its own
  # directory, once LANG is among the languages asked for. nixpkgs' Firefox,
  # built without sideloading, skips a pack put among its own extensions,
  # and installs one that a policy names, as programs.firefox.languagePacks
  # does, as the window opens, without waiting for it.
  programs.firefox = {
    package = firefox.overrideAttrs (old: {
      buildCommand = old.buildCommand + ''
        install -D -m 444 ${russian} \
            "$out/lib/firefox/distribution/extensions/locale-ru/langpack-ru@firefox.mozilla.org.xpi"
      '';
    });
    autoConfig = builtins.readFile ./firefox.js;
    # The pack changes with Firefox, by Nix. Firefox would otherwise fetch
    # the newest pack of its version from Mozilla a minute after it starts
    # and swap it in under the open windows, which leaves its welcome page
    # in English.
    policies.ExtensionSettings."langpack-ru@firefox.mozilla.org".updates_disabled = true;
  };

  # Sourced by the desktop's launcher before the compositor starts, so that
  # the compositor, every program and the user's services take the language
  # and the keyboards.
  environment.etc."rach2/session.d/10-language".text = ''
    # The language the user chose with rach2-language.
    eval "$(${language}/bin/rach2-language --session 2> /dev/null || true)"
  '';
  environment.etc."rach2/session.d/20-keyboard".text = ''
    # The system's keyboards, which labwc gives every window.
    export XKB_DEFAULT_LAYOUT=${lib.escapeShellArg xkb.layout}
    export XKB_DEFAULT_VARIANT=${lib.escapeShellArg xkb.variant}
    export XKB_DEFAULT_OPTIONS=${lib.escapeShellArg xkb.options}
  '';
}
