# The reachability checks of a trial that replaces rach2-wifi with
# NetworkManager. The machine's peers are supplied on its own root image.
{ config, lib, pkgs, ... }:
let
  state = "/var/lib/rach2-network-trial";
  peers = "${state}/peers";
in
{
  config = lib.mkIf config.networking.networkmanager.enable {
    # A start job that never finishes would keep multi-user.target, and thus
    # the health service, waiting before its own timeout begins.
    systemd.services.NetworkManager.serviceConfig.TimeoutStartSec = 30;
    rach2.root.keep.directories = [ state ];
    rach2.health.checks.network = ''
      # The first NetworkManager candidate must be checked, even if the
      # operator forgot to supply the peers. A separate trial root can be
      # checked by supplying the same file there. Ordinary boots are free
      # to start away from the machine's network.
      line=$(cat /proc/cmdline) || return 1
      case " $line " in
        *" rach2.generation=candidate "*)
          old=$(cat /etc/rach2/generation) || return 1
          if [ ! -e "$old/etc/systemd/system/rach2-wifi.service" ] &&
             [ ! -e ${peers} ]; then
            return 0
          fi
          ;;
        *" rach2.slot=trialroot "*) [ -e ${peers} ] || return 0 ;;
        *) return 0 ;;
      esac

      # There are two words in the file: a LAN IPv4 address and a tailnet
      # peer's name. Neither goes into the journal, even on failure.
      if ! read -r lan tail extra 2>/dev/null < ${peers} ||
         [ -z "$lan" ] || [ -z "$tail" ] || [ -n "$extra" ] ||
         [[ ! "$lan" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]] ||
         [[ ! "$tail" =~ ^[a-zA-Z0-9][a-zA-Z0-9.-]*$ ]]; then
        echo "network trial needs a LAN address and a tailnet peer"
        return 1
      fi
      systemctl is-active --quiet NetworkManager.service || {
        echo "NetworkManager is not active"
        return 1
      }
      route=$(${pkgs.iproute2}/bin/ip -4 route get "$lan" 2>/dev/null) || {
        echo "no route to the LAN peer"
        return 1
      }
      # Require an on-link route through one of the physical interfaces.
      case " $route " in
        *" via "*) echo "the LAN peer is not on link"; return 1 ;;
        *" dev eth0 "*) dev=eth0 ;;
        *" dev wlan0 "*) dev=wlan0 ;;
        *) echo "the LAN peer has no physical interface"; return 1 ;;
      esac
      ${pkgs.iputils}/bin/ping -4 -I "$dev" -c 1 -W 3 "$lan" >/dev/null 2>&1 || {
        echo "the LAN peer did not answer"
        return 1
      }
      /run/current-system/sw/bin/tailscale ping --c=1 --until-direct=false \
        --timeout=5s "$tail" >/dev/null 2>&1 || {
        echo "the tailnet peer did not answer"
        return 1
      }
    '';
  };
}
