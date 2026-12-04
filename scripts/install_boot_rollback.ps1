#Requires -RunAsAdministrator
param(
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"
$TaskName = "DCF_BootRestoreUMD"
$LegacyTaskNames = @("RenderDocDrv_BootRestoreUMD", "RenderDuckDrv_BootRestoreUMD")
$DisableScript = Join-Path $PSScriptRoot "disable_proxy.ps1"

if ($Uninstall) {
    $removed = $false
    foreach ($tn in (@($TaskName) + $LegacyTaskNames)) {
        if (Get-ScheduledTask -TaskName $tn -ErrorAction SilentlyContinue) {
            Unregister-ScheduledTask -TaskName $tn -Confirm:$false
            Write-Host "Uninstalled boot rollback task: $tn"
            $removed = $true
        }
    }
    if (-not $removed) {
        Write-Host "Boot rollback task not installed."
    }
    exit 0
}

$action = New-ScheduledTaskAction -Execute "powershell.exe" -Argument "-NoProfile -ExecutionPolicy Bypass -File `"$DisableScript`""
$trigger = New-ScheduledTaskTrigger -AtStartup
$principal = New-ScheduledTaskPrincipal -UserId "SYSTEM" -LogonType ServiceAccount -RunLevel Highest
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries

Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Force | Out-Null
Write-Host "Installed boot rollback failsafe task: $TaskName" -ForegroundColor Green
Write-Host "On every reboot, UserModeDriverName will automatically revert to factory NVIDIA DriverStore."
