@echo off
rem Remove the svga-vgpu own display driver: Windows falls back to its
rem standard VGA driver after a reboot. Test-signing mode stays on;
rem turn it off with: bcdedit /set testsigning off
setlocal
for /f "tokens=1,* delims=:" %%a in ('pnputil -e ^| findstr /i /c:"Published name"') do call :check %%b
echo Reboot to finish.
goto :eof
:check
set name=%1
findstr /i /m "svgavgpu.sys" "%SystemRoot%\inf\%name%" >nul 2>&1 && (
    echo removing %name%
    pnputil -f -d %name%
)
goto :eof
