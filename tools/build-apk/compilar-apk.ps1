<#
.SYNOPSIS
  Compila el APK de OpenGP Quest en este PC a partir de tus propias imágenes de disco.

.DESCRIPTION
  1. Comprueba las herramientas: JDK 17 o posterior, Android SDK (plataforma, NDK y CMake
     de las versiones que pide android/app/build.gradle) y Visual Studio con C++ (solo sus
     librerías). Con -InstalarDependencias instala lo que falte (winget y sdkmanager).
  2. Lee cada imagen (.iso / .gcm), extrae su ejecutable (sys/main.dol) a orig/<ID>/sys/ y
     comprueba su SHA-1 contra la versión admitida (games/*/game.toml). Una imagen de otra
     versión se rechaza.
  3. Compila las herramientas que corren en el PC (gekkorecomp y glslang, en build\host).
  4. Compila el APK con Gradle: el C++ del juego se genera ahí, desde orig/, dentro de
     android\app\.cxx (nada de eso se versiona).
  5. Deja el APK en salida\ (en la raíz del repositorio).

  Nada de lo que se genera se sube a git: ISO/, orig/, build/, android/app/.cxx y salida/
  están en .gitignore.

.PARAMETER Iso
  Rutas de las imágenes. Si no se dan, se buscan en ISO\ y private\ (en la raíz del
  repositorio) y, si no hay ninguna, se piden.

.PARAMETER Release
  Compila la variante release y la firma con una clave propia de este PC (se crea la primera
  vez en %LOCALAPPDATA%\OpenGP-Quest\firma). Sin -Release: debug (firmada con la clave de
  depuración de Android). El código nativo va siempre optimizado.

.PARAMETER Salida
  Carpeta donde se deja el APK (por defecto, salida\ en la raíz del repositorio).

.PARAMETER InstalarDependencias
  Instala sin preguntar lo que falte (con winget y sdkmanager). Sin él, pregunta antes.

.PARAMETER Instalar
  Al terminar, instala el APK en el visor conectado por USB (adb install -r).

.PARAMETER SoloComprobar
  Comprueba herramientas e imágenes y extrae main.dol, pero no compila.

.EXAMPLE
  .\compilar-apk.ps1 -Iso "D:\juegos\Mario Kart Arcade GP 2 (USA).iso"
#>
[CmdletBinding()]
param(
    [string[]]$Iso = @(),
    [switch]$Release,
    [string]$Salida = "",
    [switch]$InstalarDependencias,
    [switch]$Instalar,
    [switch]$SoloComprobar
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3

$Repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$Android = Join-Path $Repo 'android'
if (-not $Salida) { $Salida = Join-Path $Repo 'salida' }

# La compilación crea rutas de unos 155 caracteres dentro de la carpeta; Windows falla a partir de 260.
if ($Repo.Length -gt 95) {
    Write-Host "ERROR: la carpeta es demasiado larga ($($Repo.Length) caracteres): $Repo" -ForegroundColor Red
    Write-Host '       Muévela a una ruta corta, por ejemplo C:\OpenGP-Quest, y vuelve a ejecutar.' -ForegroundColor Red
    exit 1
}

function Write-Paso([string]$texto) { Write-Host ""; Write-Host "== $texto" -ForegroundColor Cyan }
function Write-Bien([string]$texto) { Write-Host "   OK  $texto" -ForegroundColor Green }
function Write-Aviso([string]$texto) { Write-Host "   !   $texto" -ForegroundColor Yellow }
function Stop-Error([string]$texto) { Write-Host ""; Write-Host "ERROR: $texto" -ForegroundColor Red; exit 1 }

# Ejecuta un programa externo mostrando su salida. Lo que escribe en stderr (avisos inofensivos
# como el "vswhere.exe no se reconoce" de vcvars64.bat) no debe parar el script: el resultado
# se juzga por $LASTEXITCODE.
function Invoke-Nativo([scriptblock]$orden) {
    $anterior = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { & $orden 2>&1 | ForEach-Object { Write-Host "$_" } }
    finally { $ErrorActionPreference = $anterior }
}

function Confirm-Accion([string]$pregunta) {
    if ($InstalarDependencias) { return $true }
    $r = Read-Host "   $pregunta [s/N]"
    return ($r -match '^(s|si|sí|y|yes)$')
}

# ---------------------------------------------------------------------------------------------
# Versiones que pide el proyecto Android (se leen de build.gradle para no desincronizarse)
# ---------------------------------------------------------------------------------------------
$gradleApp = Get-Content -Raw (Join-Path $Android 'app\build.gradle')
function Get-GradleValue([string]$patron, [string]$porDefecto) {
    $m = [regex]::Match($gradleApp, $patron)
    if ($m.Success) { return $m.Groups[1].Value } else { return $porDefecto }
}
$NdkVersion = Get-GradleValue "ndkVersion\s+'([^']+)'" '29.0.14206865'
$CMakeVersion = Get-GradleValue "version\s+'(\d+\.\d+\.\d+)'" '3.31.6'
$CompileSdk = Get-GradleValue 'compileSdk\s+(\d+)' '35'
$VersionName = Get-GradleValue "versionName\s+'([^']+)'" '0'
$BuildTools = '36.0.0'

# ---------------------------------------------------------------------------------------------
# 1. Herramientas
# ---------------------------------------------------------------------------------------------
Write-Paso 'Herramientas'

function Get-JavaMajor([string]$javaHome) {
    $java = Join-Path $javaHome 'bin\java.exe'
    if (-not (Test-Path $java)) { return 0 }
    $salidaJava = & cmd /c "`"$java`" -version 2>&1"
    $m = [regex]::Match(($salidaJava -join "`n"), 'version "(\d+)')
    if ($m.Success) { return [int]$m.Groups[1].Value } else { return 0 }
}

function Find-Jdk {
    $candidatos = @()
    if ($env:JAVA_HOME) { $candidatos += $env:JAVA_HOME }
    $candidatos += "$env:ProgramFiles\Android\Android Studio\jbr"
    $candidatos += "$env:LOCALAPPDATA\Programs\Android Studio\jbr"
    if (Test-Path "$env:USERPROFILE\.jdks") {
        $candidatos += Get-ChildItem "$env:USERPROFILE\.jdks" -Directory | Sort-Object Name -Descending | ForEach-Object FullName
    }
    foreach ($base in @("$env:ProgramFiles\Microsoft", "$env:ProgramFiles\Eclipse Adoptium", "$env:ProgramFiles\Java")) {
        if (Test-Path $base) {
            $candidatos += Get-ChildItem $base -Directory -Filter 'jdk*' | Sort-Object Name -Descending | ForEach-Object FullName
        }
    }
    foreach ($c in $candidatos) {
        if ($c -and (Get-JavaMajor $c) -ge 17) { return $c }
    }
    return $null
}

$Jdk = Find-Jdk
if (-not $Jdk) {
    Write-Aviso 'No hay un JDK 17 o posterior (sirve el de Android Studio).'
    if ((Get-Command winget -ErrorAction SilentlyContinue) -and (Confirm-Accion '¿Instalo Microsoft OpenJDK 21 con winget?')) {
        Invoke-Nativo { & winget install --id Microsoft.OpenJDK.21 -e --accept-source-agreements }
        $Jdk = Find-Jdk
    }
    if (-not $Jdk) { Stop-Error 'Instala Android Studio (trae su JDK en ...\Android Studio\jbr) o un JDK 21, y vuelve a ejecutar.' }
}
$env:JAVA_HOME = $Jdk
Write-Bien "JDK $(Get-JavaMajor $Jdk): $Jdk"

function Find-Sdk {
    foreach ($c in @($env:ANDROID_HOME, $env:ANDROID_SDK_ROOT, $env:ANDROID_SDK, "$env:LOCALAPPDATA\Android\Sdk")) {
        if (-not $c) { continue }
        if ((Test-Path (Join-Path $c 'platform-tools')) -or (Test-Path (Join-Path $c 'cmdline-tools'))) { return $c }
    }
    return $null
}

$Sdk = Find-Sdk
if (-not $Sdk) {
    Write-Aviso "No encuentro el Android SDK (se busca en ANDROID_HOME y en $env:LOCALAPPDATA\Android\Sdk)."
    if ((Get-Command winget -ErrorAction SilentlyContinue) -and (Confirm-Accion '¿Instalo Android Studio con winget? (luego ábrelo una vez para que descargue el SDK)')) {
        Invoke-Nativo { & winget install --id Google.AndroidStudio -e --accept-source-agreements }
    }
    Stop-Error 'Abre Android Studio una vez (asistente de primera ejecución: instala el SDK) y vuelve a ejecutar este script.'
}
$env:ANDROID_HOME = $Sdk
$env:ANDROID_SDK = $Sdk
$env:NDK_VERSION = $NdkVersion
$env:CMAKE_VERSION = $CMakeVersion

$paquetes = [ordered]@{
    "platforms;android-$CompileSdk" = "platforms\android-$CompileSdk\android.jar"
    "build-tools;$BuildTools"       = "build-tools\$BuildTools\apksigner.bat"
    "ndk;$NdkVersion"               = "ndk\$NdkVersion\toolchains\llvm\prebuilt\windows-x86_64\bin\clang-cl.exe"
    "cmake;$CMakeVersion"           = "cmake\$CMakeVersion\bin\cmake.exe"
    'platform-tools'                = 'platform-tools\adb.exe'
}
$faltan = @($paquetes.Keys | Where-Object { -not (Test-Path (Join-Path $Sdk $paquetes[$_])) })
if ($faltan.Count -gt 0) {
    Write-Aviso "Faltan en el SDK: $($faltan -join ', ')"
    $sdkmanager = @(Get-ChildItem (Join-Path $Sdk 'cmdline-tools') -Recurse -Filter 'sdkmanager.bat' -ErrorAction SilentlyContinue |
        Sort-Object { $_.FullName -notmatch '\\latest\\' } | Select-Object -First 1)
    if ($sdkmanager.Count -eq 0) {
        Stop-Error ("No hay sdkmanager. En Android Studio: Settings > Languages & Frameworks > Android SDK > SDK Tools, " +
            "marca 'Android SDK Command-line Tools', 'NDK (Side by side)' $NdkVersion y 'CMake' $CMakeVersion " +
            "(con 'Show Package Details'), y en SDK Platforms 'Android $CompileSdk'.")
    }
    if (-not (Confirm-Accion "¿Los instalo con sdkmanager? (te pedirá aceptar las licencias de Android)")) {
        Stop-Error 'Sin esos paquetes no se puede compilar.'
    }
    Invoke-Nativo { & $sdkmanager[0].FullName --sdk_root="$Sdk" @faltan }
    $faltan = @($paquetes.Keys | Where-Object { -not (Test-Path (Join-Path $Sdk $paquetes[$_])) })
    if ($faltan.Count -gt 0) { Stop-Error "Siguen faltando: $($faltan -join ', ')" }
}
Write-Bien "Android SDK: $Sdk (android-$CompileSdk, NDK $NdkVersion, CMake $CMakeVersion)"

function Find-VcVars {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { return $null }
    $r = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'VC\Auxiliary\Build\vcvars64.bat'
    if ($r) { return @($r)[0] } else { return $null }
}
$VcVars = Find-VcVars
if (-not $VcVars) {
    Write-Aviso 'No hay Visual Studio con las herramientas de C++ (se usan sus librerías para compilar gekkorecomp en el PC).'
    if ((Get-Command winget -ErrorAction SilentlyContinue) -and (Confirm-Accion '¿Instalo Visual Studio Build Tools 2022 (carga de trabajo C++, unos 6 GB) con winget?')) {
        Invoke-Nativo { & winget install --id Microsoft.VisualStudio.2022.BuildTools -e --accept-source-agreements `
            --override '--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended' }
        $VcVars = Find-VcVars
    }
    if (-not $VcVars) { Stop-Error "Instala 'Build Tools para Visual Studio' con 'Desarrollo para el escritorio con C++' y vuelve a ejecutar." }
}
$env:VCVARS = $VcVars
Write-Bien "Visual Studio C++: $VcVars"

# ---------------------------------------------------------------------------------------------
# 2. Imágenes de disco -> orig/<ID>/sys/main.dol
# ---------------------------------------------------------------------------------------------
Write-Paso 'Imágenes de disco'

# Juegos admitidos: games/*/game.toml (id, título, SHA-1 de main.dol).
$Juegos = @{}
foreach ($toml in Get-ChildItem (Join-Path $Repo 'games') -Recurse -Filter 'game.toml') {
    $t = Get-Content -Raw $toml.FullName
    $id = [regex]::Match($t, '(?m)^\s*id\s*=\s*"([^"]+)"').Groups[1].Value
    $Juegos[$id] = [pscustomobject]@{
        Id    = $id
        Title = [regex]::Match($t, '(?m)^\s*title\s*=\s*"([^"]+)"').Groups[1].Value
        Sha1  = [regex]::Match($t, '(?m)^\s*dol_sha1\s*=\s*"([^"]+)"').Groups[1].Value
    }
}

if ($Iso.Count -eq 0) {
    foreach ($carpeta in 'ISO', 'private') {
        $d = Join-Path $Repo $carpeta
        if (Test-Path $d) {
            $Iso += @(Get-ChildItem $d -Recurse -File | Where-Object { $_.Extension -in '.iso', '.gcm' } | ForEach-Object FullName)
        }
    }
}
$sha1 = [System.Security.Cryptography.SHA1]::Create()
function Get-Sha1Hex([byte[]]$datos) { return ([System.BitConverter]::ToString($sha1.ComputeHash($datos)) -replace '-', '').ToLowerInvariant() }

# Los main.dol ya extraídos y correctos (de una ejecución anterior) también entran en el APK.
$previos = @($Juegos.Values | Where-Object {
        $dol = Join-Path $Repo "orig\$($_.Id)\sys\main.dol"
        (Test-Path $dol) -and ((Get-Sha1Hex ([System.IO.File]::ReadAllBytes($dol))) -eq $_.Sha1)
    } | ForEach-Object Id)

if ($Iso.Count -eq 0 -and $previos.Count -eq 0) {
    Write-Host '   No hay imágenes en ISO\ ni en private\.'
    Write-Host '   Escribe la ruta de una imagen (.iso o .gcm; puedes arrastrar el archivo aquí). Línea vacía para terminar.'
    while ($true) {
        $r = (Read-Host '   Imagen').Trim().Trim('"')
        if (-not $r) { break }
        $Iso += $r
    }
    if ($Iso.Count -eq 0) { Stop-Error 'Hacen falta tus imágenes de Mario Kart Arcade GP y/o GP 2 (USA). Ver tools\build-apk\LEEME.md.' }
}

function Read-BigEndian32([byte[]]$b, [int]$pos) {
    # Aritmética en Int64: en PowerShell 5.1 un literal hexadecimal grande es un Int32 negativo.
    return [int64]$b[$pos] * 16777216 + [int64]$b[$pos + 1] * 65536 + [int64]$b[$pos + 2] * 256 + [int64]$b[$pos + 3]
}

# Lee sys/main.dol de una imagen de GameCube/Triforce: su posición está en la cabecera del
# disco (0x420) y su tamaño sale de su tabla de secciones. Igual que tools/setup.py.
function Read-Dol([string]$ruta) {
    $f = [System.IO.File]::OpenRead($ruta)
    try {
        $cab = New-Object byte[] 0x440
        if ($f.Read($cab, 0, $cab.Length) -lt $cab.Length) { throw 'demasiado corta para ser una imagen de disco' }
        if ((Read-BigEndian32 $cab 0x1C) -ne 3258163005) {  # 0xC2339F3D
            throw 'no es una imagen de GameCube/Triforce sin comprimir (convierte .rvz/.gcz/.ciso a ISO con Dolphin)'
        }
        $idCab = [System.Text.Encoding]::ASCII.GetString($cab, 0, 6)
        $offDol = [int64](Read-BigEndian32 $cab 0x420)
        if ($offDol + 0x100 -gt $f.Length) { throw 'dañada: el ejecutable empieza fuera de la imagen' }
        $f.Position = $offDol
        $h = New-Object byte[] 0x100
        [void]$f.Read($h, 0, 0x100)
        $fin = [int64]0x100
        for ($i = 0; $i -lt 18; $i++) {
            $o = [int64](Read-BigEndian32 $h (4 * $i))
            $s = [int64](Read-BigEndian32 $h (0x90 + 4 * $i))
            if ($s -gt 0 -and $o + $s -gt $fin) { $fin = $o + $s }
        }
        if ($fin -gt 16MB -or $offDol + $fin -gt $f.Length) { throw 'dañada o cortada: el ejecutable sale de la imagen' }
        $dol = New-Object byte[] $fin
        $f.Position = $offDol
        $leido = 0
        while ($leido -lt $fin) {
            $n = $f.Read($dol, $leido, [int]($fin - $leido))
            if ($n -le 0) { throw 'cortada: el ejecutable no está completo' }
            $leido += $n
        }
        return [pscustomobject]@{ Id = $idCab; Dol = $dol }
    }
    finally { $f.Dispose() }
}

$extraidos = @()
foreach ($ruta in $Iso) {
    $nombre = Split-Path $ruta -Leaf
    if (-not (Test-Path -LiteralPath $ruta -PathType Leaf)) { Write-Aviso "$ruta no existe"; continue }
    try { $img = Read-Dol (Resolve-Path -LiteralPath $ruta).Path }
    catch { Write-Aviso "${nombre}: $($_.Exception.Message)"; continue }
    $hash = Get-Sha1Hex $img.Dol
    $juego = $Juegos.Values | Where-Object { $_.Sha1 -eq $hash } | Select-Object -First 1
    if (-not $juego) {
        $esperado = if ($Juegos.ContainsKey($img.Id)) { " (se esperaba $($Juegos[$img.Id].Sha1))" } else { '' }
        Write-Aviso "${nombre}: cabecera $($img.Id), main.dol con SHA-1 $hash$esperado. No es una versión admitida; se ignora."
        continue
    }
    if ($img.Id -ne $juego.Id) { Write-Host "   $nombre`: la cabecera dice $($img.Id), pero contiene el main.dol de $($juego.Id)" }
    $dest = Join-Path $Repo "orig\$($juego.Id)\sys\main.dol"
    $iguales = (Test-Path $dest) -and ((Get-Sha1Hex ([System.IO.File]::ReadAllBytes($dest))) -eq $hash)
    if (-not $iguales) {
        New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
        [System.IO.File]::WriteAllBytes("$dest.part", $img.Dol)
        Move-Item -Force "$dest.part" $dest
    }
    Write-Bien "$($juego.Title) [$($juego.Id)]: main.dol SHA-1 $hash correcto -> orig\$($juego.Id)\sys\main.dol"
    $extraidos += $juego.Id
}
foreach ($id in $previos) {
    if ($id -notin $extraidos) { Write-Bien "$($Juegos[$id].Title) [$id]: orig\$id\sys\main.dol ya extraído y correcto (de una ejecución anterior)" }
}
$enApk = @(@($extraidos) + @($previos) | Sort-Object -Unique)
if ($enApk.Count -eq 0) {
    Stop-Error ("Ninguna imagen es de una versión admitida. Hacen falta las versiones USA: " +
        (($Juegos.Values | ForEach-Object { "$($_.Title) [$($_.Id)], main.dol SHA-1 $($_.Sha1)" }) -join '; '))
}

if ($SoloComprobar) { Write-Paso 'Comprobación terminada (sin compilar: -SoloComprobar)'; exit 0 }

# ---------------------------------------------------------------------------------------------
# 3. Herramientas del PC: gekkorecomp y glslang (build\host)
# ---------------------------------------------------------------------------------------------
Write-Paso 'Herramientas del PC (gekkorecomp, glslang) en build\host'
Invoke-Nativo { & "$Android\build-host.bat" }
if ($LASTEXITCODE -ne 0) { Stop-Error 'Falló la compilación de build\host (ver los mensajes de arriba).' }

# ---------------------------------------------------------------------------------------------
# 4. APK
# ---------------------------------------------------------------------------------------------
$variante = if ($Release) { 'release' } else { 'debug' }
$tarea = if ($Release) { 'assembleRelease' } else { 'assembleDebug' }
Write-Paso "APK ($variante): gradlew $tarea (la primera vez tarda: se genera y compila el C++ del juego)"
Push-Location $Android
try {
    Invoke-Nativo { & "$Android\gradlew.bat" $tarea --console=plain }
    if ($LASTEXITCODE -ne 0) { Stop-Error "Falló gradlew $tarea (ver los mensajes de arriba)." }
}
finally { Pop-Location }

$carpetaApk = Join-Path $Android "app\build\outputs\apk\$variante"
$apk = Get-ChildItem $carpetaApk -Filter '*.apk' | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $apk) { Stop-Error "Gradle terminó pero no hay APK en $carpetaApk" }

New-Item -ItemType Directory -Force $Salida | Out-Null
$final = Join-Path $Salida "OpenGP-Quest-$VersionName-$variante.apk"

if ($Release) {
    # Firma con una clave de este PC (fuera del repositorio). Conserva la carpeta: para
    # actualizar la app sin desinstalarla, cada versión tiene que ir firmada con la misma clave.
    $carpetaFirma = Join-Path $env:LOCALAPPDATA 'OpenGP-Quest\firma'
    $almacen = Join-Path $carpetaFirma 'opengp-quest.jks'
    $archivoClave = Join-Path $carpetaFirma 'contrasena.txt'
    if (-not (Test-Path $almacen)) {
        Write-Host "   Creando una clave de firma para este PC en $carpetaFirma"
        New-Item -ItemType Directory -Force $carpetaFirma | Out-Null
        $bytes = New-Object byte[] 24
        [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
        $clave = [Convert]::ToBase64String($bytes) -replace '[+/=]', 'x'
        Set-Content -Encoding ascii -NoNewline $archivoClave $clave
        Invoke-Nativo { & (Join-Path $Jdk 'bin\keytool.exe') -genkeypair -keystore $almacen -alias opengp-quest -keyalg RSA -keysize 4096 `
            -validity 10000 -storepass $clave -keypass $clave -dname 'CN=OpenGP Quest (compilacion local)' }
        if ($LASTEXITCODE -ne 0) { Stop-Error 'keytool no pudo crear la clave de firma.' }
    }
    $clave = (Get-Content -Raw $archivoClave).Trim()
    $alineado = Join-Path $Salida 'tmp-alineado.apk'
    Invoke-Nativo { & (Join-Path $Sdk "build-tools\$BuildTools\zipalign.exe") -f -p 4 $apk.FullName $alineado }
    if ($LASTEXITCODE -ne 0) { Stop-Error 'zipalign falló.' }
    Invoke-Nativo { & (Join-Path $Sdk "build-tools\$BuildTools\apksigner.bat") sign --ks $almacen --ks-pass "pass:$clave" --out $final $alineado }
    $firmaOk = ($LASTEXITCODE -eq 0)
    Remove-Item -Force $alineado, "$final.idsig" -ErrorAction SilentlyContinue
    if (-not $firmaOk) { Stop-Error 'apksigner falló.' }
}
else {
    Copy-Item -Force $apk.FullName $final
}

$mb = [math]::Round((Get-Item $final).Length / 1MB, 1)
Write-Paso 'Listo'
Write-Bien "APK: $final ($mb MB)"
$dentro = @($enApk | ForEach-Object { "$($Juegos[$_].Title) [$_]" })
Write-Host "   Juegos dentro: $($dentro -join ', ')"

if ($Instalar) {
    Write-Paso 'Instalando en el visor (adb install -r)'
    Invoke-Nativo { & (Join-Path $Sdk 'platform-tools\adb.exe') install -r $final }
    if ($LASTEXITCODE -ne 0) { Stop-Error 'adb install falló. ¿Está el visor conectado, con el modo desarrollador y la depuración USB autorizada?' }
    Write-Bien 'Instalado.'
}
Write-Host ''
Write-Host '   Siguiente paso: instala el APK en el Quest y copia tu imagen a' -NoNewline
Write-Host ' Android/data/io.github.opengp.quest/files/ISO/ (ver tools\build-apk\LEEME.md).'
