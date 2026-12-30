# BepInEx6-iOS

BepInEx 6 完整加载链的 iOS (arm64) **全量源码级原生移植**，面向调试 JIT（StikDebug / debugserver 附加，`CS_DEBUGGED`）。PC 模组（含 Il2CppInterop）零改动。

整条链（BepInEx、HarmonyX、MonoMod.RuntimeDetour/Utils、Il2CppInterop、Dobby、Chainloader、MonoVM 宿主）全部以源码纳入本仓库并 `ProjectReference` 联编，零链上 NuGet 二进制依赖。iOS 路径映射、UnityFramework 加载、metadata 定位、代码页翻转、ARM64 detour 全在源码层实现，不靠环境变量喂给上游，无适配/兼容层。详见 [PORTING.md](PORTING.md)。

## 启动链

```
注入 libBepInEx6IOS.dylib（constructor 第一行 R193 裸落盘打点 → R160 PT_TRACE_ME 清 CS_HARD）
  └─ 8MB boot 线程 + 主线程泵 CFRunLoop（PC Doorstop 同步阻塞语义）
  └─ 等待 CS_DEBUGGED / P_TRACED（默认 60s）
  └─ JIT 写路线冒烟 E/F/G/A/B/C/D（vm_region_64 真实保护位校验）
  └─ mach 异常端口（task + 全线程 thread 级） + stdio 管道捕获
  └─ MonoVM (自编译 dotnet/runtime v8.0.32 + iOS JIT/W^X 补丁, MAP_JIT, aot_only=0, 纯 IL BCL)
  └─ 链式崩溃取证 + JIT 页 SIGBUS 自愈
  └─ dllmap: libSystem.* shim / dobby / GameAssembly* → 本 dylib / UnityFramework
  └─ 主线程 mono_thread_attach + 加载 BepInEx/core/BepInEx.Unity.IL2CPP.dll
       └─ BepInEx.Unity.IL2CPP.IOSDoorstop.Start()
            └─ EnvVars.SetIOS() + 原生定位 UnityFramework
            └─ UnityPreloaderRunner.PreloaderMain()
                 └─ Paths.cs / PlatformUtils.cs / Il2CppInteropManager.cs (iOS 原生分支)
                 └─ IL2CPPChainloader.Initialize() → Execute() → HarmonyX → plugins
```

## 源码级 iOS 改动（`upstream/BepInEx/`）

| 文件 | 改动 |
|---|---|
| `BepInEx.Core/Paths.cs` | `_NSGetExecutablePath` 定位 .app；`GameRootPath`→`Documents`，`BepInExRootPath`→`Documents/BepInEx`，`GameDataPath`→bundle/UnityFramework |
| `BepInEx.Preloader.Core/PlatformUtils.cs` | 嵌入式 Mono 在 iOS 上报 MacOSX，改用 iOS 独占文件系统标记识别；冻结保护 + 64 位 ARM 标记 |
| `BepInEx.Preloader.Core/EnvVars.cs` | `SetIOS()` 由托管入口直接填充，不经 Doorstop 环境变量 |
| `Runtimes/Unity/BepInEx.Unity.IL2CPP/IOS/` | `IOSDoorstop` 原生入口、`IOSNative` UnityFramework 加载 |
| `DoorstopEntrypoint.cs` / `UnityPreloadRunner.cs` | iOS 日志目录、跳过 Windows Mutex/MessageBox/NotifySend；Cecil BCL 路径检查 |
| `IL2CPPChainloader.cs` / `Preloader.cs` / `Il2CppInteropManager.cs` | `GameAssembly` → `UnityFramework`；metadata 路径、关闭运行时 interop 生成与 xref |

## execute-only 代码页翻转（Dobby 源码补丁，无 brk）

AUI 仓库真机验证的 R110~R218 翻转方案已剥离 brk 路径后纳入 `ios-host/dobby/`；CI 上从同源 Dobby commit `b0176de` 重编三个 `.o` 并替换进 `libdobby.a`：

- `InstructionRelocationARM64.cc.patched`：重定位读源指令改 `vm_read`（APRR execute-only 页 CPU `ldr` 必 SIGSEGV）
- `InterceptRouting.cpp.patched`：保存原指令 / hex 日志改 `vm_read`
- `code-patch-tool-darwin.cc.patched`：`vm_read` 整页读源 + R200 签名页转匿名页 + R216 自造页自写分流 + R213 `vm_write` 读回校验，`R146ThreadFreeze` 微秒窗口

`dobby_shim.c` 只做 BepInEx 6 两段式 API（`DobbyPrepare`/`DobbyCommit`/`DobbyDestroy`）薄封装，不碰页权限；`dobby.cpp.o` 从归档移除以免上游 `DobbyDestroy` 写回签名页崩溃。

## 仓库结构

| 路径 | 说明 |
|---|---|
| `upstream/BepInEx/` | BepInEx 6 上游源码副本 + iOS 原生分支 |
| `chain/HarmonyX/` | HarmonyX v2.10.2 源码 |
| `chain/MonoMod/` | MonoMod v22.07.31.01 源码（含 Common 共享源码 + iOS detour 平台） |
| `chain/Il2CppInterop/` | Il2CppInterop v1.6.0 源码（含 iOS DllImportResolver / dyld 定位） |
| `chain/Dobby/` | Dobby `b0176de` 同源源码（供 iOS 重编） |
| `ios-host/host.c` | iOS 原生 MonoVM 宿主 + JIT 路线探测 + 崩溃取证/SIGBUS 自愈 |
| `ios-host/code_page.c` | 全链共用的 execute-only 代码页原语（vm_read / R200 翻转 / MAP_JIT / AAPCS64 stub 生成器） |
| `ios-host/aapcs64_stub.S` | AAPCS64 native→managed 桥接（x8 sret / HFA 返回归一化） |
| `ios-host/dobby_shim.c` | Dobby 两段式 API 桥接 |
| `ios-host/dobby/` | iOS arm64 `libdobby.a`、源码补丁、重编脚本 |
| `ios-host/mono/build_mono_ios.sh` | 从 dotnet/runtime v8.0.32 自编译 patched MonoVM（官方 iOS 包在 `mono_arch_init` 必崩） |
| `ios-host/build-ios.sh` | 自编译 MonoVM、重编 Dobby、链接 dylib、组装 core 包 |
| `.github/workflows/build-ios.yml` | Actions：全链源码联编 + 自编译 MonoVM（带缓存）+ 交叉编译 iOS 宿主，产出 `BepInEx6-iOS` |

## 构建

推送 `main` 即触发 Actions，下载 `BepInEx6-iOS` artifact：

```
libBepInEx6IOS.dylib
BepInEx/core/*.dll        # .NET 8 纯 IL BCL + BepInEx 6 全链 + 依赖
BepInEx/config/BepInEx.cfg
native/libSystem.*.dylib  # fallback
```

## 部署

1. 脱壳目标 IPA，把 `libBepInEx6IOS.dylib` 注入 `*.app/`
2. 把 `BepInEx/core/` 拷进 `*.app/BepInEx/core/`（只读 bundle，宿主首次启动时同步到 `Documents/BepInEx/core`）
3. 重签名（`com.apple.private.skip-library-validation`、`dynamic-codesigning`）
4. 调试 JIT 附加后启动 App
5. 插件放 `$HOME/Documents/BepInEx/plugins/`，宿主日志在 `$HOME/Documents/BepInEx/BepInEx6-iOS-host.log`

## 宿主环境变量（仅宿主自身）

| 变量 | 作用 |
|---|---|
| `BEPINEX6_JIT_WAIT_MS` | 等待调试器附加超时（默认 60000ms） |
| `BEPINEX6_IOS_UNITY_FRAMEWORK` | 手动指定 UnityFramework 路径（默认自动查找） |

宿主运行期（R160 CS_HARD 清除、R176 mach 异常端口、R158/R220/R221 崩溃取证与 JIT 页自愈、R193 裸落盘、六路线 JIT 冒烟、8MB 栈、日志轮转）与自编译 MonoVM 脚本均移植自 [AUI-Mod-Loader](https://github.com/Aiden6652/AUI-Mod-Loader) 的真机验证实现，clone 到本地副本后剥离 Nebula 专属逻辑；原仓库未做任何修改。

## 第三方组件

- BepInEx 6 — LGPL-2.1-only
- .NET 8 MonoVM (`Microsoft.NETCore.App.Runtime.Mono.*`) — MIT
- Dobby (jmpews/Dobby, `b0176de`) + iOS execute-only 补丁
