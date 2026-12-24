#Requires -RunAsAdministrator
param(
    [string]$ProxyDllPath = "",
    [switch]$AllowSingleGpu,
    [switch]$NoRestartAdapter,
    [ValidateSet('D3D11','D3D12')][string]$Api = 'D3D11'
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot 'driver_slots.ps1')

$repoRoot = Split-Path -Parent $PSScriptRoot
if (!$ProxyDllPath) { $ProxyDllPath = Join-Path $repoRoot 'build\Release\nvldumdx.dll' }
$ProxyDllPath = (Get-Item -LiteralPath $ProxyDllPath).FullName
if ([IO.Path]::GetFileName($ProxyDllPath) -ne 'nvldumdx.dll' -or
    $ProxyDllPath -match '\\DriverStore\\' -or !(Test-Path -LiteralPath $ProxyDllPath -PathType Leaf)) {
    throw "Expected a built nvldumdx.dll outside DriverStore."
}

$secondary = Test-DcfSecondaryGpu
if (!$secondary -and !$AllowSingleGpu) {
    throw "No active non-NVIDIA GPU detected. Refusing to switch drivers on a single-GPU desktop."
}
if (!(Test-Path -LiteralPath (Join-Path $repoRoot 'backups\orig_umd.json'))) {
    & (Join-Path $PSScriptRoot 'backup_reg.ps1')
}
$state = Get-DcfDriverState
$slot = if ($Api -eq 'D3D12') { 3 } else { 2 }
$values = Get-DcfSlotPlan $state $Api $ProxyDllPath
$original = $state.Backup.UserModeDriverName[$slot]
$other = 5 - $slot
if ($values[$other] -eq $ProxyDllPath -and $state.Backup.UserModeDriverName[$other] -ne $original) {
    throw "This proxy cannot use two different factory driver paths simultaneously."
}
$companion = Join-Path (Split-Path -Parent $ProxyDllPath) 'nvldumdx_orig_path.txt'
[IO.File]::WriteAllText($companion, $original, [Text.UTF8Encoding]::new($false))
Invoke-DcfSlotUpdate $state $values -Restart:($secondary -and !$NoRestartAdapter) -Enabling
Write-Host "Enabled $Api on NVIDIA slot [$slot] ($ProxyDllPath)." -ForegroundColor Green
