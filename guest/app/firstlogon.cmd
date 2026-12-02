@echo off
rem svga-vgpu app, first logon (run once by autounattend.xml). %1 = drive letter of this CD.
mkdir C:\svgaapp 2>nul
rem QEMU crashes when the guest resumes from S3 with vmvga: no sleep, no hibernation.
powercfg -change -standby-timeout-ac 0
powercfg -change -monitor-timeout-ac 0
powercfg -change -hibernate-timeout-ac 0
powercfg -h off
rem The VMware SVGA driver, if the user supplied a VMware Tools ISO (pnputil installs it live).
if exist %1:\svgaapp\vm3d\vm3d.inf pnputil /add-driver %1:\svgaapp\vm3d\vm3d.inf /install > C:\svgaapp\driver.log 2>&1
copy /y %1:\svgaapp\enable-d3d11.ps1 C:\svgaapp\ >nul 2>&1
rem Tell the host app that setup finished: a marker on the USB disk labelled XFER.
powershell -NoProfile -ExecutionPolicy Bypass -Command "$v = Get-Volume -FileSystemLabel XFER -ErrorAction SilentlyContinue | Select-Object -First 1; if ($v) { $d = $v.DriveLetter + ':\svgaapp'; New-Item -ItemType Directory -Force $d | Out-Null; Get-Date -Format o | Set-Content ($d + '\installed.txt'); Copy-Item C:\svgaapp\driver.log $d -ErrorAction SilentlyContinue }"
