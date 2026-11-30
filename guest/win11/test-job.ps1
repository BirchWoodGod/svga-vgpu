# Test job: dxdiag, then the d3dtest programs (guest/d3dtest) next to it; copies all logs to the XFER disk.
# Build a job ISO: put this as job.ps1 with the .exe files in a directory, then scripts/win11-vm.sh job DIR
param($Job, $Id)
$L = 'C:\svga\logs'
"== $(Get-Date -Format o) video controller"
Get-CimInstance Win32_VideoController | Format-List Name,PNPDeviceID,DriverVersion,Status,VideoModeDescription
Start-Process dxdiag -ArgumentList "/t $L\$Id-dxdiag.txt" -Wait
foreach ($t in 'd3d9test32','d3d9test64','d3d11test64') {
	"== $(Get-Date -Format o) $t"
	$p = Start-Process (Join-Path $Job "$t.exe") -PassThru -Wait -NoNewWindow -RedirectStandardOutput "$L\$Id-$t.txt" -RedirectStandardError "$L\$Id-$t.err"
	"exit code $($p.ExitCode)"
	Get-Content "$L\$Id-$t.txt"
	Start-Sleep 3
}
"== $(Get-Date -Format o) recent display/app errors"
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=(Get-Date).AddHours(-2)} -MaxEvents 300 -ErrorAction SilentlyContinue | Where-Object { $_.ProviderName -match 'Display|vm3d|dxgkrnl' -or $_.LevelDisplayName -eq 'Error' } | Select-Object -First 30 TimeCreated,ProviderName,Id,Message | Format-List
Get-WinEvent -FilterHashtable @{LogName='Application'; Level=2; StartTime=(Get-Date).AddHours(-2)} -MaxEvents 20 -ErrorAction SilentlyContinue | Format-List TimeCreated,ProviderName,Id,Message
"== done"
$x = Get-Volume -FileSystemLabel XFER -ErrorAction SilentlyContinue | Select-Object -First 1
if ($x -and -not $x.DriveLetter) { Get-Partition -Volume $x | Add-PartitionAccessPath -AssignDriveLetter; $x = Get-Volume -FileSystemLabel XFER }
if ($x.DriveLetter) { New-Item -ItemType Directory "$($x.DriveLetter):\logs" -Force | Out-Null; Copy-Item C:\svga\logs\* "$($x.DriveLetter):\logs" -Force; "copied logs to $($x.DriveLetter):" }
