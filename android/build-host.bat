@echo off
rem Builds the tools the Android build runs on this machine (Windows): gekkorecomp and glslang,
rem in build\host. Uses the clang-cl of the Android NDK and the MSVC libraries of Visual Studio
rem (2019 or later, "Desktop development with C++" or the Build Tools). See android\README.md.
setlocal
if "%ANDROID_SDK%"=="" set ANDROID_SDK=%LOCALAPPDATA%\Android\Sdk
if "%NDK_VERSION%"=="" set NDK_VERSION=29.0.14206865
if "%CMAKE_VERSION%"=="" set CMAKE_VERSION=3.31.6
set NDKBIN=%ANDROID_SDK%\ndk\%NDK_VERSION%\toolchains\llvm\prebuilt\windows-x86_64\bin
set CMAKEBIN=%ANDROID_SDK%\cmake\%CMAKE_VERSION%\bin
if "%VCVARS%"=="" for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find VC\Auxiliary\Build\vcvars64.bat`) do set VCVARS=%%i
if "%VCVARS%"=="" (echo No Visual Studio C++ tools found & exit /b 1)
call "%VCVARS%" >nul
cd /d "%~dp0.."
"%CMAKEBIN%\cmake.exe" -S . -B build\host -G Ninja -DCMAKE_MAKE_PROGRAM=%CMAKEBIN%\ninja.exe -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_C_COMPILER=%NDKBIN%\clang-cl.exe -DCMAKE_CXX_COMPILER=%NDKBIN%\clang-cl.exe -DCMAKE_LINKER=link.exe ^
  -DOPENGP_BUILD_TESTS=OFF -DOPENGP_BUILD_GAMES=OFF -DOPENGP_BUILD_VIDEO=ON || exit /b 1
"%CMAKEBIN%\cmake.exe" --build build\host --target gekkorecomp glslang-standalone || exit /b 1
echo Host tools ready in build\host
