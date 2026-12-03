@echo off
rem Install the svga-vgpu own display driver (test-signed) in the guest.
rem Run as Administrator from the folder holding svgavgpu.sys/.inf/.cat/-test.cer.
rem Uses only tools that ship with Windows 7 and later (bcdedit, certutil, pnputil).
setlocal
cd /d "%~dp0"

rem 1. Test-signing mode (takes effect after the next reboot).
bcdedit /set testsigning on

rem 2. Trust the test certificate, so the package installs without a prompt.
certutil -f -addstore Root svgavgpu-test.cer
certutil -f -addstore TrustedPublisher svgavgpu-test.cer

rem 3. Add the package to the driver store and install it on 15AD:0405.
rem    Windows 7: pnputil -i -a. Windows 10+: pnputil /add-driver ... /install.
ver | find "6.1." >nul
if %errorlevel%==0 (
    pnputil -i -a svgavgpu.inf
) else (
    pnputil /add-driver svgavgpu.inf /install
)
echo pnputil exit code %errorlevel%
echo Reboot to load the driver in test-signing mode.
endlocal
