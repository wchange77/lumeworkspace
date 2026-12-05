@echo off
setlocal
if "%~1"=="" (
  echo Usage: build_msvc.cmd BUILD_DIR [c++17^|c++20]
  exit /b 2
)
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x64" (
  echo Run this from an x64 MSVC Developer Command Prompt.
  exit /b 2
)
set "STD=%~2"
if not defined STD set "STD=c++17"
if not "%STD%"=="c++17" if not "%STD%"=="c++20" exit /b 2
set "REPO=%~dp0..\.."
set "SRC=%~dp0"
if not exist "%~f1" mkdir "%~f1"
pushd "%~f1" || exit /b 1
cl /nologo /utf-8 /TC /std:c11 /experimental:c11atomics /O2 /MT /W4 /WX /DWIN32_LEAN_AND_MEAN ^
  /I"%SRC%msvc" /I"%REPO%\rtc\include" /c "%REPO%\rtc\src\frame_pool.c" /Fo:lume_frame_pool.obj
if errorlevel 1 goto fail
rem C++/WinRT source locations would embed absolute checkout paths in C++20 builds.
cl /nologo /utf-8 /std:%STD% /O2 /MT /W4 /WX /EHsc /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
  /DWINRT_NO_SOURCE_LOCATION /D_SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS /I"%REPO%\rtc\include" ^
  /I"%REPO%\direct\include" /I"%REPO%\desktop\extensions" "%SRC%wgc_capture.cpp" "%SRC%frame_ingress_self_test.cpp" "%SRC%main.cpp" ^
  lume_frame_pool.obj D3D11.lib Dxgi.lib Dwmapi.lib WindowsApp.lib User32.lib ^
  Advapi32.lib Setupapi.lib Cfgmgr32.lib Shell32.lib Ole32.lib Uuid.lib /Fe:lume-direct-win.exe
if errorlevel 1 goto fail
popd
exit /b 0
:fail
popd
exit /b 1
