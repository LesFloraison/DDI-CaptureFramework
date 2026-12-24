#Requires -RunAsAdministrator
param(
    [switch]$NoRestartAdapter,
    [ValidateSet('D3D11','D3D12','All')][string]$Api = 'All'
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot 'driver_slots.ps1')

# No arguments restores both APIs for the existing startup rollback task.
$state = Get-DcfDriverState
$values = Get-DcfSlotPlan $state $Api
$restart = $false
if (!$NoRestartAdapter) {
    try { $restart = Test-DcfSecondaryGpu }
    catch { Write-Warning "Could not query secondary GPU. Restoring the registry without a device restart." }
}
Invoke-DcfSlotUpdate $state $values -Restart:$restart
Write-Host "Restored and verified NVIDIA user-mode driver entries ($Api)." -ForegroundColor Green
