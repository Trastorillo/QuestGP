@echo off
rem OpenGP Quest: genera el APK desde tus propias imagenes de disco (ver LEEME.md).
rem Doble clic, o desde una consola con las mismas opciones que compilar-apk.ps1, por ejemplo:
rem   compilar-apk.bat -Iso "D:\juegos\Mario Kart Arcade GP 2 (USA).iso" -Instalar
title OpenGP Quest - generador del APK
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0compilar-apk.ps1" %*
set RESULTADO=%ERRORLEVEL%
echo.
if "%OPENGP_SIN_PAUSA%"=="" pause
exit /b %RESULTADO%
