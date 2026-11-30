// Composite.cpp - the per-frame BgBlur pipeline.
#include "Composite.h"
#include "Log.h"
#include "Matting.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;
double Ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

// Step timer for the log: Mark("name") records the time since the previous mark (per render thread).
struct StepTimer
{
    const char* names[24];
    double ms[24];
    int n = 0;
    Clock::time_point last;
    void Start() { n = 0; last = Clock::now(); }
    void Mark(const char* name)
    {
        auto now = Clock::now();
        if (n < 24)
        {
            names[n] = name;
            ms[n++] = Ms(last, now);
        }
        last = now;
    }
    std::string Text() const
    {
        std::string t;
        char buf[64];
        for (int i = 0; i < n; ++i)
        {
            snprintf(buf, sizeof(buf), "%s%s %.0f", i ? ", " : "", names[i], ms[i]);
            t += buf;
        }
        return t;
    }
};
thread_local StepTimer g_steps;

int Px(double fullResPixels, double scale) { return static_cast<int>(std::lround(fullResPixels * scale)); }
int Round4(double v) { return std::max(4, static_cast<int>(std::lround(v / 4.0)) * 4); }

const float kProtectFade = 0.04f; // Protect Bottom fades in over 4% of the frame height

// Full-resolution matte for this frame (src.width * src.height values, 1 = person). False if the model failed.
// timings: [0] resize + model, [1] clean-up + guided upscale, [2] grow/shrink + softness.
bool ComputeMatte(const ImageView& src, const RenderSettings& s, std::vector<float>& alphaHi, double* timings)
{
    auto t0 = Clock::now();

    // Model resolution. RVM's main network works at ~256 px on the short side.
    //  - DirectML-ready model (tools\rvm_dml.py, GPU or CPU): we feed it the frame directly at that size
    //    (Draft: 192 px) and it returns the mask at that size; the guided upscale below does all edge refinement.
    //  - Original model: input ~384 px (Draft 288) and RVM shrinks it to ~256 internally (downsample_ratio),
    //    then refines edges at the input size itself.
    const bool smallModel = Matting::UsesSmallInput();
    const int target = smallModel ? (s.draft ? 192 : 256) : (s.draft ? 288 : 384);
    const int shortSide = std::min(src.width, src.height);
    const double k = std::min(1.0, static_cast<double>(target) / std::max(1, shortSide));
    const int mw = Round4(src.width * k);
    const int mh = Round4(src.height * k);
    const float ratio = smallModel ? 1.0f : static_cast<float>(std::min(1.0, 256.0 / std::min(mw, mh)));

    // Reserve this frame's place first, so the next frame (rendered by another thread) waits for our model
    // memory instead of recomputing it. Released automatically if anything below fails.
    std::unique_ptr<Matting::FrameReservation> reservation;
    if (s.temporal)
        reservation = std::make_unique<Matting::FrameReservation>(s.clipId, mw, mh, s.frameIndex);

    std::vector<float> rgb, alpha;
    ResizeToPlanarRGB(src, mw, mh, rgb);
    g_steps.Mark("shrink");
    bool ok;
    if (s.temporal)
    {
        // Uses the model's memory of the previous frames of this clip (steady edges, see Matting.h).
        Matting::FrameRequest req;
        req.clipId = s.clipId;
        req.frameIndex = s.frameIndex;
        req.rgb = &rgb;
        req.w = mw;
        req.h = mh;
        req.downsampleRatio = ratio;
        req.draft = s.draft;
        req.useGpu = s.useGpu;
        req.fetchEarlier = s.fetchEarlier;
        ok = Matting::ComputeAlphaTemporal(req, alpha);
    }
    else
        ok = Matting::ComputeAlpha(rgb, mw, mh, ratio, s.draft ? 1 : 2, s.useGpu, alpha); // frame on its own
    if (!ok)
        return false;
    auto t1 = Clock::now();
    g_steps.Mark("model");

    CleanupMatte(alpha, mw, mh, s.protectBottom, kProtectFade);
    g_steps.Mark("cleanup");
    GuidedUpsample(alpha, rgb, mw, mh, src, alphaHi);
    g_steps.Mark("upscale");
    auto t2 = Clock::now();

    const int W = src.width, H = src.height;
    const int grow = Px(s.maskGrow, s.scale);
    if (grow > 0)
        MaxFilterGray(alphaHi, W, H, grow);
    else if (grow < 0)
        MinFilterGray(alphaHi, W, H, -grow);

    // Edge Softness: two box blurs of radius soft/2 give a smooth (triangle-shaped) feather about `soft` px wide.
    const int softR = Px(s.edgeSoftness * 0.5, s.scale);
    if (softR > 0)
    {
        BoxBlurGray(alphaHi, W, H, softR);
        BoxBlurGray(alphaHi, W, H, softR);
    }
    g_steps.Mark("grow+soft");
    timings[0] = Ms(t0, t1);
    timings[1] = Ms(t1, t2);
    timings[2] = Ms(t2, Clock::now());
    return true;
}

// Lens-blurred background with the person painted out, at a reduced "work" resolution (planar gamma RGB).
void ComputeBokeh(const ImageView& src, const std::vector<float>& alphaHi, const RenderSettings& s,
    std::vector<float>& bokeh, int& bw, int& bh)
{
    // Work resolution: short side at most ~1080 px (Final) / ~540 px (Draft), and small enough that the disc
    // radius stays <= 8 px (Final) / 5 px (Draft). The blurred image is smooth, so it enlarges cleanly; a bigger
    // disc at higher resolution costs much more (pixels x disc height) without a visible difference.
    const double radiusFull = s.blurAmount * s.scale; // disc radius in this frame's pixels
    const double targetShort = s.draft ? 540.0 : 1080.0;
    const double maxRadius = s.draft ? 5.0 : 8.0;
    const int shortSide = std::min(src.width, src.height);
    double ws = std::min(1.0, targetShort / std::max(1, shortSide));
    if (radiusFull > maxRadius)
        ws = std::min(ws, maxRadius / radiusFull);
    bw = std::max(16, static_cast<int>(std::lround(src.width * ws)));
    bh = std::max(16, static_cast<int>(std::lround(src.height * ws)));
    const double sx = static_cast<double>(bw) / src.width; // actual scale after rounding

    // The person at work resolution (1 = person).
    std::vector<float> person;
    ResizeGray(alphaHi, src.width, src.height, bw, bh, person);

    // Where the finished bokeh is actually visible: anywhere the person is not fully opaque, plus 2 px for the
    // bilinear enlargement. Behind the solid body the blurred result is never used, so it is not computed.
    std::vector<float> visible(person.size());
    for (size_t i = 0; i < person.size(); ++i)
        visible[i] = person[i] < 0.999f ? 1.0f : 0.0f;
    MaxFilterGray(visible, bw, bh, 2);

    // Paint the person out: weight 1 = clear background, 0 = person, plus a safety margin of ~12 full-res px
    // (at least 2 work px) so edge colours of the person (skin, earbuds) do not leak into the fill.
    std::vector<float> weight = std::move(person);
    MaxFilterGray(weight, bw, bh, std::max(2, static_cast<int>(std::lround(12.0 * s.scale * sx))));
    for (float& v : weight)
    {
        v = 1.0f - v;
        if (v < 0.05f)
            v = 0.0f;
    }
    g_steps.Mark("fill-weights");

    ResizeToPlanarLinear(src, bw, bh, bokeh, &weight); // pixels with weight 0 are painted out anyway: skipped
    g_steps.Mark("bg-shrink");
    PushPullFill(bokeh, weight, bw, bh);
    g_steps.Mark("fill");

    LensBlur(bokeh, bw, bh, static_cast<float>(radiusFull * sx), s.highlight, &visible);
    g_steps.Mark("lens-blur");
    LinearToGamma(bokeh);
    g_steps.Mark("gamma");
}

std::atomic<long long> g_frames{0};

} // namespace

void RenderBgBlur(const ImageView& src, const ImageView& dst, const RenderSettings& s)
{
    auto t0 = Clock::now();
    g_steps.Start();
    double timings[3] = {0, 0, 0};
    std::vector<float> alphaHi;
    if (!ComputeMatte(src, s, alphaHi, timings))
    {
        FillSolid(dst, 1.0f, 0.0f, 0.0f);
        return;
    }
    auto t1 = Clock::now();

    double bokehMs = 0;
    if (s.view == RenderSettings::Mask)
    {
        ApplyProtectBottom(alphaHi, src.width, src.height, s.protectBottom, kProtectFade);
        WriteGrayView(alphaHi.data(), dst);
    }
    else
    {
        // The fill uses the model's matte only; Protect Bottom just decides what stays sharp in the composite.
        std::vector<float> bokeh;
        int bw = 0, bh = 0;
        ComputeBokeh(src, alphaHi, s, bokeh, bw, bh);
        bokehMs = Ms(t1, Clock::now());
        if (s.view == RenderSettings::Background)
            CompositeBokeh(src, dst, nullptr, bokeh, bw, bh, 1.0f);
        else
        {
            ApplyProtectBottom(alphaHi, src.width, src.height, s.protectBottom, kProtectFade);
            CompositeBokeh(src, dst, alphaHi.data(), bokeh, bw, bh, s.mix);
        }
        g_steps.Mark("composite");
    }

    const long long f = ++g_frames;
    if (f <= 5 || f % 50 == 0)
        BgLog("Frame %lld %dx%d %s: total %.0f ms | steps (ms): %s", f, src.width, src.height,
            s.draft ? "Draft" : "Final", Ms(t0, Clock::now()), g_steps.Text().c_str());
    (void)bokehMs;
}
