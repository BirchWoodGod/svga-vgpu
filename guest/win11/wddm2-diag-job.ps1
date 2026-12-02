param($Job, $Id)
# WDDM 2.0 Code 43 diagnostics: problem status, PnP/DxgKrnl events, a DxgKrnl
# ETW trace across a device restart, setupapi log. Read-only except the restart.
$L = 'C:\svga\logs'
New-Item -ItemType Directory $L -Force | Out-Null
$dev = Get-PnpDevice -Class Display | Where-Object FriendlyName -like 'VMware*' | Select-Object -First 1
function DevState($tag) {
	"== device ($tag)"
	$d = Get-PnpDevice -InstanceId $dev.InstanceId
	$d | Format-List FriendlyName,Status,Problem,ProblemDescription
	foreach ($k in 'DEVPKEY_Device_ProblemCode','DEVPKEY_Device_ProblemStatus','DEVPKEY_Device_DriverVersion') {
		$p = Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName $k -ErrorAction SilentlyContinue
		"$k = $($p.Data) $(if ($p.Data -is [uint32] -or $p.Data -is [int32]) { '0x{0:x8}' -f $p.Data })"
	}
}
DevState 'boot'
"== Kernel-PnP/Configuration (VMware display)"
Get-WinEvent -LogName 'Microsoft-Windows-Kernel-PnP/Configuration' -MaxEvents 400 -ErrorAction SilentlyContinue |
	Where-Object { $_.Message -match 'VEN_15AD' } | Select-Object -First 12 | Format-List TimeCreated,Id,Message
foreach ($log in 'Microsoft-Windows-DxgKrnl-Admin','Microsoft-Windows-DxgKrnl-Operational') {
	"== $log"
	Get-WinEvent -LogName $log -MaxEvents 60 -ErrorAction SilentlyContinue | Format-List TimeCreated,Id,LevelDisplayName,Message
}
"== System log: Display/dxgkrnl/vm3d, errors+warnings last 30 min"
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=(Get-Date).AddMinutes(-30)} -ErrorAction SilentlyContinue |
	Where-Object { $_.ProviderName -match 'Display|vm3d|Dxg|PnP|Graphics' -or $_.Level -le 2 } |
	Select-Object -First 40 | Format-List TimeCreated,ProviderName,Id,LevelDisplayName,Message
"== ETW trace across restart"
$etl = "$L\$Id-dxg.etl"
logman stop svgadxg -ets 2>$null | Out-Null
logman start svgadxg -p Microsoft-Windows-DxgKrnl 0xffffffffffffffff 0x5 -o $etl -bs 1024 -nb 64 256 -ets
logman update svgadxg -p Microsoft-Windows-Kernel-PnP 0xffffffffffffffff 0x5 -ets
pnputil /restart-device $dev.InstanceId
Start-Sleep 20
logman stop svgadxg -ets
tracerpt $etl -o "$L\$Id-dxg.xml" -of XML -y -summary "$L\$Id-dxg-summary.txt" | Out-Null
"etl size $((Get-Item $etl).Length)"
DevState 'after restart'
"== Kernel-PnP/Configuration after restart"
Get-WinEvent -LogName 'Microsoft-Windows-Kernel-PnP/Configuration' -MaxEvents 50 -ErrorAction SilentlyContinue |
	Where-Object { $_.Message -match 'VEN_15AD' } | Select-Object -First 4 | Format-List TimeCreated,Id,Message
"== DxgKrnl-Admin after restart"
Get-WinEvent -LogName 'Microsoft-Windows-DxgKrnl-Admin' -MaxEvents 20 -ErrorAction SilentlyContinue | Format-List TimeCreated,Id,LevelDisplayName,Message
"== ETW dxgkrnl diagnostics"
$x = [xml]("<r>" + ((Get-Content "$L\$Id-dxg.xml" -Raw) -replace '<\?xml[^>]*\?>','' -replace '<Events>|</Events>','') + "</r>")
foreach ($e in $x.r.Event) { $d = @{}; foreach ($n in $e.EventData.Data) { $d[$n.Name] = $n.'#text' }; if ($d.EventDescription) { "{0} | {1} {2}" -f $d.EventDescription, $d.EventData1, $d.EventData2 } }
