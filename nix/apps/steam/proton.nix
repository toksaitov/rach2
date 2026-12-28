# The tree's GE-Proton (../games/proton.nix) as a tool that Steam lists beside
# Valve's: Proton's script and its settings, with a link to the runtime, which
# rach2-game shares. The script looks for user_settings.py beside itself.
{ pkgs, proton }:
pkgs.runCommand "rach2-steam-proton" { inherit proton; } ''
  mkdir "$out"
  cp -r $proton/{LICENSE,filelock.py,proton,protonfixes,toolmanifest.vdf,utilities.py,version,vulkan.py} "$out"
  ln -s $proton/files "$out/files"
  cp ${./user_settings.py} "$out/user_settings.py"
  sed -e 's/"GE-Proton[^"]*" *\/\/ Internal.*/"rach2-proton"/' \
    -e 's/"display_name" .*/"display_name" "Proton (Rach2)"/' \
    $proton/compatibilitytool.vdf > "$out/compatibilitytool.vdf"
  grep -q '"rach2-proton"' "$out/compatibilitytool.vdf"
  grep -q '"Proton (Rach2)"' "$out/compatibilitytool.vdf"
''
