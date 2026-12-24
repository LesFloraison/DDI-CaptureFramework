#Requires -RunAsAdministrator
[CmdletBinding(DefaultParameterSetName='Single')]
param(
    [Parameter(Mandatory,ParameterSetName='Single')][string]$GameExe,
    [Parameter(Mandatory,ParameterSetName='Suite')][switch]$SampleSuite,
    [ValidateSet('D3D11','D3D12')][string]$Api = 'D3D11',
    [string]$BinDir,
    [string]$RenderDocBinDir,
    [string]$WorkingDirectory,
    [string]$GameArgs,
    [Parameter(ParameterSetName='Single')][switch]$WaitForLaunch,
    [Parameter(ParameterSetName='Single')][switch]$WaitForHotkey,
    [ValidateRange(1,2147483647)][int]$MinFrames = 120,
    [ValidateRange(1,3600)][int]$WaitFramesTimeoutSec = 120,
    [ValidateRange(1,3600)][int]$CaptureTimeoutSec = 90,
    [ValidateRange(1,100)][int]$CaptureCount = 1,
    [ValidateRange(0,3)][int]$LogLevel = 2,
    [switch]$CaptureOnly
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'driver_slots.ps1')
$repoRoot = Split-Path -Parent $PSScriptRoot
if (!$BinDir) { $BinDir = Join-Path $repoRoot 'build\Release' }
$Api = $Api.ToUpperInvariant()
if ($SampleSuite) {
    if ($Api -ne 'D3D12') { throw 'Use -Api D3D12 with -SampleSuite.' }
    if (!$GameArgs) { $GameArgs = '--frames 0 --hidden' }
    $BinDir = (Get-Item -LiteralPath $BinDir).FullName
    $executables = foreach ($scene in 'triangle', 'advanced', 'hot_trigger', 'queues') {
        Join-Path $BinDir "sample_d3d12_$scene.exe"
    }
} else {
    $executables = @((Get-Item -LiteralPath $GameExe).FullName)
}
$names = foreach ($path in $executables) {
    $name = [IO.Path]::GetFileName($path)
    if ($name.Length -ge 64 -or $name.Contains(',') -or $name -notlike '*.exe') {
        throw "Invalid executable name for the DCF whitelist."
    }
    $name
}
if (!$WorkingDirectory) { $WorkingDirectory = Split-Path -Parent $executables[0] }
if ($WaitForLaunch -and $GameArgs) { throw "Pass game arguments to your external launcher instead." }
$ctl = (Get-Item -LiteralPath (Join-Path $BinDir 'dcf_ctl.exe')).FullName
$proxy = (Get-Item -LiteralPath (Join-Path $BinDir 'nvldumdx.dll')).FullName
if (!$CaptureOnly) {
    $verify = (Get-Item -LiteralPath (Join-Path $BinDir 'rdc_verify.exe')).FullName
    if (!$RenderDocBinDir) { $RenderDocBinDir = $env:RENDERDOC_DIR }
    if (!$RenderDocBinDir) { $RenderDocBinDir = Join-Path $env:ProgramFiles 'RenderDoc' }
    if (!(Test-Path -LiteralPath (Join-Path $RenderDocBinDir 'renderdoc.dll') -PathType Leaf)) {
        throw "Missing RenderDoc replay runtime in $RenderDocBinDir."
    }
}

function Get-DcfLiveProcesses {
    if ($daemon.HasExited) { throw "dcf_ctl daemon exited. See $captureDir." }
    $rows = & $ctl list --json
    if ($LASTEXITCODE -ne 0) { throw "Cannot query DCF processes." }
    $parsed = ConvertFrom-Json -InputObject $rows
    foreach ($row in $parsed) { $row }
}

function Wait-DcfRenderingProcess {
    # Steam may restart the target. Follow the actual presenting process, never the launcher.
    $lastFrames = @{}
    $deadline = (Get-Date).AddSeconds($WaitFramesTimeoutSec)
    do {
        Start-Sleep -Milliseconds 200
        if ($launched -and $exeName -like 'sample_*.exe' -and $launched.HasExited) {
            throw "Sample exited before capture ($($launched.ExitCode))."
        }
        $targets = @()
        foreach ($row in (Get-DcfLiveProcesses)) {
            if ($row.exe -ne $exeName -or $row.api -ne $Api) { continue }
            if ($SampleSuite -and $row.pid -ne $launched.Id) { continue }
            $proc = Get-Process -Id $row.pid -ErrorAction SilentlyContinue
            if (!$proc -or $proc.Path -ne $GameExe -or $proc.StartTime -lt $startedAt) { continue }
            $key = "$($proc.Id)-$($proc.StartTime.Ticks)"
            $progress = $lastFrames.ContainsKey($key) -and $row.frames -gt $lastFrames[$key]
            $lastFrames[$key] = $row.frames
            if ($progress -and $row.frames -ge $MinFrames) {
                $targets += [pscustomobject]@{ Process = $proc; Entry = $row }
            }
        }
        if ($targets.Count -gt 1) { throw "Multiple rendering processes match $GameExe and $Api." }
        if ($targets.Count -eq 1) { return $targets[0] }
    } while ((Get-Date) -lt $deadline)
    throw "No matching $Api process reached $MinFrames and continued presenting within $WaitFramesTimeoutSec seconds."
}

function Assert-DcfModules {
    param($Process)
    $modules = @($Process.Modules | ForEach-Object { $_.FileName })
    $loaders = @($modules | Where-Object { $_ -match '\\nvldumdx\.dll$' })
    $drivers = @($modules | Where-Object { $_ -match '\\nvwgf2umx\.dll$' })
    $extra = @($modules | Where-Object {
        $_.StartsWith("$repoRoot\", [StringComparison]::OrdinalIgnoreCase) -and
        $_ -like '*.dll' -and $_ -ne $proxy
    })
    $modules | Set-Content -LiteralPath (Join-Path $captureDir "modules_$($Process.Id).txt") -Encoding UTF8
    if ($loaders.Count -ne 1 -or $loaders[0] -ne $proxy -or $drivers.Count -ne 1 -or
        $drivers[0] -notmatch '\\DriverStore\\FileRepository\\' -or $extra.Count) {
        throw "UMD module audit failed. Inspect modules_$($Process.Id).txt."
    }
}

function Invoke-DcfLiveCapture {
    param($Target)
    $proc = $Target.Process
    $targetId = $proc.Id
    $count = $Target.Entry.captures
    if ($WaitForHotkey) {
        Write-Host "Press F12 in the desired scene for $Api PID $targetId."
    } else {
        & $ctl capture --pid $targetId --api $Api | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "Failed to trigger $Api capture for PID $targetId." }
    }
    $deadline = (Get-Date).AddSeconds($CaptureTimeoutSec)
    do {
        Start-Sleep -Milliseconds 150
        if ($proc.HasExited) { throw "Rendering process $targetId exited during capture." }
        $row = Get-DcfLiveProcesses | Where-Object { $_.pid -eq $targetId }
        if (!$row -or $row.api -ne $Api) { throw "PID $targetId detached or changed API during capture." }
        if ($row.state -eq 'Error') { throw "Capture failed for PID $targetId. See $captureDir." }
        if ($row.state -eq 'Idle' -and $row.captures -gt $count -and $row.lastCapture) {
            $path = [IO.Path]::GetFullPath($row.lastCapture)
            if ([IO.Path]::GetDirectoryName($path) -ne $captureDir -or
                [IO.Path]::GetFileName($path) -notlike "*_pid$($targetId)_f*.rdc" -or
                !(Test-Path -LiteralPath $path -PathType Leaf)) {
                throw "Unexpected capture path for PID $targetId."
            }
            Write-Host "Captured $Api PID $targetId to $path"
            $Target.Entry = $row
            return $path
        }
    } while ((Get-Date) -lt $deadline)
    throw "Timed out waiting for capture from PID $targetId."
}

function Assert-DcfGpuHealth {
    if (!(Test-DcfSecondaryGpu) -or !(Get-CimInstance Win32_VideoController |
            Where-Object { $_.Name -match 'NVIDIA' -and $_.Status -eq 'OK' })) {
        throw "Both the secondary GPU and NVIDIA GPU must be active."
    }
}

# Hidden sample windows have no Process.MainWindowHandle. Send WM_CLOSE only to
# windows of the DCF sample class belonging to our exact launched PID.
if ($SampleSuite -and !('DcfSampleWindow' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class DcfSampleWindow {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll")]
    static extern uint GetWindowThreadProcessId(IntPtr window, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern bool PostMessage(IntPtr window, uint msg, IntPtr wp, IntPtr lp);
    public static bool Close(uint ownedPid) {
        IntPtr window = IntPtr.Zero;
        while ((window = FindWindowEx(IntPtr.Zero, window, "DcfSample12", null)) != IntPtr.Zero) {
            uint pid;
            if (GetWindowThreadProcessId(window, out pid) != 0 && pid == ownedPid)
                return PostMessage(window, 0x0010, IntPtr.Zero, IntPtr.Zero);
        }
        return false;
    }
}
'@
}

# Live tests start and end on the original driver. Leave unrelated controllers alone.
if (Get-Process -Name 'dcf_ctl','dcf_launcher' -ErrorAction SilentlyContinue) {
    throw "Close the existing DCF controller before a live test."
}
Assert-DcfGpuHealth
if (!(Test-Path -LiteralPath (Join-Path $repoRoot 'backups\orig_umd.json'))) {
    & (Join-Path $PSScriptRoot 'backup_reg.ps1')
}
$before = Get-DcfDriverState
Assert-DcfSlotsEqual $before.Slots $before.Backup.UserModeDriverName
$prefKey = 'HKCU:\Software\Microsoft\DirectX\UserGpuPreferences'
$pref = Get-ItemProperty -LiteralPath $prefKey -ErrorAction SilentlyContinue
$prefBackups = @{}
$captureDir = Join-Path $repoRoot ("captures\live_" + $Api + "_" + (Get-Date -Format 'yyyyMMdd_HHmmss_fff'))
if ($captureDir.Length + ($names | ForEach-Object { $_.Length } | Measure-Object -Maximum).Maximum + 55 -ge 260) { throw "Capture path exceeds the DCF IPC limit." }
New-Item -ItemType Directory -Path $captureDir -Force | Out-Null
$daemon = $null
$enabled = $false
$captures = @()
$failures = @()
$problems = @()
$passed = 0
$oldPath = $env:PATH
Start-Transcript -LiteralPath (Join-Path $captureDir 'live.log') | Out-Null
try {
    Write-Host "Targets $executables, API $Api, proxy $proxy"
    if ((Get-ScheduledTask -TaskName DCF_BootRestoreUMD -ErrorAction SilentlyContinue).State -ne 'Ready') {
        Write-Warning "The DCF_BootRestoreUMD startup rollback task is not ready."
    }
    try {
        $daemonArgs = 'daemon --mode whitelist --allow "{0}" --api {1} --out "{2}" --log {3}' -f ($names -join ','), $Api, $captureDir, $LogLevel
        $daemonParams = @{
            FilePath = $ctl; ArgumentList = $daemonArgs; WindowStyle = 'Hidden'; PassThru = $true
            RedirectStandardOutput = Join-Path $captureDir 'daemon.log'
            RedirectStandardError = Join-Path $captureDir 'daemon_errors.log'
        }
        $daemon = Start-Process @daemonParams
        $deadline = (Get-Date).AddSeconds(10)
        do {
            Start-Sleep -Milliseconds 100
            if ($daemon.HasExited -or (Get-Date) -ge $deadline) { throw "The DCF daemon did not start." }
        } until (Select-String -LiteralPath $daemonParams.RedirectStandardOutput -SimpleMatch 'Daemon running' -Quiet)

        if (!(Test-Path -LiteralPath $prefKey)) { New-Item -Path $prefKey -Force | Out-Null }
        foreach ($path in $executables) {
            if (!(Test-Path -LiteralPath $path -PathType Leaf)) { continue }
            $prefBackups[$path] = [pscustomobject]@{
                Exists = $pref -and ($pref.PSObject.Properties.Name -contains $path)
                Value = $pref.$path
            }
            Set-ItemProperty -LiteralPath $prefKey -Name $path -Value 'GpuPreference=2;' -Type String
        }
        $enabled = $true
        & (Join-Path $PSScriptRoot 'enable_proxy.ps1') -ProxyDllPath $proxy -Api $Api

        # DXGI enumeration may lag device node status immediately after a restart.
        Start-Sleep -Seconds 3
        foreach ($GameExe in $executables) {
            $launched = $null
            $exeName = [IO.Path]::GetFileName($GameExe)
            $logName = if ($SampleSuite) { [IO.Path]::GetFileNameWithoutExtension($GameExe) } else { 'sample' }
            Write-Host "Starting $exeName"
            try {
                $startedAt = Get-Date
                if ($WaitForLaunch) {
                    Write-Host "Start $GameExe now in $Api mode."
                } else {
                    $launchParams = @{ FilePath = $GameExe; WorkingDirectory = $WorkingDirectory; PassThru = $true }
                    if ($GameArgs) { $launchParams.ArgumentList = $GameArgs }
                    if ($exeName -like 'sample_*.exe') {
                        $launchParams.WindowStyle = 'Hidden'
                        $launchParams.RedirectStandardOutput = Join-Path $captureDir "$logName.log"
                        $launchParams.RedirectStandardError = Join-Path $captureDir "$($logName)_errors.log"
                    }
                    $launched = Start-Process @launchParams
                    Write-Host "Launched PID $($launched.Id). Waiting for actual $Api frames."
                }
                $target = Wait-DcfRenderingProcess
                Write-Host "$Api active on PID $($target.Process.Id) at frame $($target.Entry.frames)."
                Assert-DcfModules $target.Process
                for ($i = 0; $i -lt $CaptureCount; $i++) {
                    $rdc = Invoke-DcfLiveCapture $target
                    $captures += [pscustomobject]@{ Path = $rdc; Exe = $exeName }
                }
            } catch {
                if (!$SampleSuite) { throw }
                $failures += "$exeName capture failed: $_"
                Write-Warning $failures[-1]
            } finally {
                try {
                    if ($launched -and !$launched.HasExited -and $launched.Path -eq $GameExe) {
                        $closed = $launched.CloseMainWindow()
                        if ($SampleSuite -and !$closed) {
                            $closed = [DcfSampleWindow]::Close([uint32]$launched.Id)
                        }
                        $graceMs = if ($SampleSuite) { 1200 } elseif ($exeName -like "sample_*.exe") { 5000 } else { 20000 }
                        if (!$launched.WaitForExit($graceMs)) {
                            $launched.Kill()
                            if (!$launched.WaitForExit(3000)) { throw "Process still running." }
                        }
                    }
                } catch { $failures += "$exeName shutdown failed: $_" }
            }
        }
    } finally {
        try {
            if ($daemon -and !$daemon.HasExited) { $daemon.Kill(); $daemon.WaitForExit(3000) | Out-Null }
        } catch { $problems += "Daemon shutdown: $_" }
        try {
            if ($enabled) {
                $slot = if ($Api -eq 'D3D12') { 3 } else { 2 }
                $current = Get-DcfDriverState
                if ($current.Slots[$slot] -eq $proxy) {
                    & (Join-Path $PSScriptRoot 'disable_proxy.ps1') -Api $Api
                }
            }
            $after = Get-DcfDriverState
            Assert-DcfSlotsEqual $after.Slots $before.Slots
            Assert-DcfGpuHealth
        } catch { $problems += "Driver restore: $_" }
        foreach ($path in $prefBackups.Keys) {
            try {
                $prior = $prefBackups[$path]
                if ($prior.Exists) {
                    Set-ItemProperty -LiteralPath $prefKey -Name $path -Value $prior.Value -Type String
                } elseif ((Get-ItemProperty -LiteralPath $prefKey).PSObject.Properties.Name -contains $path) {
                    Remove-ItemProperty -LiteralPath $prefKey -Name $path
                }
                $actual = Get-ItemProperty -LiteralPath $prefKey
                if (($actual.PSObject.Properties.Name -contains $path) -ne $prior.Exists -or
                    ($prior.Exists -and $actual.$path -cne $prior.Value)) { throw "Preference does not match original." }
            } catch { $problems += "GPU preference restore for $path failed: $_" }
        }
        if ($problems.Count) { throw (($problems + $failures) -join [Environment]::NewLine) }
        Write-Host "Verified original driver entries, GPU status and target GPU preference."
    }

    if ($CaptureOnly) {
        Write-Warning "Capture-only mode. Replay not verified."
    } else {
        $env:PATH = "$RenderDocBinDir;$oldPath"
        foreach ($capture in $captures) {
            $rdc = $capture.Path
            $exeName = $capture.Exe
            try {
                $png = [IO.Path]::ChangeExtension($rdc, '.png')
                $replayArgs = @($rdc, '--validate', '--expect-api', $Api, '--save-png', $png)
                if ($Api -eq 'D3D12' -and $exeName -match '^sample_d3d12_(triangle|advanced|hot_trigger|queues)\.exe$') {
                    $replayArgs += @('--sample', $Matches[1].ToLowerInvariant())
                }
                & $verify @replayArgs 2>&1 | Tee-Object -FilePath ([IO.Path]::ChangeExtension($rdc, '.replay.log'))
                if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $png -PathType Leaf)) {
                    throw "Replay failed for $rdc (exit $LASTEXITCODE)."
                }
                $passed++
            } catch {
                $failures += "$exeName replay failed for $rdc : $_"
                Write-Warning $failures[-1]
            }
        }
    }
    Write-Host "Requested $($executables.Count * $CaptureCount), captured $($captures.Count), replayed $passed, failures $($failures.Count). Logs in $captureDir"
    if ($failures.Count) { throw ($failures -join [Environment]::NewLine) }
} finally {
    $env:PATH = $oldPath
    Stop-Transcript | Out-Null
}
