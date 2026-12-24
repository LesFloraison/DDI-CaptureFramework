# Offline checks only. All registry access and PnP restarts are replaced below.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'driver_slots.ps1')

function Assert-DcfFailure {
    param([scriptblock]$Operation, [string]$Message)
    try { & $Operation | Out-Null }
    catch {
        if ($_.Exception.Message -like "*$Message*") { return }
        throw
    }
    throw "Expected failure containing '$Message'."
}

$factoryDll = Join-Path $env:SystemRoot 'System32\DriverStore\FileRepository\test\nvldumdx.dll'
$proxy = 'D:\Test Build\Release\nvldumdx.dll'
$factory = [string[]]@($factoryDll, $factoryDll, $factoryDll, $factoryDll)
$backup = [pscustomobject]@{
    DriverDesc = 'NVIDIA Mock'; DriverVersion = '1.2.3'; SubKey = '0001'
    PSPath = 'Microsoft.PowerShell.Core\Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\0001'
    UserModeDriverName = $factory.Clone()
}
$state = [pscustomobject]@{ Backup = $backup; Slots = $factory.Clone() }
$mock = [pscustomobject]@{
    DriverDesc = $backup.DriverDesc; DriverVersion = $backup.DriverVersion
    UserModeDriverName = $factory.Clone()
}
$simulation = [pscustomobject]@{ Writes = 0; Restarts = 0; FailOnRestart = 0 }
function Get-DcfCurrentDriver { return $mock }
function Set-DcfDriverSlots {
    param($State, [string[]]$Values)
    $simulation.Writes++
    $mock.UserModeDriverName = $Values.Clone()
}
function Restart-DcfAdapter {
    $simulation.Restarts++
    if ($simulation.Restarts -eq $simulation.FailOnRestart) { throw 'simulated restart failure' }
}

Assert-DcfDriverIdentity $backup $mock
Assert-DcfFailure { Assert-DcfFactoryPaths $factory[0..2] } 'four'
$backup.UserModeDriverName[3] = $proxy
Assert-DcfFailure { Assert-DcfDriverIdentity $backup $mock } 'factory NVIDIA'
$backup.UserModeDriverName[3] = $factoryDll
$mock.DriverVersion = '2.0.0'
Assert-DcfFailure { Invoke-DcfSlotUpdate $state $factory -Enabling } 'version changed'
$mock.DriverVersion = $backup.DriverVersion
$mock.UserModeDriverName[0] = $proxy
Assert-DcfFailure { Invoke-DcfSlotUpdate $state $factory -Enabling } 'Unexpected change'
$mock.UserModeDriverName = $factory.Clone()
if ($simulation.Writes) { throw 'Invalid inputs reached the write path.' }

$dx11 = Get-DcfSlotPlan $state D3D11 $proxy
$dx12 = Get-DcfSlotPlan $state D3D12 $proxy
Assert-DcfSlotsEqual $dx11 @($factoryDll, $factoryDll, $proxy, $factoryDll)
Assert-DcfSlotsEqual $dx12 @($factoryDll, $factoryDll, $factoryDll, $proxy)
Assert-DcfSlotsEqual $state.Slots $factory
Invoke-DcfSlotUpdate $state $dx11 -Enabling
$state.Slots = $dx11.Clone()
$both = Get-DcfSlotPlan $state D3D12 $proxy
Assert-DcfSlotsEqual $both @($factoryDll, $factoryDll, $proxy, $proxy)
$simulation.FailOnRestart = 1
Assert-DcfFailure { Invoke-DcfSlotUpdate $state $both -Restart -Enabling } 'simulated restart failure'
Assert-DcfSlotsEqual $mock.UserModeDriverName $dx11
if ($simulation.Restarts -ne 2) { throw 'Failed enable did not restart after rollback.' }
Invoke-DcfSlotUpdate $state $both -Restart -Enabling
$state.Slots = $both.Clone()
Assert-DcfSlotsEqual (Get-DcfSlotPlan $state D3D11) $dx12
Assert-DcfSlotsEqual (Get-DcfSlotPlan $state D3D12) $dx11
Assert-DcfSlotsEqual (Get-DcfSlotPlan $state All) $factory
$simulation.FailOnRestart = $simulation.Restarts + 1
Assert-DcfFailure { Invoke-DcfSlotUpdate $state $factory -Restart } 'simulated restart failure'
Assert-DcfSlotsEqual $mock.UserModeDriverName $factory
Assert-DcfFailure { Invoke-DcfSlotUpdate $state $dx12 -Enabling } 'UMD mismatch'
Write-Host '[OK] Offline driver API selection, backup validation, rollback and stale-state protection.'
