@echo off
rem Build and run the PC tests with Visual Studio 2022's C compiler, CMake and Ninja.
rem SPDX-License-Identifier: MIT
rem
rem   firmware\test_host\scripts\build_msvc.cmd            Debug build, then ctest
rem   firmware\test_host\scripts\build_msvc.cmd Release
rem
rem Uses the CMake and Ninja that ESP-IDF installed when they are there. Set VCVARS to the full
rem path of vcvars64.bat if Visual Studio lives elsewhere.
setlocal
set "HERE=%~dp0.."
set "CONFIG=%~1"
if "%CONFIG%"=="" set "CONFIG=Debug"
if "%VCVARS%"=="" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul || exit /b 1
if exist "%USERPROFILE%\.espressif\tools\cmake\3.30.2\bin\cmake.exe" set "PATH=%USERPROFILE%\.espressif\tools\cmake\3.30.2\bin;%PATH%"
if exist "%USERPROFILE%\.espressif\tools\ninja\1.12.1\ninja.exe" set "PATH=%USERPROFILE%\.espressif\tools\ninja\1.12.1;%PATH%"
cmake -S "%HERE%" -B "%HERE%\build" -G Ninja -DCMAKE_BUILD_TYPE=%CONFIG% || exit /b 1
cmake --build "%HERE%\build" || exit /b 1
ctest --test-dir "%HERE%\build" --output-on-failure || exit /b 1
