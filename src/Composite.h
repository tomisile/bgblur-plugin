// Composite.h - the per-frame BgBlur pipeline: matte -> clean-up -> edge-aware upscale -> grow/shrink ->
// softness; background: person painted out -> lens bokeh; then sharp person over the bokeh.
#pragma once

#include "ImageOps.h"

#include <cstdint>
#include <functional>
#include <vector>

struct RenderSettings
{
    // All pixel sizes are at FULL resolution; `scale` converts them to the frame Premiere actually sent
    // (e.g. 0.25 at 1/4 playback resolution), so the look stays the same at any preview resolution.
    double scale = 1.0;
    double blurAmount = 30;    // px, bokeh disc radius
    double edgeSoftness = 4;   // px
    double maskGrow = 0;       // px, negative = shrink
    float highlight = 0.5f;    // 0..1, Highlight Bokeh
    float mix = 1.0f;          // 0..1
    float protectBottom = 0;   // 0..1 of the frame height kept sharp
    bool draft = false;
    bool useGpu = true;        // run the AI model on the Intel GPU (DirectML) when possible
    enum View { Result, Mask, Background } view = Result;

    // Temporal memory (milestone 6). When `temporal` is false every frame is processed on its own.
    bool temporal = false;
    uint64_t clipId = 0;       // which clip / effect instance this frame belongs to
    long long frameIndex = 0;  // frame number within the clip
    // Fetch an earlier frame of the clip (framesBack >= 1) as planar RGB 0..1 at fw x fh; false if unavailable.
    std::function<bool(int framesBack, int fw, int fh, std::vector<float>& rgb)> fetchEarlier;
};

// Renders one frame. Throws std::bad_alloc when out of memory. If the model cannot run, the frame is solid red
// (details in %TEMP%\bgblur.log).
void RenderBgBlur(const ImageView& src, const ImageView& dst, const RenderSettings& s);
