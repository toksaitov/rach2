# htop 3.5.3 of the pinned nixpkgs, the GNU root's version, which reads the
# settings the root's htop saved.
{ pkgs, ... }:
{
  rach2.apps.htop = {
    package = pkgs.htop;
    program = "bin/htop";
    pages = [ ../../../man/man1/htop.1 ];
    desktop = {
      desktopName = "Htop";
      genericName = "Process Viewer";
      comment = "Show System Processes";
      exec = "htop";
      terminal = true;
      icon = "${pkgs.htop}/share/icons/hicolor/scalable/apps/htop.svg";
      categories = [
        "System"
        "Monitor"
      ];
    };
  };
}
