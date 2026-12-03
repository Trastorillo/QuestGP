@echo off
rem OpenGP Quest: compila el APK desde tus propias imagenes de disco (ver LEEME.md).
rem Doble clic, o desde una consola con las mismas opciones que compilar-apk.ps1, por ejemplo:
rem   compilar-apk.bat -Iso "D:\juegos\Mario Kart Arcade GP 2 (USA).iso" -Instalar
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0compilar-apk.ps1" %*
set RESULTADO=%ERRORLEVEL%
rem Con doble clic la ventana se cerraria al acabar: espera a una tecla.
echo %CMDCMDLINE% | find /i "/c" >nul && pause
exit /b %RESULTADO%
