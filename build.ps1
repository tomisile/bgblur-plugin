# build.ps1 - builds BgBlur.aex (Release x64) into build\Release\
# Usage (normal PowerShell, no admin needed):   .\build.ps1
$ErrorActionPreference = "Stop"

$root = $PSScriptRoot
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & "$vswhere" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Visual Studio with the C++ workload was not found." }

$devCmd = Join-Path $vs "Common7\Tools\VsDevCmd.bat"
$proj = Join-Path $root "BgBlur.vcxproj"

# The plugin ships the DirectML-ready model, made from the original RVM model by tools\rvm_dml.py.
$model = Join-Path $root "models\rvm_mobilenetv3_bgblur.onnx"
if (-not (Test-Path $model)) {
    $orig = Join-Path $root "models\rvm_mobilenetv3_fp32.onnx"
    $py = Join-Path $root "build\pyenv\Scripts\python.exe"
    if (-not (Test-Path $orig)) { throw "Missing $orig - see models\README.md" }
    if (-not (Test-Path $py)) { throw "Missing $py - create it: python -m venv build\pyenv; build\pyenv\Scripts\pip install onnx==1.17.0 numpy==1.26.4" }
    & $py (Join-Path $root "tools\rvm_dml.py") $orig $model
    if ($LASTEXITCODE -ne 0) { throw "Model conversion failed." }
}

# VsDevCmd sets up the compiler for this one command; its "vswhere.exe is not recognized" line is harmless.
cmd /c "`"$devCmd`" -arch=x64 -host_arch=x64 >nul && msbuild `"$proj`" /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo"
if ($LASTEXITCODE -ne 0) { throw "Build failed (exit code $LASTEXITCODE)." }

$aex = Join-Path $root "build\Release\BgBlur.aex"
Write-Host "Built: $aex" -ForegroundColor Green
