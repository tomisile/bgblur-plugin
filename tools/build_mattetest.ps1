# build_mattetest.ps1 - builds tools\mattetest.cpp together with the plugin's own source files into build\tools.
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$t = Join-Path $root "build\tools"
$src = Join-Path $root "src"
New-Item -ItemType Directory -Force $t, (Join-Path $t "BgBlur") | Out-Null
Copy-Item (Join-Path $root "models\rvm_mobilenetv3_fp32.onnx") (Join-Path $t "BgBlur") -Force
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
cmd /c "`"$vs\Common7\Tools\VsDevCmd.bat`" -arch=x64 -host_arch=x64 >nul 2>nul && cd /d `"$t`" && cl /nologo /std:c++17 /O2 /EHsc /MT /arch:AVX2 /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /I `"$src`" /I C:\Users\HP\Documents\Projects\deps\onnxruntime-1.13-headers\include `"$root\tools\mattetest.cpp`" `"$src\Composite.cpp`" `"$src\Matting.cpp`" `"$src\ImageOps.cpp`" /Fe:mattetest.exe >build.log"
if ($LASTEXITCODE -ne 0) { Get-Content (Join-Path $t "build.log") | Select-String "error" | Select-Object -First 10; throw "mattetest build failed" }
