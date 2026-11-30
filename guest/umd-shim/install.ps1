<#
.SYNOPSIS
  Install or remove the D3D9 UMD shim: w7xum9.dll for 32-bit programs,
  w7xum9x64.dll for 64-bit programs. Windows 7 and Windows 10/11.
  PowerShell 2.0 compatible; run elevated from 64-bit PowerShell.

    powershell -ExecutionPolicy Bypass -File install.ps1 [-Bits 32|64|both]
    powershell -ExecutionPolicy Bypass -File install.ps1 -Uninstall

.DESCRIPTION
  For every display adapter key whose UserModeDriverNameWow (32-bit) or
  UserModeDriverName (64-bit) names a VMware SVGA driver, the first entry
  (the D3D9 UMD) is replaced by the shim, and the original list is kept in
  W7xOrig<value>. The shim finds the real driver through
  HKLM\SOFTWARE\win7ext\umdshim\Target9 (32-bit) / Target9x64 (64-bit).

  "VMware SVGA driver" means a plain vm3d*.dll name (Windows 7, system
  directory) or a full path to vm3d*.dll directly inside
  %SystemRoot%\System32\DriverStore\FileRepository\vm3d.inf_amd64_<hash>\
  (Windows 10 1709+). Anything else is left alone; the shim applies the
  same rule when it loads the target.

  The adapter reads the UMD names when it starts: reboot afterwards.
  The 64-bit shim also sits in DWM's path (Direct3D feature level 9_x goes
  through the D3D9 driver interface); use -Bits 32 to leave 64-bit alone.
#>
param([switch]$Uninstall, [ValidateSet('32', '64', 'both')][string]$Bits = 'both')

$ErrorActionPreference = 'Stop'
if ([IntPtr]::Size -ne 8) { throw 'Run this from 64-bit PowerShell.' }

$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$Sys32 = Join-Path $env:SystemRoot 'System32'
$Store = (Join-Path $Sys32 'DriverStore\FileRepository').ToLowerInvariant() + '\vm3d.inf_amd64_'
$Hklm = [Microsoft.Win32.Registry]::LocalMachine
$Roots = @(
	'SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}',
	'SYSTEM\CurrentControlSet\Control\Video'
)
# value name, shim file, target value, directory the shim goes to
$Kinds = @()
if ($Bits -ne '64') {
	$Kinds += , @('UserModeDriverNameWow', 'w7xum9.dll', 'Target9', (Join-Path $env:SystemRoot 'SysWOW64'))
}
if ($Bits -ne '32') {
	$Kinds += , @('UserModeDriverName', 'w7xum9x64.dll', 'Target9x64', $Sys32)
}

# Some subkeys (e.g. Class\{...}\Properties) are SYSTEM-only even for admins.
function Open-Key($path) {
	try { $Hklm.OpenSubKey($path) } catch { $null }
}

# All adapter keys with the value (two levels below Video\{guid}\NNNN, one below Class).
function Get-AdapterKeys($value) {
	foreach ($root in $Roots) {
		$k = Open-Key $root
		if (-not $k) { continue }
		foreach ($a in $k.GetSubKeyNames()) {
			$sub = "$root\$a"
			$ak = Open-Key $sub
			if (-not $ak) { continue }
			if ($ak.GetValue($value)) { $sub }
			foreach ($b in $ak.GetSubKeyNames()) {
				$bk = Open-Key "$sub\$b"
				if ($bk -and $bk.GetValue($value)) { "$sub\$b" }
				if ($bk) { $bk.Close() }
			}
			$ak.Close()
		}
		$k.Close()
	}
}

function Test-VMwareUmd([string]$name) {
	if ($name -notmatch '[\\/:]') { return $name -like 'vm3d*.dll' -or $name -like 'vm3d*' }
	$n = $name.ToLowerInvariant()
	if (-not $n.StartsWith($Store) -or $n.Contains('..')) { return $false }
	$rest = $n.Substring($Store.Length)          # <hash>\vm3d...dll
	$parts = $rest.Split('\')
	return $parts.Count -eq 2 -and $parts[0].Length -gt 0 -and $parts[0] -notmatch '[/:.]' -and
		$parts[1] -like 'vm3d*.dll' -and $parts[1] -notmatch '[/:]'
}

$changed = 0
foreach ($kind in $Kinds) {
	$value, $shim, $targetValue, $dir = $kind
	foreach ($path in (Get-AdapterKeys $value | Select-Object -Unique)) {
		$key = $Hklm.OpenSubKey($path, $true)
		$names = [string[]]$key.GetValue($value)
		$orig = [string[]]$key.GetValue("W7xOrig$value")

		if ($Uninstall) {
			if ($orig) {
				$key.SetValue($value, $orig, [Microsoft.Win32.RegistryValueKind]::MultiString)
				$key.DeleteValue("W7xOrig$value")
				Write-Host "restored  $path $value : $($orig[0])"
				$changed++
			}
		} elseif ($names[0] -eq $shim) {
			Write-Host "already   $path $value"
		} elseif (Test-VMwareUmd $names[0]) {
			$key.SetValue("W7xOrig$value", $names, [Microsoft.Win32.RegistryValueKind]::MultiString)
			$target = $names[0]
			$names[0] = $shim
			$key.SetValue($value, $names, [Microsoft.Win32.RegistryValueKind]::MultiString)
			$cfg = $Hklm.CreateSubKey('SOFTWARE\win7ext\umdshim')
			$cfg.SetValue($targetValue, $target, [Microsoft.Win32.RegistryValueKind]::String)
			$cfg.Close()
			Write-Host "shimmed   $path $value : $target -> $shim"
			$changed++
		} else {
			Write-Host "skipped   $path $value : $($names[0]) (not a VMware SVGA driver)"
		}
		$key.Close()
	}
	if (-not $Uninstall) {
		Copy-Item -Force (Join-Path $Here $shim) (Join-Path $dir $shim)
		Write-Host "copied    $shim -> $dir"
	}
}
Write-Host "$changed value(s) changed. Reboot so the adapter picks it up."
