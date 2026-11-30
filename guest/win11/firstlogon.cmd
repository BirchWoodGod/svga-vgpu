@echo off
rem svga-vgpu test VM, first logon. %1 = drive letter of this CD.
mkdir C:\svga 2>nul
mkdir C:\svga\logs 2>nul
mkdir C:\svga\done 2>nul
copy /y %1:\svga\runner.ps1 C:\svga\runner.ps1
rem QEMU crashes when the guest resumes from S3 with vmvga: no sleep.
powercfg -change -standby-timeout-ac 0
powercfg -change -monitor-timeout-ac 0
powercfg -change -hibernate-timeout-ac 0
powercfg -h off
rem Run test jobs from the CD in the interactive session at every logon.
schtasks /create /f /tn svga-runner /sc onlogon /ru svga /rl highest /it /tr "powershell -NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File C:\svga\runner.ps1"
schtasks /run /tn svga-runner
