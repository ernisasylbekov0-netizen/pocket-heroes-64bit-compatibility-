# Pocket Heroes — arm64 port

**Developed by chardteezy**

Makes DroidHang's *Pocket Heroes* (2015, `com.droidhang.ph` 2.0.5) playable again on modern
64-bit-only Android phones. The original game only ships 32-bit ARM code, which current
phones can't run. This port runs that original code inside a 64-bit app with an ARM32→ARM64 JIT.

> **No game files are included.** This repository contains only the port's own code. You build
> the playable APK from **your own copy** of the original game APK.
> Not affiliated with or endorsed by DroidHang.

## What you get

- Runs on arm64-only devices (Android 5.0+, tested on Android 16, Mali-G615 MC2, ~60 fps)
- Full-screen on wide 18:9 / 20:9 phones, including the camera cutout area, with
  selectable aspect modes (see *Settings*)
- Works fully offline: the dead analytics/ad/cross-promo SDKs are disabled, so the game
  never waits on DroidHang's retired servers
- Free "watch a video" rewards work offline, with the game's original rewards and daily limits
- Session logs and crash reports saved to `Download/PocketHeroes-arm64/`

Not included: in-app purchases (DroidHang's store is gone; the purchase buttons do nothing),
Facebook login, Google Play Games, and other online features.

## Build the APK

You need: Linux, macOS or WSL with Java 11+, Python 3 and Android build-tools
(`zipalign`, `apksigner`), plus your original `Pocket Heroes 2.0.5` APK (unmodified).

1. Download `libgame.so` from the [Releases](../../releases) page,
   or build it yourself with `scripts/build_runtime.sh` (see below).
2. Run:

   ```sh
   ./port/build_apk.sh /path/to/original-pocket-heroes.apk /path/to/libgame.so PocketHeroes-arm64.apk
   ```

3. Uninstall any other copy of Pocket Heroes, then install `PocketHeroes-arm64.apk`.

The script creates a signing key (`port-signing.jks`) next to the output the first time.
Keep it: future builds must use the same key to install as updates. To use your own key,
set `KEYSTORE`, `KS_PASS` and `KS_ALIAS`. The script refuses modified/repacked APKs.

## Settings

On first launch the game creates `Download/PocketHeroes-arm64/settings.txt`:

| `aspect =` | Result on wide screens |
|---|---|
| `balanced` (default) | full screen, backgrounds stretched at most 12%, small top/bottom crop |
| `fill` | full screen, no stretching, more crop |
| `stretch` | original game behaviour |
| `fit` | no stretching or crop, black bars beside some backgrounds |

Edit it with any text editor (keep the file name) and restart the game.

## Logs

Every launch writes `Download/PocketHeroes-arm64/ph_<date>_<time>.txt` (newest 10 kept):
device and GPU info, the game's log output, crash reports with a symbolised backtrace,
the tail of the previous session if it crashed, and FPS statistics every 10 seconds.
Attach the latest log when reporting a problem.

## How it works

```
Java (original Cocos2d-x activity, patched)
   │  System.loadLibrary("game")
   ▼
libgame.so (arm64, this repo: runtime/)
   ├─ dynarmic JIT: runs the original 32-bit libgame_arm32.so
   ├─ ELF loader + ~240 bionic libc / pthread functions (HLE)
   ├─ GLES2 bridge, JNI bridge (guest JNIEnv ↔ real JVM), 49 native trampolines
   └─ log file, settings, aspect patch
```

| Path | Contents |
|---|---|
| `runtime/src` | the runtime (C++) |
| `runtime/gen` | generators for the GL bridge and native trampolines |
| `runtime/test` | host tests: fake-JVM loader test, real-JVM bridge test, offscreen render harness |
| `port/` | APK build script and Java (smali) patches |
| `scripts/build_runtime.sh` | builds the arm64 `libgame.so` with the Android NDK |

### Changes to the original game

Everything is applied by `port/build_apk.sh`, nothing is hidden:

- `AndroidUtil::verifySignature()` → no-op (the game quits if the APK isn't signed by
  DroidHang, and every rebuilt APK is re-signed). No purchase or licence logic is touched.
- 97 Java SDK methods stubbed (`port/stub_smali.py`): Umeng, Tapjoy, ads, cross-promotion,
  billing, Play Games auto sign-in, IMEI read.
- Display cutout + immersive mode (`port/patch_fullscreen.py`), offline video rewards
  (`port/patch_rewards.py`), aspect patch (`runtime/src/patches.cpp`).
- Target SDK 24 so it installs on Android 14+.

## Build the runtime from source

```sh
sudo apt install cmake ninja-build git libboost-dev    # plus the Android NDK r26+
export ANDROID_NDK_HOME=/path/to/android-ndk
./scripts/build_runtime.sh        # -> out/libgame.so
```

## Credits and licences

- Port and runtime: chardteezy — MIT licence (see `LICENSE`)
- [dynarmic](https://github.com/azahar-emu/dynarmic) ARM JIT — 0BSD (fetched at build time)
- dlmalloc by Doug Lea — public domain (`runtime/third_party/dlmalloc.c`)
- *Pocket Heroes* © DroidHang. All game code, art and audio belong to their owners and are
  not part of this repository.

