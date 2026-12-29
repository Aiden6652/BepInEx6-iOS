using System;
using System.IO;
using System.Runtime.InteropServices;
using BepInEx.Preloader.Core;

namespace BepInEx.Unity.IL2CPP;

/// <summary>
///     Native iOS doorstop entrypoint invoked by the embedded MonoVM host.
///     All iOS path mapping is implemented here in managed source; no Doorstop
///     environment variables are required.
/// </summary>
public static class IOSDoorstop
{
    private const int RTLD_NOW = 0x2;

    [DllImport("libSystem.dylib", EntryPoint = "_NSGetExecutablePath",
        CallingConvention = CallingConvention.Cdecl)]
    private static extern int NSGetExecutablePath(byte[] buffer, ref uint size);

    [DllImport("libSystem.dylib", EntryPoint = "dlopen",
        CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
    private static extern IntPtr dlopen(string path, int mode);

    public static void Start()
    {
        var appBundle = GetAppBundlePath();
        if (string.IsNullOrEmpty(appBundle))
            throw new InvalidOperationException("iOS: cannot locate the app bundle");

        var unityFramework = FindUnityFramework(appBundle);
        if (string.IsNullOrEmpty(unityFramework))
            throw new InvalidOperationException("iOS: UnityFramework not found in " + appBundle);

        var home = Environment.GetEnvironmentVariable("HOME") ?? "/var/mobile";
        var bepinRoot = Path.Combine(home, "Documents", "BepInEx");
        var coreDir = Path.Combine(bepinRoot, "core");

        Directory.CreateDirectory(coreDir);
        Directory.CreateDirectory(Path.Combine(bepinRoot, "plugins"));
        Directory.CreateDirectory(Path.Combine(bepinRoot, "patchers"));
        Directory.CreateDirectory(Path.Combine(bepinRoot, "interop"));
        Directory.CreateDirectory(Path.Combine(bepinRoot, "config"));

        EnvVars.SetIOS(appBundle, unityFramework, coreDir);

        // NativeLibrary.TryLoad("GameAssembly") in IL2CPPChainloader is redirected
        // to UnityFramework via IOSNative.LoadUnityFramework().
        IOSNative.RegisterUnityFramework(unityFramework);

        UnityPreloaderRunner.PreloaderMain();
    }

    private static string GetAppBundlePath()
    {
        var buf = new byte[1024];
        uint size = (uint)buf.Length;
        if (NSGetExecutablePath(buf, ref size) != 0)
            return null;
        var exe = System.Text.Encoding.UTF8.GetString(buf, 0, Array.IndexOf(buf, (byte)0));
        var slash = exe.LastIndexOf('/');
        if (slash <= 0) return null;
        var dir = exe.Substring(0, slash);
        var app = dir.LastIndexOf(".app/", StringComparison.Ordinal);
        return app >= 0 ? exe.Substring(0, app + 4) : dir;
    }

    private static string FindUnityFramework(string appBundle)
    {
        var direct = new[]
        {
            Path.Combine(appBundle, "Frameworks", "UnityFramework.framework", "UnityFramework"),
            Path.Combine(appBundle, "UnityFramework.framework", "UnityFramework"),
        };
        foreach (var path in direct)
            if (File.Exists(path) && dlopen(path, RTLD_NOW) != IntPtr.Zero)
                return path;

        var frameworks = Path.Combine(appBundle, "Frameworks");
        if (Directory.Exists(frameworks))
            foreach (var dir in Directory.GetDirectories(frameworks, "*.framework"))
            {
                var candidate = Path.Combine(dir, Path.GetFileName(dir).Replace(".framework", ""));
                if (File.Exists(candidate) && dlopen(candidate, RTLD_NOW) != IntPtr.Zero)
                    return candidate;
            }

        return null;
    }
}
