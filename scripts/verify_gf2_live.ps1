#Requires -RunAsAdministrator
# Preserve the existing D3D11 entry point, including optional replay verification.
param(
    [Parameter(Mandatory = $true)][string]$GameExe,
    [string]$RenderDocBinDir = "",
    [int]$MinFrames = 300,
    [int]$WaitFramesTimeoutSec = 90,
    [int]$CaptureTimeoutSec = 90
)
$ErrorActionPreference = "Stop"
$binDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'build\Release'
$captureOnly = !(Test-Path -LiteralPath (Join-Path $binDir 'rdc_verify.exe') -PathType Leaf)
$options = @{
    GameExe = $GameExe; RenderDocBinDir = $RenderDocBinDir; Api = 'D3D11'
    MinFrames = $MinFrames; WaitFramesTimeoutSec = $WaitFramesTimeoutSec
    CaptureTimeoutSec = $CaptureTimeoutSec; CaptureOnly = $captureOnly
}
& (Join-Path $PSScriptRoot 'verify_live.ps1') @options
