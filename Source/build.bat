@echo off
rem Builds FreeflowCombat.dll (one DLL for SE 1.5.97 + AE 1.6/1.7) into build\.
rem The first run compiles all of CommonLibSSE-NG (~1-2 GB of build files); later runs are incremental.
rem   build.bat          configure (once) + build
rem   build.bat build    incremental build
rem Optional: set COMMONLIB_DIR (default ..\CommonLibSSE-NG) and TPC_BUILD_DIR (default .\build).
set "VS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
if not defined COMMONLIB_DIR set "COMMONLIB_DIR=%~dp0..\CommonLibSSE-NG"
if not defined TPC_BUILD_DIR set "TPC_BUILD_DIR=%~dp0build"
if not defined VCPKG_ROOT set "VCPKG_ROOT=%VS%\VC\vcpkg"
cd /d "%~dp0"
if "%1"=="build" goto build
cmake -S . -B "%TPC_BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
  -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_C_COMPILER=clang-cl -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL ^
  -DCOMMONLIB_DIR="%COMMONLIB_DIR%" ^
  -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static-md || exit /b 1
:build
cmake --build "%TPC_BUILD_DIR%" --target FreeflowCombat || exit /b 1

