# svga-vgpu test runner: polls the CD drives for \svga\job\id.txt + job.ps1
# and runs each job id once. Output goes to C:\svga\logs and, if present, to
# the FAT drive labelled XFER (read on the host).
$ErrorActionPreference = 'Continue'
while ($true) {
	foreach ($d in (Get-PSDrive -PSProvider FileSystem)) {
		$job = Join-Path $d.Root 'svga\job'
		$idf = Join-Path $job 'id.txt'
		if (-not (Test-Path $idf)) { continue }
		$id = (Get-Content $idf -TotalCount 1).Trim()
		if (-not $id -or (Test-Path "C:\svga\done\$id")) { continue }
		New-Item -ItemType File "C:\svga\done\$id" -Force | Out-Null
		$log = "C:\svga\logs\$id.log"
		try {
			& (Join-Path $job 'job.ps1') -Job $job -Id $id *>&1 | Out-File -Encoding utf8 $log
		} catch { "runner: $_" | Out-File -Append -Encoding utf8 $log }
		$x = Get-Volume -FileSystemLabel XFER -ErrorAction SilentlyContinue | Select-Object -First 1
		if ($x -and $x.DriveLetter) {
			$dst = "$($x.DriveLetter):\logs"
			New-Item -ItemType Directory $dst -Force | Out-Null
			Copy-Item "C:\svga\logs\$id*" $dst -Force
			Copy-Item "C:\svga\logs\$id-*" $dst -Force -ErrorAction SilentlyContinue
		}
	}
	Start-Sleep -Seconds 5
}
