#Requires -RunAsAdministrator
param(
    [Parameter(Mandatory = $true)]
    [string]$GameExe,
    [string]$RenderDocBinDir = "",
    [int]$MinFrames = 300,
    [int]$WaitFramesTimeoutSec = 90,
    [int]$CaptureTimeoutSec = 90
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$RelDir   = Join-Path $RepoRoot "build\Release"
$DcfCtl   = Join-Path $RelDir "dcf_ctl.exe"
$RdcVerify= Join-Path $RelDir "rdc_verify.exe"
$CapDir   = Join-Path $RepoRoot "captures"

if (-not (Test-Path $GameExe)) { throw "Target game not found: $GameExe" }
if (-not (Test-Path $DcfCtl))  { throw "dcf_ctl.exe not found: $DcfCtl" }
New-Item -ItemType Directory -Force -Path $CapDir | Out-Null

# 1. Verify safety prerequisites
$gpus = Get-CimInstance Win32_VideoController | Where-Object { $_.Status -eq "OK" }
$nonNvGpus = $gpus | Where-Object { $_.Name -notmatch "NVIDIA" }
if (-not $nonNvGpus) {
    throw "No active non-NVIDIA iGPU detected; refusing to run automated live test."
}
$bootTask = Get-ScheduledTask -TaskName "DCF_BootRestoreUMD" -ErrorAction SilentlyContinue
if (-not $bootTask -or $bootTask.State -ne "Ready") {
    Write-Warning "DCF_BootRestoreUMD scheduled task is not Ready (state=$($bootTask.State))."
}

# 2. Backup & set Windows MSHybrid GPU preference for target exe -> High Performance NVIDIA (GpuPreference=2;)
$exeBasename = Split-Path -Leaf $GameExe
$exeStem     = [System.IO.Path]::GetFileNameWithoutExtension($exeBasename)
$gpuPrefKey = "HKCU:\Software\Microsoft\DirectX\UserGpuPreferences"
if (-not (Test-Path $gpuPrefKey)) {
    New-Item -Path $gpuPrefKey -Force | Out-Null
}
$hadPrevPref = $false
$prevPrefVal = $null
$props = Get-ItemProperty -Path $gpuPrefKey -ErrorAction SilentlyContinue
if ($props -and ($props.PSObject.Properties.Name -contains $GameExe)) {
    $hadPrevPref = $true
    $prevPrefVal = $props.$GameExe
}
Set-ItemProperty -Path $gpuPrefKey -Name $GameExe -Value "GpuPreference=2;" -Type String
Write-Host "Temporarily set UserGpuPreferences -> GpuPreference=2; for $GameExe" -ForegroundColor Cyan

$daemonOut = Join-Path $CapDir "${exeStem}_daemon_out.log"
$daemonErr = Join-Path $CapDir "${exeStem}_daemon_err.log"
Remove-Item $daemonOut,$daemonErr -ErrorAction SilentlyContinue

$daemonProc  = $null
$gameProc    = $null
$capturedRdc = $null

try {
    # 3. Start dcf_ctl daemon (Whitelist = target game exe only)
    $daemonProc = Start-Process -FilePath $DcfCtl `
        -ArgumentList @("daemon", "--mode", "whitelist", "--allow", $exeBasename, "--out", $CapDir, "--log", "2") `
        -RedirectStandardOutput $daemonOut -RedirectStandardError $daemonErr -PassThru -WindowStyle Hidden

    $daemonReady = $false
    for ($i = 0; $i -lt 40; $i++) {
        Start-Sleep -Milliseconds 100
        $null = & $DcfCtl status 2>$null
        if ($LASTEXITCODE -eq 0) { $daemonReady = $true; break }
    }
    if (-not $daemonReady) { throw "dcf_ctl daemon failed to initialize." }

    # 4. Enable Slot[2] D3D11 single nvldumdx.dll
    & (Join-Path $PSScriptRoot "enable_proxy.ps1")

    # 5. Launch target executable
    $gameDir = Split-Path -Parent $GameExe
    Write-Host "Launching $GameExe ..." -ForegroundColor Cyan
    $gameProc = Start-Process -FilePath $GameExe -WorkingDirectory $gameDir -PassThru
    $pidStr = [string]$gameProc.Id
    Write-Host "$exeBasename started (PID=$pidStr)"

    # 6. Wait for D3D11 attach + stable frames (>= MinFrames)
    $attached = $false
    $deadline = (Get-Date).AddSeconds($WaitFramesTimeoutSec)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 500
        if ($gameProc.HasExited) {
            throw "$exeBasename exited prematurely (exitCode=$($gameProc.ExitCode))"
        }
        $listOut = & $DcfCtl list
        $line = $listOut | Where-Object { $_ -match "^\s*$pidStr\s+" }
        if ($line) {
            Write-Host "  [list] $line"
            if ($line -match "^\s*$pidStr\s+\S+\s+\S+\s+(\d+)\s+" -and ([int]$Matches[1] -ge $MinFrames)) {
                $attached = $true
                break
            }
        }
    }
    if (-not $attached) {
        Write-Host "Final dcf_ctl list:"
        & $DcfCtl list
        throw "$exeBasename did not attach and reach $MinFrames D3D11 frames within ${WaitFramesTimeoutSec}s."
    }

    # 7. Inspect live process modules -> assert ZERO extra DLLs
    $gameProc.Refresh()
    $mods = @($gameProc.Modules | ForEach-Object { $_.FileName })
    $nvldMods = @($mods | Where-Object { $_ -imatch "\\nvldumdx\.dll$" })
    $nvwgfMods = @($mods | Where-Object { $_ -imatch "\\nvwgf2umx\.dll$" })
    $repoMods = @($mods | Where-Object { $_ -like "$RepoRoot*" })

    Write-Host "Live Module Audit (total=$($mods.Count)):" -ForegroundColor Green
    Write-Host "  nvldumdx.dll  ($($nvldMods.Count)): $($nvldMods -join '; ')"
    Write-Host "  nvwgf2umx.dll ($($nvwgfMods.Count)): $($nvwgfMods -join '; ')"
    Write-Host "  repo modules  ($($repoMods.Count)): $($repoMods -join '; ')"

    $expectedDll = Join-Path $RelDir "nvldumdx.dll"
    if ($nvldMods.Count -ne 1 -or $nvldMods[0] -ne $expectedDll) {
        throw "Module invariant failed for nvldumdx.dll: $($nvldMods -join '; ')"
    }
    if ($nvwgfMods.Count -ne 1 -or $nvwgfMods[0] -notmatch "DriverStore") {
        throw "Module invariant failed for nvwgf2umx.dll: $($nvwgfMods -join '; ')"
    }
    if ($repoMods.Count -ne 1 -or $repoMods[0] -ne $expectedDll) {
        throw "Extra repo DLLs detected in ${exeBasename}: $($repoMods -join '; ')"
    }

    # 8. Trigger live frame capture
    Write-Host "Triggering capture on PID $pidStr ..." -ForegroundColor Cyan
    & $DcfCtl capture --pid $gameProc.Id
    if ($LASTEXITCODE -ne 0) { throw "dcf_ctl capture command failed." }

    $capDeadline = (Get-Date).AddSeconds($CaptureTimeoutSec)
    while ((Get-Date) -lt $capDeadline) {
        Start-Sleep -Milliseconds 250
        if ($gameProc.HasExited) {
            throw "$exeBasename exited during capture (exitCode=$($gameProc.ExitCode))"
        }
        $listOut = & $DcfCtl list
        $line = $listOut | Where-Object { $_ -match "^\s*$pidStr\s+" }
        if ($line -match "^\s*$pidStr\s+\S+\s+Idle\s+\d+\s+(\d+)\s+(.+\.rdc)\s*$") {
            if ([int]$Matches[1] -ge 1) {
                $capturedRdc = $Matches[2].Trim()
                break
            }
        } elseif ($line -match "^\s*$pidStr\s+\S+\s+Error\s+") {
            throw "Capture state entered Error: $line"
        }
    }

    if (-not $capturedRdc -or -not (Test-Path $capturedRdc)) {
        Write-Host "Final dcf_ctl list:"
        & $DcfCtl list
        throw "Capture did not complete within ${CaptureTimeoutSec}s."
    }

    Write-Host "Captured $exeBasename frame: $capturedRdc ($((Get-Item $capturedRdc).Length) bytes)" -ForegroundColor Green
}
finally {
    Write-Host "Cleaning up processes and restoring factory UMD..." -ForegroundColor Yellow
    if ($gameProc -and -not $gameProc.HasExited) {
        Stop-Process -Id $gameProc.Id -Force -ErrorAction SilentlyContinue
    }
    $gameDir = Split-Path -Parent $GameExe
    Get-Process -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -and $_.Path.StartsWith($gameDir, [System.StringComparison]::OrdinalIgnoreCase) } |
        Stop-Process -Force -ErrorAction SilentlyContinue

    & (Join-Path $PSScriptRoot "disable_proxy.ps1")

    if ($daemonProc -and -not $daemonProc.HasExited) {
        Stop-Process -Id $daemonProc.Id -Force -ErrorAction SilentlyContinue
    }

    if ($hadPrevPref) {
        Set-ItemProperty -Path $gpuPrefKey -Name $GameExe -Value $prevPrefVal -Type String
    } else {
        Remove-ItemProperty -Path $gpuPrefKey -Name $GameExe -ErrorAction SilentlyContinue
    }

    # Verify factory registry restoration
    $backup = Get-Content (Join-Path $RepoRoot "backups\orig_umd.json") -Raw | ConvertFrom-Json
    $curReg = @((Get-ItemProperty -Path $backup.PSPath -Name "UserModeDriverName").UserModeDriverName)
    for ($i = 0; $i -lt $backup.UserModeDriverName.Count; $i++) {
        if ($curReg[$i] -ne $backup.UserModeDriverName[$i]) {
            Write-Error "CRITICAL: Registry slot [$i] mismatch after disable_proxy.ps1!"
        }
    }
    Write-Host "Verified factory UserModeDriverName restored cleanly." -ForegroundColor Green
}

Write-Host "=== Daemon Sink Log ===" -ForegroundColor Cyan
if (Test-Path $daemonOut) { Get-Content $daemonOut }
if (Test-Path $daemonErr) { Get-Content $daemonErr }

# 9. Optional replay verification via RenderDoc (now running on restored factory driver!)
if ($capturedRdc) {
    if ([string]::IsNullOrWhiteSpace($RenderDocBinDir)) {
        if (-not [string]::IsNullOrWhiteSpace($env:RENDERDOC_DIR)) {
            $RenderDocBinDir = $env:RENDERDOC_DIR
        } elseif (Test-Path (Join-Path $env:ProgramFiles "RenderDoc")) {
            $RenderDocBinDir = Join-Path $env:ProgramFiles "RenderDoc"
        }
    }
    if (Test-Path $RdcVerify) {
        if (-not [string]::IsNullOrWhiteSpace($RenderDocBinDir)) {
            $env:PATH = "$RenderDocBinDir;$env:PATH"
        }
        $pngPath = [System.IO.Path]::ChangeExtension($capturedRdc, ".png")
        Write-Host "=== Replaying $capturedRdc via rdc_verify.exe ===" -ForegroundColor Cyan
        & $RdcVerify $capturedRdc --save-png $pngPath
        if ($LASTEXITCODE -ne 0) {
            throw "rdc_verify.exe failed on $capturedRdc (exit=$LASTEXITCODE)"
        }
        Write-Host "=== LIVE CAPTURE & REPLAY VERIFICATION PASSED ===" -ForegroundColor Green
    } else {
        Write-Host "rdc_verify.exe not built (optional); open '$capturedRdc' in RenderDoc (qrenderdoc.exe) to inspect." -ForegroundColor Yellow
    }
}
