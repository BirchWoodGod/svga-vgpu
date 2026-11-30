# First job on the setup CD: install the VMware SVGA driver (Windows 10+
# variant, extracted by scripts/win11-vm.sh driver), log the result, reboot.
param($Job, $Id)
$L = 'C:\svga\logs'
"== before"; Get-CimInstance Win32_VideoController | Format-List Name,PNPDeviceID,DriverVersion,Status
Start-Process dxdiag -ArgumentList "/t $L\$Id-dxdiag-before.txt" -Wait
"== pnputil"; pnputil /add-driver (Join-Path $Job '..\vm3d\vm3d.inf') /install
Start-Sleep 20
"== after"; Get-CimInstance Win32_VideoController | Format-List Name,PNPDeviceID,DriverVersion,Status,VideoModeDescription
Get-PnpDevice -Class Display | Format-List FriendlyName,InstanceId,Status,Problem
"== tpm/secureboot"; Get-Tpm | Format-List TpmPresent,TpmReady,ManufacturerIdTxt; try { Confirm-SecureBootUEFI } catch { "SecureBoot: $_" }
Get-ComputerInfo -Property OsName,OsVersion,OsBuildNumber | Format-List
"== done, rebooting"
shutdown /r /t 15
