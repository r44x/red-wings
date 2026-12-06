@echo off
rem The overlay demo: builds rw-overlay-demo (Visual Studio preset) and opens its magenta window.
rem F1 (or L3+R3 on a controller) opens the overlay; resize the window to see the compact layout.
rem Output goes to overlay_demo.log next to this file, so Claude can read it.
setlocal
set "ROOT=%~dp0"
set "LOG=%ROOT%overlay_demo.log"
echo Overlay demo %DATE% %TIME% > "%LOG%"

rem ---- find the Visual Studio tools (cmake is not on PATH by default) ----
where cmake >nul 2>nul
if not errorlevel 1 goto have_tools
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_tools
"%VSWHERE%" -latest -products * -property installationPath > "%TEMP%\rw_vsdir.txt"
set "VSDIR="
set /p VSDIR=<"%TEMP%\rw_vsdir.txt"
if not defined VSDIR goto no_tools
call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul
where cmake >nul 2>nul
if errorlevel 1 goto no_tools

:have_tools
rem ---- SDL3: libs\SDL, else a sibling project's checkout (the template has no submodule of its own) ----
set "SDL="
if exist "%ROOT%libs\SDL\CMakeLists.txt" set "SDL=%ROOT%libs\SDL"
if not defined SDL for /d %%P in ("%ROOT%..\*") do if not defined SDL if exist "%%~fP\libs\SDL\CMakeLists.txt" set "SDL=%%~fP\libs\SDL"
if not defined SDL goto no_sdl
set "SDL=%SDL:\=/%"
echo Using SDL3 from %SDL%>> "%LOG%"

cd /d "%ROOT%program"
echo [1/2] Configuring...
cmake --preset windows-msvc -DRW_SDL_DIR="%SDL%" >> "%LOG%" 2>&1
if errorlevel 1 goto failed
echo [2/2] Building the demo (the first build takes a few minutes)...
cmake --build --preset windows-msvc --target rw_overlay_demo >> "%LOG%" 2>&1
if errorlevel 1 goto failed

echo RESULT: OK>> "%LOG%"
echo Starting the demo: press F1 in its window.
start "" "%ROOT%program\build\windows-msvc\RelWithDebInfo\rw-overlay-demo.exe"
exit /b 0

:no_sdl
echo RESULT: FAILED (no SDL3 checkout)>> "%LOG%"
echo No SDL3 found: run program\scripts\bootstrap, or keep another PCUP project next to the template.
pause
exit /b 1

:no_tools
echo RESULT: FAILED (no cmake / Visual Studio found)>> "%LOG%"
echo Could not find CMake or Visual Studio Build Tools.
pause
exit /b 1

:failed
echo RESULT: FAILED>> "%LOG%"
echo.
echo ---- last lines of overlay_demo.log ----
powershell -NoProfile -Command "Get-Content -Tail 30 -LiteralPath '%LOG%'"
echo.
echo FAILED - tell Claude, it can read overlay_demo.log.
pause
exit /b 1
