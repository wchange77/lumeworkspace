@echo off
setlocal
if "%~1"=="" (
  echo Usage: test_msvc.cmd SCRATCH_DIR [PREPARED_UPSTREAM_SOURCE]
  exit /b 2
)
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x64" (
  echo Run this from an x64 MSVC Developer Command Prompt.
  exit /b 2
)
set "REPO=%~dp0..\.."
set "SRC=%~dp0"
set "PREPARED=%~f2"
if not exist "%~f1" mkdir "%~f1"
pushd "%~f1" || exit /b 1
for %%V in (c++17 c++20) do (
  echo MSVC x64 %%V /W4 /WX
  call "%SRC%build_msvc.cmd" "%~f1\%%V" %%V
  if errorlevel 1 goto fail
  "%%V\lume-direct-win.exe" --self-test
  if errorlevel 1 goto fail
  "%%V\lume-direct-win.exe" --restore-displays --journal "%~f1\nonexistent.journal"
  if errorlevel 1 goto fail
  cl /nologo /utf-8 /std:%%V /MT /W4 /WX /EHsc /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
    /DWINRT_NO_SOURCE_LOCATION /D_SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS /I"%REPO%\rtc\include" ^
    /I"%REPO%\direct\include" "%SRC%wgc_capture_test.cpp" "%%V\wgc_capture.obj" ^
    "%%V\frame_ingress_self_test.obj" "%%V\lume_frame_pool.obj" ^
    D3D11.lib Dxgi.lib WindowsApp.lib User32.lib Gdi32.lib /Fe:lume_direct_win_test-%%V.exe
  if errorlevel 1 goto fail
  lume_direct_win_test-%%V.exe
  if errorlevel 1 goto fail
  cl /nologo /utf-8 /std:%%V /W4 /WX /EHsc "%REPO%\desktop\extensions\windows_driver_acl_test.cpp" ^
    Advapi32.lib /Fe:lume_driver_acl_test-%%V.exe
  if errorlevel 1 goto fail
  lume_driver_acl_test-%%V.exe
  if errorlevel 1 goto fail
  cl /nologo /utf-8 /std:%%V /W4 /WX /EHsc /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
    /I"%REPO%\desktop\extensions" "%REPO%\desktop\extensions\display_topology_test.cpp" ^
    User32.lib Dwmapi.lib Dxgi.lib Advapi32.lib Setupapi.lib Cfgmgr32.lib Shell32.lib Ole32.lib Uuid.lib ^
    /Fe:lume_display_topology_test-%%V.exe
  if errorlevel 1 goto fail
  lume_display_topology_test-%%V.exe
  if errorlevel 1 goto fail
  if defined PREPARED (
    cl /nologo /utf-8 /std:%%V /W4 /WX /EHsc /I"%PREPARED%\apps\desktop\src" ^
      "%REPO%\desktop\extensions\vdd_mit_test.cpp" Setupapi.lib Cfgmgr32.lib Advapi32.lib Uuid.lib ^
      /Fe:lume_vdd_mit_test-%%V.exe
    if errorlevel 1 goto fail
    lume_vdd_mit_test-%%V.exe
    if errorlevel 1 goto fail
  )
)
popd
exit /b 0
:fail
popd
exit /b 1
