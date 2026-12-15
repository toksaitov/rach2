# The system's languages: English, Russian and Kyrgyz, their UTF-8 locales,
# fonts with every Cyrillic letter the two need, the three keyboards, and the
# choice of a user's language, which their next login shows.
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
  '';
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
