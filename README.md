# BepInEx6-iOS

BepInEx 6 完整加载链的 iOS (arm64) 原生移植。**上游托管源码一行不改，无兼容层**：iOS 差异全部由原生宿主通过标准 Doorstop 环境变量供给，由 BepInEx 6 自己跑完 `Doorstop.Entrypoint.Start() → Preloader → IL2CPPChainloader → Il2CppInterop → HarmonyX → plugins`。

运行时依赖调试 JIT（StikDebug / debugserver 附加后内核置 `CS_DEBUGGED`，宿主据此启用 `MAP_JIT` + 纯 IL JIT）。

## 启动链

```
注入 libBepInEx6IOS.dylib（constructor 异步派发到主线程）
  └─ 等待 CS_DEBUGGED / P_TRACED
  └─ MonoVM (.NET 8, MAP_JIT, aot_only=0, 纯 IL BCL)
  └─ dllmap: 5 × libSystem.* shim → 本 dylib；GameAssembly* → UnityFramework
  └─ 设置标准 Doorstop 环境变量 + 可写 Documents 根目录
  └─ 加载 BepInEx/core/BepInEx.Unity.IL2CPP.dll
       └─ Doorstop.Entrypoint.Start()
            └─ UnityPreloaderRunner.PreloaderMain()
                 └─ BepInEx.Preloader.Core.Patching / Il2CppInteropManager
                      └─ IL2CPPChainloader.Initialize() → Execute() → plugins
```

## 仓库结构

| 路径 | 说明 |
|---|---|
| `upstream/BepInEx/` | BepInEx 6 上游完整源码副本（commit `54792c7`，原样未改） |
| `ios-host/host.c` | iOS 原生 MonoVM 宿主，无适配层，直接调用上游入口 |
| `ios-host/build-ios.sh` | 下载 .NET 8 MonoVM，交叉编译 arm64 dylib，组装 core 包 |
| `.github/workflows/build-ios.yml` | Actions：编译托管链 + 交叉编译 iOS 宿主，产出 `BepInEx6-iOS` |

## 构建

推送即触发 GitHub Actions，下载 `BepInEx6-iOS` artifact：

```
libBepInEx6IOS.dylib
BepInEx/core/*.dll        # .NET 8 纯 IL BCL + BepInEx 6 全链 + 依赖
BepInEx/config/BepInEx.cfg
native/libSystem.*.dylib  # fallback
```

## 部署

1. 脱壳目标 IPA，把 `libBepInEx6IOS.dylib` 注入 `AmongUs.app/`
2. 把 `BepInEx/core/` 整个拷进 `AmongUs.app/BepInEx/core/`
3. 重签名（需 `com.apple.private.skip-library-validation` 与 `dynamic-codesigning`）
4. 以调试 JIT 方式启动 App（例如 StikDebug attach 后运行）
5. 插件放 `$HOME/Documents/BepInEx6Host/BepInEx/plugins/`，日志在 `$HOME/Documents/BepInEx6Host/BepInEx6-iOS-host.log`

## 环境变量

| 变量 | 作用 |
|---|---|
| `BEPINEX6_JIT_WAIT_MS` | 等待调试器附加的超时（默认 2000ms） |
| `BEPINEX6_IOS_UNITY_FRAMEWORK` | 手动指定 `UnityFramework` 路径（默认自动在 app bundle 查找） |
| `BEPINEX_GAME_ASSEMBLY_PATH` | 标准 Doorstop 变量，宿主自动设为 UnityFramework |
| `DOORSTOP_*` / `MONO_PATH` | 标准 Doorstop 变量，宿主自动设置 |

## 第三方组件

- BepInEx 6 — LGPL-2.1-only
- .NET 8 MonoVM (`Microsoft.NETCore.App.Runtime.Mono.*`) — MIT
