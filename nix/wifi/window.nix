# The Wi-Fi window of the desktop: the GNU root's window and its button on
# the panel, wifi(1) for this system, and root's helper on the system bus,
# which runs wifi(1) and sets eth0 and wlan0 through dhcpcd for the account
# at the machine's screen. Both talk to the wpa_supplicant of ./default.nix
# through its control socket.
{ lib, pkgs, ... }:
let
  gnuDesktop = ../../vendor/gnu/desktop/root;

  # wifi(1) of Rach2's userland, built against this system's C library.
  # wpa_supplicant's control socket is where ./default.nix asks for it, and
  # its events go to the journal, which `wifi status` does not read.
  wifi = pkgs.runCommandCC "rach2-wifi-command" { } ''
    mkdir -p $out/bin
    $CC -O2 -Wall -Wextra -Werror \
        -DWIFI_CTRL_DIR='"/run/wpa_supplicant"' -DWIFI_LOG='"/dev/null"' \
        -o $out/bin/wifi ${../../utils/wifi.c}
    install -Dm644 ${../../man/man1/wifi.1} $out/share/man/man1/wifi.1
  '';

  python = pkgs.python3.withPackages (ps: [ ps.pygobject3 ]);
  # The libraries the window's GTK reaches through introspection.
  typelibs = lib.makeSearchPath "lib/girepository-1.0" (
    map lib.getLib [
      pkgs.at-spi2-core
      pkgs.gdk-pixbuf
      pkgs.glib
      pkgs.gobject-introspection
      pkgs.gtk3
      pkgs.harfbuzz
      pkgs.pango
    ]
  );

  # The window, its menu entry and its page.
  window = pkgs.runCommand "rach2-wifi-window" { } ''
    mkdir -p $out/bin
    cat > $out/bin/rach2-wifi <<EOF
    #!${pkgs.runtimeShell}
    export GI_TYPELIB_PATH=${typelibs}
    exec ${python}/bin/python3 ${gnuDesktop + "/usr/bin/rach2-wifi"} "\$@"
    EOF
    chmod +x $out/bin/rach2-wifi
    install -Dm644 ${gnuDesktop + "/usr/share/applications/rach2-wifi.desktop"} \
        $out/share/applications/rach2-wifi.desktop
    install -Dm644 ${../../man/man1/rach2-wifi.1} $out/share/man/man1/rach2-wifi.1
  '';

  # The helper, its policy on the bus, and its name, which the bus starts as
  # rach2-wifi-helper.service at the first call. Its dhcpcd is the one the
  # system runs, whose control socket it speaks.
  helper = pkgs.runCommand "rach2-wifi-helper" { } ''
    mkdir -p $out/libexec $out/share/dbus-1/system-services
    cat > $out/libexec/rach2-wifi-helper <<EOF
    #!${pkgs.runtimeShell}
    export GI_TYPELIB_PATH=${typelibs}
    export RACH2_WIFI=${wifi}/bin/wifi
    export RACH2_DHCPCD=${pkgs.dhcpcd}/bin/dhcpcd
    export RACH2_IP=${pkgs.iproute2}/bin/ip
    exec ${python}/bin/python3 ${./helper.py} "\$@"
    EOF
    chmod +x $out/libexec/rach2-wifi-helper
    install -Dm644 ${./org.rach2.Desktop.conf} $out/share/dbus-1/system.d/org.rach2.Desktop.conf
    printf '%s\n' '[D-BUS Service]' 'Name=org.rach2.Desktop' \
        "Exec=$out/libexec/rach2-wifi-helper" 'User=root' \
        'SystemdService=rach2-wifi-helper.service' \
        > $out/share/dbus-1/system-services/org.rach2.Desktop.service
  '';
in
{
  environment.systemPackages = [
    wifi
    window
  ];
  services.dbus.packages = [ helper ];

  # Started by the bus, and by nothing else; it stays once started. One that
  # ends on a signal or an error is started again, and reverts the change it
  # left waiting.
  systemd.services.rach2-wifi-helper = {
    description = "The Wi-Fi window's helper";
    serviceConfig = {
      Type = "dbus";
      BusName = "org.rach2.Desktop";
      ExecStart = "${helper}/libexec/rach2-wifi-helper";
      Restart = "on-failure";
    };
  };

  # The settings the window kept, which dhcpcd does not know: made after each
  # start of dhcpcd, which takes every card by DHCP.
  systemd.services.rach2-network = {
    description = "The network window's kept settings";
    wantedBy = [
      "multi-user.target"
      "dhcpcd.service"
    ];
    after = [ "dhcpcd.service" ];
    partOf = [ "dhcpcd.service" ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
      ExecStart = "${helper}/libexec/rach2-wifi-helper --apply";
    };
  };

  rach2.desktop.wifi = true;
}
