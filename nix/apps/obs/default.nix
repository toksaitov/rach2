# OBS Studio 30.2.3, the GNU root's own, run from there in bubblewrap.
{ config, ... }:
let
  icons = "/run/rach2-gnu/usr/share/icons/hicolor";
in
{
  imports = [ ../gnu ];

  rach2.apps.obs = {
    package = config.rach2.gnu.program "obs" "/usr/bin/obs";
    program = "bin/obs";
    pages = [ ../../../man/man1/obs.1 ];
    desktop = {
      # The GNU root's entry's id, which a panel's launcher may name.
      name = "com.obsproject.Studio";
      desktopName = "OBS Studio";
      genericName = "Streaming/Recording Software";
      comment = "Free and Open Source Streaming/Recording Software";
      icon = "${icons}/scalable/apps/com.obsproject.Studio.svg";
      startupWMClass = "obs";
      startupNotify = true;
      categories = [
        "AudioVideo"
        "Recorder"
      ];
    };
  };
}
