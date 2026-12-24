# `unity-editors`, for a guest: the search for external script editors of
# Unity's packages for Visual Studio, which finds VS Code, and for Rider, in
# the packages' own code, run by Mono as Unity's editor runs it, but without
# Unity and its licence. editors/editors.cs gives its two forms.
{ pkgs, ... }:
let
  # A package as Unity's registry gives it to the editor.
  unity =
    name: version: sha256:
    pkgs.fetchurl {
      url = "https://download.packages.unity.com/${name}/-/${name}-${version}.tgz";
      inherit sha256;
    };
  studio =
    unity "com.unity.ide.visualstudio" "2.0.31"
      "e0c09074e3d787ba11115092c522a2dada8e20d9f287ed804bff04a4092f018a";
  rider =
    unity "com.unity.ide.rider" "3.1.3"
      "48bcbcd93420eaf2d7088fd7253f24639aca08bb0e47765631603cee7ce14045";
  editors = pkgs.runCommand "unity-editors" { nativeBuildInputs = [ pkgs.mono ]; } ''
    mkdir -p studio rider "$out/bin" "$out/lib"
    tar -xzf ${studio} -C studio --strip-components=1
    tar -xzf ${rider} -C rider --strip-components=1
    cp rider/Rider/Editor/JetBrains.Rider.PathLocator.dll "$out/lib/"
    csc -nologo -langversion:latest -nowarn:0436,0649 -d:UNITY_EDITOR_LINUX -d:UNITY_MSBUILD_ENABLED \
      -out:"$out/lib/unity-editors.exe" -r:"$out/lib/JetBrains.Rider.PathLocator.dll" \
      -r:${pkgs.mono}/lib/mono/4.5/Facades/netstandard.dll -r:System.Web.Extensions.dll \
      ${./editors/editors.cs} \
      studio/Editor/{Discovery,FileUtility,ProcessRunner,SimpleJSON}.cs \
      studio/Editor/{VisualStudioCodeInstallation,VisualStudioInstallation}.cs \
      rider/Rider/Editor/Discovery.cs rider/Rider/Editor/Util/{FileSystemUtil,LibcNativeInterop}.cs
    printf '#!%s\nexec %s "%s" "$@"\n' ${pkgs.runtimeShell} ${pkgs.mono}/bin/mono \
      "$out/lib/unity-editors.exe" > "$out/bin/unity-editors"
    chmod +x "$out/bin/unity-editors"
  '';
in
{
  environment.systemPackages = [ editors ];
}
