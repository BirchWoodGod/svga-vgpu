<#
  Benchmark job for the Windows 11 test VM (scripts/win11-vm.sh job DIR, with this
  file as DIR\job.ps1 and a DIR\runs.txt). Each runs.txt line:
      name;program;working directory;arguments;timeout in seconds
  Each program is started in the interactive session, waited for (killed after the
  timeout), and every log/result file it wrote under the user profile or the
  working directory's parent is copied to C:\svga\logs\<id>-<name>-*.
  The benchmarks themselves are downloaded and installed by the owner/agent
  (Unigine Heaven/Valley from assets.unigine.com); none ship with this repo.
#>
param($Job, $Id)
$L = 'C:\svga\logs'
function Copy-Logs {
	$x = Get-Volume -FileSystemLabel XFER -ErrorAction SilentlyContinue | Select-Object -First 1
	if ($x -and -not $x.DriveLetter) { Get-Partition -Volume $x | Add-PartitionAccessPath -AssignDriveLetter; $x = Get-Volume -FileSystemLabel XFER }
	if ($x.DriveLetter) { New-Item -ItemType Directory "$($x.DriveLetter):\logs" -Force | Out-Null; Copy-Item C:\svga\logs\* "$($x.DriveLetter):\logs" -Force }
}
"== adapter"
Get-CimInstance Win32_VideoController | Format-List Name, DriverVersion, Status, CurrentHorizontalResolution, CurrentVerticalResolution
Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\0000' | Select-Object UserModeDriverName, UserModeDriverNameWow | Format-List
foreach ($line in Get-Content (Join-Path $Job 'runs.txt')) {
	if (-not $line.Trim() -or $line.StartsWith('#')) { continue }
	$name, $exe, $wd, $args1, $tmo = $line.Split(';')
	$t0 = Get-Date
	"== run $name $(Get-Date -Format o)"
	"$exe $args1"
	$p = Start-Process $exe -WorkingDirectory $wd -ArgumentList $args1 -PassThru
	if (-not $p.WaitForExit([int]$tmo * 1000)) { "TIMEOUT after $tmo s, killing"; $p | Stop-Process -Force -ErrorAction SilentlyContinue }
	"exit code $($p.ExitCode) after $([int]((Get-Date) - $t0).TotalSeconds) s"
	$roots = @($env:USERPROFILE, (Split-Path $wd -Parent)) + @(Get-ChildItem $env:USERPROFILE -Directory -ErrorAction SilentlyContinue | Where-Object Name -match 'Heaven|Valley|Unigine' | ForEach-Object FullName)
	$files = Get-ChildItem $roots -Recurse -File -Include *.html, *.log, *.txt, *.cfg -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -ge $t0 -and $_.FullName -notlike 'C:\svga\*' -and $_.FullName -notmatch '\\AppData\\' }
	foreach ($f in $files) { "wrote $($f.FullName)"; Copy-Item $f.FullName "$L\$Id-$name-$($f.Name)" -Force }
	$shim = 'C:\ProgramData\win7ext\umdshim.log' # D3D9 shim log, when the shim is installed
	if (Test-Path $shim) { Copy-Item $shim "$L\$Id-$name-umdshim.log" -Force; Remove-Item $shim -Force -ErrorAction SilentlyContinue }
	"== WER / application errors since start"
	Get-WinEvent -FilterHashtable @{LogName = 'Application'; Level = 2; StartTime = $t0 } -MaxEvents 10 -ErrorAction SilentlyContinue | Format-List TimeCreated, ProviderName, Id, Message
	Get-WinEvent -FilterHashtable @{LogName = 'System'; StartTime = $t0 } -MaxEvents 50 -ErrorAction SilentlyContinue | Where-Object { $_.ProviderName -match 'Display|vm3d|dxgkrnl' -or $_.Level -le 2 } | Format-List TimeCreated, ProviderName, Id, Message
	Copy-Logs
	Start-Sleep 5
}
"== done $(Get-Date -Format o)"
Copy-Logs
