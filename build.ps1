# build.ps1 - builds BgBlur.aex (Release x64) into build\Release\
# Usage (normal PowerShell, no admin needed):   .\build.ps1
$ErrorActionPreference = "Stop"

$root = $PSScriptRoot
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & "$vswhere" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Visual Studio with the C++ workload was not found." }

$devCmd = Join-Path $vs "Common7\Tools\VsDevCmd.bat"
$proj = Join-Path $root "BgBlur.vcxproj"

# VsDevCmd sets up the compiler for this one command; its "vswhere.exe is not recognized" line is harmless.
cmd /c "`"$devCmd`" -arch=x64 -host_arch=x64 >nul && msbuild `"$proj`" /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo"
if ($LASTEXITCODE -ne 0) { throw "Build failed (exit code $LASTEXITCODE)." }

$aex = Join-Path $root "build\Release\BgBlur.aex"
Write-Host "Built: $aex" -ForegroundColor Green
