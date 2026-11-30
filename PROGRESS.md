# BgBlur progress

## Milestone 1 — build and deploy the SDK Skeleton sample (DONE 2026-11-29: owner confirmed Skeleton appears in Premiere under Video Effects > Sample Plug-ins)

Facts found (2026-11-29):
- AE_SDK_ROOT = C:\Users\HP\Documents\Projects\AfterEffectsSDK (no nested folder; Headers is at Examples\Headers)
- Skeleton project: %AE_SDK_ROOT%\Examples\Template\Skeleton\Win\Skeleton.vcxproj (toolset v143)
- The project writes its .aex to $(AE_PLUGIN_BUILD_DIR); we pass it on the msbuild command line
  as C:\Users\HP\Documents\Projects\bgblurplugin\build\Skeleton (SDK files left unmodified).
- MediaCore folder exists: C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore (contains only dummy.txt)
- Premiere Pro 2023 is installed.

Blocker: Visual Studio 2022 Community is installed WITHOUT the C++ workload
(no VC\Tools\MSVC, no Windows 10/11 SDK, Microsoft.Cpp.Default.props missing).
Fix: Visual Studio Installer -> Modify -> tick "Desktop development with C++" -> Modify.

Build command (run in plain PowerShell after the workload is installed):
    $out = "C:\Users\HP\Documents\Projects\bgblurplugin\build\Skeleton"
    $proj = "C:\Users\HP\Documents\Projects\AfterEffectsSDK\Examples\Template\Skeleton\Win\Skeleton.vcxproj"
    cmd /c "`"C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat`" -arch=x64 -host_arch=x64 && msbuild `"$proj`" /p:Configuration=Release /p:Platform=x64 `"/p:AE_PLUGIN_BUILD_DIR=$out`" /m /v:minimal"

Expected output: build\Skeleton\Skeleton.aex

2026-11-29: C++ workload installed; build succeeded -> build\Skeleton\Skeleton.aex (22 KB).
Notes: the "'vswhere.exe' is not recognized" line printed by VsDevCmd is harmless.
Intermediate files go to the SDK's Skeleton\Win\x64\Release folder (SDK sources untouched).

Deployed: Skeleton.aex copied (admin PowerShell) to C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\
This proves the toolchain, SDK, and MediaCore deployment path all work.

## Milestone 2: BgBlur shell (DONE 2026-11-29: owner confirmed effect appears, controls work)

Test results / facts learned:
- Owner's footage is PORTRAIT: frames arrive as 2160x3840 (full) and 540x960 (1/4 preview, downsample=0.250).
  => "short side" for model resolution is the WIDTH.
- Premiere sent only BGRA_4444_8u so far. The 32f path is untested in Premiere (tested offline only).
  Sequence "Maximum Bit Depth" kept reverting to off; owner chose to move on. To test 32f later:
  Export > Video > tick "Render at Maximum Depth", then check the log for BGRA_4444_32f.
- Log file is at C:\Users\HP\AppData\Local\Temp\bgblur.log (Explorer search does not find it; paste
  %TEMP%\bgblur.log into the address bar). Log lines alternate because full-res and 1/4 previews interleave;
  consider logging each unique format/size only once (small change, do in milestone 3).
- ONNX Runtime is NOT yet at C:\Users\HP\Documents\Projects\deps\onnxruntime\ (folder missing) - needed for milestone 3.

Files:
- BgBlur.vcxproj  Release|x64 only. AE_SDK_ROOT defaults to ...\AfterEffectsSDK\Examples (the folder holding
                  Headers/Util/Resources). Output build\Release\BgBlur.aex, objects in build\obj\Release.
- build.ps1       finds VS via vswhere, runs VsDevCmd + msbuild. deploy.ps1: admin, copies .aex (+ BgBlur\ folder later).
- src\BgBlur.h/.cpp   entry point, 7 params, Premiere pixel formats (BGRA_4444_32f preferred, BGRA_4444_8u), render.
- src\ImageOps.h/.cpp SDK-independent image ops: separable running-sum box blur + mix, multithreaded (std::thread).
- src\Log.h           %TEMP%\bgblur.log (GlobalSetup + one line whenever render format/size/downsample changes).
- src\BgBlurPiPL.r    Name "BgBlur", Category "BgBlur", Match name "BGBL BgBlur" (never change), outflags DEEP_COLOR_AWARE.

Gotchas hit:
- Include "SPBasic.h" before "PrSDKAESupport.h" (else SPAPI undefined -> C3646 errors).
- PF_REGISTER_EFFECT_EXT2 assigns to a local variable that must be named `result`.
- CRASH on load ("A low-level exception occurred in: BgBlur (AEVideoFilter:1)", empty log): Premiere 2023 bundles
  msvcp140.dll 14.00.24210 (VS2015) and it gets used by our /MD build from VS 17.14 -> std::mutex crash.
  FIX: static runtime (/MT, RuntimeLibrary=MultiThreaded). BgBlur.aex now depends only on KERNEL32.dll.
  Keep /MT. EffectMain also has an SEH guard that logs "CRASH in cmd N: exception 0x... offset 0x..." to the log.
- Scripts blocked by execution policy -> run with: powershell -ExecutionPolicy Bypass -File <script>

Current behaviour (placeholder until matting exists): whole frame = background.
- Result: box blur, radius = Blur Amount * downsample, then Mix. Background only: blur ignoring Mix.
- Mask: opaque black. Edge Softness / Grow / Highlight / Quality: present but unused.
Verified offline: standalone test of ImageOps (constant image unchanged, impulse energy conserved, mix, huge radius).

Test checklist for owner: effect appears under Video Effects > BgBlur; 7 controls; blur changes with slider;
Mix 0 = original; View popup works; 1/2 and 1/4 playback look same; log shows BGRA_4444_32f vs 8u
(toggle Sequence Settings > Maximum Bit Depth); export works.

## Milestone 3: ONNX Runtime + RVM (DONE 2026-11-30: owner confirmed Mask view in Premiere, Final quality good)

Downloads:
- RVM model: models\rvm_mobilenetv3_fp32.onnx (owner downloaded from PeterL1n/RobustVideoMatting v1.0.0),
  14,975,696 bytes, SHA256 88D4531297118F595BF2FD60F6F566AEC2E559393802D1F436C380F0CBBD2828.
  Inputs src[N,3,H,W], r1i..r4i (start as [1,1,1,1] zeros), downsample_ratio[1]. Outputs fgr, pha, r1o..r4o.
- github.com/microsoft/onnxruntime returned 404 (owner + checked 2026-11-30). Used NuGet instead.
  deps\onnxruntime = Microsoft.ML.OnnxRuntime 1.31.1 (published 2026-10-28; skipped 1.32.0 of 2026-11-13 because it
  coincides with the repo incident). Package signature (Microsoft + NuGet repo) and DLL Authenticode verified.
  deps\onnxruntime-1.13-headers = headers only from Microsoft.ML.OnnxRuntime 1.13.1 (2022), signature verified.

KEY FINDING (tools\ortcheck.cpp, build\tools\ortcheck*.exe; --simulate-premiere preloads Premiere's DLLs):
- Premiere 2023 ships its own onnxruntime.dll 1.13.1 (has DmlExecutionProvider + CPU) and msvcp140/vcruntime140 14.00 (2015).
- Loading OUR ORT by full path works side-by-side with Adobe's (no name clash) BUT it binds to Premiere's old
  msvcp140/vcruntime140 and crashes (0xC0000005) at Env/Session creation. Our ORT 1.31 is NOT usable in-process.
- Adobe's ORT 1.13 + 1.13 headers runs RVM fine in the simulated Premiere process (same outputs as 1.31).
  CPU, 512x912 input: ~530 ms at downsample_ratio 1.0, ~140 ms at 0.5. (1.31 outside Premiere: ~340 / ~120 ms.)
- Using 1.31 headers against the 1.13 DLL crashes in Run (0xC0000409): headers must match the DLL's API version.

Implemented (2026-11-30), built OK, waiting for owner test in Premiere:
- src\Matting.h/.cpp: loads Premiere's onnxruntime.dll by full path (host exe folder; env var BGBLUR_ORT_DIR
  overrides, for test tools only), GetApi(13), one shared Env+Session created lazily on first Mask render and
  intentionally never freed (safe shutdown). Runs serialised by a mutex; intra-op threads = cores/2 (4).
  Model path: <folder of BgBlur.aex>\BgBlur\rvm_mobilenetv3_fp32.onnx. Load attempted once; failure is logged.
- Mask view: frame -> block-average to short side 512 (Final) / 288 (Draft), multiple of 4 -> RVM with
  downsample_ratio = min(1, 256/short) (Final 0.5) -> Final runs the frame twice feeding back RVM's memory,
  Draft once -> bilinear upscale -> grey matte. SOLID RED frame = model could not run (see log).
  Result / Background only unchanged (box blur, model not run).
- vcxproj: ORT_INCLUDE property, CopyModel target -> build\Release\BgBlur\model. deploy.ps1 copies folder contents.
- Log: render formats now logged once per unique combination; Matting logs frames 1-5 then every 50th with ms.
- tools\mattetest.cpp: plugin's Matting+ImageOps with Premiere DLLs preloaded. 2160x3840 frame, Final:
  resize 7 ms, model ~175-330 ms, mask upscale 30 ms. (Synthetic frame -> alpha 0, as expected: no person.)

Owner test 2026-11-30 (screenshots C:\Users\HP\Pictures\Screenshots\bgbluroriginal.png / bgblurmask.png):
- Works in Premiere: ORT 1.13.1 loaded, model loaded 145 ms, 350+ frames, no errors. Quality was DRAFT
  (288x512, ratio 0.889, 1 run): 78-168 ms per frame.
- Footage: owner in dark navy shirt, dark mic on boom arm IN FRONT of him (lower centre), black chair back behind
  right shoulder, plant + orange panel + warm wall in background, desk lower left.
- Matte: head/face/ears/hand clean; background solid black. Problems: (1) hole (black/grey) in the mic body;
  (2) grey noise lower-left desk area; (3) chair back right of shoulder partly grey/white; (4) soft blobby edges
  (expected at Draft + bilinear; M4 guided filter).
  Ideas for M4: fill holes enclosed by the subject (mic) - e.g. flood-fill background from frame border at low res.
- Log location confusion: Explorer search does not cover %TEMP%. Tell owner: Win+R -> %TEMP%\bgblur.log.
- NEXT: owner to screenshot Quality=Final mask (bgblurmask-final). If OK -> M3 done -> M4.

Final quality test 2026-11-30 (bgblurmask-final.png; 512x912, ratio 0.5, 2 runs, ~178 ms/frame):
- Clearly better than Draft: mic hole shrank to one small grey blob near the top of the mic; lower-left noise
  reduced to the bottom-left corner (desk); chair beside right shoulder mostly clean (a few grey specks);
  outline smoother. Remaining for M4: fill enclosed holes (mic blob), clean small specks, guided-filter edges.
- Milestone 3 DONE. NEXT: Milestone 4.

## Milestone 4: guided upscale, grow/shrink, softness, composite (DONE 2026-11-30: owner says "right on track")

Code:
- src\Composite.h/.cpp: RenderBgBlur() = per-frame pipeline. Model (as M3) -> CleanupMatte (low res) ->
  GuidedUpsample to full res -> Grow/Shrink (square max/min filter, px*scale) -> Edge Softness (2 box blurs,
  radius soft/2 * scale) -> view: Mask = grey matte; Result = BlurComposite(weight = mix*(1-alpha));
  Background only = blur, no model. Model failure -> solid red. Logs stage timings (frames 1-5, every 50th).
- src\ImageOps: BlurComposite (replaces BoxBlurMix; per-pixel weight), BoxBlurGray, Max/MinFilterGray
  (monotonic-deque rows + blocked transpose), CleanupMatte, GuidedUpsample, WriteGrayView.
  CleanupMatte (low-res px): drop fg blobs < 0.1% of frame; fill enclosed bg holes < 2% of frame (mic);
  zero alpha > 6 px from the 0.5-contour (haze); alpha=1 > 3 px inside the contour (solid core).
  GuidedUpsample: fast guided filter on luminance, r=2 low-res px, eps=1e-3 (tuning knobs).
- BgBlur.cpp Render just fills RenderSettings and calls RenderBgBlur; guards input/output size mismatch.

Tests (tools\mattetest.cpp, build\tools): filter checks vs brute force all pass (max/min/box r=1,3,7,60;
CleanupMatte hole/speck/haze/core/soft-edge). Real frame = owner's screenshot (401x723, has Premiere guide-grid
lines -> --degrid paints them out; the guided filter snapped to them before) enlarged to 2160x3840:
  model ~250-370 ms, cleanup+upscale ~85 ms, grow+soft ~45 ms, composite ~100 ms => ~0.45-0.5 s/frame (Final).
  Result looks right: mic/hand/earbuds sharp, background blurred, outline follows head. Visible: faint dark halo
  around head from the box blur including the person (fix in M5: halo-free background fill).
- tools\imgconv.ps1 converts PNG<->PPM (with optional resize) for these tests.
- Perf note: 2-min 4K (2880 frames) at ~0.5 s = ~24 min; M7 must bring it under ~15 min.

Owner test 2026-11-30 (screenshot bgblur-milestone4-Result.png, Blur Amount 12, Final, Result):
- Mask "okay for now"; Result looks right. ONE ISSUE: the silver part of the mic arm (bottom-left, runs to the
  frame edge) is blurred - RVM calls it background, and hole-filling cannot catch it because it touches the
  frame border. Not fixed yet. Idea to offer owner: a "Protect Bottom" control (keep the lowest N% of the frame
  sharp; desk/mic arm are in front of the subject anyway), or a feathered region. Ask before adding params.
- Owner feedback on controls: Grow/Shrink not needed (edge near perfect). Edge Softness: little visible
  difference at normal zoom (default 4 kept). Mix: not useful to owner (prefers Blur Amount) - keep for now,
  could hide/remove later if owner wants. Highlight Bokeh: no effect yet (expected, M5).
- PERF FINDING (log, real Premiere, 540x960 1/4-res preview): model 210-590 ms, cleanup+upscale 285-470 ms
  (vs ~85 ms in the standalone test!), total 0.65-1.2 s/frame. Likely CPU oversubscription: Premiere renders
  several frames at once, each ParallelFor spawns up to 16 new std::threads, ORT uses 4 more, and
  LabelRegions is single-threaded. M7: use a persistent thread pool, cap total threads, profile cleanup.
- NEXT: Milestone 5 (lens bokeh with highlights, halo-free background fill, Mix, Draft/Final).

## Milestone 5: lens bokeh, halo-free fill, Highlight Bokeh, Draft/Final, Protect Bottom (DONE 2026-11-30: owner "everything looks good")

Plugin version is now 1.1.0 (PiPL 557057). New param "Protect Bottom" (0-50 %, default 0, DISK_ID 8) appended
LAST so existing clips keep their settings; fades in over 4% of frame height (kProtectFade in Composite.cpp).
Pipeline (Composite.cpp): ComputeMatte (as M4) -> ComputeBokeh at work res -> CompositeBokeh at full res.
- Work res: short side <= 1080 (Final) / 540 (Draft), further reduced so the disc radius <= 24 / 12 work px.
- ResizeToPlanarLinear (gamma 2.2 -> linear via LUTs; toGamma LUT indexed by sqrt for accurate darks).
- Fill weight = 1 - dilate(alpha at work res, ~12 full-res px); < 0.05 -> 0. PushPullFill (pyramid) paints the
  person out. Protect Bottom is NOT used for the fill, only for the composite alpha.
- LensBlur: highlight gain 1 + H*8*smoothstep(0.45..1 linear luminance); anti-aliased disc via per-row prefix
  sums; exact inverse of the gain afterwards (bisection). LinearToGamma. CompositeBokeh enlarges bilinearly.
- Views: Mask = matte incl. Protect Bottom; Background only = filled bokeh (now needs the model); Result.
- BlurComposite (box blur) removed.
Tests: mattetest filter checks incl. push-pull, flat-image invariance, disc energy/roundness, highlight
(bright 3x3 spot after r=8 blur: 0.061 without vs 0.396 with Highlight 100%), gamma round trip, protect bottom.
Bugs found by tests and fixed: disc missing its top/bottom tip pixels; gamma LUT error near black (1.4/255).
Real 4K frame: no dark halo around head. Background-only shows faint earbud glow (earbuds sit on the matte edge)
- acceptable, mention if owner sees glints beside ears. Protect Bottom 12% makes the silver mic arm sharp.
Timing 4K Final standalone: model ~280 ms, cleanup+upscale ~115, grow+soft ~50, bokeh ~340-430 ms
=> ~0.7-1.0 s/frame (Draft ~0.5 s). M7 must cut this a lot (thread pool, cheaper bokeh, DirectML).

Owner test 2026-11-30 (screenshot bgblur-milestone6-Result-b20-pb11.png - owner's name says m6 but it is the M5 test):
Blur 20, Protect Bottom 11%, Final: mic arm sharp, no halo, background bokeh looks right. "Everything looks good."
- Protect Bottom will differ per video (mic position changes) - it is a normal per-clip setting and can be
  keyframed in Effect Controls if the mic moves within a clip.
- PERF in real Premiere (1/4-res preview 540x960, Final): 1.1-1.6 s/frame. cleanup+upscale 500-630 ms (!),
  model 300-800 ms, bokeh ~500 ms. The standalone 4K test is faster than Premiere's 1/4-res preview, which
  confirms the thread oversubscription suspicion (M7 #1: persistent pool, cap threads, avoid per-call spawns).
- NEXT: Milestone 6 (temporal cache + warm-up, flicker check on sequential export).

## Milestone 6: temporal memory (DONE 2026-11-30: owner says edges look steady in the export)

Code:
- BgBlur.cpp: SequenceData {magic 'BGBL', version 1, uint64 clipId} per effect instance (SEQUENCE_SETUP /
  RESETUP keeps valid data / SETDOWN disposes / FLATTEN passes through - plain bytes). Out flags now
  DEEP_COLOR_AWARE | WIDE_TIME_INPUT (PiPL 0x02000002). Render: frameIndex = round(current_time/time_step);
  fetchEarlier = PF_CHECKOUT_PARAM of the input at earlier times (same pixel format check), resized.
- Matting.cpp: RunOnce helper (RecState r1..r4); ComputeAlpha (stand-alone, as before) and ComputeAlphaTemporal:
  cache keyed by (clipId, model w, h) -> frameIndex -> {inProgress, state after, alpha, input hash, 16x28 thumb}.
  Same frame + same input hash -> cached alpha (no model). Waits up to 3 s for in-progress frames within 4 back.
  Starts from nearest finished frame within 4 back if thumbnail diff < 0.10 (else treated as a cut);
  otherwise warms up on 3 earlier frames at RVM's internal size with ratio 1 (memory tensors same size).
  First frame of a clip with nothing earlier: Final runs the frame twice (as before). Max 32 entries, LRU.
  Fallback: if the memory is rejected by ORT -> "memory not usable" logged, fresh start for that frame.
- Composite: RenderSettings.temporal/clipId/frameIndex/fetchEarlier -> FrameRequest.
Test (mattetest --temporal, 540x960 simulated clip = owner frame shifted 0-5 px/frame + noise, Final):
  edge flicker 47.8 -> 30.3 levels (-37%), 361 -> 274 ms/frame; re-render same frame 92 ms (cached matte);
  jump with warm-up ~650 ms (Final and Draft, no fallback); 4 threads x 16 frames OK (318 ms/frame).

Owner export test #1 (2026-11-30 10:2x): 10.18 s clip exported in 3 min 9.42 s (~244 frames -> ~0.78 s/frame;
2-min video would be ~37 min). BUT the installed MediaCore\BgBlur.aex was still the 09:17 M5 build (log showed
old "2 run(s)" format, no "SequenceSetup" line; file hash differs from build\Release 10:03). So this is the
M5 BASELINE. Owner asked to redeploy, Shift-start, re-export same range at Final and report time + edge flicker.
Export log details (M5, Premiere, 2160x3840 frames, several render threads at once):
  model 0.6 s, cleanup+upscale 1.2-1.4 s (standalone 0.12 s!), grow+soft 0.27-0.32 s, bokeh 1.5-2.0 s
  (standalone 0.4 s) => per-frame latency 3.5-4.4 s. Some export frames were Draft (Quality toggled?), and at
  10:25 Premiere also sent BGRA_4444_32f 2160x3840 (32-bit path exercised in Premiere for the first time, no errors).
  => M7 #1: thread oversubscription - each ParallelFor spawns up to 16 std::threads per call per render thread.

CRASH 2026-11-30 10:43 (screenshot preprocrash.png), right after the M6 plugin was deployed (log: SequenceSetup x2,
model loaded, frames 1-2 "fresh start", then nothing). Windows event: APPCRASH 0xC0000374 heap corruption in ntdll.
Adobe Sentry dump %TEMP%\Adobe\Premiere Pro\23.0\SentryIO-db\reports\3b6c14b9-....dmp analysed with
tools\dumpscan.cpp (build\tools\dumpscan.exe <dmp> <BgBlur.aex> [--all]; uses dbghelp + our PDB):
  exception 0xC0000005 in ImporterHost.dll+0x838e9; crashing thread stack = Intel OpenCL driver igdrcl64.dll,
  no BgBlur.aex frames. Our render thread 11728 was idle in onnxruntime. Screenshot also shows Premiere toast
  "Unable to import video C:\Users\HP\Videos\... File contains Bad frames" + "Media pending".
  => Most likely Premiere importer / Intel GPU decode of a damaged file, NOT BgBlur (not 100% provable).
  Advice given: avoid that file; retry export; if crashes recur in the Intel path, set Project Settings >
  Renderer: Mercury Playback Engine Software Only. (dumpscan --all heuristic is noisy; ignore its "other threads".)
Note: Premiere created 2 BgBlur instances (2 clip ids) at once - 1/2-res monitor + full-res; memories not shared
between them (fine). Both first frames were "fresh start" (no earlier frames fetched) - check later logs for
"warm-up on earlier frames" to confirm PF_CHECKOUT_PARAM works in Premiere.

Owner media problem 2026-11-30 (not a plugin bug): clips C067 (and C071) show "Media Offline"/"File contains Bad
frames" in Premiere and re-import crashes Premiere. Investigation (tools\movinspect.cpp - read-only MOV checker:
boxes, per-track codec/frames/timing, keyframes, every HEVC frame's NAL units):
- C067 and C068 both: complete files (moov at end), hvc1 HEVC 24 fps with B-frames, keyframe every 21 frames,
  small timing jitter (19/21 vs 20 ticks), AAC + tmcd. 0 malformed frames. The files are NOT corrupt.
- Premiere's media cache (%APPDATA%\Adobe\Common\Media Cache Files\*.ims): healthy clips have one ~3.5 KB .ims;
  C067 and C071 have only 205-byte .ims containing "mOpenResult":-1610153880 = a cached FAILED open. Written
  10:51 when Premiere reopened after the 10:41 hang + 10:43 crash in ImporterHost/Intel OpenCL (igdrcl64).
- Advice: close Premiere, delete those 205-byte .ims (or Preferences > Media Cache > Delete), disable hardware
  accelerated decoding, Link Media to relink (trims are kept). Prevention: transcode iPhone HEVC to ProRes 422 /
  CineForm (Ingest or proxies) before editing; clear cache after crashes; avoid duplicate copies.
  Asked owner for permission before deleting cache files.

M6 export test #2 (2026-11-30 11:40, testexport2.mp4, M6 build): 10 s range took 4:00 (SLOWER than M5's 3:09).
Log: Premiere called SEQUENCE_SETUP ~18 times during one export (a new effect instance per render thread / job),
so every instance got a new clipId -> cache never matched -> almost all frames "fresh start" (2 model runs).
Also never "warm-up on earlier frames" -> fetchEarlier (PF_CHECKOUT_PARAM) failed silently in Premiere.
Per-frame latency 4.8-6.4 s with ~5 concurrent instances; mixed 8u and 32f instances in one export.
FIX (built, not yet tested in Premiere):
- Removed sequence-data clip IDs entirely (no SEQUENCE_* handlers any more); cache key = model w,h only
  (clipId 0). Frames are matched by frame index + thumbnail similarity (cut check) - works across instances.
- fetchEarlier now accepts 8u or 32f regardless of the current frame's format and logs the first 20 failures
  with the reason ("fetchEarlier: ... failed: <reason> (<code>)").
- Matting log lines (frames 1-5, every 50th) now include running counts: continued / short gap / warm-up /
  fresh / cached. Next export: expect mostly "continued".
Offline test unchanged (flicker 47.8 -> 30.3, 270 ms/frame).
Workflow notes: C: has 54 GB free; Adobe Media Encoder is NOT installed (Ingest transcode / proxies need it).

M6 export test #3 (2026-11-30 12:13, build 11:56): 10 s range took ~3:30 (M5 3:09, broken M6 4:00).
- Memory WORKS in Premiere now: of 250 frames, 228 continued from previous frame, 16 short gap, 6 fresh, 0 cached.
  Model step now one run, ~0.2-0.6 s.
- fetchEarlier always failed: "unsupported pixel format (1650946657)" = 0x62677261 = 'argb' = PF_PixelFormat_ARGB32:
  Premiere returns checked-out earlier frames in AE-style ARGB 8-bit. FIXED (built 2026-11-30, not yet deployed):
  fetchEarlier accepts BGRA/ARGB 8u/32f with the matching alpha index. Warm-up after jumps should now work.
- Export still slower than M5 overall: per-frame cleanup+upscale 1.3-1.7 s and bokeh 1.9-2.1 s under Premiere's
  parallel rendering (oversubscription). Throughput ~1.16 frames/s. That is M7's main job.
- Owner has not yet reported how the edges look in the export (flicker) - needed to close M6.
Camera advice given: HEVC 36 is already efficient; HEVC 54 gives little visible gain; H.264 36 (same size) or
54 for Premiere 2023 reliability. Owner undecided.

M6 DONE 2026-11-30: owner confirmed steady edges in export #3. The ARGB fetchEarlier fix (warm-up after jumps) is
built but NOT yet deployed/verified - deploy and check the log for "warm-up on earlier frames" in the M7 session.

IDEA backlog (owner request, discussed 2026-11-30, NO code yet): the mesh chair backrest right behind the owner's
shoulder gets full blur; owner wants ~20-30% blur there. RVM cannot help (person/not-person only).
- Core need: VARIABLE-RADIUS blur (smaller radius, not a blend with the sharp image). E.g. 2-3 pre-blurred levels
  at work res + per-pixel interpolation, care for halos at near/far borders. ~1.5-2x bokeh cost.
- Option A (recommended first, "M8"): manual near zone - point param (on-screen handle) + width/height + feather +
  zone blur %. ~0 extra runtime beyond the variable blur.
- Option B (later): monocular depth model (Depth Anything V2 Small, Apache-2.0, ~100 MB; or MiDaS small ~25 MB)
  -> per-pixel radius. Static camera => compute depth once per shot and cache (thumbnail check), so ~0 per-frame
  cost. Risk: ONNX opset/ops compatibility with Premiere's ORT 1.13; rough depth at thin mesh edges.
- Zero-cost workaround suggested: Premiere effect mask on BgBlur (pen/ellipse around the chair, Inverted, feather)
  keeps the chair fully sharp - owner to try; unverified for third-party AE-API effects.
- Agreed order: M7 speed first, then M8 variable blur + zone, depth later if wanted.
NEXT SESSION: Milestone 7 (performance). Start with the thread oversubscription (persistent pool / thread cap).

## Milestone 7: performance (DONE 2026-11-30: final export 1:24 for 10 s, mic fix confirmed)

Tools: tools\mattetest.cpp --bench <threads> <frames> = Premiere-like export benchmark (N render threads take the
next 4K frame; Result, Final, Blur 20, Protect 11%, temporal on); --compare a.ppm b.ppm; tools\build_mattetest.ps1.
Benchmarks are noisy (+-15%): the laptop throttles as it heats - always A/B in alternating runs.
Log now prints per-step ms ("steps (ms): shrink, model, cleanup, upscale, grow+soft, bg-shrink, fill-weights,
fill, lens-blur, gamma, composite") for frames 1-5 and every 50th. BGBLUR_THREADS=1 runs everything single-
threaded (CPU cost profiling). BGBLUR_DEVICE=dml selects DirectML (see below).

Findings / changes (bench 5 threads x 60 frames, 4K):
- Baseline 2.25 fps (real Premiere export was ~1.16 fps: Premiere also decodes HEVC + encodes).
- DirectML (Premiere's ORT 1.13 + DirectML.dll 1.9.1, OrtSessionOptionsAppendExecutionProvider_DML): RVM
  FAILS at node 'Resize_3' ("parameter is incorrect") at every downsample_ratio. Would need ONNX graph surgery
  (Python/onnx tools, not installed). Shelved; CPU path optimised instead.
- Shared WorkerPool (ImageOps.cpp): fixed workers (hardware_concurrency-1), caller thread participates,
  exceptions forwarded, DLL pinned (GetModuleHandleEx) so workers never outlive the code. Worker threads run at
  BELOW_NORMAL priority (no bench change; leaves Premiere's decode/encode first). Per-step times dropped ~3x
  (cleanup 377->125 ms, bokeh 692->190-270 ms) but throughput unchanged: the serial model became the bottleneck.
- ORT intra-op spinning disabled (session.intra_op.allow_spinning=0). ORT threads: 2 vs 4 = noise, 1 = worse.
- Single-thread CPU profile (ms, cool CPU): model 187, lens-blur 185, composite 131, upscale 89, bg-shrink 83,
  grow+soft 48, fill+weights 76, other ~67 => ~870 ms CPU per 4K frame.
- Cheaper background: lens blur disc radius capped at 8 work px (Draft 5) instead of 24/12; bg-shrink and fill
  weights sample sparsely for big shrink factors; composite copies pixels where alpha>=1 (no bokeh lookup);
  guided apply skips luminance where the fit is flat (|a|<1e-4). Result vs before: mean diff 0.07 levels.
- Frame reservation (Matting::FrameReservation, RAII, at the start of ComputeMatte): frame N now waits for N-1
  instead of re-running the model ("short gap" 19/50 -> 0/50). Bench 2.25 -> 2.8 fps.
- Final model input 512 -> 384 short side (RVM base network still ~256 px; only its DGF refinement is smaller):
  near-identical matte (side-by-side crop), result diff 0.09 levels, temporal flicker test 30.3 -> 22.9 (better).
  Bench now 2.9 fps (~16.5 min per 2-min 4K video in the benchmark; Premiere will be slower).
NEXT: owner deploys (also carries the ARGB warm-up fix) and exports the same 10 s range -> real timing.
Then decide: real-Premiere gap vs 15-min target. Options if needed: lighter Draft-for-export, transcode/H.264
source (cheaper decode), DirectML via model surgery later.

Owner export after first M7 build (2026-11-30 16:30): 10 s range in 1:41 (was 3:30) = ~2.4 fps in REAL Premiere
(~20 min per 2-min 4K video). Warm-up after jumps confirmed working ("warm-up on earlier frames", no fetch errors).

MIC FIX (owner's badmicmask.png - rogue frame where RVM dropped the whole mic): the mic hole was ~3% of the frame
(> 2% limit) and open at the bottom, because CleanupMatte ran on the raw matte BEFORE Protect Bottom.
- CleanupMatte(alpha, w, h, protectBottom, protectFade): rows inside Protect Bottom INCLUDING its fade zone count as
  person for hole enclosure; holes touching that zone may be up to 6% of the frame (others 2%); a filled hole is
  continued straight down through the protected rows so the mic base is not half-blurred in the fade zone.
- Tests: synthetic mic hole (not filled without protect, filled with protect 10%, 14% hole stays background);
  --cleanup mode on the real bad mask at model size with protect 11%: mic filled (only 1-px grey specks remain).

Final M7 background savings: weights computed first; bg-shrink skips painted-out pixels (weight 0) and samples
every ~1.5 px; lens blur only computes pixels where background is visible (person < 0.999, dilated 2 px).
Bench: 3.0 fps (start of M7: 2.25). Result vs previous build: mean diff 0.06 levels.
Profile in Premiere-like load (frame 50): model 277, upscale 350, composite 265, lens-blur 233, grow+soft 147,
fill-weights 142, gamma 115 ms ... - no single dominant step left; further gains need a different approach
(DirectML via ONNX model surgery, or H.264 sources so Premiere's decode costs less).

M7 STATUS: all listed tasks done (profile, DirectML tried - blocked by Resize_3 in DirectML 1.9, blur/pipeline
multithreaded with a shared pool). Target "2-min 4K export < ~15 min": NOT yet met in real Premiere
(~20 min expected from the 16:30 export; the final build should be a bit faster). Waiting for owner's final export
time + check of the mic fix.

FINAL M7 RESULT (owner, 2026-11-30): mic is sharp on the rogue frame; 10.18 s range exported in 1:24
(~244 frames / 84 s = ~2.9 fps in real Premiere) => ~16.5 min per 2-min 4K video. Target "~15 min" nearly met
(was ~37 min at the start of M6 testing). M7 DONE. All 7 milestones complete.

Possible next steps (owner to choose, none started):
- "M8": variable-radius blur + manual near zone (chair at 20-30% blur) - see IDEA backlog above.
- Record in H.264 (36 or 54 Mbps) - less decode CPU in Premiere, more reliable imports.
- DirectML: rewrite RVM ONNX graph (Resize_3) with Python/onnx tools so Premiere's DirectML 1.9 accepts it.
- Depth-map blur (Depth Anything V2 Small / MiDaS), computed once per shot.

## DirectML on the Intel GPU (DONE in code 2026-11-30, waiting for owner test in Premiere)
Repo: https://github.com/tomisile/bgblur-plugin (local git initialised, first commit d848651 by tomisile
<75077076+tomisile@users.noreply.github.com>, no Claude co-author line - owner's instruction). NOT pushed yet:
stored GitHub credential is stale; owner will run `cmdkey /delete:git:https://tomisile@github.com` and
`git push -u origin main` himself. Later changes (DirectML work) are not committed yet.
Python 3.12.10 installed (winget, user scope); project venv build\pyenv with onnx 1.17.0 + numpy 1.26.4.

Findings:
- tools\onnxdump.cpp (read-only ONNX dumper). RVM has 7 Resize nodes (opset 12, linear, pytorch_half_pixel):
  Resize_3 (input shrink by downsample_ratio), Resize_190/220/250/280 (decoder x2, const scales),
  Resize_332/346 (deep-guided-filter refiner, dynamic sizes to full src size).
- tools\resize_variants.py + tools\ortrun.cpp: Premiere's DirectML rejects EVERY Resize form (linear/nearest, all
  coordinate modes, scales/sizes, roi/no roi) with "Exception during initialization ... AbiCustomRegistry";
  ConvTranspose works.
- tools\rvm_dml.py -> models\rvm_mobilenetv3_bgblur.onnx: input src_small (frame at RVM's internal size) + r1i..r4i,
  output pha_small (= Clip(Split_295 mask, 0, 1)) + r1o..r4o. Decoder resizes -> Pad(edge)+depthwise ConvTranspose
  (bilinear k=[.25,.75,.75,.25], s2, p1)+Slice crop 2 (EXACT: max diff 0 vs Resize on CPU). Refiner removed.
  Also writes *_ref.onnx (same cut with original Resize) for exactness tests.
- tools\dmltest.cpp: DirectML vs CPU same model: max diff 3e-5. Model time: original CPU ~120 ms,
  new CPU ~120-135 ms, new DirectML ~55-60 ms. GPU session creation ~130 ms.
- Intel driver compiles GPU programs per new input shape the FIRST time ever (seen: 53 s for Final 256x456,
  5.8 s for Draft 192x340), then caches them on disk (next process: 0.17 s). Shapes are fixed (Final 256 short side,
  Draft 192, independent of playback resolution), so this pause happens once after install / driver update.

Plugin changes:
- Matting: loads rvm_mobilenetv3_bgblur.onnx if present (else original; BGBLUR_MODEL overrides for tests),
  detects "src_small" input; CPU session + lazily created GPU (DirectML) session; RunOnce(useGpu): GPU failure is
  logged, GPU disabled for the session, frame re-run on CPU. BGBLUR_DEVICE env var removed.
- Composite: with the new model, model input = 256 px short side (Draft 192), ratio 1; mask refined only by
  BgBlur's guided upscale. New param "Use GPU" (checkbox, default on, DISK_ID 9, appended); version 1.2.0 (589825).
- vcxproj MODEL_FILE = models\rvm_mobilenetv3_bgblur.onnx; build.ps1 generates it via build\pyenv if missing.
Quality (4K test frame): final result vs old pipeline mean diff 0.054 levels; mask 5.7% of values differ > 4
levels - outline slightly softer (right side of head) without RVM's refiner. Mask Grow/Shrink -2 can tighten.
Bench (5 threads, 60 frames, alternating): GPU 3.46 / 3.39 fps vs CPU 2.76 / 3.14 fps (~14 min per 2-min video
in the bench; real Premiere should gain more because the CPU is freed for decode/encode).

Owner test of DirectML build (2026-11-30 17:43): log "GPU (DirectML) session ready in 1162 ms", no CPU fallback,
model ~60-80 ms per frame in Premiere. 10 s range exported in 1:09 (was 1:24 CPU) = ~3.5 fps =>
~13.5 min per 2-min 4K video. TARGET (< ~15 min) MET.
Git rule recorded in CLAUDE.md ("Git (owner's rules)") and Claude memory: never add Co-Authored-By Claude lines.
