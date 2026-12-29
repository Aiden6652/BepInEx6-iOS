# BepInEx 6 → iOS 全量源码级移植清单

范围：**整条加载链**，不是单个 BepInEx。所有托管组件以源码纳入本仓库并 `ProjectReference` 联编，零链上 NuGet 二进制引用；iOS 差异全部在源码层实现，不用环境变量喂变量，无适配/兼容层。

## 组件与版本

| 组件 | 上游版本 | 位置 | 联编方式 |
|---|---|---|---|
| BepInEx 6 | 6.0.0 | `upstream/BepInEx` | 源码 |
| HarmonyX (0Harmony) | v2.10.2 | `chain/HarmonyX` | 源码 |
| MonoMod.Utils / RuntimeDetour / Common | v22.07.31.01 | `chain/MonoMod` | 源码 |
| Il2CppInterop (Common/Runtime/Generator/HarmonySupport) | v1.6.0 | `chain/Il2CppInterop` | 源码 |
| Dobby | b0176de | `chain/Dobby` + `ios-host/dobby` | iOS 源码重编 |
| MonoVM 宿主 | .NET 8 Mono ios-arm64 | `ios-host` | arm64 dylib |

## 源码级 iOS 改动

### 1. BepInEx (`upstream/BepInEx`)
- `BepInEx.Core/IOS/IOSPlatform.cs`（新增）：`_NSGetExecutablePath` / `NSHomeDirectory`、`.app` bundle 与 UnityFramework 定位、可写 `Documents/BepInEx` 根。
- `BepInEx.Core/Paths.cs`：iOS 根映射（`GameRootPath`/`BepInExRootPath`/`GameDataPath`/`ManagedPath`/`PluginPath`/`ConfigPath`/`CachePath`），从 libSystem 取路径，不用 `HOME` 变量。
- `BepInEx.Preloader.Core/PlatformUtils.cs`：嵌入式 Mono 在 iOS 上报 MacOSX，改为从 iOS 专属文件系统标记判定 `Platform.iOS | Bits64 | ARM`，并避开 macOS 专用 `sysctl` 分支。
- `BepInEx.Preloader.Core/EnvVars.cs`：`SetIOS` 原生填充 Doorstop 字段，`LoadVars` 在 iOS 不覆写。
- `Runtimes/Unity/BepInEx.Unity.IL2CPP/IOS/IOSDoorstop.cs`、`IOSNative.cs`（新增）：iOS 入口、UnityFramework `dlopen` + `il2cpp_init` 校验、路径创建。
- `DoorstopEntrypoint.cs`：iOS 跳过 `Global\` Mutex、MessageBox、NotifySend，异常日志落 `Documents/BepInEx`。
- `UnityPreloadRunner.cs`：Cecil 平台程序集目录从 `Paths.ManagedPath` 派生。
- `Preloader.cs`、`IL2CPPChainloader.cs`、`Il2CppInteropManager.cs`：`GameAssembly` → UnityFramework；metadata 路径 `{GameDataPath}/Managed/Metadata/global-metadata.dat`；禁用运行时下载 base libraries 与 xref 扫描。
- 全部 `PackageReference` (HarmonyX / MonoMod) 改为 in-tree `ProjectReference`。

### 2. MonoMod / HarmonyX (`chain/MonoMod`, `chain/HarmonyX`)
- `MonoMod.Common/RuntimeDetour/Platforms/Native/DetourNativeIOSPlatform.cs`（新增）：实现 `IDetourNativePlatform`，AArch64 跳板写入走宿主 `BepInEx6IOS_*` 原生页翻转（vm_read + 签名页转匿名页 + 严格 W^X），`FlushICache` 走 `sys_icache_invalidate`，`MemAlloc` 走 `MAP_JIT`，彻底绕开 iOS 上失效的 `mprotect`/libc/Mono 平台后端和 ARM shellcode 刷缓存。
- `MonoMod.Common/RuntimeDetour/DetourHelper.cs`：`DetourHelper.Native` 在 iOS 上选择 `DetourNativeIOSPlatform`。
- HarmonyX 的 `NativeDetourMethodPatcher` 随 `NativeDetour` 自动走 iOS 后端，源码无兼容层补丁。
- HarmonyX `MonoMod.RuntimeDetour` 包引用改为 in-tree `ProjectReference`。

### 3. Il2CppInterop (`chain/Il2CppInterop`)
- `Il2CppInterop.Runtime/IOS/IOSUnityFramework.cs`（新增）：`[ModuleInitializer]` 注册 `NativeLibrary.SetDllImportResolver`，把 `IL2CPP.cs` 中 300+ 个 `[DllImport("GameAssembly")]` 在源码层映射到 UnityFramework；同时实现 dyld `__TEXT` 段解析以取得真实基址/大小。
- `Il2CppInterop.Runtime/IOS/Il2CppImageInfo.cs`（新增）：替换 `ProcessModule` 抽象；`InjectorHelpers.cs` / `MemoryUtils.cs` 不再依赖 `Process.GetCurrentProcess().Modules`（.NET 8 Mono iOS 不支持）和硬编码 `GameAssembly.dll` 模块名。
- `Il2CppInterop.Common/XrefScans/XrefScannerLowLevel.cs`：iOS ARM64 上禁用 x86-only Iced 解码/execute-only 页裸读；`InjectorHelpers.FindClassInit` 走 `il2cpp_*` 原生导出替代路径。
- `Il2CppInterop.HarmonySupport`：包引用改为 in-tree `HarmonyX`。

### 4. Dobby (`ios-host/dobby`, `chain/Dobby`)
- 基于 AUI 真机验证补丁，已剥离全部 brk 路径（iOS 26 以下调试 JIT 不需要）：
  - `InstructionRelocationARM64.cc.patched`：重定位读源改 `vm_read`
  - `InterceptRouting.cpp.patched`：原序言保存改 `vm_read`
  - `code-patch-tool-darwin.cc.patched`：`vm_read` 读源页 + R200 签名页转匿名页 + R146 微秒级线程冻结 + R216 自写分流（无 brk）
- `rebuild_dobby_ios.sh` 从 `chain/Dobby` 同源 commit `b0176de` 重编三个 `.o` 并替换进 `libdobby.a`。
- `dobby_shim.c`：仅做 `DobbyPrepare/Commit/Destroy` 两阶段 API 桥接，不改权限。

### 5. 原生宿主 (`ios-host`)
- `host.c`：异步构造启动、等待调试 JIT (`CS_DEBUGGED`/`P_TRACED`)、`mono_setmmapjit(1)`、JIT 写入路线冒烟探测（路线 E `MAP_JIT(RW)→mprotect(R-X)` / 路线 A `MAP_JIT(R-X)+vm_write`）、CoreLib shim dllmap、Dobby/BepInEx6IOS dllmap、调用 `BepInEx.Unity.IL2CPP.IOSDoorstop.Start()`。
- `code_page.c`（新增）：供 MonoMod / Il2CppInterop / Dobby 共用的代码页原语（`BepInEx6IOS_ReadCode/WriteCode/MakeWritable/MakeExecutable/WriteTrampoline/AllocTrampoline/FlushICache`），与 Dobby 补丁同源 R200/R146 策略。
- `build-ios.sh`：全链 DLL 打包入 `BepInEx/core`，编译宿主与 code_page，交叉编译 arm64 iPhoneOS dylib，校验关键导出符号。

## 待真机验证的深水区（预留时间至 2028 春节，不赶）

1. `Il2CppDetourMethodPatcher.GenerateNativeToManagedTrampoline`：AAPCS64 sret(x8) / HFA 返回规则与上游 `// TODO: Handle ARM`，需在真机 Unity IL2CPP ARM64 上逐类验证值类型返回。
2. `mono_jit_set_aot_only` 与 Embedded Mono 在 iOS 下的 generic/breakpoint trampoline 行为（AUI 实测需要 aot-only 绕开 `g_assert_not_reached`），需与纯 IL BCL JIT 路线协调。
3. JIT 冒烟路线 E/A 在具体 iOS 版本 + 调试器组合下的表现，必要时扩展 R220 风格 SIGBUS 自愈。
4. Unity 版本差异：`global-metadata.dat` 实际位置、`il2cpp_init` 导出名、UnityFramework 加载时机。
