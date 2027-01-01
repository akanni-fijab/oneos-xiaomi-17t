#!/usr/bin/env bash
# Builds all 13 ARM64 native helpers + oneos-net-agent.dex for Xiaomi 17T (chagall / HyperOS 4 / Android 17).
# Outputs land strictly in device/native/out/.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NAT_DIR="$REPO_ROOT/device/native"
JAVA_DIR="$REPO_ROOT/device/java"
OUT_DIR="$NAT_DIR/out"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"

ANDROID_SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [ ! -d "$ANDROID_SDK" ]; then
    echo "ERROR: Android SDK not found at $ANDROID_SDK (set ANDROID_HOME)" >&2
    exit 1
fi

NDK_DIR="${ANDROID_NDK_HOME:-$(ls -d "$ANDROID_SDK"/ndk/* 2>/dev/null | sort -V | tail -n 1)}"
if [ ! -d "$NDK_DIR" ]; then
    echo "ERROR: Android NDK not found under $ANDROID_SDK/ndk" >&2
    exit 1
fi

TC="$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC="$TC/aarch64-linux-android35-clang"
CXX="$TC/aarch64-linux-android35-clang++"
STRIP="$TC/llvm-strip"

if [ ! -x "$CC" ] || [ ! -x "$CXX" ]; then
    echo "ERROR: NDK API-35 clang toolchain not found in $TC" >&2
    exit 1
fi

CFLAGS="-O2 -Wall -Wextra -Wno-unused-parameter -fPIE -pie"
CXXFLAGS="-O2 -std=c++17 -Wall -Wextra -Wno-unused-parameter -fPIE -pie -static-libstdc++"

echo "=== Building ARM64 native helpers (NDK: $(basename "$NDK_DIR")) ==="

build_c() {
    local out="$1"; shift
    echo "  [CC]  $out"
    "$CC" $CFLAGS -I"$NAT_DIR" "$@" -o "$OUT_DIR/$out"
    "$STRIP" --strip-unneeded "$OUT_DIR/$out"
}

build_cxx() {
    local out="$1"; shift
    echo "  [CXX] $out"
    "$CXX" $CXXFLAGS -I"$NAT_DIR" "$@" -o "$OUT_DIR/$out"
    "$STRIP" --strip-unneeded "$OUT_DIR/$out"
}

build_so() {
    local out="$1"; shift
    echo "  [SO]  $out"
    "$CC" -O2 -Wall -Wextra -Wno-unused-parameter -fPIC -shared "$@" -o "$OUT_DIR/$out"
    "$STRIP" --strip-unneeded "$OUT_DIR/$out"
}

build_c   oneos-headless-composer3 "$NAT_DIR/oneos_headless_composer3.c" -lbinder_ndk -ldl
build_so  libqti_performance.so     "$NAT_DIR/oneos_perf_stub.c"
build_c   oneos-zygote-launcher    "$NAT_DIR/oneos_zygote_launcher.c"
build_c   oneos-prop-sink          "$NAT_DIR/oneos_prop_sink.c"
build_c   oneos-prop-patch         "$NAT_DIR/oneos_prop_patch.c"
build_c   oneos-apex-stub          "$NAT_DIR/oneos_apex_stub.c" -lbinder_ndk -ldl
build_c   oneos-bpf-clone          "$NAT_DIR/oneos_bpf_clone.c"
build_c   oneos-fastfs             "$NAT_DIR/oneos_fastfs.c"
build_c   oneos-watchdog           "$NAT_DIR/oneos_watchdog.c" -lbinder_ndk -ldl
build_c   oneos-touch-router       "$NAT_DIR/oneos_touch_router.c" -lbinder_ndk -ldl
build_c   oneos-input-injector     "$NAT_DIR/oneos_input_injector.c" -lbinder_ndk -ldl -lm
build_c   oneos-audio-sink         "$NAT_DIR/oneos_audio_sink.c" -laaudio -lbinder_ndk -ldl
build_c   oneos-media-proxy        "$NAT_DIR/oneos_media_proxy.c"
build_c   oneos-simg2img           "$NAT_DIR/oneos_simg2img.c"
build_c   oneos-net-ctl            "$NAT_DIR/oneos_net_ctl.c"
build_c   oneos-net-proxy          "$NAT_DIR/oneos_net_proxy.c" -llog

build_cxx oneos-display-presenter  "$NAT_DIR/oneos_display_presenter.cpp" -landroid -lEGL -lGLESv2 -lbinder_ndk -ldl
build_cxx oneos-camera-bridge      "$NAT_DIR/oneos_camera_bridge.cpp" -lcamera2ndk -lmediandk -landroid -ldl
build_cxx oneos-camera-provider    "$NAT_DIR/oneos_camera_provider.cpp" -lbinder_ndk -landroid -ldl

# AIDL-based LineageOS Guest Mode audio bridge (IConfig + IModule/default -> audio.sock)
AIDL_SRC_DIR="$NAT_DIR/aidl"
BT_LATEST="$(ls -d "$ANDROID_SDK"/build-tools/* 2>/dev/null | sort -V | tail -n 1)"
AIDL_BIN="$BT_LATEST/aidl"
PLAT_LATEST="$(ls -d "$ANDROID_SDK"/platforms/android-37* 2>/dev/null | sort -V | tail -n 1)"
BINDER_CPP_INC="$PLAT_LATEST/optional/libbinder_ndk_cpp"
if [ ! -x "$AIDL_BIN" ] || [ ! -d "$BINDER_CPP_INC" ]; then
    echo "ERROR: AIDL compiler or libbinder_ndk_cpp headers missing" >&2
    exit 1
fi
AIDL_TMP="$(mktemp -d)"
mkdir -p "$AIDL_TMP/gen"
while IFS= read -r af; do
    "$AIDL_BIN" --lang=ndk --structured --stability=vintf --min_sdk_version=35 --version=4 \
        -I "$AIDL_SRC_DIR" -o "$AIDL_TMP/gen" --header_out="$AIDL_TMP/gen" "$af" >/dev/null
done < <(find "$AIDL_SRC_DIR" -name '*.aidl' | sort)
echo "  [AIDL] generated $(find "$AIDL_TMP/gen" -name '*.cpp' | wc -l) NDK sources"
"$CXX" -O2 -std=c++17 -fPIC -I"$AIDL_TMP/gen" -I"$BINDER_CPP_INC" $CXXFLAGS \
    "$NAT_DIR/oneos_audio_hal.cpp" -o "$OUT_DIR/oneos-audio-hal.tmp" \
    $(find "$AIDL_TMP/gen" -name '*.cpp' | sort) -lbinder_ndk -llog -ldl
"$STRIP" --strip-unneeded "$OUT_DIR/oneos-audio-hal.tmp"
mv -f "$OUT_DIR/oneos-audio-hal.tmp" "$OUT_DIR/oneos-audio-hal"
rm -rf "$AIDL_TMP"

echo "=== Building oneos-net-agent.dex ==="
BT_DIR="$(ls -d "$ANDROID_SDK"/build-tools/* 2>/dev/null | sort -V | tail -n 1)"
PLAT_JAR="$(ls "$ANDROID_SDK"/platforms/android-*/android.jar 2>/dev/null | sort -V | tail -n 1)"
D8="$BT_DIR/d8"

if [ -x "$D8" ] && [ -f "$PLAT_JAR" ] && command -v javac >/dev/null 2>&1; then
    TMP_JAVA="$(mktemp -d)"
    trap 'rm -rf "$TMP_JAVA"' EXIT

    # Compile-only @SystemApi stubs for javac (never packaged into the output .dex)
    mkdir -p "$TMP_JAVA/stubs/android/net" "$TMP_JAVA/classes" "$TMP_JAVA/stub_classes"
    cat > "$TMP_JAVA/stubs/android/net/NetworkProvider.java" << 'JEOF'
package android.net;
import android.content.Context;
import android.os.Looper;
public class NetworkProvider {
    public NetworkProvider(Context ctx, Looper looper, String name) {}
}
JEOF
    cat > "$TMP_JAVA/stubs/android/net/NetworkAgentConfig.java" << 'JEOF'
package android.net;
public final class NetworkAgentConfig {
    public static final class Builder {
        public Builder setLegacyType(int type) { return this; }
        public Builder setLegacyTypeName(String name) { return this; }
        public NetworkAgentConfig build() { return new NetworkAgentConfig(); }
    }
}
JEOF
    cat > "$TMP_JAVA/stubs/android/net/NetworkAgent.java" << 'JEOF'
package android.net;
import android.content.Context;
import android.os.Looper;
public abstract class NetworkAgent {
    public NetworkAgent(Context ctx, Looper looper, String tag, NetworkCapabilities nc,
                        LinkProperties lp, int score, NetworkAgentConfig cfg, NetworkProvider provider) {}
    public void onNetworkUnwanted() {}
    public Network register() { return null; }
    public void markConnected() {}
    public void unregister() {}
}
JEOF
    javac --release 17 -cp "$PLAT_JAR" -d "$TMP_JAVA/stub_classes" \
        "$TMP_JAVA/stubs/android/net/NetworkProvider.java" \
        "$TMP_JAVA/stubs/android/net/NetworkAgentConfig.java" \
        "$TMP_JAVA/stubs/android/net/NetworkAgent.java"

    javac --release 17 -cp "$TMP_JAVA/stub_classes:$PLAT_JAR" -d "$TMP_JAVA/classes" \
        "$JAVA_DIR/OneosNetAgent.java"

    "$D8" --min-api 31 --output "$TMP_JAVA" \
        "$TMP_JAVA"/classes/OneosNetAgent*.class
    mv -f "$TMP_JAVA/classes.dex" "$OUT_DIR/oneos-net-agent.dex"
    echo "  [DEX] oneos-net-agent.dex"

    mkdir -p "$TMP_JAVA/media_classes" "$TMP_JAVA/media_dex"
    javac --release 17 -cp "$PLAT_JAR" -d "$TMP_JAVA/media_classes" \
        "$JAVA_DIR/OneosMediaSession.java"
    "$D8" --min-api 31 --output "$TMP_JAVA/media_dex" \
        "$TMP_JAVA"/media_classes/OneosMediaSession*.class
    mv -f "$TMP_JAVA/media_dex/classes.dex" "$OUT_DIR/oneos-media-session.dex"
    echo "  [DEX] oneos-media-session.dex"

    # Build minimal guest Quick Settings TileService APK (com.oneos.qstiles)
    QS_DIR="$REPO_ROOT/device/qstiles"
    if [ -d "$QS_DIR" ] && [ -x "$BT_DIR/aapt2" ] && [ -x "$BT_DIR/zipalign" ] && [ -x "$BT_DIR/apksigner" ]; then
        QS_TMP="$TMP_JAVA/qstiles"
        mkdir -p "$QS_TMP/gen" "$QS_TMP/classes" "$QS_TMP/dex" "$QS_TMP/compiled"
        KEYSTORE="$HOME/.android/debug.keystore"
        if [ ! -f "$KEYSTORE" ]; then
            mkdir -p "$HOME/.android"
            keytool -genkeypair -keystore "$KEYSTORE" -storepass android -keypass android \
                -alias androiddebugkey -dname "CN=Android Debug,O=Android,C=US" \
                -keyalg RSA -keysize 2048 -validity 10000 >/dev/null 2>&1
        fi
        "$BT_DIR/aapt2" compile --dir "$QS_DIR/res" -o "$QS_TMP/compiled/res.zip"
        "$BT_DIR/aapt2" link -o "$QS_TMP/unsigned.apk" \
            -I "$PLAT_JAR" \
            --manifest "$QS_DIR/AndroidManifest.xml" \
            --java "$QS_TMP/gen" \
            "$QS_TMP/compiled/res.zip"
        javac --release 17 -cp "$PLAT_JAR" -d "$QS_TMP/classes" \
            $(find "$QS_DIR/src" "$QS_TMP/gen" -name '*.java' | sort)
        "$D8" --min-api 31 --output "$QS_TMP/dex" \
            $(find "$QS_TMP/classes" -name '*.class' | sort)
        python3 - "$QS_TMP/unsigned.apk" "$QS_TMP/dex/classes.dex" << 'PYEOF'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], 'a', compression=zipfile.ZIP_STORED) as z:
    z.write(sys.argv[2], 'classes.dex')
PYEOF
        "$BT_DIR/zipalign" -f 4 "$QS_TMP/unsigned.apk" "$QS_TMP/aligned.apk"
        "$BT_DIR/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android \
            --out "$OUT_DIR/oneos-qs-tiles.apk" "$QS_TMP/aligned.apk"
        rm -f "$OUT_DIR/oneos-qs-tiles.apk.idsig"
        echo "  [APK] oneos-qs-tiles.apk"
    fi
else
    echo "WARN: d8 or javac or android.jar missing; skipping oneos-net-agent.dex" >&2
fi

if [ -f "$NAT_DIR/oneos_audio_policy_configuration.xml" ]; then
    cp -f "$NAT_DIR/oneos_audio_policy_configuration.xml" "$OUT_DIR/oneos-audio-policy.xml"
fi

CFG_DIR="$REPO_ROOT/device/camera_cfg"
if [ -d "$CFG_DIR" ]; then
    for cf in "$CFG_DIR"/*; do
        [ -f "$cf" ] || continue
        cp -f "$cf" "$OUT_DIR/$(basename "$cf")"
    done
fi

echo "=== Native build summary ==="
ls -lh "$OUT_DIR"

echo "=== Bundling runtime scripts + native binaries into Android APK assets ==="
ASSETS_DIR="$REPO_ROOT/app/app/src/main/assets/runtime"
rm -rf "$ASSETS_DIR"
mkdir -p "$ASSETS_DIR"

for s in "$REPO_ROOT/device/bin"/*.sh; do
    bn="$(basename "$s")"
    tr -d '\r' < "$s" > "$ASSETS_DIR/$bn"
done
for b in "$OUT_DIR"/*; do
    [ -f "$b" ] || continue
    cp -f "$b" "$ASSETS_DIR/$(basename "$b")"
done
(
    cd "$ASSETS_DIR"
    sha256sum * | sort > manifest.sha256
    sha256sum manifest.sha256 | awk '{print $1}' > version.txt
)
echo "Bundled $(wc -l < "$ASSETS_DIR/manifest.sha256") runtime assets (version: $(cat "$ASSETS_DIR/version.txt" | cut -c1-12)..)"
