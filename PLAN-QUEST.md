# OpenGP Quest: Mario Kart Arcade GP 2 en Meta Quest 3

Port de [OpenGP](https://github.com/OpenGP-dev/OpenGP) (recompilación estática de MKGP / MKGP 2 a C++, GPL-3.0) a Meta Quest 3. Rama local `quest`; no se sube a ningún sitio. Nada del juego está en el repositorio: el C++ se genera desde la ISO propia en este PC (`orig/` y `build/` están en .gitignore), y la ISO va en el visor.

## Estado (30-11-2026): fase 1 compilada, sin probar en el visor

- **APK:** `Escritorio\OpenGPQuest-0.1.apk` (también en `android\app\build\outputs\apk\debug\app-debug.apk`).
- **No se ha probado en el Quest:** no estaba conectado. Por adb solo aparecía una tablet Android 7 ("iPad_Air_pro"), y no he instalado nada en ella.
- Un subagente revisó el código y encontró 5 fallos de ejecución y 2 riesgos. Ya están corregidos: gatillos a medio recorrido, botones bloqueados al perder el foco, RestartActivity con `Theme.NoDisplay`, imágenes del swapchain sin liberar, sesión XR fallida que dejaba la pantalla en negro, hilo XR sin adjuntar a la JVM, e intent-filter de VR separado. También el D-pad del stick derecho, que giraba durante la carrera.

### Qué hay hecho
- **C++ de GP 2 generado en el PC:** gekkorecomp compilado con el clang-cl del NDK 29 y las librerías MSVC de VS 2019 Build Tools (`android\build-host.bat`). Salen 7644 funciones (57 MB). glslang también se compila para el PC, porque los shaders se generan al compilar.
- **Compilación cruzada:** `OPENGP_HOST_GEKKORECOMP` usa el recompilador del PC. En Android el juego es `libmain.so` y SDL3 se compila como librería compartida. Los flags de OpenGP para el código del juego (`-ffp-contract=off -fwrapv -fno-strict-aliasing`) se aplican igual que en PC.
- **Runtime en Android:**
  - memfd por syscall, con ASharedMemory como alternativa (minSdk 29).
  - Sin execinfo antes de API 33.
  - Carpeta de datos `Android/data/io.github.opengp.quest/files`: `ISO/` y `user/`, que se pasa en `OPENGP_HOME`.
  - Reinicios del juego (menú de test, OSResetSystem) con RestartActivity en otro proceso.
  - stdout y stderr van a logcat (`OpenGP`).
- **Render para el visor:** el renderer SDL3 GPU (Vulkan) presenta el juego y el menú ImGui en una imagen de 1440x1080. Esa imagen se descarga con fences (3 huecos) y la capa XR la sube a un swapchain GLES sRGB.
  - Es un puente por CPU, unos 6 MB por fotograma. SDL 3.4.16 no expone el VkDevice ni tiene OpenXR, así que el puente AHardwareBuffer de WakerQuest no se puede usar sin parchear SDL.
- **OpenXR (`android/app/src/main/cpp/xr_layer.cpp`):**
  - Pantalla gigante: capa quad de 4 m a 3,2 m en el espacio LOCAL.
  - 90 Hz por defecto (configurable a 72, 80 o 120) y rendimiento CPU/GPU en SUSTAINED_HIGH.
  - Se configura en `user/xr.ini`.
- **Mandos Touch:** funcionan como un mando virtual SDL, así que se usan los controles de gamepad de OpenGP (`user/controls.toml`).

  | Mando Touch | Acción |
  |---|---|
  | Gatillo derecho | Acelerar |
  | Gatillo izquierdo | Frenar |
  | Stick izquierdo | Girar |
  | Los dos grips | Volante: inclinas la línea entre las manos (±75° = tope) |
  | A | Objeto |
  | B | Cancelar |
  | X | Moneda |
  | Y | Start |
  | Botón menú izquierdo | Menú de OpenGP |
  | Stick derecho | Flechas del menú, solo con el menú abierto |

  El force feedback del volante se convierte en vibración.
- **Manifest de Quest:** categoría VR + IMMERSIVE_HMD en el filtro del launcher, `supportedDevices` quest3, quest3s y questpro, y headtracking.

### 01-12-2026: probado en el Quest 3
- Arranca: Vulkan, audio, 90 Hz, juego a ~59 fps, mandos Touch como mando.
- **Memoria arreglada:** la memoria de GPU crecía ~30 MB/s hasta dejar el visor sin RAM (3,6 GB en 90 s). Sin el swapchain de una ventana nada limitaba los fotogramas en cola. Ahora el renderer espera para no tener más de 2 en vuelo. Además la ISO ya no se carga entera en RAM en Android (480 MB menos). Resultado: unos 630 MB estables tras más de 3 minutos.
- La carpeta de datos debe crearla la app: si adb crea `files/` antes, la app no ve la ISO.

## 0.2 (01-12-2026): pantalla 3D
- Cada fotograma se dibuja dos veces (ojo izquierdo y derecho). `tev.vert` desplaza solo los draws en perspectiva: `x += s·(w − foco)`. Es la proyección del propio juego vista desde un ojo movido de lado en espacio de vista, con convergencia en el foco.
  - El foco es automático: percentil 30 de la profundidad de los vértices en perspectiva, suavizado.
  - Lo ortográfico (HUD, menús, 2D) queda en el plano de la pantalla.
  - Los fotogramas sin nada en perspectiva se dibujan una sola vez.
  - Las copias del EFB se rehacen por ojo, así que los efectos son coherentes en cada ojo. Las lecturas del EFB por la CPU solo las responde el ojo izquierdo.
- La capa XR recibe los dos ojos lado a lado: un swapchain de 2880x1080 y un quad por ojo.
- Controles: grip derecho + stick derecho cambia la fuerza; grip derecho + clic del stick derecho activa o quita el 3D. En `xr.ini`: `stereo` y `stereo_strength` (0,02 por defecto, máximo 0,035).
- El escritorio no cambia: sin estéreo el shader deja la posición intacta. Probado: renderer, máquina y launcher compilan con clang-cl.
- **Medido en el Quest 3 (3 min):** memoria estable en unos 750 MB (la 0.1, 630 MB).
  - En 3D, las pantallas 2D van a ~59 fps, pero en carrera (demo del attract) el juego baja a 30–40 fps y la GPU está al 75–99 % a 545 MHz.
  - A veces el visor cae a ~60 Hz, y en picos a 21. Eso molesta.
  - En plano: 59 fps y GPU al 59 %.
  - Probado con resolución interna 1 en 3D: 40–56 fps, no compensa.
- **Pendiente para que el 3D vaya a 60:**
  1. Shaders TEV especializados por combinación (hoy es un ubershader con bucles: lo más caro por píxel).
  2. Quitar el readback por CPU con AHardwareBuffer compartido entre Vulkan y GLES (o un swapchain Vulkan de OpenXR).
  3. Menos store/load del EFB en GPU de tiles: cada copia del EFB cierra y reabre el render pass a resolución completa.
  4. Bajar la resolución solo del segundo ojo, o resolución dinámica según la carga de la GPU.
- Redibujar el último fotograma a 90 Hz con la pose nueva (fase 3): `render()` ya separa los comandos del fotograma por pasada. Haría falta guardar el último `gx::Frame` (hoy se devuelve a la cola) y los parámetros de proyección (hoy solo hay `perspective` por draw; la posición de vista se reconstruye de `clip` y `proj`).

## GP 1
Usa el mismo runtime: hay que generar su C++ (`tools/setup.py` con su ISO + gekkorecomp del PC), compilar `mkgp1` como segunda librería (`libmain` por juego o un selector) y buscar su ISO en `ISO/`. Cálculo: media sesión, unos 30 MB más de APK.

## 0.3 (01-12-2026): GP 1 y selector
- GP 1 y GP 2 en el mismo APK. Cada juego es una librería con su propio runtime (`libmkgp2.so` y `libmkgp1.so`), y las dos se enlazan con `libopengp_xr.so`, que lleva la capa XR, el selector y la parte de Android.
- `libmain.so` arranca la capa XR y muestra en la pantalla gigante los juegos que tienen su ISO en `ISO/` o `private/`, también en subcarpetas.
  - Detecta cada juego por el ID del disco o, si no, por el nombre del fichero.
  - Se elige con el stick y se entra con A o el gatillo derecho. La elección cuenta al soltar, para que la pulsación no le llegue al juego.
  - Recuerda el último en `xr.ini` (`game`).
  - Si la sesión XR termina con el selector abierto, la app sale.
- Un reinicio del juego (menú de test) vuelve al mismo juego sin preguntar: `#game=` en `restart-args.txt`.
- Gradle compila solo los juegos cuyo `main.dol` se ha extraído.
- Todo lo de VR (3D, escala, profundidad, mandos, memoria) es común a los dos.
- Instalada el 01-12 con las dos ISO en las gafas. El selector se ve, y GP 2 arrancó desde él y corrió a ~50–60 fps. Las correcciones que encontró la revisión van en el commit siguiente, todavía sin instalar.

## 0.4 (01-12-2026): ajustes 3D y menú
- **Distancia de la cámara al kart** (`camera_distance`, de 1 a 3). La cámara no se engancha con los símbolos del juego, así que vale igual para GP y GP 2.
  - Cada draw en perspectiva guarda cuánto se mueve su posición en clip del host si la cámara retrocede una unidad (`DrawCmd::camera_back`, sale de la proyección y del viewport).
  - `tev.vert` le suma `(camera − 1) × foco` (el foco, suavizado despacio).
  - Las capas planas a pantalla completa en perspectiva (lluvia, fundidos) no se mueven.
  - Límite: también se mueven los draws en perspectiva que van a texturas (reflejos).
- **Escala del mundo** (`world_scale`, del 25 al 100 %). El kart se ve delante de la pantalla, a esa fracción de su distancia: su disparidad cruzada sale de una IPD de 63 mm. Así parece más pequeño (maqueta).
  - Es independiente del efecto 3D (`stereo_strength`, separación en el infinito) y de la profundidad (`stereo_depth`).
  - Con el efecto 3D a 0 no hace nada.
- **Menú en capa propia.** El overlay (menú, avisos, perfilador) se dibuja una vez sobre transparencia, se lee junto a la imagen del juego y se muestra como un quad con mezcla, un poco por delante de la pantalla. Antes salía partido entre los ojos.
- **Página «Realidad virtual» del menú:** modo, cámara, escala, efecto 3D, profundidad, tamaño y distancia de la pantalla, y Hz.
  - Se aplica al momento y se guarda en `xr.ini` un segundo después del último cambio, y también al parar la sesión.
  - Los grips hacen de LB/RB con el menú abierto.
  - Los atajos con el grip derecho siguen funcionando.

## 0.5 experimental (01-12-2026): modo inmersivo
- **Modo 2:** los fotogramas con draws en perspectiva se dibujan una vez por ojo desde los ojos reales.
  - `DrawCmd::unproject` devuelve el vértice al espacio de vista de la cámara del juego.
  - Se escala para que el kart quede a 1,6 m (× escala del mundo).
  - Se proyecta con la proyección × vista del ojo en LOCAL, con la cámara del juego donde empezó la cabeza.
  - El campo de visión se ajusta al rectángulo de la copia XFB.
  - La capa XR lo muestra como capa de proyección con las poses con las que se dibujó, así que el compositor corrige el giro de cabeza.
  - Las pantallas sin perspectiva siguen en la pantalla gigante.
- **Falta:**
  - HUD: los draws ortográficos se omiten. La idea es dibujarlos en una pasada aparte sobre transparencia y mostrarlos en un panel flotante.
  - Horizonte estable: el mundo gira con la cámara del juego. Haría falta conocer la orientación de la cámara para quitar balanceo y cabeceo.
  - Viñeta.
  - Niebla: usa la profundidad del juego, así que en inmersivo sale aproximada.
  - Redibujar a 90 Hz con la pose nueva: ahora es a 60, y el compositor reproyecta.
- Sin medir todavía en las gafas.

## 0.5 en las gafas (01-12-2026, tarde): inmersivo corregido
Arreglos probados en el Quest 3 (sobre todo en el puente de Yoshi):
- **Suelo negro:** el mapa de sombra de los karts se dibuja en 2D en una textura y el inmersivo lo omitía. Ahora los dibujos que van a texturas (los que acaban en una copia a textura con limpieza) se hacen tal cual; solo la imagen final se mueve por ojo.
- **Parpadeo cerca de la cámara:** la profundidad sale de la función de profundidad del juego aplicada a la distancia real a su cámara, no a la profundidad plana.
- **Lo que desaparecía bajo la cámara:**
  - Se amplían cada fotograma las pirámides de descarte del juego, que se crean una sola vez ("Dibujar alrededor": como el juego, amplio o todo).
  - Se abre el descarte cercano del gestor de dibujo (`clDrawMan_AddSorted`).
  - Se quita el recorte por rectángulo del juego y el descarte de caras en la CPU.
  - La causa final de la placa del puente era que su profundidad no varía en línea recta sobre la imagen del ojo: un triángulo grande interpolado desde sus esquinas quedaba detrás de las vigas. Ahora la profundidad se calcula por píxel (variante IMMERSIVE_DEPTH de `tev.frag`), solo en los dibujos cerca de la cámara.
- **Pantalla 3D:** lo cercano se acerca suavemente al tope, sin aplastarse.
- **Otros:**
  - Las ISOs también se buscan en la carpeta Download de las gafas (permiso de acceso a todos los archivos).
  - Selector de resolución también en la página Realidad virtual.
  - Volcado GX bajo demanda (`user/gxdump`) e interruptor de diagnóstico `debug_depth`.
- **Rendimiento** (demo, con ruido): juego a 40–50 fps en 3D e inmersivo, GPU al 50–70 %, ningún hilo de CPU saturado. 1× y 2× rinden casi igual. Pendiente: medir en carreras reales y buscar la espera entre CPU y GPU.
- **Código:** github.com/Trastorillo/QuestGP, rama `quest`.

## Qué falta comprobar / puede fallar
1. **Primer arranque en el visor (lo más importante).** Comprobar:
   - Que SDL3 crea el dispositivo Vulkan sin ventana reclamada.
   - Que la sesión XR arranca y se ve la pantalla.
   - Que el audio (AAudio) funciona.
   - Que el juego llega al attract.
2. **Rendimiento:** CPU de la recompilación en el XR2 Gen 2, y el coste del readback de 6 MB por fotograma a 60 fps. El log del XR imprime cada 10 s los fotogramas/s del visor y del juego.
3. **Reinicio por RestartActivity:** se entra al menú de test con el menú de OpenGP. Al reiniciar se sale del modo inmersivo un momento.
4. **Ritmo:** el juego va a 60 fps y el visor a 90 Hz, lo que da judder 2-1. Con `refresh = 120` debería verse fluido.
5. **Detalles:**
   - El ratón no funciona en el menú ImGui; solo se maneja con el mando.
   - No hay fondo: la pantalla flota en negro.
   - Si se pausa con el visor quitado, el juego sigue corriendo.

## Cómo seguir (cuando el Quest esté conectado)
```powershell
& "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe" install -r "$env:USERPROFILE\OneDrive\Escritorio\OpenGPQuest-0.1.apk"
```
```powershell
& "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe" shell mkdir -p /sdcard/Android/data/io.github.opengp.quest/files/ISO
```
```powershell
& "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe" push "<tu ISO de GP 2>" /sdcard/Android/data/io.github.opengp.quest/files/ISO/
```
Después se arranca desde la biblioteca (Orígenes desconocidos) y se mira el logcat: `adb logcat -s OpenGP OpenGP-XR SDL`, resumido con el LLM local según las notas globales.

Las instrucciones de compilación están en `android/README.md`: `python tools\setup.py --no-dtk`, `android\build-host.bat` y `gradlew assembleDebug` con JAVA_HOME = jbr-21.

Decisiones tomadas por mi cuenta:
- **NDK 29 en lugar de 26.3:** el clang 21 del NDK 29 da menos problemas con el C++20 de OpenGP, y además el NDK 29 trae clang-cl para compilar las herramientas del PC.
- **CMake 3.31.6, que ya estaba instalado:** se mantiene el mínimo de 3.25.

## Siguientes fases
- **Fase 2: estéreo real.**
  - Mover la proyección de `runtime/gx/transform.h` a la GPU: hoy los vértices se transforman en CPU. La idea es mandar la matriz de proyección como uniform y aplicar una matriz por ojo (IPD, frustum del visor).
  - Dibujar el EFB dos veces (o con multiview) y redibujar a 72/90 Hz con la última pose, en vez de a 60 fps del juego.
  - Con eso el render tiene que ir directo a un swapchain Vulkan de OpenXR. Hay dos caminos: parchear SDL GPU para importar imágenes externas, o usar AHardwareBuffer con el puente GLES de WakerQuest. Así desaparece el readback por CPU.
- **Fase 3: inmersivo en tercera persona.**
  - Cámara del juego anclada al kart, a escala real o ajustable.
  - Horizonte estable: compensar el cabeceo y el balanceo del kart para evitar mareo.
  - Viñeta en los giros fuertes.
  - HUD en un panel aparte (recortado del XFB o redibujado).
- **Fase 4: compilar la ISO en las propias gafas.**
  - Meter gekkorecomp y un Clang/LLD para aarch64 dentro del APK, o descargarlos a la primera.
  - Generar y compilar el C++ en el visor y cargarlo con `dlopen`. Así el APK no contiene nada derivado del juego y se puede repartir.
  - Unos 64 ficheros de ~1 MB a -O2: varios minutos en el XR2 Gen 2.
- **Extra: la recreativa en passthrough.** Un modelo del mueble de MKGP2 en la habitación (passthrough con `XR_FB_passthrough`) con la pantalla en su monitor. El volante y los pedales serían los mandos, o un volante USB/Bluetooth por SDL.
