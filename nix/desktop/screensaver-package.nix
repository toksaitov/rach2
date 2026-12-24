# Xfce Screensaver with its Wayland idle notifier and session locker.
{ pkgs }:
let
  rev = "4d37dc9da9a1f699b86d4e6b05f4619b8eee4ee8";
  protocols = "4264185db3b7e961e7f157e1cc4fd0ab75137568";
  libwlembed = pkgs.stdenv.mkDerivation {
    pname = "libwlembed";
    version = "0.0.0-unstable-2025-07-15";
    src = pkgs.fetchurl {
      url = "https://gitlab.xfce.org/kelnos/libwlembed/-/archive/${rev}/libwlembed-${rev}.tar.bz2";
      sha256 = "de1fbbbd401dc5244e7bbb79b15865d07018ca9eb4b8177c38a9b6efaafe02ed";
    };
    # The source archive leaves the protocol submodule empty.
    postUnpack = ''
      tar -xf ${pkgs.fetchurl {
        url = "https://gitlab.freedesktop.org/wlroots/wlr-protocols/-/archive/${protocols}/wlr-protocols-${protocols}.tar.bz2";
        sha256 = "f92ea2fd9b677dce2add4aa697e2e8e2c740a1428b6f7d29eab939802ede7c01";
      }} -C "$sourceRoot/protocol/wlr-protocols" --strip-components=1
    '';
    # The saver forwards the clipboard to its unlock dialog. When a dialog
    # ended, labwc went on sending offers to the dialog's data device, whose
    # new ids the saver dropped, and a later copy made while the screen was
    # locked could then end the saver.
    patches = [ ./libwlembed-release-data-device.patch ];
    nativeBuildInputs = with pkgs; [
      meson
      ninja
      pkg-config
      python3
      wayland-scanner
      xfce4-dev-tools
    ];
    buildInputs = with pkgs; [
      glib
      gtk3
      gtk-layer-shell
      libxkbcommon
      wayland
      wayland-protocols
    ];
    mesonFlags = [
      "-Dexamples=false"
      "-Dintrospection=false"
    ];
  };
in
pkgs.xfce4-screensaver.overrideAttrs (old: {
  nativeBuildInputs = old.nativeBuildInputs ++ [ pkgs.wayland-scanner ];
  buildInputs = old.buildInputs ++ [
    libwlembed
    pkgs.libxfce4windowing
    pkgs.wayland
    pkgs.wayland-protocols
    pkgs.wayland-scanner.dev
  ];
  mesonFlags = (old.mesonFlags or [ ]) ++ [ "-Dwayland=enabled" ];
  patches = (old.patches or [ ]) ++ [
    # The lock's window was fullscreen, which GDK does not resize, so that the
    # saver drew the old size after it had acknowledged a new one and ended
    # with a protocol error, as when a client of another size takes a locked
    # remote desktop, which then stayed locked and black.
    ./screensaver-resize.patch
    # A call of SimulateUserActivity put off a lock that was due some minutes
    # after the saver, though nobody was there.
    ./screensaver-lock-due.patch
    # The unlock dialog looked for the wallpaper under the monitor's model,
    # where xfdesktop saves it under the connector, and drew Xfce's own picture
    # for want of it. The saver tells it the place, by the workspace too, and
    # what it draws where nothing is set is Rach2's default.
    ./screensaver-wallpaper.patch
  ];
})
