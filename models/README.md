# Model files (not stored in git)

## 1. Download the original RVM model

- `rvm_mobilenetv3_fp32.onnx` (14,975,696 bytes,
  SHA256 `88D4531297118F595BF2FD60F6F566AEC2E559393802D1F436C380F0CBBD2828`)
- Download: https://github.com/PeterL1n/RobustVideoMatting/releases (release v1.0.0, asset `rvm_mobilenetv3_fp32.onnx`)
- License: GPL-3.0 (see the RobustVideoMatting repository)

## 2. The plugin's model is generated from it

`rvm_mobilenetv3_bgblur.onnx` is made by `tools\rvm_dml.py` so that Premiere 2023's DirectML (Intel GPU) can run it:
the input shrink is done by BgBlur, the decoder's Resize nodes become ConvTranspose (exactly equivalent), and RVM's
edge refiner is removed (BgBlur's guided upscale does that). `build.ps1` generates it automatically if missing; it
needs a Python environment in `build\pyenv`:

    python -m venv build\pyenv
    build\pyenv\Scripts\pip install onnx==1.17.0 numpy==1.26.4

`build.ps1` copies it to `build\Release\BgBlur\`, and `deploy.ps1` installs it next to `BgBlur.aex`. If only the
original file is present in the installed BgBlur folder, the plugin falls back to it (CPU only).
