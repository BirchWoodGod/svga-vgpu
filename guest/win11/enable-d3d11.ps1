<#
  Run once in the guest (as administrator) after booting the VM with
  WIN11_D3D11=1 for the first time on an existing install.

  DXGI caches each adapter's highest D3D11 feature level under
  HKLM\SOFTWARE\Microsoft\DirectX\{adapter}\MaxD3D11FeatureLevel, keyed to the
  driver version. If it was recorded while the driver ran in its D3D9-only
  mode (0x9300), D3D11 refuses 10_0+ without even asking the driver, so delete
  it for the VMware adapter and restart the adapter.
#>
$ErrorActionPreference = 'Stop'
foreach ($k in Get-ChildItem HKLM:\SOFTWARE\Microsoft\DirectX) {
	$p = Get-ItemProperty $k.PSPath
	if ($p.VendorId -eq 0x15ad -and $null -ne $p.MaxD3D11FeatureLevel) {
		Remove-ItemProperty $k.PSPath -Name MaxD3D11FeatureLevel
		Write-Host ("cleared cached MaxD3D11FeatureLevel 0x{0:x} for {1}" -f $p.MaxD3D11FeatureLevel, $p.Description)
	}
}
$dev = Get-PnpDevice -Class Display | Where-Object FriendlyName -like 'VMware*'
if ($dev) { pnputil /restart-device $dev.InstanceId }
