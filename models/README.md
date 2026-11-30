# Model files (not stored in git)

BgBlur needs the Robust Video Matting model in this folder:

- `rvm_mobilenetv3_fp32.onnx` (14,975,696 bytes,
  SHA256 `88D4531297118F595BF2FD60F6F566AEC2E559393802D1F436C380F0CBBD2828`)
- Download: https://github.com/PeterL1n/RobustVideoMatting/releases (release v1.0.0, asset `rvm_mobilenetv3_fp32.onnx`)
- License: GPL-3.0 (see the RobustVideoMatting repository)

`build.ps1` copies it to `build\Release\BgBlur\`, and `deploy.ps1` installs it next to `BgBlur.aex`.
