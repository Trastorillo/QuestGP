# Compilar el APK de OpenGP Quest en Windows

Este repositorio no contiene nada de los juegos. El APK se genera en tu PC a partir de **tus
propias imágenes de disco**: la herramienta extrae su ejecutable, comprueba que es la versión
admitida, genera desde él el C++ del juego y compila el APK.

## Qué necesitas

- Windows 10 u 11 de 64 bits, unos 15 GB libres y conexión a internet la primera vez (Gradle,
  SDL, ImGui, glslang y el cargador de OpenXR se descargan al compilar).
- Tus imágenes de disco, sin comprimir (`.iso` o `.gcm`), de una de estas versiones o de las dos:

  | Juego | ID | SHA-1 de `main.dol` |
  |-------|----|---------------------|
  | Mario Kart Arcade GP (USA) | `GGPE01` | `0e84df7cac27eab7d6dbb1892933ae3bf762f742` |
  | Mario Kart Arcade GP 2 (USA) | `GGPE02` | `2969c177219dda71ad36b41575bede7ad4637f96` |

  Se comprueba el hash del ejecutable (`sys/main.dol`) y no el de la imagen entera, porque la
  misma versión circula con cabeceras distintas. Una imagen comprimida (`.rvz`, `.gcz`, `.wia`,
  `.ciso`) se convierte antes con Dolphin (clic derecho > *Convertir archivo* > ISO). Más
  detalles en [docs/game-files.md](../../docs/game-files.md).
- Herramientas (el script comprueba cada una y, si falta, se ofrece a instalarla):
  - **Android Studio**: aporta el JDK (`C:\Program Files\Android\Android Studio\jbr`) y el
    Android SDK. Ábrelo una vez después de instalarlo para que descargue el SDK.
  - Del SDK: plataforma Android 35, NDK 29.0.14206865, CMake 3.31.6, build-tools y
    platform-tools. Si faltan, el script los instala con `sdkmanager` (te pedirá aceptar las
    licencias de Android).
  - **Visual Studio 2019 o posterior** (o solo *Build Tools*) con *Desarrollo para el
    escritorio con C++*. Solo se usan sus librerías para compilar las herramientas que corren en
    el PC; el compilador es el clang-cl del NDK.

  No hace falta Python.

## Pasos

1. Clona el repositorio (o descárgalo) en una ruta sin caracteres raros, por ejemplo
   `C:\src\opengp-quest`.
2. Copia tus imágenes a la carpeta `ISO\` de la raíz del repositorio (está en `.gitignore`:
   nunca se sube), o ten a mano su ruta.
3. Haz doble clic en `tools\build-apk\compilar-apk.bat`, o desde PowerShell:

   ```powershell
   .\tools\build-apk\compilar-apk.ps1
   ```

   Si no hay imágenes en `ISO\` ni en `private\`, te pide la ruta (puedes arrastrar el archivo a
   la ventana). También se pueden pasar:

   ```powershell
   .\tools\build-apk\compilar-apk.ps1 -Iso "D:\juegos\Mario Kart Arcade GP 2 (USA).iso"
   ```

4. La primera compilación tarda bastante (se generan y compilan unos 57 MB de C++ por juego).
   Al terminar, el APK queda en **`salida\OpenGP-Quest-<versión>-debug.apk`**.
5. Instálalo en el Quest (modo desarrollador y depuración USB activados):

   ```powershell
   & "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe" install -r salida\OpenGP-Quest-1.2-debug.apk
   ```

   o con `-Instalar` en el paso 3. Abre la app una vez (crea su carpeta) y copia tu imagen a
   `Android/data/io.github.opengp.quest/files/ISO/` en el visor:

   ```powershell
   & "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe" push "Mario Kart Arcade GP 2 (USA).iso" /sdcard/Android/data/io.github.opengp.quest/files/ISO/
   ```

   La app ejecuta solo la imagen que contiene el mismo `main.dol` con el que se compiló.

Las ejecuciones siguientes son incrementales. Si no das imágenes y ya hay un `main.dol` correcto
en `orig\` de una ejecución anterior, se reutiliza.

### Opciones

| Opción | Qué hace |
|--------|----------|
| `-Iso <ruta>[,<ruta>]` | Las imágenes a usar (por defecto: las de `ISO\` y `private\`). |
| `-Release` | Compila la variante release y la firma con una clave de este PC, que se crea la primera vez en `%LOCALAPPDATA%\OpenGP-Quest\firma` (con su contraseña en `contrasena.txt`). Guárdala: para actualizar la app sin desinstalarla, cada versión tiene que ir firmada con la misma clave. |
| `-Salida <carpeta>` | Dónde dejar el APK (por defecto `salida\`). |
| `-Instalar` | Instala el APK en el visor conectado (`adb install -r`). |
| `-InstalarDependencias` | Instala lo que falte sin preguntar (winget y sdkmanager). |
| `-SoloComprobar` | Comprueba herramientas e imágenes y extrae `main.dol`, sin compilar. |

## Qué hace, paso a paso

1. **Herramientas**: busca el JDK (17 o posterior: `JAVA_HOME`, el de Android Studio o
   `%USERPROFILE%\.jdks`), el SDK (`ANDROID_HOME` o `%LOCALAPPDATA%\Android\Sdk`) con las
   versiones que pide `android\app\build.gradle`, y Visual Studio con C++ (`vswhere`).
2. **Imágenes**: lee la cabecera de cada imagen, extrae `sys/main.dol` y calcula su SHA-1. Si
   coincide con el de `games\*\game.toml`, lo escribe en `orig\<ID>\sys\main.dol`; si no, avisa
   con el hash y no lo usa.
3. **Herramientas del PC** (`android\build-host.bat`): compila `gekkorecomp` (el recompilador) y
   `glslang` en `build\host`.
4. **APK** (`android\gradlew.bat assembleDebug` o `assembleRelease`): CMake ejecuta gekkorecomp
   sobre `orig\<ID>\sys\main.dol` y genera el C++ del juego dentro de `android\app\.cxx`, lo
   compila para arm64 y lo empaqueta (`libmkgp1.so` / `libmkgp2.so`, más `libmain.so` y
   `libopengp_xr.so`, que son solo código del proyecto).
5. Copia el APK a `salida\`.

## Qué hay en el repositorio y qué no

Se versiona solo lo que describe los juegos sin contenerlos (igual que en OpenGP):

| Archivo | Qué es | Origen |
|---------|--------|--------|
| `games/*/config/symbols.txt`, `splits.txt`, `config.yml` | Direcciones, tamaños y nombres de funciones y datos | Análisis de decomp-toolkit; nombres del SDK (firmas de Dolphin), de [mkgp2-decomp](https://github.com/naari3/mkgp2-decomp) (CC0) y escritos a mano. Ningún byte de código ni de datos. |
| `games/*/recomp.toml` | Ajustes del recompilador, ganchos y unos pocos parches de una instrucción | Escrito a mano |
| `games/*/game.toml` | ID, título y SHA-1 del `main.dol` admitido | Escrito a mano |
| `games/*/patches.cpp`, `games/common/*`, `runtime/`, `android/` | Código propio (sustituciones de funciones, HLE, port a Android/OpenXR) | Escrito a mano |
| `thirdparty/gc-fonts/*.bin` | Fuentes de sustitución de la BIOS | Libres (Droid Sans, Apache 2.0), de Dolphin; no son las de Nintendo |
| `android/app/src/main/cpp/ui_font.h` | Atlas de la fuente del selector | DejaVu Sans (licencia Bitstream Vera) |

Nunca se versiona (todo está en `.gitignore`):

| Ruta | Qué es |
|------|--------|
| `ISO/`, `private/`, `*.iso`, `*.gcm`… | Tus imágenes |
| `orig/<ID>/sys/main.dol` | El ejecutable extraído de tu imagen |
| `build/` (incluye `build/host`) | Herramientas compiladas en el PC y, en el escritorio, el C++ generado |
| `android/app/.cxx/`, `android/app/build/` | El C++ generado desde tu `main.dol` (marcado «Generated by gekkorecomp… do not commit») y las librerías compiladas |
| `salida/`, `*.apk`, `*.so` | El APK, que contiene el juego recompilado: **no lo publiques** |
| `*.jks`, `*.keystore` | Claves de firma |

### Comprobarlo

```powershell
.\tools\build-apk\comprobar-repo.ps1 -Historial
```

Clona el commit actual en una carpeta temporal (como lo vería cualquiera desde GitHub) y busca
imágenes, ejecutables, APKs, librerías, claves, código generado por gekkorecomp, binarios no
permitidos y archivos de más de 1 MB. Si en tu PC hay `orig\<ID>\sys\main.dol`, busca además
cualquier trozo de 64 bytes del ejecutable del juego dentro de los binarios versionados. Con
`-Historial` revisa también los nombres de archivo de todo el historial de git. CI ejecuta la
comprobación equivalente `tools/check_game_data.py`.

**El APK no se puede publicar**: lleva dentro el código del juego recompilado. Lo que se publica
es el repositorio; cada persona compila su APK con sus propias imágenes.

## Publicar una release en GitHub

Lo que se sube a la release es un zip con el compilador (el código del repositorio y estas
herramientas), nunca un APK:

```powershell
.\tools\build-apk\empaquetar-release.ps1
```

Exige que no haya cambios sin commitear, pasa `comprobar-repo.ps1` y crea
`salida\OpenGP-Quest-<versión>-compilador.zip` con `git archive` (solo archivos versionados). En
la raíz del zip añade lo que hay en `tools/build-apk/release/`: `COMPILAR-APK.bat`, `LEEME.txt`
(las instrucciones cortas para el usuario) y una carpeta `ISO\` vacía. El usuario descomprime,
copia sus imágenes a `ISO\`, hace doble clic en `COMPILAR-APK.bat` y obtiene su APK en `salida\`.
