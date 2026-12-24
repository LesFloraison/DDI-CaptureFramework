# Dot-source from enable/disable and the offline tests. No work runs at import time.
function Assert-DcfFactoryPaths {
    param([string[]]$Slots)
    if ($Slots.Count -lt 4) { throw "Expected four or more NVIDIA UMD entries." }
    $store = Join-Path $env:SystemRoot "System32\DriverStore\FileRepository"
    foreach ($slot in 2, 3) {
        $path = [IO.Path]::GetFullPath($Slots[$slot])
        if (!$path.StartsWith("$store\", [StringComparison]::OrdinalIgnoreCase) -or
            [IO.Path]::GetFileName($path) -ne 'nvldumdx.dll') {
            throw "Slot [$slot] is not a factory NVIDIA UMD. Refusing to use a modified backup."
        }
    }
}

function Assert-DcfSlotsEqual {
    param([string[]]$Actual, [string[]]$Expected)
    if ($Actual.Count -ne $Expected.Count) { throw "The UMD slot count changed." }
    for ($i = 0; $i -lt $Expected.Count; $i++) {
        if ($Actual[$i] -cne $Expected[$i]) { throw "UMD mismatch at slot [$i]." }
    }
}

function Assert-DcfDriverIdentity {
    param($Backup, $Current)
    if ($Backup.SubKey -notmatch '^\d{4}$' -or !$Backup.PSPath -or
        $Backup.PSPath -ne "Microsoft.PowerShell.Core\Registry::HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\$($Backup.SubKey)") {
        throw "Invalid backup registry key."
    }
    if (!$Backup.DriverVersion -or $Backup.DriverDesc -notmatch 'NVIDIA' -or
        $Current.DriverVersion -ne $Backup.DriverVersion -or $Current.DriverDesc -ne $Backup.DriverDesc) {
        throw "NVIDIA driver identity or version changed. Check the factory settings before refreshing the backup."
    }
    Assert-DcfFactoryPaths $Backup.UserModeDriverName
    if ($Current.UserModeDriverName.Count -ne $Backup.UserModeDriverName.Count) {
        throw "UMD layout changed since backup."
    }
    for ($i = 0; $i -lt $Current.UserModeDriverName.Count; $i++) {
        $path = $Current.UserModeDriverName[$i]
        if ($path -eq $Backup.UserModeDriverName[$i]) { continue }
        if ($i -notin 2, 3 -or $path -match '\\DriverStore\\' -or
            [IO.Path]::GetFileName($path) -notin 'nvldumdx.dll', 'nvldumdx_proxy.dll') {
            throw "Unexpected change in UMD slot [$i]. Refusing to overwrite it."
        }
    }
}

function Get-DcfCurrentDriver {
    param($Backup)
    Get-ItemProperty -LiteralPath $Backup.PSPath
}

function Get-DcfDriverState {
    $jsonPath = Join-Path (Split-Path -Parent $PSScriptRoot) 'backups\orig_umd.json'
    $backup = Get-Content -LiteralPath $jsonPath -Raw -Encoding UTF8 | ConvertFrom-Json
    # Validate the registry key itself before following any path in the backup.
    Assert-DcfDriverIdentity $backup $backup
    $current = Get-DcfCurrentDriver $backup
    Assert-DcfDriverIdentity $backup $current
    foreach ($slot in 2, 3) {
        if (!(Test-Path -LiteralPath $backup.UserModeDriverName[$slot] -PathType Leaf)) {
            throw "The original NVIDIA driver file for slot [$slot] is missing."
        }
    }
    return [pscustomobject]@{ Backup = $backup; Slots = [string[]]$current.UserModeDriverName }
}

function Get-DcfSlotPlan {
    param($State, [ValidateSet('D3D11','D3D12','All')][string]$Api, [string]$ProxyDllPath)
    [string[]]$values = $State.Slots.Clone()
    $factory = $State.Backup.UserModeDriverName
    $indexes = switch ($Api) { D3D11 { 2 } D3D12 { 3 } All { 2, 3 } }
    foreach ($slot in $indexes) {
        if ($ProxyDllPath) {
            if ($values[$slot] -ne $factory[$slot] -and $values[$slot] -ne $ProxyDllPath) {
                throw "Slot [$slot] already points at another build. Restore that proxy first."
            }
            $values[$slot] = $ProxyDllPath
        } else {
            $values[$slot] = $factory[$slot]
        }
    }
    return ,$values
}

function Set-DcfDriverSlots {
    param($State, [string[]]$Values)
    $key = $State.Backup.PSPath
    Set-ItemProperty -LiteralPath $key -Name UserModeDriverName -Value $Values -Type MultiString
    $actual = (Get-ItemProperty -LiteralPath $key -Name UserModeDriverName).UserModeDriverName
    Assert-DcfSlotsEqual $actual $Values
}

function Restart-DcfAdapter {
    param($State)
    $key = "{4d36e968-e325-11ce-bfc1-08002be10318}\$($State.Backup.SubKey)"
    $matchesForKey = @(Get-PnpDevice -Class Display -PresentOnly | Where-Object {
        $_.InstanceId -match 'VEN_10DE' -and
            (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Driver).Data -eq $key
    })
    if ($matchesForKey.Count -ne 1) { throw "Unable to identify the NVIDIA device for $key." }
    $id = $matchesForKey[0].InstanceId
    try {
        if ($matchesForKey[0].Status -eq 'OK') {
            Disable-PnpDevice -InstanceId $id -Confirm:$false -ErrorAction Stop
            Start-Sleep -Milliseconds 300
        }
    } finally {
        Enable-PnpDevice -InstanceId $id -Confirm:$false -ErrorAction Stop
    }
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        if ((Get-PnpDevice -InstanceId $id).Status -eq 'OK') { return }
    }
    throw "NVIDIA adapter did not return to OK after restart."
}

function Invoke-DcfSlotUpdate {
    param($State, [string[]]$Values, [switch]$Restart, [switch]$Enabling)
    $current = Get-DcfCurrentDriver $State.Backup
    Assert-DcfDriverIdentity $State.Backup $current
    Assert-DcfSlotsEqual $current.UserModeDriverName $State.Slots
    if (($State.Slots -join [char]0) -ceq ($Values -join [char]0)) { return }
    try {
        Set-DcfDriverSlots $State $Values
        if ($Restart) { Restart-DcfAdapter $State }
    } catch {
        $cause = $_
        # Failed disable must never put the proxy back. Failed enable rolls
        # back only this operation, preserving a proxy already on another slot.
        if ($Enabling) {
            try {
                Set-DcfDriverSlots $State $State.Slots
                if ($Restart) { Restart-DcfAdapter $State }
            } catch {
                throw "Enable failed ($cause). Rollback could not be verified ($_)"
            }
        }
        throw $cause
    }
}

function Test-DcfSecondaryGpu {
    $adapters = @(Get-CimInstance Win32_VideoController | Where-Object {
        $_.Status -eq 'OK' -and $_.Name -notmatch 'NVIDIA' -and $_.PNPDeviceID -match '^PCI\\'
    })
    return $adapters.Count -gt 0
}
