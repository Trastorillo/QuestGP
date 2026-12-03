<#
.SYNOPSIS
  Genera el APK de OpenGP Quest en este PC a partir de tus propias imágenes de disco.

.DESCRIPTION
  Pensado para hacer doble clic en COMPILAR-APK.bat y no tener que instalar nada a mano:

  1. Imágenes: usa las de ISO\ (o private\); si no hay, abre una ventana para elegirlas.
     Extrae de cada una su ejecutable (sys/main.dol) a orig\<ID>\sys\ y comprueba su SHA-1
     contra la versión admitida (games\*\game.toml). Una imagen de otra versión se rechaza.
  2. Herramientas: si el PC ya tiene un JDK 17+ o un Android SDK (Android Studio), los usa. Si
     no, descarga versiones portátiles (JDK de Microsoft, command-line tools de Google, NDK,
     CMake y el compilador llvm-mingw) en %LOCALAPPDATA%\OpenGP-Quest\herramientas, comprobando
     el hash de cada descarga. No instala nada en el sistema ni hace falta Visual Studio.
  3. Compila en el PC el recompilador (gekkorecomp) y glslang, en build\host.
  4. Compila el APK con Gradle: el C++ del juego se genera ahí, desde orig\, dentro de
     android\app\.cxx.
  5. Deja el APK en salida\, abre esa carpeta y, si hay un Quest conectado, ofrece instalarlo.

  Nada de lo que se genera se sube a git: ISO/, orig/, build/, android/app/.cxx y salida/
  están en .gitignore.

.PARAMETER Iso
  Rutas de las imágenes (por defecto: las de ISO\ y private\, o las que elijas en la ventana).

.PARAMETER Release
  Variante release, firmada con una clave de este PC (se crea la primera vez en
  %LOCALAPPDATA%\OpenGP-Quest\firma). Sin -Release: debug. El código nativo va siempre optimizado.

.PARAMETER Salida
  Carpeta donde dejar el APK (por defecto, salida\).

.PARAMETER Instalar
  Instala el APK en el Quest conectado sin preguntar.

.PARAMETER SinPreguntas
  No pregunta nada (para scripts): descarga lo que falte, no abre ventanas. Las licencias del
  Android SDK tienen que estar ya aceptadas, o aceptarse con -AceptoLicenciasAndroid.

.PARAMETER AceptoLicenciasAndroid
  Declaras que aceptas las licencias del Android SDK de Google
  (https://developer.android.com/studio/terms) sin que se te pregunte.

.PARAMETER HerramientasPropias
  No usa el JDK ni el SDK que haya en el sistema: solo los portátiles de
  %LOCALAPPDATA%\OpenGP-Quest\herramientas (o de -CarpetaHerramientas).

.PARAMETER CarpetaHerramientas
  Dónde guardar las herramientas portátiles (por defecto %LOCALAPPDATA%\OpenGP-Quest\herramientas).

.PARAMETER SoloComprobar
  Comprueba las imágenes y extrae main.dol, sin descargar ni compilar.
#>
[CmdletBinding()]
param(
    [string[]]$Iso = @(),
    [switch]$Release,
    [string]$Salida = '',
    [switch]$Instalar,
    [switch]$SinPreguntas,
    [switch]$AceptoLicenciasAndroid,
    [switch]$HerramientasPropias,
    [string]$CarpetaHerramientas = '',
    [switch]$SoloComprobar
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3
$ProgressPreference = 'SilentlyContinue'
try { [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12 } catch { }

$Repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$Android = Join-Path $Repo 'android'
if (-not $Salida) { $Salida = Join-Path $Repo 'salida' }
if (-not $CarpetaHerramientas) { $CarpetaHerramientas = Join-Path $env:LOCALAPPDATA 'OpenGP-Quest\herramientas' }
$Inicio = Get-Date

function Write-Paso([string]$texto) { Write-Host ''; Write-Host "== $texto" -ForegroundColor Cyan }
function Write-Bien([string]$texto) { Write-Host "   OK  $texto" -ForegroundColor Green }
function Write-Aviso([string]$texto) { Write-Host "   !   $texto" -ForegroundColor Yellow }
function Stop-Error([string]$texto) {
    Write-Host ''
    Write-Host "ERROR: $texto" -ForegroundColor Red
    Write-Host '       Más ayuda en tools\build-apk\LEEME.md' -ForegroundColor Red
    exit 1
}

# Ejecuta un programa externo mostrando su salida. Lo que escribe en stderr no debe parar el
# script (muchos escriben ahí avisos inofensivos): el resultado se juzga por $LASTEXITCODE.
function Invoke-Nativo([scriptblock]$orden) {
    $anterior = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { & $orden 2>&1 | ForEach-Object { Write-Host "$_" } }
    finally { $ErrorActionPreference = $anterior }
}

# Pregunta sí/no; Enter vale la respuesta por defecto. Con -SinPreguntas, la de por defecto.
function Confirm-Usuario([string]$pregunta, [bool]$porDefecto = $true) {
    if ($SinPreguntas) { return $porDefecto }
    $opciones = if ($porDefecto) { '[S/n]' } else { '[s/N]' }
    $r = (Read-Host "   $pregunta $opciones").Trim()
    if (-not $r) { return $porDefecto }
    return ($r -match '^(s|si|sí|y|yes)$')
}

Write-Host ''
Write-Host '  OpenGP Quest - generador del APK' -ForegroundColor White
Write-Host '  Tu PC genera el APK a partir de TUS imágenes de Mario Kart Arcade GP / GP 2.' -ForegroundColor Gray

# La compilación crea rutas de unos 155 caracteres dentro de la carpeta; Windows falla a partir de 260.
if ($Repo.Length -gt 95) {
    Stop-Error "La carpeta es demasiado larga ($($Repo.Length) caracteres): $Repo`n       Muévela a una ruta corta, por ejemplo C:\OpenGP-Quest, y vuelve a ejecutar."
}

# ---------------------------------------------------------------------------------------------
# Versiones (se leen del proyecto para no desincronizarse)
# ---------------------------------------------------------------------------------------------
$gradleApp = Get-Content -Raw (Join-Path $Android 'app\build.gradle')
function Get-Valor([string]$texto, [string]$patron) {
    $m = [regex]::Match($texto, $patron)
    if (-not $m.Success) { throw "No encuentro '$patron' en el proyecto" }
    return $m.Groups[1].Value
}
$NdkVersion = Get-Valor $gradleApp "ndkVersion\s+'([^']+)'"
$CMakeVersion = Get-Valor $gradleApp "version\s+'(\d+\.\d+\.\d+)'"
$CompileSdk = Get-Valor $gradleApp 'compileSdk\s+(\d+)'
$VersionName = Get-Valor $gradleApp "versionName\s+'([^']+)'"
$BuildTools = '36.0.0'

# El compilador para el PC: el mismo llvm-mingw que fija el instalador de escritorio.
$paqueteCmake = Get-Content -Raw (Join-Path $Repo 'cmake\package.cmake')
$MingwVersion = Get-Valor $paqueteCmake 'set\(OPENGP_LLVM_MINGW_VERSION\s+(\S+)\)'
$MingwSha256 = Get-Valor $paqueteCmake 'set\(OPENGP_LLVM_MINGW_SHA256\s+(\S+)\)'
$MingwDir = "llvm-mingw-$MingwVersion-ucrt-x86_64"
$MingwUrl = "https://github.com/mstorsjo/llvm-mingw/releases/download/$MingwVersion/$MingwDir.zip"

# JDK portátil (Microsoft Build of OpenJDK) y command-line tools del Android SDK (Google),
# con los hashes que publican Microsoft y Google.
$JdkUrl = 'https://aka.ms/download-jdk/microsoft-jdk-21.0.13.1-1-windows-x64.zip'
$JdkSha256 = '206e1fff36e6651cf3317901f185b66e755b4a4cbac916260b3595444deb5452'
$CmdlineUrl = 'https://dl.google.com/android/repository/commandlinetools-win-17093898_latest.zip'
$CmdlineSha1 = '967ec3b35648fec8bb5720e2745b04073767a1ce'
# Python portátil (el paquete "embeddable" de python.org): glslang lo usa para generar una cabecera.
$PythonUrl = 'https://www.python.org/ftp/python/3.14.10/python-3.14.10-embed-amd64.zip'
$PythonSha256 = '90905e64a840557d8c1bc4f5b74db3d7ee85e3ffb217611cac1c7813acea4159'

# ---------------------------------------------------------------------------------------------
# 1. Imágenes de disco -> orig\<ID>\sys\main.dol
# ---------------------------------------------------------------------------------------------
Write-Paso 'Tus imágenes de disco'

$Juegos = @{}
foreach ($toml in Get-ChildItem (Join-Path $Repo 'games') -Recurse -Filter 'game.toml') {
    $t = Get-Content -Raw $toml.FullName
    $id = Get-Valor $t '(?m)^\s*id\s*=\s*"([^"]+)"'
    $Juegos[$id] = [pscustomobject]@{
        Id    = $id
        Title = Get-Valor $t '(?m)^\s*title\s*=\s*"([^"]+)"'
        Sha1  = Get-Valor $t '(?m)^\s*dol_sha1\s*=\s*"([^"]+)"'
    }
}

$sha1 = [System.Security.Cryptography.SHA1]::Create()
function Get-Sha1Hex([byte[]]$datos) { return ([System.BitConverter]::ToString($sha1.ComputeHash($datos)) -replace '-', '').ToLowerInvariant() }

# Los main.dol ya extraídos y correctos (de una ejecución anterior) también valen.
$previos = @($Juegos.Values | Where-Object {
        $dol = Join-Path $Repo "orig\$($_.Id)\sys\main.dol"
        (Test-Path $dol) -and ((Get-Sha1Hex ([System.IO.File]::ReadAllBytes($dol))) -eq $_.Sha1)
    } | ForEach-Object Id)

if ($Iso.Count -eq 0) {
    foreach ($carpeta in 'ISO', 'private') {
        $d = Join-Path $Repo $carpeta
        if (Test-Path $d) {
            $Iso += @(Get-ChildItem $d -Recurse -File | Where-Object { $_.Extension -in '.iso', '.gcm' } | ForEach-Object FullName)
        }
    }
}
if ($Iso.Count -eq 0 -and $previos.Count -eq 0) {
    if ($SinPreguntas) { Stop-Error 'No hay imágenes en la carpeta ISO.' }
    Write-Host '   No hay imágenes en la carpeta ISO. Elige tus imágenes en la ventana que se abre...'
    Add-Type -AssemblyName System.Windows.Forms
    $dialogo = New-Object System.Windows.Forms.OpenFileDialog
    $dialogo.Title = 'OpenGP Quest: elige tus imágenes de Mario Kart Arcade GP / GP 2 (.iso o .gcm)'
    $dialogo.Filter = 'Imágenes de disco (*.iso;*.gcm)|*.iso;*.gcm|Todos los archivos (*.*)|*.*'
    $dialogo.Multiselect = $true
    $ventana = New-Object System.Windows.Forms.Form -Property @{ TopMost = $true }
    if ($dialogo.ShowDialog($ventana) -eq [System.Windows.Forms.DialogResult]::OK) { $Iso += $dialogo.FileNames }
    $ventana.Dispose()
    if ($Iso.Count -eq 0) { Stop-Error 'No has elegido ninguna imagen. También puedes copiarlas a la carpeta ISO y volver a ejecutar.' }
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
        if ($f.Read($cab, 0, $cab.Length) -lt $cab.Length) { throw 'demasiado pequeño para ser una imagen de disco' }
        if ((Read-BigEndian32 $cab 0x1C) -ne 3258163005) {  # 0xC2339F3D, la marca de disco de GameCube
            throw 'no es una imagen de GameCube/Triforce sin comprimir (una .rvz, .gcz o .ciso se convierte a ISO con Dolphin)'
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
        if ($fin -gt 16MB -or $offDol + $fin -gt $f.Length) { throw 'dañada o incompleta: el ejecutable sale de la imagen' }
        $dol = New-Object byte[] $fin
        $f.Position = $offDol
        $leido = 0
        while ($leido -lt $fin) {
            $n = $f.Read($dol, $leido, [int]($fin - $leido))
            if ($n -le 0) { throw 'incompleta: el ejecutable está cortado' }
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
        $esperado = if ($Juegos.ContainsKey($img.Id)) { " (la admitida tiene $($Juegos[$img.Id].Sha1))" } else { '' }
        Write-Aviso "${nombre}: no es una versión admitida (cabecera $($img.Id), main.dol SHA-1 $hash$esperado). Se ignora."
        continue
    }
    $dest = Join-Path $Repo "orig\$($juego.Id)\sys\main.dol"
    $iguales = (Test-Path $dest) -and ((Get-Sha1Hex ([System.IO.File]::ReadAllBytes($dest))) -eq $hash)
    if (-not $iguales) {
        New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
        [System.IO.File]::WriteAllBytes("$dest.part", $img.Dol)
        Move-Item -Force "$dest.part" $dest
    }
    Write-Bien "$($juego.Title): versión correcta ($nombre)"
    $extraidos += $juego.Id
}
foreach ($id in $previos) {
    if ($id -notin $extraidos) { Write-Bien "$($Juegos[$id].Title): ya preparado de una vez anterior" }
}
$enApk = @(@($extraidos) + @($previos) | Sort-Object -Unique)
if ($enApk.Count -eq 0) {
    Stop-Error ("Ninguna imagen es de una versión admitida. Hacen falta las versiones USA: " +
        (($Juegos.Values | ForEach-Object { "$($_.Title) [$($_.Id)], main.dol SHA-1 $($_.Sha1)" }) -join '; '))
}
if ($SoloComprobar) { Write-Paso 'Comprobación terminada (sin compilar: -SoloComprobar)'; exit 0 }

# ---------------------------------------------------------------------------------------------
# 2. Herramientas: las del sistema si las hay; si no, portátiles en $CarpetaHerramientas
# ---------------------------------------------------------------------------------------------
Write-Paso 'Herramientas'

function Get-JavaMajor([string]$javaHome) {
    $java = Join-Path $javaHome 'bin\java.exe'
    if (-not (Test-Path $java)) { return 0 }
    $texto = & cmd /c "`"$java`" -version 2>&1"
    $m = [regex]::Match(($texto -join "`n"), 'version "(\d+)')
    if ($m.Success) { return [int]$m.Groups[1].Value } else { return 0 }
}

$JdkPortatil = Join-Path $CarpetaHerramientas 'jdk'
function Find-Jdk {
    $candidatos = @($JdkPortatil)
    if (-not $HerramientasPropias) {
        if ($env:JAVA_HOME) { $candidatos += $env:JAVA_HOME }
        $candidatos += "$env:ProgramFiles\Android\Android Studio\jbr", "$env:LOCALAPPDATA\Programs\Android Studio\jbr"
        if (Test-Path "$env:USERPROFILE\.jdks") {
            $candidatos += @(Get-ChildItem "$env:USERPROFILE\.jdks" -Directory | Sort-Object Name -Descending | ForEach-Object FullName)
        }
        foreach ($base in @("$env:ProgramFiles\Microsoft", "$env:ProgramFiles\Eclipse Adoptium", "$env:ProgramFiles\Java")) {
            if (Test-Path $base) { $candidatos += @(Get-ChildItem $base -Directory -Filter 'jdk*' | Sort-Object Name -Descending | ForEach-Object FullName) }
        }
    }
    foreach ($c in $candidatos) { if ($c -and (Get-JavaMajor $c) -ge 17) { return $c } }
    return $null
}

$SdkPortatil = Join-Path $CarpetaHerramientas 'android-sdk'
function Find-Sdk {
    $candidatos = @()
    if (-not $HerramientasPropias) { $candidatos += $env:ANDROID_HOME, $env:ANDROID_SDK_ROOT, "$env:LOCALAPPDATA\Android\Sdk" }
    foreach ($c in $candidatos) {
        if ($c -and ((Test-Path (Join-Path $c 'platform-tools')) -or (Test-Path (Join-Path $c 'cmdline-tools')))) { return $c }
    }
    return $SdkPortatil
}

$paquetes = [ordered]@{
    "platforms;android-$CompileSdk" = "platforms\android-$CompileSdk\android.jar"
    "build-tools;$BuildTools"       = "build-tools\$BuildTools\apksigner.bat"
    "ndk;$NdkVersion"               = "ndk\$NdkVersion\toolchains\llvm\prebuilt\windows-x86_64\bin\clang++.exe"
    "cmake;$CMakeVersion"           = "cmake\$CMakeVersion\bin\cmake.exe"
    'platform-tools'                = 'platform-tools\adb.exe'
}
$tamanos = @{ 'platforms' = 70; 'build-tools' = 60; 'ndk' = 1100; 'cmake' = 30; 'platform-tools' = 10 }

$Jdk = Find-Jdk
$Sdk = Find-Sdk
$faltan = @($paquetes.Keys | Where-Object { -not (Test-Path (Join-Path $Sdk $paquetes[$_])) })
function Find-Sdkmanager {
    $r = @(Get-ChildItem (Join-Path $Sdk 'cmdline-tools') -Recurse -Filter 'sdkmanager.bat' -ErrorAction SilentlyContinue |
        Sort-Object { $_.FullName -notmatch '\\latest\\' })
    if ($r.Count -gt 0) { return $r[0].FullName } else { return $null }
}
$Sdkmanager = Find-Sdkmanager

# El compilador para el PC: si build\host ya está configurado con otro (el de un desarrollador,
# con Visual Studio: android\build-host.bat), se respeta; si no, llvm-mingw portátil.
$cacheHost = Join-Path $Repo 'build\host\CMakeCache.txt'
$HostConVs = (Test-Path $cacheHost) -and -not (Select-String -Path $cacheHost -Pattern 'CMAKE_CXX_COMPILER:.*mingw' -Quiet)
$Mingw = Join-Path $CarpetaHerramientas $MingwDir
$necesitaMingw = (-not $HostConVs) -and -not (Test-Path (Join-Path $Mingw 'bin\x86_64-w64-mingw32-clang++.exe'))
$Python = Join-Path $CarpetaHerramientas 'python'
$necesitaPython = (-not $HostConVs) -and -not (Test-Path (Join-Path $Python 'python.exe'))

$descargas = @()
if (-not $Jdk) { $descargas += 'Java (JDK 21 de Microsoft), 200 MB' }
if ($faltan.Count -gt 0) {
    if (-not $Sdkmanager) { $descargas += 'Herramientas del Android SDK de Google, 150 MB' }
    foreach ($p in $faltan) { $descargas += "Android SDK: $p, $($tamanos[($p -split ';')[0]]) MB" }
}
if ($necesitaMingw) { $descargas += "Compilador llvm-mingw $MingwVersion, 180 MB" }
if ($necesitaPython) { $descargas += 'Python portátil, 12 MB' }

if ($descargas.Count -gt 0) {
    Write-Host '   La primera vez hay que descargar estas herramientas (luego se reutilizan):'
    $descargas | ForEach-Object { Write-Host "     - $_" }
    Write-Host '     - Gradle y librerías de código abierto (SDL, glslang...), unos 400 MB'
    Write-Host "   Se guardan en $CarpetaHerramientas (no se instala nada en Windows)."
    Write-Host '   En total hacen falta unos 12 GB libres y un buen rato la primera vez.'
    if (-not (Confirm-Usuario '¿Continuar?')) { Stop-Error 'Cancelado.' }
}

# Espacio libre: unos 10 GB en la carpeta del proyecto (el código generado y su compilación).
$libre = (Get-PSDrive ($Repo.Substring(0, 1))).Free
if ($libre -lt 10GB) { Write-Aviso "Solo quedan $([math]::Round($libre / 1GB, 1)) GB libres en el disco $($Repo.Substring(0, 1)): (hacen falta unos 10 GB)." }

# Descarga $url a $destino comprobando su hash. curl.exe viene con Windows 10/11 y muestra el progreso.
function Get-Descarga([string]$url, [string]$destino, [string]$algoritmo, [string]$hashEsperado, [string]$nombre) {
    Write-Host "   Descargando $nombre..."
    New-Item -ItemType Directory -Force (Split-Path $destino) | Out-Null
    $parcial = "$destino.part"
    $curl = Join-Path $env:SystemRoot 'System32\curl.exe'
    if (Test-Path $curl) {
        & $curl -L --fail --retry 3 --progress-bar -o $parcial $url
        if ($LASTEXITCODE -ne 0) { Remove-Item -Force $parcial -ErrorAction SilentlyContinue; Stop-Error "No se pudo descargar $nombre ($url). ¿Hay conexión a internet?" }
    }
    else {
        Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $parcial
    }
    $hash = (Get-FileHash -Algorithm $algoritmo $parcial).Hash.ToLowerInvariant()
    if ($hash -ne $hashEsperado.ToLowerInvariant()) {
        Remove-Item -Force $parcial
        Stop-Error "La descarga de $nombre no es la esperada ($algoritmo $hash, se esperaba $hashEsperado). Vuelve a intentarlo."
    }
    Move-Item -Force $parcial $destino
}

# Descomprime un zip en una carpeta temporal y devuelve su ruta (tar.exe viene con Windows 10/11).
function Expand-Zip([string]$zip, [string[]]$excluir = @()) {
    $tmp = "$zip.dir"
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $tmp | Out-Null
    $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
    if (Test-Path $tar) {
        $argsTar = @('-xf', $zip, '-C', $tmp)
        foreach ($e in $excluir) { $argsTar += @('--exclude', $e) }
        & $tar @argsTar
        if ($LASTEXITCODE -ne 0) { Stop-Error "No se pudo descomprimir $zip" }
    }
    else { Expand-Archive -Path $zip -DestinationPath $tmp }
    return $tmp
}

$descargasDir = Join-Path $CarpetaHerramientas 'descargas'

if (-not $Jdk) {
    $zip = Join-Path $descargasDir 'jdk.zip'
    Get-Descarga $JdkUrl $zip 'SHA256' $JdkSha256 'Java (JDK 21)'
    $tmp = Expand-Zip $zip
    $raiz = Get-ChildItem $tmp -Directory | Select-Object -First 1
    Remove-Item -Recurse -Force $JdkPortatil -ErrorAction SilentlyContinue
    Move-Item $raiz.FullName $JdkPortatil
    Remove-Item -Recurse -Force $tmp, $zip
    $Jdk = $JdkPortatil
    if ((Get-JavaMajor $Jdk) -lt 17) { Stop-Error 'El JDK descargado no funciona.' }
}
$env:JAVA_HOME = $Jdk
Write-Bien "Java $(Get-JavaMajor $Jdk): $Jdk"

if ($faltan.Count -gt 0) {
    if (-not $Sdkmanager) {
        $zip = Join-Path $descargasDir 'cmdline-tools.zip'
        Get-Descarga $CmdlineUrl $zip 'SHA1' $CmdlineSha1 'herramientas del Android SDK'
        $tmp = Expand-Zip $zip
        $destino = Join-Path $Sdk 'cmdline-tools\latest'
        Remove-Item -Recurse -Force $destino -ErrorAction SilentlyContinue
        New-Item -ItemType Directory -Force (Split-Path $destino) | Out-Null
        Move-Item (Join-Path $tmp 'cmdline-tools') $destino
        Remove-Item -Recurse -Force $tmp, $zip
        $Sdkmanager = Find-Sdkmanager
    }
    $env:ANDROID_HOME = $Sdk
    # Las licencias del SDK de Google: el usuario las acepta (una pregunta para todas).
    $licencias = Join-Path $Sdk 'licenses\android-sdk-license'
    if (-not (Test-Path $licencias)) {
        if (-not $AceptoLicenciasAndroid) {
            if ($SinPreguntas) { Stop-Error 'Hay que aceptar las licencias del Android SDK (-AceptoLicenciasAndroid).' }
            Write-Host ''
            Write-Host '   El Android SDK de Google tiene sus propias licencias:'
            Write-Host '   https://developer.android.com/studio/terms'
            if (-not (Confirm-Usuario '¿Aceptas las licencias del Android SDK?')) { Stop-Error 'Sin aceptar las licencias del Android SDK no se puede compilar.' }
        }
        $si = (1..30 | ForEach-Object { 'y' }) -join "`n"
        $anterior = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
        $si | & $Sdkmanager --sdk_root="$Sdk" --licenses 2>&1 | Out-Null
        $ErrorActionPreference = $anterior
    }
    Write-Host "   Descargando del Android SDK: $($faltan -join ', ') (el NDK tarda)..."
    # sdkmanager es un .bat: para cmd.exe el ';' de "platforms;android-35" separa argumentos
    # si no va entre comillas.
    $paquetesEntreComillas = @($faltan | ForEach-Object { "`"$_`"" })
    Invoke-Nativo { & $Sdkmanager --sdk_root="$Sdk" @paquetesEntreComillas }
    $faltan = @($paquetes.Keys | Where-Object { -not (Test-Path (Join-Path $Sdk $paquetes[$_])) })
    if ($faltan.Count -gt 0) { Stop-Error "No se pudieron instalar: $($faltan -join ', ')" }
}
$env:ANDROID_HOME = $Sdk
$env:ANDROID_SDK_ROOT = $Sdk
Write-Bien "Android SDK: $Sdk"

if ($necesitaMingw) {
    $zip = Join-Path $descargasDir "$MingwDir.zip"
    Get-Descarga $MingwUrl $zip 'SHA256' $MingwSha256 "compilador llvm-mingw $MingwVersion"
    $tmp = Expand-Zip $zip @('*/aarch64-w64-mingw32/*', '*/armv7-w64-mingw32/*', '*/i686-w64-mingw32/*', '*/python/*')
    Remove-Item -Recurse -Force $Mingw -ErrorAction SilentlyContinue
    Move-Item (Join-Path $tmp $MingwDir) $Mingw
    Remove-Item -Recurse -Force $tmp, $zip
}
if ($necesitaPython) {
    $zip = Join-Path $descargasDir 'python.zip'
    Get-Descarga $PythonUrl $zip 'SHA256' $PythonSha256 'Python portátil'
    $tmp = Expand-Zip $zip
    Remove-Item -Recurse -Force $Python -ErrorAction SilentlyContinue
    Move-Item $tmp $Python
    Remove-Item -Force $zip
}
if (-not $HostConVs) { Write-Bien "Compilador para el PC: $Mingw" }

# ---------------------------------------------------------------------------------------------
# 3. Herramientas del PC: gekkorecomp y glslang (build\host)
# ---------------------------------------------------------------------------------------------
Write-Paso 'Preparando el recompilador (gekkorecomp)'
$cmakeBin = Join-Path $Sdk "cmake\$CMakeVersion\bin"
if ($HostConVs) {
    # build\host de un desarrollador (Visual Studio + clang-cl del NDK)
    $env:ANDROID_SDK = $Sdk; $env:NDK_VERSION = $NdkVersion; $env:CMAKE_VERSION = $CMakeVersion
    Invoke-Nativo { & "$Android\build-host.bat" }
    if ($LASTEXITCODE -ne 0) { Stop-Error 'Falló la compilación de build\host (ver los mensajes de arriba).' }
}
else {
    $hostDir = Join-Path $Repo 'build\host'
    $rutaAnterior = $env:PATH
    $env:PATH = "$Mingw\bin;$cmakeBin;$env:PATH"
    try {
        if (-not (Test-Path $cacheHost)) {
            Invoke-Nativo { & "$cmakeBin\cmake.exe" -S $Repo -B $hostDir -G Ninja "-DCMAKE_MAKE_PROGRAM=$cmakeBin\ninja.exe" `
                    -DCMAKE_BUILD_TYPE=Release "-DCMAKE_C_COMPILER=$Mingw\bin\x86_64-w64-mingw32-clang.exe" `
                    "-DCMAKE_CXX_COMPILER=$Mingw\bin\x86_64-w64-mingw32-clang++.exe" `
                    "-DPython3_EXECUTABLE=$Python\python.exe" `
                    -DCMAKE_EXE_LINKER_FLAGS=-static `
                    -DOPENGP_BUILD_TESTS=OFF -DOPENGP_BUILD_GAMES=OFF -DOPENGP_BUILD_VIDEO=ON }
            if ($LASTEXITCODE -ne 0) { Remove-Item -Force $cacheHost -ErrorAction SilentlyContinue; Stop-Error 'Falló la configuración de build\host (ver los mensajes de arriba).' }
        }
        Invoke-Nativo { & "$cmakeBin\cmake.exe" --build $hostDir --target gekkorecomp glslang-standalone }
        if ($LASTEXITCODE -ne 0) { Stop-Error 'Falló la compilación de build\host (ver los mensajes de arriba).' }
    }
    finally { $env:PATH = $rutaAnterior }
    # gekkorecomp y glslang necesitan las DLL de llvm-mingw (libc++) al ejecutarse desde Gradle.
    $env:PATH = "$Mingw\bin;$env:PATH"
}
Write-Bien 'Recompilador listo'

# ---------------------------------------------------------------------------------------------
# 4. APK
# ---------------------------------------------------------------------------------------------
$variante = if ($Release) { 'release' } else { 'debug' }
$tarea = if ($Release) { 'assembleRelease' } else { 'assembleDebug' }
Write-Paso 'Generando el código del juego y compilando el APK (la primera vez tarda bastante)'
Push-Location $Android
try {
    Invoke-Nativo { & "$Android\gradlew.bat" $tarea --console=plain }
    if ($LASTEXITCODE -ne 0) { Stop-Error "Falló la compilación del APK (gradlew $tarea; ver los mensajes de arriba)." }
}
finally { Pop-Location }

$carpetaApk = Join-Path $Android "app\build\outputs\apk\$variante"
$apk = Get-ChildItem $carpetaApk -Filter '*.apk' | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $apk) { Stop-Error "Gradle terminó pero no hay APK en $carpetaApk" }

New-Item -ItemType Directory -Force $Salida | Out-Null
$final = Join-Path $Salida "OpenGP-Quest-$VersionName-$variante.apk"

if ($Release) {
    # Firma con una clave de este PC (fuera del proyecto). Hay que conservarla: para actualizar
    # la app sin desinstalarla, cada versión tiene que ir firmada con la misma clave.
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
$minutos = [math]::Round(((Get-Date) - $Inicio).TotalMinutes, 1)
Write-Paso 'Listo'
Write-Bien "APK: $final ($mb MB, $minutos min)"
Write-Host "   Juegos dentro: $((@($enApk | ForEach-Object { $Juegos[$_].Title })) -join ', ')"
Write-Host '   El APK lleva dentro el juego recompilado: es para ti, no lo compartas.' -ForegroundColor Yellow

# ---------------------------------------------------------------------------------------------
# 5. Instalar en el Quest
# ---------------------------------------------------------------------------------------------
$adb = Join-Path $Sdk 'platform-tools\adb.exe'
$visores = @()
if (Test-Path $adb) {
    $anterior = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    $visores = @(& $adb devices 2>$null | Select-Object -Skip 1 | Where-Object { $_ -match '\tdevice$' } | ForEach-Object { ($_ -split '\t')[0] })
    $ErrorActionPreference = $anterior
}
# Con -SinPreguntas solo se instala si se pide con -Instalar.
if ($visores.Count -gt 0 -and ($Instalar -or ((-not $SinPreguntas) -and (Confirm-Usuario 'Hay un visor conectado por USB. ¿Instalo el APK ahora?')))) {
    Write-Paso 'Instalando en el visor'
    Invoke-Nativo { & $adb -s $visores[0] install -r $final }
    if ($LASTEXITCODE -ne 0) { Write-Aviso 'No se pudo instalar. ¿Está el visor desbloqueado y la depuración USB autorizada?' }
    else { Write-Bien 'Instalado.' }
}
elseif ($Instalar) { Write-Aviso 'No hay ningún visor conectado (modo desarrollador y depuración USB activados).' }

Write-Host ''
Write-Host '   Siguientes pasos:'
Write-Host '   1. Instala el APK en el Quest (con este programa, SideQuest o adb install).'
Write-Host '   2. Abre OpenGP Quest una vez (en Biblioteca > Orígenes desconocidos).'
Write-Host '   3. Copia tu imagen a la carpeta Android/data/io.github.opengp.quest/files/ISO del visor,'
Write-Host '      o a su carpeta Download (la app la encuentra allí también).'
if (-not $SinPreguntas) { Start-Process explorer.exe "/select,`"$final`"" }
