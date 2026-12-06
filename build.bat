@echo off
REM build.bat — Configure and build ScreenRecorder
REM Uses pinned CMake 4.5.1 and Visual Studio 2026 (handles SDK paths automatically)

set "CMAKE_EXE=cmake"
set "CTEST_EXE=ctest"
if defined LOCALAPPDATA if exist "%LOCALAPPDATA%\Programs\CMake\4.5.1\bin\cmake.exe" set "CMAKE_EXE=%LOCALAPPDATA%\Programs\CMake\4.5.1\bin\cmake.exe"
if defined LOCALAPPDATA if exist "%LOCALAPPDATA%\Programs\CMake\4.5.1\bin\ctest.exe" set "CTEST_EXE=%LOCALAPPDATA%\Programs\CMake\4.5.1\bin\ctest.exe"
echo Using CMake: %CMAKE_EXE%
echo Using CTest: %CTEST_EXE%
"%CMAKE_EXE%" --version
"%CTEST_EXE%" --version
if errorlevel 1 exit /b 1

if "%1"=="configure" goto :do_configure
if "%1"=="build" goto :do_build
if "%1"=="test" goto :do_test
if "%1"=="release" goto :do_release
goto :do_all

:do_configure
echo === Configuring CMake (VS 2026, x64) ===
"%CMAKE_EXE%" --preset windows-vs2026
exit /b %ERRORLEVEL%

:do_build
echo === Building (Debug) ===
"%CMAKE_EXE%" --build --preset windows-debug
exit /b %ERRORLEVEL%

:do_test
echo === Running Tests ===
"%CTEST_EXE%" --preset windows-debug
exit /b %ERRORLEVEL%

:do_release
echo === Release Build ===
"%CMAKE_EXE%" --build --preset windows-release
exit /b %ERRORLEVEL%

:do_all
echo === Full Build ===
"%CMAKE_EXE%" --preset windows-vs2026
if %ERRORLEVEL% neq 0 (
    echo CMake configure failed!
    exit /b 1
)
"%CMAKE_EXE%" --build --preset windows-debug
exit /b %ERRORLEVEL%
