// ImageOps.h - image processing that does not depend on the Adobe SDK.
#pragma once

#include <cstddef>
#include <vector>

// What one channel of a pixel is stored as.
enum class ChannelType
{
    U8,  // 0..255            (Premiere BGRA_4444_8u, After Effects 8-bit ARGB)
    U16, // 0..32768          (After Effects 16-bit ARGB)
    F32, // 0.0..1.0 nominal  (Premiere BGRA_4444_32f; values above 1.0 are allowed)
};

// A view onto pixels owned by the host. Always 4 interleaved channels.
struct ImageView
{
    void* data = nullptr;
    int width = 0;
    int height = 0;
    std::ptrdiff_t rowBytes = 0; // may be larger than width * pixel size
    ChannelType type = ChannelType::U8;
    int alphaIndex = 3; // 3 for Premiere BGRA, 0 for After Effects ARGB
};

// ---------------------------------------------------------------------------------------------
// Frame operations
// ---------------------------------------------------------------------------------------------

// Final composite at full resolution. `bokeh` is planar gamma-encoded RGB (all R, all G, all B) at bw x bh,
// enlarged bilinearly. With alpha (src.width * src.height values, 1 = person):
//   result = alpha * src + (1 - alpha) * bokeh,  dst = src + mix * (result - src)
// With alpha == nullptr, dst = bokeh (the "Background only" view). Alpha channel is copied from src.
void CompositeBokeh(const ImageView& src, const ImageView& dst, const float* alpha, const std::vector<float>& bokeh,
    int bw, int bh, float mix);

// Copy `src` to `dst` unchanged.
void CopyImage(const ImageView& src, const ImageView& dst);

// Fill `dst` with an opaque solid colour (r, g, b in 0..1).
void FillSolid(const ImageView& dst, float r, float g, float b);

// Shrink `src` to outW x outH by averaging blocks of pixels, writing planar float RGB in 0..1
// (all R, then all G, then all B) into `rgb` (resized to 3 * outW * outH).
void ResizeToPlanarRGB(const ImageView& src, int outW, int outH, std::vector<float>& rgb);

// Draw a full-size alpha matte (dst.width * dst.height values, 0..1) into `dst` as opaque grey.
void WriteGrayView(const float* alpha, const ImageView& dst);

// ---------------------------------------------------------------------------------------------
// Single-channel float images (row-major, w * h values)
// ---------------------------------------------------------------------------------------------

// Box blur in place (edges clamped). Cost does not depend on the radius.
void BoxBlurGray(std::vector<float>& img, int w, int h, int radius);

// Square max filter (grow) or min filter (shrink) in place.
void MaxFilterGray(std::vector<float>& img, int w, int h, int radius);
void MinFilterGray(std::vector<float>& img, int w, int h, int radius);

// Clean up the low-resolution matte from the model (all sizes are in low-res pixels):
//   - removes small separate blobs and faint haze far away from the person,
//   - fills background holes enclosed by the person (e.g. a dark microphone in front); the Protect Bottom area
//     (protectBottom + protectFade, fractions of the height) counts as person for this, see ImageOps.cpp,
//   - makes the inside of the person solid (alpha 1), leaving the soft outline untouched.
void CleanupMatte(std::vector<float>& alpha, int w, int h, float protectBottom = 0.0f, float protectFade = 0.0f);

// Shrink a single-channel image by averaging blocks of pixels.
void ResizeGray(const std::vector<float>& in, int w, int h, int outW, int outH, std::vector<float>& out);

// Keep the bottom `fraction` (0..1) of the frame sharp: alpha = max(alpha, ramp), where the ramp is 1 below the
// line and fades to 0 over `fadeFraction` of the frame height above it.
void ApplyProtectBottom(std::vector<float>& alpha, int w, int h, float fraction, float fadeFraction);

// ---------------------------------------------------------------------------------------------
// Lens bokeh on planar RGB images (all R, then all G, then all B; w * h values each)
// ---------------------------------------------------------------------------------------------

// Shrink `src` to outW x outH like ResizeToPlanarRGB, but in LINEAR light (gamma 2.2 removed), unclamped above 1.
// onlyWhere (optional, outW*outH values): pixels <= 0 are not needed and are set to 0 without reading src.
void ResizeToPlanarLinear(const ImageView& src, int outW, int outH, std::vector<float>& rgb,
    const std::vector<float>* onlyWhere = nullptr);

// Fill pixels with low weight (0 = unknown, 1 = keep) from their surroundings, smoothly ("push-pull" pyramid).
// Used to paint the person out of the background before blurring, so no dark halo bleeds into the bokeh.
void PushPullFill(std::vector<float>& rgb, const std::vector<float>& weight, int w, int h);

// Lens blur in linear light: boost highlights (highlight 0..1), blur with an anti-aliased disc of `radius` px,
// then compress the highlights back. Bright points become bright discs, like an out-of-focus lens.
// onlyWhere (optional, w*h values): only pixels > 0 get the blur (the rest is never shown, so it is skipped).
void LensBlur(std::vector<float>& rgb, int w, int h, float radius, float highlight,
    const std::vector<float>* onlyWhere = nullptr);

// Linear light -> gamma 2.2, in place.
void LinearToGamma(std::vector<float>& rgb);

// Edge-aware upscale ("fast guided filter"): enlarges the low-res matte to the size of `guideHi`,
// following edges in the full-resolution brightness. rgbLo is the planar low-res frame the model saw.
// alphaHi receives guideHi.width * guideHi.height values in 0..1.
void GuidedUpsample(const std::vector<float>& alphaLo, const std::vector<float>& rgbLo, int lw, int lh,
    const ImageView& guideHi, std::vector<float>& alphaHi);
