#!/usr/bin/env bash
# Build the iOS arm64 native host + complete BepInEx 6 core bundle.
#
# Usage:
#   bash ios-host/build-ios.sh <managed-dist-dir> <output-dir>
#
# <managed-dist-dir> must contain the DLLs produced by the managed build
# (BepInEx.Core, BepInEx.Preloader.Core, BepInEx.Unity.IL2CPP and dependencies).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MANAGED_DIR="${1:?usage: build-ios.sh <managed-dist-dir> <output-dir>}"
OUT="${2:?usage: build-ios.sh <managed-dist-dir> <output-dir>}"
CACHE="${CACHE_DIR:-$HOME/.cache/bepinex6-ios}"
MONO_VERSION="${MONO_VERSION:-8.0.32}"
MIN_IOS="${MIN_IOS:-13.0}"

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
CCBIN="$(xcrun --sdk iphoneos -f clang)"

mkdir -p "$CACHE" "$OUT"
rm -rf "$OUT/libBepInEx6IOS.dylib" "$OUT/BepInEx" "$OUT/native"
mkdir -p "$OUT/BepInEx/core" "$OUT/BepInEx/config" "$OUT/native"

echo "SDK: $SDK"
echo "CC : $CCBIN"
echo "MonoVM: $MONO_VERSION"

# ---------------------------------------------------------------------------
# 1. Fetch official .NET 8 MonoVM packages
#    ios-arm64  -> native static libs + headers + iOS native shims
#    osx-arm64  -> pure-IL BCL (no AOT images, required for PIE+ASLR JIT)
# ---------------------------------------------------------------------------
fetch_nupkg() {
    local id="$1" lower dest
    lower="$(printf '%s' "$id" | tr '[:upper:]' '[:lower:]')"
    dest="$CACHE/${lower}.${MONO_VERSION}.nupkg"
    if [ ! -f "$dest" ]; then
        echo "downloading $id $MONO_VERSION ..."
        curl -fsSL -o "$dest" \
            "https://api.nuget.org/v3-flatcontainer/${lower}/${MONO_VERSION}/${lower}.${MONO_VERSION}.nupkg"
    fi
    echo "$dest"
}

IOS_NUPKG="$(fetch_nupkg Microsoft.NETCore.App.Runtime.Mono.ios-arm64)"
OSX_NUPKG="$(fetch_nupkg Microsoft.NETCore.App.Runtime.Mono.osx-arm64)"

WORK="$CACHE/unpack-$MONO_VERSION"
rm -rf "$WORK"
mkdir -p "$WORK/ios" "$WORK/osx"
unzip -q -o "$IOS_NUPKG" 'runtimes/ios-arm64/native/*' -d "$WORK/ios"
unzip -q -o "$OSX_NUPKG" 'runtimes/osx-arm64/lib/net8.0/*' 'runtimes/osx-arm64/native/System.Private.CoreLib.dll' -d "$WORK/osx"

IOS_NATIVE="$WORK/ios/runtimes/ios-arm64/native"
MONO_INC="$IOS_NATIVE/include/mono-2.0"
BCL_DIR="$WORK/osx/runtimes/osx-arm64/lib/net8.0"

if [ ! -f "$IOS_NATIVE/libmonosgen-2.0.a" ] || [ ! -d "$MONO_INC/mono" ]; then
    echo "FATAL: MonoVM native libs/headers missing in $IOS_NATIVE" >&2
    exit 1
fi

# ---------------------------------------------------------------------------
# 2. Collect static libraries (pure-JIT component selection)
# ---------------------------------------------------------------------------
LIBS=()
FORCE_LOAD=()
while IFS= read -r line; do
    base="$(basename "$line")"
    case "$base" in
        libmono-component-debugger-static.a) continue ;;          # debugger is unused on iOS
        libmono-component-marshal-ilgen-stub-static.a) continue ;; # pure JIT needs full ilgen
        libSystem.*.a) FORCE_LOAD+=("$line"); continue ;;
        libicu*.a) FORCE_LOAD+=("$line"); continue ;;
    esac
    LIBS+=("$line")
done < <(find "$IOS_NATIVE" -name '*.a' | sort)

MI_FULL=0; MI_STUB=0
for l in "${LIBS[@]}"; do
    case "$(basename "$l")" in
        libmono-component-marshal-ilgen-static.a) MI_FULL=1 ;;
        libmono-component-marshal-ilgen-stub-static.a) MI_STUB=1 ;;
    esac
done
if [ "$MI_FULL" -ne 1 ] || [ "$MI_STUB" -ne 0 ]; then
    echo "FATAL: marshal-ilgen must be full (got full=$MI_FULL stub=$MI_STUB)" >&2
    exit 1
fi

# ---------------------------------------------------------------------------
# 3. Compile the native host dylib
# ---------------------------------------------------------------------------
printf '*\n_SystemNative_*\n_GlobalizationNative_*\n' > "$OUT/export_list.txt"

# shellcheck disable=SC2206
FORCE_ARGS=()
for a in "${FORCE_LOAD[@]}"; do
    FORCE_ARGS+=("-Wl,-force_load,$a")
done

echo "compiling ios-host/host.c -> libBepInEx6IOS.dylib"
"$CCBIN" -arch arm64 -isysroot "$SDK" -miphoneos-version-min="$MIN_IOS" \
    -O2 -fPIC -fno-exceptions \
    -I"$MONO_INC" \
    -dynamiclib \
    -Wl,-exported_symbols_list,"$OUT/export_list.txt" \
    "$ROOT/host.c" \
    "${LIBS[@]}" \
    "${FORCE_ARGS[@]}" \
    -framework Foundation -framework CoreFoundation -framework Security \
    -lSystem -lresolv -lz -liconv \
    -o "$OUT/libBepInEx6IOS.dylib"

# Verify critical exports are present in the final dylib.
for sym in _mono_jit_init_version _mono_dllmap_insert _SystemNative_GetEnv; do
    if ! nm -gU "$OUT/libBepInEx6IOS.dylib" | grep -q "$sym"; then
        echo "FATAL: required symbol $sym missing from libBepInEx6IOS.dylib" >&2
        exit 1
    fi
done
echo "verified: MonoVM + CoreLib shim exports present"

# ---------------------------------------------------------------------------
# 4. Assemble BepInEx/core (BCL + upstream BepInEx6 managed chain + deps)
#    Copy BCL first, then BepInEx DLLs so our assemblies win on name collisions.
# ---------------------------------------------------------------------------
cp "$IOS_NATIVE/System.Private.CoreLib.dll" "$OUT/BepInEx/core/" 2>/dev/null || \
    cp "$WORK/osx/runtimes/osx-arm64/native/System.Private.CoreLib.dll" "$OUT/BepInEx/core/"
cp "$BCL_DIR"/*.dll "$OUT/BepInEx/core/"
cp "$MANAGED_DIR"/*.dll "$OUT/BepInEx/core/"

if [ ! -f "$OUT/BepInEx/core/BepInEx.Unity.IL2CPP.dll" ]; then
    echo "FATAL: BepInEx.Unity.IL2CPP.dll missing from $MANAGED_DIR" >&2
    exit 1
fi

cat > "$OUT/BepInEx/config/BepInEx.cfg" <<'EOF'
[IL2CPP]
UpdateInteropAssemblies = false
ScanMethodRefs = false
GlobalMetadataPath = {GameDataPath}/Managed/Metadata/global-metadata.dat

[Logging]
LogLevel = Info
EOF

# Native shim fallback (host dllmaps them to itself when statically linked).
cp "$IOS_NATIVE"/libSystem.*.dylib "$OUT/native/" 2>/dev/null || true

echo "=== OUTPUT ==="
ls -lh "$OUT/libBepInEx6IOS.dylib"
echo "core dlls: $(find "$OUT/BepInEx/core" -name '*.dll' | wc -l)"
echo "OK: $OUT"
