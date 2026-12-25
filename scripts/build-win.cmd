@echo off
setlocal EnableExtensions
cd /d "%~dp0.."

rem 1) Locate MSVC vcvars64.bat
if not defined VCVARS64 (
  if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" (
    for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
      if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS64=%%I\VC\Auxiliary\Build\vcvars64.bat"
    )
  )
)
if not defined VCVARS64 (
  echo ERROR: Could not locate vcvars64.bat. Set VCVARS64 environment variable.
  exit /b 1
)
call "%VCVARS64%" >nul

rem 2) Locate Blood compiler
if exist "%LOCALAPPDATA%\Programs\Blood\bin\blood.exe" set "PATH=%LOCALAPPDATA%\Programs\Blood\bin;%PATH%"
where blood.exe >nul 2>&1
if errorlevel 1 (
  echo ERROR: Could not locate blood.exe in PATH or %%LOCALAPPDATA%%\Programs\Blood\bin.
  exit /b 1
)

rem 3) Locate Clang / Clang++
if not defined CLANG (
  if defined BLOOD_CC (
    set "CLANG=%BLOOD_CC%"
  ) else if exist "C:\Program Files\LLVM\bin\clang.exe" (
    set "CLANG=C:\Program Files\LLVM\bin\clang.exe"
  ) else (
    for /f "delims=" %%I in ('where clang.exe 2^>nul') do if not defined CLANG set "CLANG=%%I"
  )
)
if not defined CLANG (
  echo ERROR: Could not locate clang.exe. Set BLOOD_CC or install LLVM.
  exit /b 1
)
if not defined BLOOD_CC set "BLOOD_CC=%CLANG%"
if not defined CLANGXX set "CLANGXX=%CLANG:clang.exe=clang++.exe%"
if not exist "%CLANGXX%" (
  echo ERROR: Could not locate clang++.exe alongside %CLANG%.
  exit /b 1
)

if not exist build mkdir build

echo [1/3] Compiling native C/C++ SIMD/Win32/COM/WinRT engine (x86-64-v3 AVX2)...
"%CLANG%" -O3 -march=x86-64-v3 -mavx2 -mfma -mbmi2 -DWIN32_LEAN_AND_MEAN -DNOMINMAX -c native\cu_sys.c -o native\cu_sys.obj
if errorlevel 1 exit /b 1
"%CLANGXX%" -std=c++20 -O3 -march=x86-64-v3 -mavx2 -mfma -mbmi2 -fno-exceptions -fno-rtti -DWIN32_LEAN_AND_MEAN -DNOMINMAX -c native\cu_capture.cpp -o native\cu_capture.obj
if errorlevel 1 exit /b 1
"%CLANGXX%" -std=c++20 -O3 -march=x86-64-v3 -mavx2 -mfma -mbmi2 -fno-exceptions -fno-rtti -DWIN32_LEAN_AND_MEAN -DNOMINMAX -c native\cu_uia.cpp -o native\cu_uia.obj
if errorlevel 1 exit /b 1
"%CLANGXX%" -std=c++20 -O3 -march=x86-64-v3 -mavx2 -mfma -mbmi2 -fno-exceptions -fno-rtti -DWIN32_LEAN_AND_MEAN -DNOMINMAX -c native\cu_ocr.cpp -o native\cu_ocr.obj
if errorlevel 1 exit /b 1

echo [2/3] Archiving native\cu_native.lib...
lib.exe /nologo /out:native\cu_native.lib native\cu_sys.obj native\cu_capture.obj native\cu_uia.obj native\cu_ocr.obj
if errorlevel 1 exit /b 1

echo [3/3] Building computer-use-blood.exe (Blood --release --opt 3 --lto thin)...
blood build cu.main --release --opt 3 --lto thin -o build\computer-use-blood.exe
if errorlevel 1 exit /b 1

for %%I in (build\computer-use-blood.exe) do echo BUILD OK: build\computer-use-blood.exe (%%~zI bytes)
exit /b 0
