@echo off
REM build.bat — Configure and build ScreenRecorder
REM Uses Visual Studio 2026 generator (handles SDK paths automatically)

if "%1"=="configure" goto :do_configure
if "%1"=="build" goto :do_build
if "%1"=="test" goto :do_test
if "%1"=="release" goto :do_release
goto :do_all

:do_configure
echo === Configuring CMake (VS 2026, x64) ===
cmake --preset windows-vs2026
exit /b %ERRORLEVEL%

:do_build
echo === Building (Debug) ===
cmake --build --preset windows-debug
exit /b %ERRORLEVEL%

:do_test
echo === Running Tests ===
ctest --preset windows-debug
exit /b %ERRORLEVEL%

:do_release
echo === Release Build ===
cmake --build --preset windows-release
exit /b %ERRORLEVEL%

:do_all
echo === Full Build ===
cmake --preset windows-vs2026
if %ERRORLEVEL% neq 0 (
    echo CMake configure failed!
    exit /b 1
)
cmake --build --preset windows-debug
exit /b %ERRORLEVEL%
