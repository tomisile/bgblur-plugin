// mattetest.cpp - runs the plugin's own pipeline (Composite + Matting + ImageOps) outside Premiere, after loading
// Premiere's old C++ runtime first, exactly like inside Premiere. Also checks the image filters against brute force.
//
//   set BGBLUR_ORT_DIR=C:\Program Files\Adobe\Adobe Premiere Pro 2023
//   mattetest.exe input.ppm [scale]     (model must be in .\BgBlur\ next to the exe)
//
// Writes out_mask.ppm, out_result.ppm, out_background.ppm.
#include <windows.h>

#include "Composite.h"
#include "ImageOps.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

static bool ReadPPM(const char* path, int& w, int& h, std::vector<uint8_t>& bgra)
{
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    int maxv = 0;
    if (fscanf(f, "P6 %d %d %d", &w, &h, &maxv) != 3 || maxv != 255) { fclose(f); return false; }
    fgetc(f);
    std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
    size_t got = fread(rgb.data(), 1, rgb.size(), f);
    fclose(f);
    if (got != rgb.size()) return false;
    bgra.resize(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i)
    {
        bgra[4 * i + 0] = rgb[3 * i + 2];
        bgra[4 * i + 1] = rgb[3 * i + 1];
        bgra[4 * i + 2] = rgb[3 * i + 0];
        bgra[4 * i + 3] = 255;
    }
    return true;
}

// Paint out thin bright guide lines (e.g. Premiere's grid overlay in a screenshot): any column/row that is
// clearly brighter than the pixels 3 px either side over most of its length is replaced by their average.
static void Degrid(int w, int h, std::vector<uint8_t>& bgra)
{
    auto lum = [&](int x, int y) {
        const uint8_t* p = &bgra[(static_cast<size_t>(y) * w + x) * 4];
        return 0.299 * p[2] + 0.587 * p[1] + 0.114 * p[0];
    };
    auto fix = [&](int x, int y, int xa, int ya, int xb, int yb) {
        uint8_t* p = &bgra[(static_cast<size_t>(y) * w + x) * 4];
        const uint8_t* a = &bgra[(static_cast<size_t>(ya) * w + xa) * 4];
        const uint8_t* b = &bgra[(static_cast<size_t>(yb) * w + xb) * 4];
        for (int c = 0; c < 3; ++c) p[c] = uint8_t((a[c] + b[c]) / 2);
    };
    int cols = 0, rows = 0;
    for (int x = 3; x < w - 3; ++x)
    {
        int bright = 0;
        for (int y = 0; y < h; ++y) bright += lum(x, y) > std::max(lum(x - 3, y), lum(x + 3, y)) + 25;
        if (bright > h * 6 / 10) { ++cols; for (int y = 0; y < h; ++y) fix(x, y, x - 3, y, x + 3, y); }
    }
    for (int y = 3; y < h - 3; ++y)
    {
        int bright = 0;
        for (int x = 0; x < w; ++x) bright += lum(x, y) > std::max(lum(x, y - 3), lum(x, y + 3)) + 25;
        if (bright > w * 6 / 10) { ++rows; for (int x = 0; x < w; ++x) fix(x, y, x, y - 3, x, y + 3); }
    }
    printf("degrid: replaced %d columns, %d rows\n", cols, rows);
}

static void WritePPM(const char* path, int w, int h, const std::vector<uint8_t>& bgra)
{
    FILE* f = fopen(path, "wb");
    fprintf(f, "P6 %d %d 255\n", w, h);
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i)
    {
        fputc(bgra[4 * i + 2], f);
        fputc(bgra[4 * i + 1], f);
        fputc(bgra[4 * i + 0], f);
    }
    fclose(f);
}

static int CheckFilters()
{
    int fails = 0;
    const int w = 53, h = 37;
    std::vector<float> img(w * h);
    for (int i = 0; i < w * h; ++i) img[i] = float((i * 2654435761u) % 1000) / 1000.0f;

    for (int r : {1, 3, 7, 60})
    {
        for (int isMax = 0; isMax < 2; ++isMax)
        {
            std::vector<float> got = img;
            if (isMax) MaxFilterGray(got, w, h, r); else MinFilterGray(got, w, h, r);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    float e = isMax ? -1.0f : 2.0f;
                    for (int yy = std::max(0, y - r); yy <= std::min(h - 1, y + r); ++yy)
                        for (int xx = std::max(0, x - r); xx <= std::min(w - 1, x + r); ++xx)
                            e = isMax ? std::max(e, img[yy * w + xx]) : std::min(e, img[yy * w + xx]);
                    if (got[y * w + x] != e) { ++fails; printf("extreme r=%d max=%d mismatch at %d,%d\n", r, isMax, x, y); goto next; }
                }
        next:;
        }
        std::vector<float> got = img;
        BoxBlurGray(got, w, h, r);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                double s = 0;
                for (int yy = y - r; yy <= y + r; ++yy)
                    for (int xx = x - r; xx <= x + r; ++xx)
                        s += img[std::clamp(yy, 0, h - 1) * w + std::clamp(xx, 0, w - 1)];
                s /= double(2 * r + 1) * (2 * r + 1);
                if (std::fabs(got[y * w + x] - s) > 1e-4) { ++fails; printf("boxblur r=%d mismatch\n", r); y = h; break; }
            }
    }

    // CleanupMatte: a 40x60 person block with a small enclosed hole, a speck, faint far haze, a grey interior patch.
    {
        const int W = 100, H = 100;
        std::vector<float> a(W * H, 0.0f);
        for (int y = 30; y < 100; ++y) for (int x = 30; x < 70; ++x) a[y * W + x] = 1.0f;   // body (touches bottom)
        for (int y = 50; y < 55; ++y) for (int x = 45; x < 50; ++x) a[y * W + x] = 0.1f;    // small hole
        a[5 * W + 5] = 0.9f;                                                                // speck
        a[10 * W + 90] = 0.3f;                                                              // far haze
        for (int y = 70; y < 75; ++y) for (int x = 55; x < 60; ++x) a[y * W + x] = 0.7f;    // grey patch inside
        a[30 * W + 25] = 0.3f;                                                              // soft edge near body
        CleanupMatte(a, W, H);
        if (a[52 * W + 47] != 1.0f) { ++fails; printf("hole not filled\n"); }
        if (a[5 * W + 5] != 0.0f) { ++fails; printf("speck not removed\n"); }
        if (a[10 * W + 90] != 0.0f) { ++fails; printf("haze not removed\n"); }
        if (a[72 * W + 57] != 1.0f) { ++fails; printf("grey interior not solid\n"); }
        if (std::fabs(a[30 * W + 25] - 0.3f) > 1e-6) { ++fails; printf("soft edge changed\n"); }
    }
    // CleanupMatte + Protect Bottom: a "microphone" hole inside the body that runs off the bottom of the frame.
    {
        const int W = 100, H = 100;
        auto body = [&](int hx0, int hx1, int hy0) {
            std::vector<float> a(W * H, 0.0f);
            for (int y = 30; y < H; ++y) for (int x = 20; x < 80; ++x) a[y * W + x] = 1.0f;
            for (int y = hy0; y < H; ++y) for (int x = hx0; x < hx1; ++x) a[y * W + x] = 0.05f;
            return a;
        };
        std::vector<float> a = body(40, 55, 60);
        CleanupMatte(a, W, H); // no protection: the hole reaches the frame edge -> must stay background
        if (a[70 * W + 47] >= 0.5f) { ++fails; printf("mic hole filled without Protect Bottom\n"); }
        a = body(40, 55, 60);
        CleanupMatte(a, W, H, 0.10f, 0.04f); // protected below row 86 -> enclosed, 3.9% of frame -> filled
        if (a[70 * W + 47] != 1.0f) { ++fails; printf("mic hole NOT filled with Protect Bottom\n"); }
        a = body(30, 70, 50);
        CleanupMatte(a, W, H, 0.10f, 0.04f); // 14% of the frame: too big, stays background
        if (a[70 * W + 50] >= 0.5f) { ++fails; printf("huge hole filled\n"); }
    }
    // PushPullFill: uniform colour with a garbage-coloured hole of weight 0 -> hole takes the surrounding colour.
    {
        const int W = 64, H = 48, N = W * H;
        std::vector<float> rgb(3 * N), wt(N, 1.0f);
        for (int i = 0; i < N; ++i) { rgb[i] = 0.2f; rgb[N + i] = 0.5f; rgb[2 * N + i] = 0.8f; }
        for (int y = 10; y < 30; ++y) for (int x = 20; x < 40; ++x) { int i = y * W + x; wt[i] = 0; rgb[i] = rgb[N + i] = rgb[2 * N + i] = 9.0f; }
        PushPullFill(rgb, wt, W, H);
        int i = 20 * W + 30;
        if (std::fabs(rgb[i] - 0.2f) > 1e-3 || std::fabs(rgb[N + i] - 0.5f) > 1e-3 || std::fabs(rgb[2 * N + i] - 0.8f) > 1e-3)
        { ++fails; printf("push-pull fill wrong: %f %f %f\n", rgb[i], rgb[N + i], rgb[2 * N + i]); }
    }
    // LensBlur: flat image stays flat; an impulse keeps its energy (highlight 0) and spreads into a round disc.
    {
        const int W = 80, H = 80, N = W * H;
        for (float hl : {0.0f, 1.0f})
        {
            std::vector<float> rgb(3 * N, 0.3f);
            LensBlur(rgb, W, H, 7.3f, hl);
            float mx = 0; for (float v : rgb) mx = std::max(mx, std::fabs(v - 0.3f));
            if (mx > 1e-4) { ++fails; printf("flat image changed by lens blur (hl=%g): %g\n", hl, mx); }
        }
        std::vector<float> rgb(3 * N, 0.0f);
        rgb[40 * W + 40] = 1.0f;
        LensBlur(rgb, W, H, 10.0f, 0.0f);
        double sum = 0; int nz = 0;
        for (int i = 0; i < N; ++i) { sum += rgb[i]; nz += rgb[i] > 1e-6f; }
        const double area = 3.14159 * 10 * 10;
        if (std::fabs(sum - 1.0) > 1e-3 || nz < area * 0.85 || nz > area * 1.25) { ++fails; printf("disc: sum %f, %d px (expect ~%.0f)\n", sum, nz, area); }
        if (std::fabs(rgb[40 * W + 30] - rgb[30 * W + 40]) > 1e-6 || rgb[40 * W + 51] != 0.0f) { ++fails; printf("disc not round\n"); }
        // A small very bright spot on a dark background: with Highlight Bokeh it stays much brighter.
        float peak[2];
        for (int hl = 0; hl < 2; ++hl)
        {
            std::vector<float> img(3 * N, 0.02f);
            for (int y = 39; y <= 41; ++y) for (int x = 39; x <= 41; ++x) for (int c = 0; c < 3; ++c) img[c * N + y * W + x] = 1.0f;
            LensBlur(img, W, H, 8.0f, float(hl));
            peak[hl] = img[N + 40 * W + 40];
        }
        if (!(peak[1] > peak[0] * 2.0f)) { ++fails; printf("highlight boost too weak: %f vs %f\n", peak[1], peak[0]); }
        else printf("highlight check: bright spot after blur %.3f without, %.3f with Highlight Bokeh\n", peak[0], peak[1]);
    }
    // Gamma round trip and Protect Bottom.
    {
        const int W = 16, H = 16;
        std::vector<uint8_t> px(W * H * 4);
        for (int i = 0; i < W * H * 4; ++i) px[i] = uint8_t(i * 7);
        ImageView v; v.data = px.data(); v.width = W; v.height = H; v.rowBytes = W * 4; v.type = ChannelType::U8; v.alphaIndex = 3;
        std::vector<float> lin;
        ResizeToPlanarLinear(v, W, H, lin);
        LinearToGamma(lin);
        float worst = 0;
        for (int i = 0; i < W * H; ++i) worst = std::max(worst, std::fabs(lin[i] * 255.0f - px[4 * i + 2]));
        if (worst > 0.6f) { ++fails; printf("gamma round trip off by %f\n", worst); }

        std::vector<float> a(W * 100, 0.25f);
        ApplyProtectBottom(a, W, 100, 0.2f, 0.04f);
        if (a[0] != 0.25f || a[75 * W] != 0.25f || a[80 * W] != 1.0f || a[99 * W] != 1.0f || !(a[78 * W] > 0.25f && a[78 * W] < 1.0f))
        { ++fails; printf("protect bottom wrong: %f %f %f %f\n", a[75 * W], a[78 * W], a[80 * W], a[99 * W]); }
    }
    printf("filter checks: %s\n", fails ? "FAILED" : "all passed");
    return fails;
}

// Simulated clip: frame k = the base picture shifted right by (k % 6) px, plus +-3 levels of fixed per-frame noise.
static void MakeFrame(const std::vector<uint8_t>& base, int w, int h, long long k, std::vector<uint8_t>& out)
{
    out.resize(base.size());
    const int shift = static_cast<int>(k % 6);
    uint32_t seed = static_cast<uint32_t>(k * 2654435761u + 12345u);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            const uint8_t* s = &base[(static_cast<size_t>(y) * w + std::max(0, x - shift)) * 4];
            uint8_t* d = &out[(static_cast<size_t>(y) * w + x) * 4];
            for (int c = 0; c < 3; ++c)
            {
                seed = seed * 1664525u + 1013904223u;
                d[c] = static_cast<uint8_t>(std::clamp(int(s[c]) + int(seed >> 29) - 3, 0, 255));
            }
            d[3] = 255;
        }
}

static int TemporalTest(const std::vector<uint8_t>& base, int w, int h, double scale)
{
    auto view = [&](std::vector<uint8_t>& px) {
        ImageView v; v.data = px.data(); v.width = w; v.height = h; v.rowBytes = static_cast<std::ptrdiff_t>(w) * 4;
        v.type = ChannelType::U8; v.alphaIndex = 3; return v;
    };
    auto settingsFor = [&](long long idx, bool temporal, bool draft, uint64_t clip) {
        RenderSettings s;
        s.scale = scale; s.view = RenderSettings::Mask; s.draft = draft;
        s.temporal = temporal; s.clipId = clip; s.frameIndex = idx;
        s.fetchEarlier = [&base, w, h, idx, view](int back, int fw, int fh, std::vector<float>& rgb) {
            if (idx - back < 0) return false;
            std::vector<uint8_t> f;
            MakeFrame(base, w, h, idx - back, f);
            ResizeToPlanarRGB(view(f), fw, fh, rgb);
            return true;
        };
        return s;
    };
    auto maskOf = [&](long long idx, bool temporal, bool draft, uint64_t clip, std::vector<uint8_t>& mask, double* ms) {
        std::vector<uint8_t> in, out(base.size());
        MakeFrame(base, w, h, idx, in);
        auto t0 = std::chrono::steady_clock::now();
        RenderBgBlur(view(in), view(out), settingsFor(idx, temporal, draft, clip));
        if (ms) *ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        mask.resize(static_cast<size_t>(w) * h);
        for (size_t i = 0; i < mask.size(); ++i) mask[i] = out[4 * i + 2];
    };
    // Mean frame-to-frame mask change, measured only where the mask is "edge" (not solid 0 or 255).
    auto flicker = [&](const std::vector<std::vector<uint8_t>>& masks) {
        double sum = 0; long long n = 0;
        for (size_t f = 1; f < masks.size(); ++f)
            for (size_t i = 0; i < masks[f].size(); ++i)
            {
                const int a = masks[f - 1][i], b = masks[f][i];
                if ((a > 5 && a < 250) || (b > 5 && b < 250)) { sum += std::abs(a - b); ++n; }
            }
        return n ? sum / n : 0.0;
    };

    int fails = 0;
    for (int temporal = 0; temporal < 2; ++temporal)
    {
        std::vector<std::vector<uint8_t>> masks(12);
        double total = 0, ms;
        for (long long k = 0; k < 12; ++k) { maskOf(k, temporal != 0, false, 1000 + temporal, masks[k], &ms); if (k) total += ms; }
        printf("%s: flicker %.2f levels (edge pixels), %.0f ms/frame\n",
            temporal ? "WITH memory   " : "WITHOUT memory", flicker(masks), total / 11);
    }

    double ms;
    std::vector<uint8_t> m;
    maskOf(5, true, false, 1001, m, &ms);
    printf("re-render same frame: %.0f ms (should be fast: cached matte)\n", ms);
    maskOf(200, true, false, 1001, m, &ms);
    printf("jump to frame 200 (warm-up, Final): %.0f ms\n", ms);
    maskOf(200, true, true, 1001, m, &ms);
    printf("jump to frame 200 (warm-up, Draft): %.0f ms\n", ms);

    // 4 threads render frames 300..315 at the same time, like Premiere during export.
    {
        std::vector<std::thread> th;
        std::atomic<long long> next{300};
        auto t0 = std::chrono::steady_clock::now();
        for (int t = 0; t < 4; ++t)
            th.emplace_back([&] {
                for (long long k; (k = next++) < 316;) { std::vector<uint8_t> mm; maskOf(k, true, false, 2000, mm, nullptr); }
            });
        for (auto& t : th) t.join();
        printf("4 threads, 16 frames: %.0f ms/frame\n",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 16);
    }
    return fails;
}

// Premiere-like export benchmark: `threads` render threads each take the next frame number and render it
// (Result view, Final, Blur 20, Protect Bottom 11%, temporal memory on). Reports frames per second.
static int Bench(const std::vector<uint8_t>& base, int w, int h, int threads, int frames)
{
    std::vector<std::vector<uint8_t>> variants(6);
    for (int k = 0; k < 6; ++k) MakeFrame(base, w, h, k, variants[k]);
    auto view = [&](uint8_t* px) {
        ImageView v; v.data = px; v.width = w; v.height = h; v.rowBytes = static_cast<std::ptrdiff_t>(w) * 4;
        v.type = ChannelType::U8; v.alphaIndex = 3; return v;
    };
    std::atomic<long long> next{0};
    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> th;
    for (int t = 0; t < threads; ++t)
        th.emplace_back([&] {
            std::vector<uint8_t> out(base.size());
            for (long long k; (k = next++) < frames;)
            {
                RenderSettings s;
                s.view = RenderSettings::Result; s.blurAmount = 20; s.protectBottom = 0.11f;
                s.useGpu = getenv("BGBLUR_NO_GPU") == nullptr;
                s.temporal = true; s.frameIndex = 1000 + k;
                auto& in = variants[k % 6];
                s.fetchEarlier = [&](int back, int fw, int fh, std::vector<float>& rgb) {
                    ResizeToPlanarRGB(view(variants[(k - back + 600) % 6].data()), fw, fh, rgb);
                    return true;
                };
                RenderBgBlur(view(in.data()), view(out.data()), s);
            }
        });
    for (auto& t : th) t.join();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("BENCH %dx%d, %d render threads, %d frames: %.1f s = %.2f frames/s  (2-min 4K video ~ %.1f min)\n",
        w, h, threads, frames, secs, frames / secs, 2880.0 / (frames / secs) / 60.0);
    return 0;
}

// Compare two PPM files: mean and max absolute difference per channel (0..255).
static int Compare(const char* a, const char* b)
{
    int wa, ha, wb, hb;
    std::vector<uint8_t> A, B;
    if (!ReadPPM(a, wa, ha, A) || !ReadPPM(b, wb, hb, B) || wa != wb || ha != hb) { printf("cannot compare\n"); return 1; }
    double sum = 0; int mx = 0; long long over4 = 0;
    for (size_t i = 0; i < A.size(); ++i)
    {
        if ((i & 3) == 3) continue;
        const int d = std::abs(int(A[i]) - int(B[i]));
        sum += d; mx = std::max(mx, d); over4 += d > 4;
    }
    const double n = A.size() * 0.75;
    printf("COMPARE %s vs %s: mean diff %.3f levels, max %d, %.3f%% of values differ by more than 4\n", a, b, sum / n, mx,
        100.0 * over4 / n);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc > 3 && std::string(argv[1]) == "--compare")
        return Compare(argv[2], argv[3]);
    if (argc > 3 && std::string(argv[1]) == "--cleanup")
    {
        // Run CleanupMatte on a mask image (red channel = alpha) with the given Protect Bottom fraction.
        int w, h;
        std::vector<uint8_t> px;
        if (!ReadPPM(argv[2], w, h, px)) { printf("cannot read %s\n", argv[2]); return 1; }
        std::vector<float> a(static_cast<size_t>(w) * h);
        for (size_t i = 0; i < a.size(); ++i) a[i] = px[4 * i + 2] / 255.0f;
        CleanupMatte(a, w, h, static_cast<float>(atof(argv[3])), 0.04f);
        long long changed = 0;
        for (size_t i = 0; i < a.size(); ++i)
        {
            const uint8_t v = static_cast<uint8_t>(std::clamp(a[i], 0.0f, 1.0f) * 255.0f + 0.5f);
            if (std::abs(int(v) - int(px[4 * i + 2])) > 64) ++changed;
            px[4 * i] = px[4 * i + 1] = px[4 * i + 2] = v;
        }
        WritePPM("out_cleanup.ppm", w, h, px);
        printf("cleanup with protect %s: %lld pixels changed a lot (%.2f%% of frame)\n", argv[3], changed, 100.0 * changed / a.size());
        return 0;
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (CheckFilters()) return 1;
    if (argc < 2) return 0;

    const wchar_t* pr = L"C:\\Program Files\\Adobe\\Adobe Premiere Pro 2023\\";
    for (const wchar_t* dll : {L"vcruntime140.dll", L"msvcp140.dll"})
        printf("pre-load Premiere %ls: %s\n", dll,
            LoadLibraryExW((std::wstring(pr) + dll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) ? "ok" : "FAILED");

    int w, h;
    std::vector<uint8_t> frame;
    if (!ReadPPM(argv[1], w, h, frame)) { printf("cannot read %s\n", argv[1]); return 1; }
    const double scale = argc > 2 ? atof(argv[2]) : 1.0;
    if (argc > 3 && std::string(argv[3]) == "--degrid")
    {
        Degrid(w, h, frame);
        WritePPM("in_degrid.ppm", w, h, frame);
    }
    if (argc > 3 && std::string(argv[3]) == "--temporal")
        return TemporalTest(frame, w, h, scale);
    if (argc > 3 && std::string(argv[3]) == "--bench")
        return Bench(frame, w, h, argc > 4 ? atoi(argv[4]) : 5, argc > 5 ? atoi(argv[5]) : 60);

    ImageView src;
    src.data = frame.data(); src.width = w; src.height = h; src.rowBytes = static_cast<std::ptrdiff_t>(w) * 4;
    src.type = ChannelType::U8; src.alphaIndex = 3;
    std::vector<uint8_t> out(frame.size());
    ImageView dst = src;
    dst.data = out.data();

    RenderSettings s;
    s.useGpu = getenv("BGBLUR_NO_GPU") == nullptr;
    s.scale = scale;
    const struct { RenderSettings::View v; float protect; bool draft; const char* file; } views[] = {
        {RenderSettings::Mask, 0.0f, false, "out_mask.ppm"}, {RenderSettings::Result, 0.0f, false, "out_result.ppm"},
        {RenderSettings::Background, 0.0f, false, "out_background.ppm"},
        {RenderSettings::Result, 0.12f, false, "out_result_protect.ppm"},
        {RenderSettings::Result, 0.0f, true, "out_result_draft.ppm"}};
    for (auto& v : views)
    {
        s.view = v.v;
        s.protectBottom = v.protect;
        s.draft = v.draft;
        auto t0 = std::chrono::steady_clock::now();
        RenderBgBlur(src, dst, s);
        printf("%s: %dx%d, %.0f ms\n", v.file, w, h,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        WritePPM(v.file, w, h, out);
    }
    printf("ALL OK\n");
    return 0;
}
