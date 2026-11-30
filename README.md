# BgBlur

Background blur (lens bokeh) effect for **Premiere Pro 2023 (v23.x) on Windows**. Finds the person with an AI
matting model (RVM), keeps them sharp and blurs the background. Runs on the GPU (DirectML) or the CPU.

## Requirements
- Windows 10/11 x64, Premiere Pro 2023 (uses Premiere's own ONNX Runtime 1.13)
- Visual Studio 2022 with **Desktop development with C++**
- [After Effects SDK](https://developer.adobe.com/after-effects/) (extracted)
- ONNX Runtime **1.13.1** headers: NuGet package `Microsoft.ML.OnnxRuntime` 1.13.1, folder `build/native/include`
- Python 3.12

## Build
1. In `BgBlur.vcxproj`, set `AE_SDK_ROOT` (the SDK's `Examples` folder) and `ORT_INCLUDE` (the 1.13.1 headers).
2. Download `rvm_mobilenetv3_fp32.onnx` into `models\` (see [models/README.md](models/README.md)).
3. Create the Python environment, then build:
   ```powershell
   python -m venv build\pyenv
   build\pyenv\Scripts\pip install onnx==1.17.0 numpy==1.26.4
   powershell -ExecutionPolicy Bypass -File build.ps1
   ```

## Install
1. Close Premiere.
2. In PowerShell **as administrator**: `powershell -ExecutionPolicy Bypass -File deploy.ps1`
   (copies `BgBlur.aex` and the `BgBlur\` model folder to `C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\`).
3. Start Premiere holding **Shift** (rescans plugins). The effect is under **Video Effects > BgBlur**.

The first frame after installing can pause for up to a minute while the GPU driver prepares (once only).
Log: `%TEMP%\bgblur.log`.

## License note
The RVM model is GPL-3.0 ([RobustVideoMatting](https://github.com/PeterL1n/RobustVideoMatting)); it is not
included in this repository.
