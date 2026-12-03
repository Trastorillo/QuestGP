<#
.SYNOPSIS
  Crea el zip para la release de GitHub: el compilador del APK, sin nada de los juegos.

.DESCRIPTION
  El zip sale de `git archive` del commit actual (HEAD), así que solo lleva archivos versionados:
  nunca ISO/, orig/, build/, el C++ generado ni APKs. Antes pasa comprobar-repo.ps1 y se niega a
  empaquetar si encuentra algo. En la raíz del zip añade COMPILAR-APK.bat, LEEME.txt y una
  carpeta ISO vacía (de tools/build-apk/release).

  Resultado: salida\OpenGP-Quest-<versión>-compilador.zip. Se sube como archivo de la release.
#>
[CmdletBinding()]
param([string]$Salida = '')

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3
$Repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (-not $Salida) { $Salida = Join-Path $Repo 'salida' }

$cambios = @(& git -C $Repo status --porcelain --untracked-files=no)
if ($cambios.Count -gt 0) {
    Write-Host 'Hay cambios sin commitear: el zip se hace desde HEAD y no los incluiría.' -ForegroundColor Yellow
    $cambios | ForEach-Object { Write-Host "  $_" }
    exit 1
}

& (Join-Path $PSScriptRoot 'comprobar-repo.ps1')
if ($LASTEXITCODE -ne 0) { Write-Host 'No se empaqueta: corrige lo de arriba.' -ForegroundColor Red; exit 1 }

$gradle = Get-Content -Raw (Join-Path $Repo 'android\app\build.gradle')
$version = [regex]::Match($gradle, "versionName\s+'([^']+)'").Groups[1].Value
$nombre = "OpenGP-Quest-$version"
New-Item -ItemType Directory -Force $Salida | Out-Null
$zip = Join-Path $Salida "$nombre-compilador.zip"
Remove-Item -Force $zip -ErrorAction SilentlyContinue

$release = Join-Path $PSScriptRoot 'release'
& git -C $Repo archive --format=zip -9 -o $zip `
    "--prefix=$nombre/ISO/" "--add-file=$release\ISO\PON-AQUI-TUS-ISOS.txt" `
    "--prefix=$nombre/" "--add-file=$release\COMPILAR-APK.bat" "--add-file=$release\LEEME.txt" `
    HEAD
if ($LASTEXITCODE -ne 0) { Write-Host 'git archive falló' -ForegroundColor Red; exit 1 }

$commit = (& git -C $Repo rev-parse --short HEAD)
$hash = (Get-FileHash -Algorithm SHA256 $zip).Hash.ToLowerInvariant()
$mb = [math]::Round((Get-Item $zip).Length / 1MB, 1)
Write-Host ''
Write-Host "Zip: $zip ($mb MB, commit $commit)" -ForegroundColor Green
Write-Host "SHA-256: $hash"
Write-Host 'Súbelo como archivo de la release. No subas nunca el APK: lleva el juego recompilado.'
