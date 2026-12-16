# OpenGP Quest (Android / Meta Quest 3)

Mario Kart Arcade GP 2 recompiled by OpenGP, as an Android app for Meta Quest: the game on a
giant screen in the headset (OpenXR) and the Touch controllers as the cabinet's wheel and pedals.
Package `io.github.opengp.quest`, arm64-v8a, minSdk 29, targetSdk 35.

Nothing from the game is in this folder or in the repository. The C++ is generated from your own
disc on your machine (`orig/` and `build/` are gitignored), and the disc image goes on the
headset next to the app.

## Building (Windows)

The quick way: `tools\build-apk\compilar-apk.bat`. It needs nothing installed: it uses the JDK
and SDK already on the PC or downloads portable ones (with llvm-mingw instead of Visual Studio
for the host tools), verifies your images by hash, builds the APK and leaves it in `salida\`.
See [tools/build-apk/LEEME.md](../tools/build-apk/LEEME.md) (in Spanish). The manual steps, for
development:

You need: Android Studio (SDK 35, NDK 29.0.14206865, CMake 3.31.6 from the SDK Manager), a JDK 21
(Android Studio's), Python 3, and Visual Studio 2019 or later with the C++ tools (only its MSVC
libraries are used: the compiler is the NDK's clang-cl).

1. Put your image in `ISO/` at the repository root and extract `main.dol`:
   ```powershell
   python tools\setup.py --no-dtk
   ```
2. Build the tools that run on this PC (gekkorecomp and glslang, in `build\host`):
   ```powershell
   android\build-host.bat
   ```
3. Build the APK (the first build compiles the 57 MB of generated C++):
   ```powershell
   cd android
   $env:JAVA_HOME = "$env:USERPROFILE\.jdks\jbr-21.0.11"
   .\gradlew.bat assembleDebug
   ```
   The APK is `android\app\build\outputs\apk\debug\app-debug.apk`. The native code is always
   built optimised (Release), also in the debug APK.

## Installing and playing

```powershell
adb install -r android\app\build\outputs\apk\debug\app-debug.apk
# Start the app once first: it must create its own folder (one made by adb it cannot read).
adb push "Mario Kart Arcade GP 2 (USA).iso" /sdcard/Android/data/io.github.opengp.quest/files/ISO/
```

The images can also be in the headset's **Download** folder (or a subfolder): the app looks there too,
which needs "all files access" (the app asks once when its own ISO folder is empty; or
`adb shell appops set --uid io.github.opengp.quest MANAGE_EXTERNAL_STORAGE allow`).

Start "OpenGP Quest" from the library (Unknown sources). Logs: `adb logcat -s OpenGP OpenGP-XR SDL`.

The app's folder is `Android/data/io.github.opengp.quest/files`: `ISO/` holds the image, `user/`
the settings (`settings.toml`, `controls.toml`), saves and cards, as in a desktop build.

### Controls

| Touch | Cabinet |
|-------|---------|
| Right trigger | Accelerate |
| Left trigger | Brake |
| Left stick | Steer |
| Both grips held | A wheel: tilt the line between your hands to steer |
| A | Item |
| B | Cancel |
| X | Coin |
| Y | Start |
| Left menu button | OpenGP's menu (navigate with the right stick, A, B) |

They are OpenGP's gamepad bindings (`user/controls.toml`, `[gamepad]`): the controllers appear
as an SDL gamepad called "Meta Quest Touch".

### Resolution and pictures a second

In the menu's VR page (saved in `user/settings.toml`, `[video]`). In the races, by default, the
game is drawn 30 times a second, which leaves more time for each picture; the headset keeps its
own rate and reprojects. The resolution chosen is the most: it goes down by itself when the GPU is
late, and back up.

| Setting | Values | Default |
|---------|--------|---------|
| `xr_resolution` | times 640x528, the most | 2.5 |
| `xr_30` | immersive: `true` 30 a second, up to 2.5x; `false` 60 or 45, up to 2.25x | `true` |
| `xr_window_30` | 3D window: `true` 30 a second, up to 2x; `false` 60, up to 1.25x | `true` |
| `xr_msaa` | smoother edges: 0, 2 or 4 samples a pixel | 4 |

### `user/xr.ini`

Optional, read at start:

```ini
screen_width = 4.0     ; metres
screen_distance = 3.2  ; metres in front of you
screen_height = 0      ; metres above (or below, negative) eye height
refresh = 90           ; Hz: 72, 80, 90 or 120 (the game runs at 60: 120 is the smoothest)
wheel_degrees = 75     ; how far the hands turn the wheel for full lock
xr = 1                 ; 0: no headset layer (plain Android window)
zero_copy = 1          ; 0: the headset's pictures read back through the CPU (1.3's way), if sharing them misbehaves
```
