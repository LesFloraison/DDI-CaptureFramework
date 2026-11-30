#Requires -RunAsAdministrator
param(
    [switch]$NoRestartAdapter
)
$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$JsonPath = Join-Path $RepoRoot "backups\orig_umd.json"

if (-not (Test-Path $JsonPath)) {
    throw "Backup file not found: $JsonPath. Cannot automatically restore!"
}

$backup = Get-Content $JsonPath -Raw | ConvertFrom-Json
if (-not $backup.PSPath -or $backup.UserModeDriverName.Count -lt 4) {
    throw "Invalid backup file: $JsonPath"
}

[string[]]$origValues = @($backup.UserModeDriverName)
$beforeValues = @((Get-ItemProperty -Path $backup.PSPath -Name "UserModeDriverName").UserModeDriverName)
$wasModified = ($beforeValues.Count -ne $origValues.Count)
if (-not $wasModified) {
    for ($i = 0; $i -lt $origValues.Count; $i++) {
        if ($beforeValues[$i] -ne $origValues[$i]) { $wasModified = $true; break }
    }
}

Set-ItemProperty -Path $backup.PSPath -Name "UserModeDriverName" -Value $origValues -Type MultiString

$verify = @((Get-ItemProperty -Path $backup.PSPath -Name "UserModeDriverName").UserModeDriverName)
for ($i = 0; $i -lt $origValues.Count; $i++) {
    if ($verify[$i] -ne $origValues[$i]) {
        throw "Restore verification mismatch at Slot[$i]!"
    }
}

Write-Host "RESTORED factory UserModeDriverName on [$($backup.SubKey)] ($($backup.DriverDesc)):" -ForegroundColor Cyan
for ($i = 0; $i -lt $verify.Count; $i++) {
    Write-Host "  Slot[$i]: $($verify[$i])"
}

if (-not $NoRestartAdapter -and $wasModified) {
    $nonNvGpus = Get-CimInstance Win32_VideoController | Where-Object { $_.Status -eq "OK" -and $_.Name -notmatch "NVIDIA" }
    if ($nonNvGpus) {
        $nvPnp = Get-PnpDevice -Class Display | Where-Object { $_.InstanceId -match "VEN_10DE" } | Select-Object -First 1
        if ($nvPnp) {
            Write-Host "Reloading NVIDIA dGPU PnP device ($($nvPnp.FriendlyName)) so dxgkrnl restores factory UMD..." -ForegroundColor Cyan
            Disable-PnpDevice -InstanceId $nvPnp.InstanceId -Confirm:$false -ErrorAction SilentlyContinue
            Start-Sleep -Milliseconds 300
            Enable-PnpDevice -InstanceId $nvPnp.InstanceId -Confirm:$false -ErrorAction Stop
            Start-Sleep -Milliseconds 500
        }
    }
}
