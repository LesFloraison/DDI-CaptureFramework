param(
    [switch]$Force
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot 'driver_slots.ps1')

$RepoRoot = Split-Path -Parent $PSScriptRoot
$BackupDir = Join-Path $RepoRoot "backups"
$JsonPath = Join-Path $BackupDir "orig_umd.json"
$RegPathFile = Join-Path $BackupDir "orig_umd.reg"
$DisplayClassKey = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"

New-Item -ItemType Directory -Force -Path $BackupDir | Out-Null

$nvAdapter = $null
$igpuAdapters = @()

Get-ChildItem $DisplayClassKey -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -match '^\d{4}$' } | ForEach-Object {
    $props = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
    if ($props -and $props.DriverDesc) {
        if ($props.DriverDesc -match "NVIDIA") {
            $nvAdapter = [PSCustomObject]@{
                SubKey = $_.PSChildName
                PSPath = $_.PSPath
                RegKey = "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\$($_.PSChildName)"
                DriverDesc = $props.DriverDesc
                DriverVersion = $props.DriverVersion
                UserModeDriverName = @($props.UserModeDriverName)
            }
        } else {
            $igpuAdapters += $props.DriverDesc
        }
    }
}

if (-not $nvAdapter) {
    throw "No NVIDIA display adapter found under $DisplayClassKey."
}

if ($nvAdapter.UserModeDriverName.Count -lt 4) {
    throw "Unexpected UserModeDriverName count ($($nvAdapter.UserModeDriverName.Count)) on $($nvAdapter.SubKey)."
}

Write-Host "Found NVIDIA adapter [$($nvAdapter.SubKey)]: $($nvAdapter.DriverDesc) (v$($nvAdapter.DriverVersion))"
Write-Host "Other display adapters (desktop safety net): $($igpuAdapters -join ', ')"
for ($i = 0; $i -lt $nvAdapter.UserModeDriverName.Count; $i++) {
    Write-Host "  Slot[$i]: $($nvAdapter.UserModeDriverName[$i])"
}

if ((Test-Path $JsonPath) -and (-not $Force)) {
    Write-Host "Backup already exists at $JsonPath (use -Force to overwrite). Refusing to clobber original backup."
    exit 0
}

# Reject the current single-DLL proxy as well as legacy proxy filenames.
Assert-DcfFactoryPaths $nvAdapter.UserModeDriverName
foreach ($slot in 2, 3) {
    if (!(Test-Path -LiteralPath $nvAdapter.UserModeDriverName[$slot] -PathType Leaf)) {
        throw "Factory NVIDIA driver file missing at slot [$slot]."
    }
}

$backupObj = [ordered]@{
    Timestamp = (Get-Date).ToString("o")
    SubKey = $nvAdapter.SubKey
    PSPath = $nvAdapter.PSPath
    RegKey = $nvAdapter.RegKey
    DriverDesc = $nvAdapter.DriverDesc
    DriverVersion = $nvAdapter.DriverVersion
    OriginalNvldumdPath = $nvAdapter.UserModeDriverName[2]
    UserModeDriverName = $nvAdapter.UserModeDriverName
}

& reg.exe export $nvAdapter.RegKey $RegPathFile /y | Out-Null
if ($LASTEXITCODE -ne 0) { throw "Failed to export the NVIDIA registry backup." }
$backupObj | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $JsonPath -Encoding UTF8

Write-Host "Saved factory backup:"
Write-Host "  JSON: $JsonPath"
Write-Host "  REG : $RegPathFile"
