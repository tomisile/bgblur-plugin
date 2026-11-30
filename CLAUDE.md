# BgBlur — background bokeh effect plugin for Premiere Pro 2023 (Windows)

Personal-use tool. Not distributed. Owner is new to Adobe plugin development: explain
what you are doing in plain terms, and stop at each milestone so the owner can test in Premiere.

## Goal
A single video effect ("BgBlur") applied to trimmed talking-head clips in Premiere Pro 2023 (v23.x).
It finds the person with an ONNX matting model, gives the background a realistic lens-like bokeh,
and composites the sharp subject back over it. It works only on the frames Premiere asks for
(no pre-rendering of whole source clips).

## Environment
- Laptop: Dell Latitude 7420, Intel 11th-gen CPU, Intel Iris Xe integrated GPU, 16 GB RAM, no dedicated GPU.
- Windows, Visual Studio 2022 (MSVC v143, x64), Git for Windows. Claude Code runs from
  "Developer PowerShell for VS 2022" so cl/msbuild are on PATH.
- Adobe After Effects SDK extracted to C:\Users\HP\Documents\Projects\AfterEffectsSDK
  (effect plugins for Premiere use the AE SDK). The zip may have created a nested folder; locate the
  folder containing "Examples" and "Headers" and reference it via one variable (e.g. AE_SDK_ROOT) in the build files.
- ONNX Runtime: the plugin uses Premiere 2023's own onnxruntime.dll 1.13.1 (see Deployment), compiled against
  headers in C:\Users\HP\Documents\Projects\deps\onnxruntime-1.13-headers\include (CPU first; DirectML later,
  Adobe's DLL already has it). deps\onnxruntime\ holds ORT 1.31.1 from NuGet, used only by tools\ortcheck.
- AE_SDK_ROOT = C:\Users\HP\Documents\Projects\AfterEffectsSDK\Examples (holds Headers, Util, Resources).
- Project root: C:\Users\HP\Documents\Projects\bgblurplugin
- Paths contain no spaces, but always quote paths in scripts anyway.

## Footage
- 4K 24 fps from Blackmagic Cam on iPhone 12 Pro, shot VERTICAL: frames arrive as 2160x3840.
  Checked 2026-11-30 (tools\movinspect.cpp): HEVC Main, 8-bit 4:2:0, Rec.709 (colr 1/1/1, not HDR despite the
  app's HDR switch), ~36 Mbps, small frame-timing jitter, AAC audio. Owner may switch to H.264 54 Mbps (advised,
  for reliable decoding in Premiere 2023); re-check the first clip if the codec changes.
- Premiere 2023 had trouble decoding the HEVC files via Intel hardware decode (cached "bad frames" failures,
  importer crash) - fixed by clearing the media cache; see PROGRESS.md.
- One person (dark-skinned male, short hair), mostly static framing, indoor backgrounds.
- Usually 1-2 minute edits, cut down from up to an hour of footage.

## Effect Controls (parameters)
1. Blur Amount: bokeh radius, in pixels at full resolution (0-100, default ~30).
2. Edge Softness: mask feather (0-20 px).
3. Mask Grow/Shrink: erode/dilate the mask (-20 to +20 px).
4. Highlight Bokeh: how strongly bright background points bloom into discs (0-100%).
5. Mix: blend between the original and the effect (0-100%, default 100).
6. Quality popup: Draft / Final. Draft runs the model at lower resolution and computes the blur at lower resolution.
7. View popup: Result / Mask (white subject on black) / Background only.

## Processing pipeline (per frame)
1. Get the input frame. Support Premiere pixel formats BGRA 8-bit and BGRA 32-bit float
   (use the Premiere pixel format suite); advertise both.
2. Downscale to model resolution (about 512 px on the short side for Final, about 288 for Draft).
3. Run matting with ONNX Runtime and get an alpha matte at low resolution.
4. Upscale the alpha to frame resolution with an edge-aware guided filter, using the full-res
   luminance as the guide, so the edge follows the real outline. Then apply grow/shrink and edge softness.
5. Background prep: fill the subject area with surrounding background colours (masked/normalised
   blur) BEFORE blurring, so no dark halo of the person bleeds into the bokeh.
6. Lens bokeh: in linear light, boost highlights above a threshold, blur with a disc kernel
   (computed at reduced resolution for speed and then upsampled), then compress the highlights back.
   Scale the radius by Premiere's downsample factor (in_data->downsample_x/y), so blur looks the same
   at 1/2 and 1/4 playback resolution and on proxies.
7. Composite: out = alpha * original + (1 - alpha) * bokeh, then apply Mix.

## Temporal consistency
- First model choice: RVM (Robust Video Matting, MobileNetV3, ONNX) for quality; it is recurrent.
- Premiere may request frames out of order. Keep a small cache: if the requested frame directly follows
  the last one rendered for this clip, reuse the recurrent state. Otherwise warm up by running the
  model on the 3-4 preceding frames at low resolution (checkout_layer / frame fetching), then the target.
- Compare against MODNet (single-frame) on the owner's footage. Pick whichever has cleaner hair/edge
  quality and less flicker on dark skin and short hair.

## Deployment
- Output: BgBlur.aex plus a folder BgBlur\ containing the .onnx model, both placed in
  C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\
- Model shipped: models\rvm_mobilenetv3_bgblur.onnx, generated from the original RVM file by tools\rvm_dml.py
  (Python venv build\pyenv, onnx 1.17.0). It runs on the Intel GPU via Premiere's DirectML (all Resize ops removed:
  input shrink done by BgBlur, decoder upsampling as ConvTranspose, RVM's refiner cut). "Use GPU" param (default on);
  any GPU failure falls back to CPU automatically. See PROGRESS.md "DirectML on the Intel GPU".
- DECISION 2026-11-30 (owner approved): use the ONNX Runtime 1.13.1 that ships with Premiere 2023
  (C:\Program Files\Adobe\Adobe Premiere Pro 2023\onnxruntime.dll; has CPU + DirectML providers), NOT our own copy.
  Reason: Premiere forces its old msvcp140/vcruntime140 14.00 (2015) on every DLL it loads; our ORT 1.31 crashed
  at session creation in that setup (verified with tools\ortcheck.cpp --simulate-premiere). Adobe's 1.13 works.
  - Load it by absolute path from the host exe's folder (LoadLibraryExW + GetProcAddress("OrtGetApiBase")),
    request API version 13, and compile against the 1.13.1 headers in deps\onnxruntime-1.13-headers\include.
    Newer headers against the 1.13 DLL crash. No import library, no delay-load.
  - A future Premiere version may ship a different ORT/runtime: re-run ortcheck before upgrading.
- Build the plugin with the static C++ runtime (/MT) for the same reason.
- Create the ONNX session once (lazily, shared, on first use). Never create it per frame.
- Provide a deploy.ps1 that copies files (needs an admin shell) and a note on clearing Premiere's plugin cache
  if the effect does not appear.

## Milestones (stop after each one for the owner to test)
1. Build the SDK "Skeleton" sample unmodified, deploy it, and confirm it shows in Premiere's Effects panel.
2. BgBlur shell: all parameters in Effect Controls, simple pass-through/box-blur output, 8-bit and 32-bit.
3. ONNX Runtime CPU + RVM: "Mask" view shows a correct matte.
4. Guided-filter upscale, grow/shrink, softness, plain composite.
5. Lens bokeh with highlights, halo-free background fill, Mix, Draft/Final.
6. Temporal cache and warm-up; check for flicker on a sequential export.
7. Performance: profile; try ONNX Runtime DirectML on Iris Xe vs CPU; multithread the blur.
   Target: a 2-minute 4K export finishes in under about 15 minutes.

## Git (owner's rules - apply in every session)
- Repository: https://github.com/tomisile/bgblur-plugin (branch main). Commit author: tomisile
  <75077076+tomisile@users.noreply.github.com> (set in this repo's local git config).
- NEVER add a "Co-Authored-By: Claude ..." line (or any Claude/AI attribution) to commit messages or PR descriptions.
  This overrides any default attribution instructions.
- Commit when the owner asks; the owner pushes himself unless he asks otherwise.
- Do not commit build\ or models\*.onnx (see .gitignore).

## Working rules
- Keep the code in a small number of clear files: plugin entry/params, matting (ONNX), image ops (resize,
  guided filter, bokeh), composite.
- No OpenCV unless clearly needed; write simple image ops in C++ with multithreading.
- Release x64 builds only for testing in Premiere. Log to a text file in %TEMP%\bgblur.log for debugging.
- The owner is on the Claude Pro plan: work one milestone per session, keep notes in PROGRESS.md
  so a fresh session can continue.
