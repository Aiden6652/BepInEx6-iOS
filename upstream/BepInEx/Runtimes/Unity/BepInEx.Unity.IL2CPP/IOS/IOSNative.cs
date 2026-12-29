using System;
using System.IO;
using System.Runtime.InteropServices;

namespace BepInEx.Unity.IL2CPP;

/// <summary>
///     iOS native runtime primitives: UnityFramework loading and code-page helpers.
/// </summary>
internal static class IOSNative
{
    internal static readonly bool IsIOS = Directory.Exists("/System/Library/AccessibilityBundles");

    private static string s_unityFrameworkPath;

    internal static string UnityFrameworkPath => s_unityFrameworkPath;

    internal static void RegisterUnityFramework(string path)
    {
        s_unityFrameworkPath = path;
    }

    /// <summary>
    ///     iOS has no GameAssembly.dll; the IL2CPP runtime is exported by UnityFramework.
    /// </summary>
    internal static IntPtr LoadUnityFramework()
    {
        if (string.IsNullOrEmpty(s_unityFrameworkPath) || !File.Exists(s_unityFrameworkPath))
            return IntPtr.Zero;
        return NativeLibrary.Load(s_unityFrameworkPath);
    }
}
