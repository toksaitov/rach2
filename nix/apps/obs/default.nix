# OBS Studio of the pinned nixpkgs.
{ pkgs, ... }:
{
  rach2.apps.obs = {
    package = pkgs.obs-studio;
    program = "bin/obs";
    pages = [ ../../../man/man1/obs.1 ];
    desktop = {
      # OBS's own entry's id, which a panel's launcher may name.
      name = "com.obsproject.Studio";
      desktopName = "OBS Studio";
      genericName = "Streaming/Recording Software";
      comment = "Free and Open Source Streaming/Recording Software";
      icon = "${pkgs.obs-studio}/share/icons/hicolor/scalable/apps/com.obsproject.Studio.svg";
      startupWMClass = "obs";
      startupNotify = true;
      categories = [
        "AudioVideo"
        "Recorder"
      ];
    };
  };
}
