#Requires -RunAsAdministrator
param(
    [string]$ProxyDllPath = "",
    [switch]$AllowSingleGpu,
    [switch]$NoRestartAdapter
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($ProxyDllPath)) {
    $ProxyDllPath = Join-Path $RepoRoot "build\Release\nvldumdx_proxy.dll"
}
$ProxyDllPath = [System.IO.Path]::GetFullPath($ProxyDllPath)

if (-not (Test-Path $ProxyDllPath)) {
    throw "Proxy DLL not found: $ProxyDllPath"
}

$JsonPath = Join-Path $RepoRoot "backups\orig_umd.json"
if (-not (Test-Path $JsonPath)) {
    Write-Host "No backup found yet; creating factory backup first..."
    & (Join-Path $PSScriptRoot "backup_reg.ps1")
}

$backup = Get-Content $JsonPath -Raw | ConvertFrom-Json
if (-not $backup.PSPath -or $backup.UserModeDriverName.Count -lt 4) {
    throw "Invalid backup file: $JsonPath"
}

# Verify non-NVIDIA iGPU is active to protect dwm.exe
$gpus = Get-CimInstance Win32_VideoController | Where-Object { $_.Status -eq "OK" }
$nonNvGpus = $gpus | Where-Object { $_.Name -notmatch "NVIDIA" }
if (-not $nonNvGpus -and (-not $AllowSingleGpu)) {
    throw "No active non-NVIDIA iGPU detected! Refusing to enable unsigned UMD proxy while dGPU-only MUX may be active. Pass -AllowSingleGpu only if you accept dwm.exe risk."
}

# Verify original DriverStore DLL still exists untouched
$origDll = [string]$backup.OriginalNvldumdPath
if (-not (Test-Path $origDll)) {
    throw "Original DriverStore nvldumdx.dll missing (driver updated?): $origDll. Re-run backup_reg.ps1 -Force after disable_proxy.ps1."
}

# Write companion path file next to proxy DLL so proxy knows exact original nvldumdx.dll
$origPathTxt = Join-Path (Split-Path -Parent $ProxyDllPath) "nvldumdx_orig_path.txt"
[System.IO.File]::WriteAllText($origPathTxt, $origDll, [System.Text.Encoding]::UTF8)

# Patch ONLY slot [2] (D3D11), preserving slots [0] DX9, [1] DX10, [3] DX12 untouched
[string[]]$newValues = @($backup.UserModeDriverName)
$newValues[2] = $ProxyDllPath

Set-ItemProperty -Path $backup.PSPath -Name "UserModeDriverName" -Value $newValues -Type MultiString

# Read back and verify
$verify = @((Get-ItemProperty -Path $backup.PSPath -Name "UserModeDriverName").UserModeDriverName)
if ($verify[2] -ne $ProxyDllPath) {
    throw "Registry readback verification failed!"
}

Write-Host "ENABLED D3D11 UMD Proxy on [$($backup.SubKey)] ($($backup.DriverDesc)):" -ForegroundColor Green
for ($i = 0; $i -lt $verify.Count; $i++) {
    $tag = if ($i -eq 2) { "<-- PROXY (D3D11)" } else { "(original)" }
    Write-Host "  Slot[$i]: $($verify[$i]) $tag"
}
Write-Host "Companion path file written: $origPathTxt"

if (-not $NoRestartAdapter -and $nonNvGpus) {
    $nvPnp = Get-PnpDevice -Class Display -Status OK | Where-Object { $_.InstanceId -match "VEN_10DE" } | Select-Object -First 1
    if ($nvPnp) {
        Write-Host "Reloading NVIDIA dGPU PnP device ($($nvPnp.FriendlyName)) so dxgkrnl refreshes UserModeDriverName..." -ForegroundColor Cyan
        Disable-PnpDevice -InstanceId $nvPnp.InstanceId -Confirm:$false -ErrorAction Stop
        Start-Sleep -Milliseconds 300
        Enable-PnpDevice -InstanceId $nvPnp.InstanceId -Confirm:$false -ErrorAction Stop
        Start-Sleep -Milliseconds 500
    }
}

Write-Host "Reminder: Run disable_proxy.ps1 immediately after testing, and do not launch online anti-cheat games while enabled." -ForegroundColor Yellow
