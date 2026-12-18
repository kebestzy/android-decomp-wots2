# Android Decomp WOTS2

> **Unofficial fork of [acklavidian/decomp_wots2](https://github.com/acklavidian/decomp_wots2).**
> All of the decompilation work that makes this game run natively is the
> work of its original creator, **acklavidian** — thank you. This fork only
> adds an Android layer on top of it. It is not officially affiliated with
> the original creator, Acquire, or the rights holders of
> *Way of the Samurai 2*.

An Android port of the *Way of the Samurai 2* (PS2, 2004) decompilation:
the game runs natively as an ARM64 program, not through emulation. The
OpenGL ES 3 renderer was written specifically for Android (with no desktop
GL shim) and optimized for Snapdragon 680 / Adreno 610-class devices with
4 GB of RAM.

**Status: 1.0 (stable release).** Tested on the reference device, a Xiaomi
2201117TY (Snapdragon 680, Android 13). The app name in the launcher is
**WOTS2**.

## Download & install

1. Get **WOTS2 1.0** from the
   [Releases](https://github.com/kebestzy/android-decomp-wots2/releases)
   page.
2. Install the APK (arm64-v8a, Android 7.0/API 24 or later). Future builds
   can be installed over it; saves, settings, backups, and the touch-button
   layout are preserved.
3. Open the app and select **your own** game ISO through the file picker.
   The app extracts and validates its contents on the device.

**No game data is included** — not in this repository and not in the APK.
You must provide your own legally obtained copy of the game.

1.0 release APK:

- File: `WOTS2-1.0.apk` (5,535,787 bytes, versionName `1.0`,
  versionCode 26)
- SHA256: `72f610bd7df45b1e5ace97023d4249f43f0df4b68fdeaa92ee1e403c217cac70`

## Features

- Native **OpenGL ES 3.x renderer, arm64-v8a only**, with no
  gl4es/ANGLE/desktop GL shim.
- Fine-grained resolution scaling: **1.0× / 1.10× / 1.15× / 1.25× / 1.5× /
  1.75× / 2.0×**, changeable while playing.
- Optional **Dynamic Resolution Scaling (DRS)** with its indicator directly
  below the toggle: it steps down when GPU/frame times get heavy and back
  up when they lighten, with a 1.0× floor so the image does not get too
  blurry. A fixed resolution can also be used if your device can handle it.
- **30 FPS** target, plus a **60 FPS** (interpolated) option for scenes and
  resolutions that can sustain it.
- Snapdragon 680 optimizations: 3D and effect texture mipmapping, GPU
  skinning, static map mesh cache + supertile merging, mass 2D quad
  instancing, effect particle batching, blend-off for geometry proven to be
  fully opaque, model/map/archive/sheet caches to reduce transition stalls,
  per-frame texture/mipmap budgets, and black cutscene transition fades
  (not bright flashes).
- **Emulator-style touch controls**: DualShock layout (△ ○ ✕ □, D-Pad,
  analog sticks, L1/L2/R1/R2, L3/R3, SELECT/START), a small-panel layout
  editor to move/resize/show/hide each button, Standard/Compact presets,
  reset to the default layout, working button transparency, and a small
  square settings gear that can be moved or hidden completely.
- **Swipe Back** from the screen edge opens the in-game settings; swiping
  again closes them. Back never throws the player straight to the launcher.
- **When settings open: Pause game / Keep running** — choose whether the
  game and music stop completely while a panel/editor is open, or keep
  running behind it.
- **Bluetooth & USB-OTG gamepads** through SDL, including live remapping
  and rumble. Android has no standard Wi-Fi gamepad API; the realistic
  wireless options are Bluetooth or a 2.4 GHz dongle over USB-OTG.
- **Save backup slots** in the launcher: 4 named slots + an auto slot;
  restoring automatically backs up the active save first. This is a
  memory-card backup, not a mid-scene savestate.
- Minimalist **Indonesian / English** interface; the language is selected
  in the launcher. The About menu contains only the app version and a log
  for bug reports.

## Honest limitations

- `.PSS` movies are skipped (no decoder yet); in-engine cutscenes run.
- No savestates or frameskip yet. Save backups follow the game's last save
  point, not your exact current position.
- The first transition to a place can still freeze briefly while assets
  load; caches help on later visits, but there is no guarantee of stall-free
  performance in every scene.
- Master volume only; the upstream level editor is not included on Android.
- S3TC-format HD texture packs may appear white on Adreno because S3TC is
  unsupported; use another format if available.
- The heaviest scenes can still drop below target at high resolutions.
  DRS helps maintain frame times; it is not magic.

## Building from source

Requires the Android SDK + NDK r27, JDK 17, CMake/Ninja, and SDL2 2.30.9
(place its official source in `third_party/SDL2-2.30.9/`; it is not part of
this repository).

```sh
# manual SDK-tools path (used for this fork's release APK)
tools/android/build_apk.sh            # output in build/

# or the Gradle project in android/ for a regular machine
cd android && ./gradlew assembleRelease
```

The `android-beta` branch contains the minimal decomp changes needed for
Android in `src/`, the Android app in `android/`, build and host-test
scripts in `tools/android/`, and the design document at
[`docs/WOTS_STABLE_RANCANGAN.md`](docs/WOTS_STABLE_RANCANGAN.md).

## Credits

- **acklavidian** — the original
  [decomp_wots2](https://github.com/acklavidian/decomp_wots2)
  decompilation that made this port possible. Please support and follow the
  original project there.
- SDL2 by the SDL team (zlib license), used for windowing/audio/input.
- *Way of the Samurai 2* belongs to its respective rights holders; this
  project is unaffiliated and includes no game assets.
