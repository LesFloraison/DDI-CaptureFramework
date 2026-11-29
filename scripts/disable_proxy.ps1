#Requires -RunAsAdministrator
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
