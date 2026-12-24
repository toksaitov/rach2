// The external script editors that Unity's packages for Visual Studio and for
// Rider find, listed and started by the packages' own code without Unity.
//
//   unity-editors
//   unity-editors open NAME SOLUTION FILE LINE COLUMN
//
// The first form prints a line for each editor that Unity's list would show:
// its name there, its path and, for Rider, the path with every link followed
// and the plugins beside it that the package can load into Unity's editor. The
// second starts the one editor whose name begins with NAME on FILE of
// SOLUTION, with the arguments that Unity gives it. The status is 0 when that
// worked, 1 when no editor was found or the one named could not be started, or
// when Rider's package would refuse the Rider it found, and 2 for a wrong
// usage.
//
// The packages' sources are compiled beside this file (../editors.nix), which
// supplies the few names of Unity's editor that they use.

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Web.Script.Serialization;
using Microsoft.Unity.VisualStudio.Editor;
using Packages.Rider.Editor.Util;
using Unity.CodeEditor;

namespace UnityEngine
{
    public enum OperatingSystemFamily { Other, MacOSX, Windows, Linux }

    public static class SystemInfo
    {
        public static OperatingSystemFamily operatingSystemFamily => OperatingSystemFamily.Linux;
    }

    public static class Application
    {
        public static string dataPath => Directory.GetCurrentDirectory();
    }

    /** Unity's reader, which fills public fields and passes over other keys. */
    public static class JsonUtility
    {
        public static T FromJson<T>(string json) => new JavaScriptSerializer().Deserialize<T>(json);

        public static object FromJson(string json, Type type) =>
            new JavaScriptSerializer().Deserialize(json, type);
    }

    public static class Debug
    {
        public static void Log(object said) => Console.Error.WriteLine("unity-editors: log: " + said);
        public static void LogWarning(object said) => Log(said);
        public static void LogError(object said) => Log(said);
        public static void LogException(Exception said) => Log(said);
    }
}

namespace Unity.CodeEditor
{
    public static class CodeEditor
    {
        public struct Installation
        {
            public string Name;
            public string Path;
        }
    }
}

namespace JetBrains.Annotations
{
    internal class NotNullAttribute : Attribute { }
}

namespace Microsoft.Unity.VisualStudio.Editor
{
    internal static class MSBuildProjectIntegration
    {
        public static string SolutionFileName => "Project.slnx";
    }
}

namespace Packages.Rider.Editor
{
    /** The package's RiderScriptEditor as its search uses it, no editor chosen yet. */
    internal static class RiderScriptEditor
    {
        public static string CurrentEditor => "";

        public static bool IsRiderOrFleetInstallation(string path) =>
            !string.IsNullOrEmpty(path) &&
            new FileInfo(path).Name.StartsWith("rider", StringComparison.OrdinalIgnoreCase);
    }
}

internal static class Editors
{
    /** Find the editors, then list them or open a file in one, as the head of this file says. */
    private static int Main(string[] args)
    {
        var codes = Discovery.GetVisualStudioInstallations().ToList();
        var riders = new Packages.Rider.Editor.Discovery().PathCallback();

        if (args.Length == 0)
            return List(codes, riders);
        if (args.Length != 6 || args[0] != "open" || !int.TryParse(args[4], out var line) ||
            !int.TryParse(args[5], out var column))
        {
            Console.Error.WriteLine("usage: unity-editors [open NAME SOLUTION FILE LINE COLUMN]");
            return 2;
        }
        return Open(codes, riders, args[1], args[2], args[3], line, column);
    }

    /** Print each editor found. Returns the program's status. */
    private static int List(List<IVisualStudioInstallation> codes, CodeEditor.Installation[] riders)
    {
        var usable = true;
        foreach (var code in codes.Select(c => c.ToCodeEditorInstallation()))
            Console.WriteLine($"{code.Name}: {code.Path}");
        foreach (var rider in riders)
        {
            Console.WriteLine($"{rider.Name}: {rider.Path}");
            usable &= Usable(rider.Path);
        }
        if (codes.Count + riders.Length == 0)
            Console.Error.WriteLine("unity-editors: no editor found");
        return usable && codes.Count + riders.Length > 0 ? 0 : 1;
    }

    /**
     * Do what the package does with a Rider once it is chosen, and print what comes of it: follow
     * every link in PATH, look at the name again and find the plugins beside bin/. Returns whether
     * the package would take it.
     */
    private static bool Usable(string path)
    {
        var real = FileSystemUtil.GetFinalPathName(path);
        var named = Packages.Rider.Editor.RiderScriptEditor.IsRiderOrFleetInstallation(real);
        Console.WriteLine($"  follows to {real}, " + (named ? "a Rider" : "no Rider by its name"));
        try
        {
            var plugins = Path.Combine(real, "../../plugins/rider-unity/EditorPlugin");
            foreach (var plugin in Directory.GetFiles(plugins, "JetBrains.Rider.Unity.Editor.Plugin.*.dll"))
                Console.WriteLine($"  plugin {Path.GetFileName(plugin)}");
            return named;
        }
        catch (IOException e)
        {
            Console.WriteLine($"  no plugin: {e.Message}");
            return false;
        }
    }

    /** Start the first editor whose name begins with NAME. Returns the program's status. */
    private static int Open(List<IVisualStudioInstallation> codes, CodeEditor.Installation[] riders,
                            string name, string solution, string file, int line, int column)
    {
        var code = codes.FirstOrDefault(c => c.ToCodeEditorInstallation().Name.StartsWith(name));
        if (code != null)
            return code.Open(file, line, column, solution) ? 0 : 1;
        var rider = riders.FirstOrDefault(r => r.Name.StartsWith(name));
        if (rider.Path != null)
            return Packages.Rider.Editor.Discovery.RiderFileOpener.OpenFile(rider.Path, solution, file,
                                                                            line, column) ? 0 : 1;
        Console.Error.WriteLine($"unity-editors: no editor found whose name begins with {name}");
        return 1;
    }
}
