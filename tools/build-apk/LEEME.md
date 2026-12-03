# Compilar el APK de OpenGP Quest en Windows

Este repositorio no contiene nada de los juegos. El APK se genera en tu PC a partir de **tus
propias imágenes de disco**: la herramienta extrae su ejecutable, comprueba que es la versión
admitida, genera desde él el C++ del juego y compila el APK.

## Para el usuario: un doble clic

No hace falta instalar nada antes: ni Android Studio, ni Visual Studio, ni Java, ni Python.

1. Descarga el zip de la release (`OpenGP-Quest-<versión>-compilador.zip`) y descomprímelo en
   una carpeta corta, por ejemplo `C:\OpenGP-Quest` (con rutas largas Windows falla).
2. Copia tus imágenes (`.iso` o `.gcm`) a la carpeta `ISO`. Si no lo haces, se abre una ventana
   para elegirlas.
3. Doble clic en **`COMPILAR-APK.bat`**. La primera vez pregunta dos cosas: si descargar las
   herramientas y si aceptas las licencias del Android SDK de Google. Después, nada más.
4. Al terminar se abre la carpeta `salida` con el APK. Si hay un Quest conectado por USB (modo
   desarrollador), ofrece instalarlo.
5. En el Quest: abre OpenGP Quest una vez y copia tu imagen a
   `Android/data/io.github.opengp.quest/files/ISO/` o a la carpeta `Download` del visor.

Desde un clon del repositorio es lo mismo con `tools\build-apk\compilar-apk.bat`.

### Imágenes admitidas

Imágenes sin comprimir de una de estas versiones, o de las dos:

| Juego | ID | SHA-1 de `main.dol` |
|-------|----|---------------------|
| Mario Kart Arcade GP (USA) | `GGPE01` | `0e84df7cac27eab7d6dbb1892933ae3bf762f742` |
| Mario Kart Arcade GP 2 (USA) | `GGPE02` | `2969c177219dda71ad36b41575bede7ad4637f96` |

Se comprueba el hash del ejecutable (`sys/main.dol`) y no el de la imagen entera, porque la
misma versión circula con cabeceras distintas. Una imagen comprimida (`.rvz`, `.gcz`, `.wia`,
`.ciso`) se convierte antes con Dolphin (clic derecho > *Convertir archivo* > ISO). Más detalles
en [docs/game-files.md](../../docs/game-files.md).

### Lo que se descarga (solo la primera vez)

Si el PC ya tiene un JDK 17+ o un Android SDK (por ejemplo de Android Studio), se usan. Si no,
se descargan versiones portátiles en `%LOCALAPPDATA%\OpenGP-Quest\herramientas`, sin instalar
nada en Windows, y se comprueba el hash de cada descarga:

| Qué | Para qué | Tamaño |
|-----|----------|--------|
| JDK 21 de Microsoft | Ejecutar Gradle | 200 MB |
| Command-line tools del Android SDK (Google) | Descargar lo siguiente (`sdkmanager`) | 150 MB |
| Android SDK: plataforma 35, NDK 29, CMake 3.31.6, build-tools, platform-tools | Compilar para el Quest y empaquetar | 1,3 GB |
| llvm-mingw (el mismo que usa el instalador de escritorio de OpenGP) | Compilar en el PC el recompilador y glslang | 180 MB |
| Python *embeddable* de python.org | Lo usa glslang para generar una cabecera | 12 MB |
| Gradle y librerías libres (SDL, glslang, ImGui, OpenXR) | Las descarga la compilación | 400 MB |

En total hacen falta unos 12 GB libres. Borrar `%LOCALAPPDATA%\OpenGP-Quest` lo quita todo
(salvo la clave de firma de `-Release`, que está en `firma\`).

### Opciones

| Opción | Qué hace |
|--------|----------|
| `-Iso <ruta>[,<ruta>]` | Las imágenes a usar (por defecto: las de `ISO\` y `private\`, o las que elijas). |
| `-Release` | Variante release, firmada con una clave de este PC que se crea la primera vez en `%LOCALAPPDATA%\OpenGP-Quest\firma` (con su contraseña en `contrasena.txt`). Guárdala: para actualizar la app sin desinstalarla, cada versión tiene que ir firmada con la misma clave. |
| `-Salida <carpeta>` | Dónde dejar el APK (por defecto `salida\`). |
| `-Instalar` | Instala el APK en el visor conectado sin preguntar. |
| `-SinPreguntas` | No pregunta ni abre ventanas (para scripts). |
| `-AceptoLicenciasAndroid` | Aceptas las licencias del Android SDK sin que se pregunte. |
| `-HerramientasPropias` | Ignora el JDK y el SDK del sistema y usa solo los portátiles. |
| `-CarpetaHerramientas <carpeta>` | Dónde guardar las herramientas portátiles. |
| `-SoloComprobar` | Comprueba las imágenes y extrae `main.dol`, sin descargar ni compilar. |

## Qué hace, paso a paso

1. **Imágenes**: lee la cabecera de cada imagen, extrae `sys/main.dol` y calcula su SHA-1. Si
   coincide con el de `games\*\game.toml`, lo escribe en `orig\<ID>\sys\main.dol`; si no, avisa
   con el hash y no lo usa. Si no das imágenes y ya hay un `main.dol` correcto de otra vez, se
   reutiliza.
2. **Herramientas**: busca o descarga lo de la tabla de arriba.
3. **Recompilador**: compila `gekkorecomp` y `glslang` para el PC en `build\host` con
   llvm-mingw (el C++ que genera es idéntico byte a byte al del gekkorecomp compilado con
   Visual Studio). Si `build\host` ya estaba configurado con Visual Studio
   (`android\build-host.bat`, el flujo de desarrollo), se respeta.
4. **APK** (`android\gradlew.bat assembleDebug` o `assembleRelease`): CMake ejecuta gekkorecomp
   sobre `orig\<ID>\sys\main.dol` y genera el C++ del juego dentro de `android\app\.cxx`, lo
   compila para arm64 y lo empaqueta (`libmkgp1.so` / `libmkgp2.so`, más `libmain.so` y
   `libopengp_xr.so`, que son solo código del proyecto).
5. Copia el APK a `salida\`, abre la carpeta y, si hay un visor conectado, ofrece instalarlo.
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
