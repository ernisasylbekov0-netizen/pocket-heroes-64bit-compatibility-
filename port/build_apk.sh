#!/usr/bin/env bash
# Turn your own original Pocket Heroes APK (com.droidhang.ph 2.0.5, armeabi)
# into the arm64 port.
#
#   ./port/build_apk.sh <original.apk> <arm64 libgame.so> [output.apk]
#
# Needs: Java 11+, Python 3, Android build-tools (zipalign, apksigner) on PATH
# or in ANDROID_BUILD_TOOLS, and apktool (downloaded automatically if missing).
# Signing: uses KEYSTORE / KS_PASS / KS_ALIAS if set, otherwise creates
# port-signing.jks next to the output the first time and reuses it after.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
IN="${1:?usage: build_apk.sh <original.apk> <arm64 libgame.so> [output.apk]}"
SHIM="${2:?missing arm64 libgame.so (from Releases or scripts/build_runtime.sh)}"
OUT="${3:-PocketHeroes-arm64.apk}"
OUT_DIR="$(cd "$(dirname "$OUT")" && pwd)"

EXPECTED_GAME_SHA256=baaeb697ed64c80c     # prefix of lib/armeabi/libgame.so in 2.0.5
APKTOOL_VER=2.10.0
VERSION_NAME="2.0.5-arm64.4"
VERSION_CODE=36

tool() {  # find an Android build-tools binary
  if command -v "$1" >/dev/null 2>&1; then command -v "$1"; return; fi
  for d in "${ANDROID_BUILD_TOOLS:-}" "${ANDROID_HOME:-$HOME/Android/Sdk}"/build-tools/*; do
    [ -n "$d" ] && [ -x "$d/$1" ] && { echo "$d/$1"; return; }
  done
  echo "error: $1 not found (install Android build-tools or set ANDROID_BUILD_TOOLS)" >&2; exit 1
}
ZIPALIGN=$(tool zipalign); APKSIGNER=$(tool apksigner)

WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
APKTOOL_JAR="${APKTOOL_JAR:-$HOME/.cache/apktool_$APKTOOL_VER.jar}"
if [ ! -f "$APKTOOL_JAR" ]; then
  mkdir -p "$(dirname "$APKTOOL_JAR")"
  echo "downloading apktool $APKTOOL_VER..."
  curl -fsSL -o "$APKTOOL_JAR" "https://github.com/iBotPeaches/Apktool/releases/download/v$APKTOOL_VER/apktool_$APKTOOL_VER.jar"
fi
apktool() { java -jar "$APKTOOL_JAR" "$@"; }

echo "[1/6] checking the input APK"
unzip -p "$IN" lib/armeabi/libgame.so > "$WORK/libgame_arm32.so" || { echo "not a Pocket Heroes APK (no lib/armeabi/libgame.so)"; exit 1; }
got=$(sha256sum "$WORK/libgame_arm32.so" | cut -c1-16)
if [ "$got" != "$EXPECTED_GAME_SHA256" ]; then
  echo "warning: libgame.so does not match the tested 2.0.5 build ($got); the port may not work"
fi
LISTING="$(unzip -l "$IN")"
if grep -qE "lib/armeabi/libstub.so|classes2.dex|pm_tools" <<<"$LISTING"; then
  echo "error: this looks like a modified/repacked APK. Use the original com.droidhang.ph 2.0.5."; exit 1
fi

echo "[2/6] decoding"
apktool d -f -o "$WORK/app" "$IN" >/dev/null

echo "[3/6] patching Java code"
python3 "$HERE/stub_smali.py" "$WORK/app/smali"
python3 "$HERE/patch_fullscreen.py" "$WORK/app/smali"
python3 "$HERE/patch_rewards.py" "$WORK/app/smali"

echo "[4/6] manifest, SDK levels, arm64 libraries"
python3 - "$WORK/app" "$VERSION_NAME" "$VERSION_CODE" <<'EOF'
import sys, re
app, vname, vcode = sys.argv[1:4]
y = open(f"{app}/apktool.yml").read()
y = re.sub(r"minSdkVersion: '?\d+'?", "minSdkVersion: 21", y)
y = re.sub(r"targetSdkVersion: '?\d+'?", "targetSdkVersion: 24", y)
y = re.sub(r"versionCode: '?\d+'?", f"versionCode: {vcode}", y)
y = re.sub(r"versionName: .*", f"versionName: {vname} (Developed by chardteezy)", y)
open(f"{app}/apktool.yml", "w").write(y)
m = open(f"{app}/AndroidManifest.xml").read()
if "extractNativeLibs" not in m:
    m = m.replace("<application ", '<application android:extractNativeLibs="true" ', 1)
open(f"{app}/AndroidManifest.xml", "w").write(m)
EOF
rm -rf "$WORK/app/lib/armeabi"; mkdir -p "$WORK/app/lib/arm64-v8a"
cp "$SHIM" "$WORK/app/lib/arm64-v8a/libgame.so"
cp "$WORK/libgame_arm32.so" "$WORK/app/lib/arm64-v8a/libgame_arm32.so"

echo "[5/6] building"
apktool b -o "$WORK/unsigned.apk" "$WORK/app" >/dev/null
"$ZIPALIGN" -f -p 16 "$WORK/unsigned.apk" "$WORK/aligned.apk"

echo "[6/6] signing"
KEYSTORE="${KEYSTORE:-$OUT_DIR/port-signing.jks}"; KS_PASS="${KS_PASS:-android}"; KS_ALIAS="${KS_ALIAS:-port}"
if [ ! -f "$KEYSTORE" ]; then
  keytool -genkeypair -keystore "$KEYSTORE" -alias "$KS_ALIAS" -keyalg RSA -keysize 2048 -validity 10000 \
    -storepass "$KS_PASS" -keypass "$KS_PASS" -dname "CN=Pocket Heroes arm64 port" >/dev/null 2>&1
  echo "created signing key $KEYSTORE (keep it: updates must be signed with the same key)"
fi
"$APKSIGNER" sign --ks "$KEYSTORE" --ks-pass "pass:$KS_PASS" --key-pass "pass:$KS_PASS" --ks-key-alias "$KS_ALIAS" \
  --out "$OUT" "$WORK/aligned.apk"
"$APKSIGNER" verify "$OUT"
echo "done: $OUT"
