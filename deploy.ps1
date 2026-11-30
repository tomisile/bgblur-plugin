# deploy.ps1 - copies BgBlur into Premiere's shared plug-in folder (MediaCore).
# Usage: close Premiere, open PowerShell with "Run as administrator", then:
#   & "C:\Users\HP\Documents\Projects\bgblurplugin\deploy.ps1"
$ErrorActionPreference = "Stop"

$mediaCore = "C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore"
$root = $PSScriptRoot
$aex = Join-Path $root "build\Release\BgBlur.aex"
$extras = Join-Path $root "build\Release\BgBlur"   # the .onnx model (ONNX Runtime itself comes with Premiere)

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { throw "Please run this from a PowerShell window opened with 'Run as administrator'." }
if (-not (Test-Path $aex)) { throw "Not built yet: $aex  (run build.ps1 first)" }
if (Get-Process -Name "Adobe Premiere Pro", "Adobe Media Encoder" -ErrorAction SilentlyContinue) {
    throw "Premiere Pro or Media Encoder is running. Close it first (Windows locks the plugin file while it is loaded)."
}

Copy-Item $aex $mediaCore -Force
Write-Host "Copied BgBlur.aex -> $mediaCore"

if (Test-Path $extras) {
    $dest = Join-Path $mediaCore "BgBlur"
    New-Item -ItemType Directory -Force $dest | Out-Null
    Copy-Item (Join-Path $extras "*") $dest -Recurse -Force   # copy the contents, so it never nests BgBlur\BgBlur
    Write-Host "Copied BgBlur\ folder contents -> $dest"
    Get-ChildItem $dest | ForEach-Object { Write-Host ("   {0}  ({1:N1} MB)" -f $_.Name, ($_.Length / 1MB)) }
}

Write-Host "Done. Start Premiere and search the Effects panel for 'BgBlur'." -ForegroundColor Green
Write-Host "If it does not appear: start Premiere while holding Shift to rescan plug-ins."
