// dmltest.cpp - checks the DirectML-friendly RVM model (tools\rvm_dml.py) against the original, using
// Premiere 2023's own ONNX Runtime 1.13 (+ DirectML), with Premiere's old C++ runtime preloaded.
//   dmltest.exe <original.onnx> <dml.onnx> <frame.ppm>
#include <windows.h>

#define ORT_API_MANUAL_INIT
#include "onnxruntime_cxx_api.h"
#undef ORT_API_MANUAL_INIT

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

static const wchar_t* kPr = L"C:\\Program Files\\Adobe\\Adobe Premiere Pro 2023\\";
static HMODULE g_ort;

static bool ReadPPM(const char* path, int& w, int& h, std::vector<unsigned char>& rgb)
{
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    int maxv = 0;
    if (fscanf(f, "P6 %d %d %d", &w, &h, &maxv) != 3) { fclose(f); return false; }
    fgetc(f);
    rgb.resize(size_t(w) * h * 3);
    bool ok = fread(rgb.data(), 1, rgb.size(), f) == rgb.size();
    fclose(f);
    return ok;
}

// Area-average shrink of an RGB8 image to planar float RGB (what BgBlur feeds the model as `src`).
static std::vector<float> Planar(const std::vector<unsigned char>& rgb, int w, int h, int ow, int oh)
{
    std::vector<float> out(size_t(3) * ow * oh);
    for (int y = 0; y < oh; ++y)
        for (int x = 0; x < ow; ++x)
        {
            int x0 = x * w / ow, x1 = std::max(x0 + 1, (x + 1) * w / ow), y0 = y * h / oh, y1 = std::max(y0 + 1, (y + 1) * h / oh);
            float s[3] = {0, 0, 0};
            for (int yy = y0; yy < y1; ++yy)
                for (int xx = x0; xx < x1; ++xx)
                    for (int c = 0; c < 3; ++c) s[c] += rgb[(size_t(yy) * w + xx) * 3 + c];
            for (int c = 0; c < 3; ++c) out[size_t(c) * ow * oh + size_t(y) * ow + x] = s[c] / (255.0f * (y1 - y0) * (x1 - x0));
        }
    return out;
}

// Exactly what Resize_3 does: linear, pytorch_half_pixel, output = floor(in * scale).
static std::vector<float> ResizeLikeRVM(const std::vector<float>& src, int w, int h, float scale, int& ow, int& oh)
{
    ow = int(std::floor(w * scale));
    oh = int(std::floor(h * scale));
    std::vector<float> out(size_t(3) * ow * oh);
    auto coord = [&](int o, int outLen, int inLen) {
        float c = outLen > 1 ? (o + 0.5f) / scale - 0.5f : 0.0f;
        return std::clamp(c, 0.0f, float(inLen - 1));
    };
    for (int c = 0; c < 3; ++c)
        for (int y = 0; y < oh; ++y)
        {
            float fy = coord(y, oh, h);
            int y0 = int(fy), y1 = std::min(y0 + 1, h - 1);
            float wy = fy - y0;
            for (int x = 0; x < ow; ++x)
            {
                float fx = coord(x, ow, w);
                int x0 = int(fx), x1 = std::min(x0 + 1, w - 1);
                float wx = fx - x0;
                const float* P = &src[size_t(c) * w * h];
                float top = P[y0 * w + x0] * (1 - wx) + P[y0 * w + x1] * wx;
                float bot = P[y1 * w + x0] * (1 - wx) + P[y1 * w + x1] * wx;
                out[size_t(c) * ow * oh + size_t(y) * ow + x] = top * (1 - wy) + bot * wy;
            }
        }
    return out;
}

struct Rec
{
    std::vector<float> d[4];
    std::vector<int64_t> s[4];
};

static Ort::Session MakeSession(Ort::Env& env, const std::wstring& path, bool dml)
{
    Ort::SessionOptions o;
    o.SetIntraOpNumThreads(4);
    o.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    o.AddConfigEntry("session.intra_op.allow_spinning", "0");
    if (dml)
    {
        using Fn = OrtStatus*(ORT_API_CALL*)(OrtSessionOptions*, int);
        auto f = reinterpret_cast<Fn>(GetProcAddress(g_ort, "OrtSessionOptionsAppendExecutionProvider_DML"));
        o.DisableMemPattern();
        o.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        if (OrtStatus* st = f(o, 0)) { printf("DML append failed: %s\n", Ort::GetApi().GetErrorMessage(st)); }
    }
    return Ort::Session(env, path.c_str(), o);
}

// Original model: inputs src, r1-4, downsample_ratio -> pha (full model-input size).
static std::vector<float> RunOriginal(Ort::Session& s, const std::vector<float>& src, int w, int h, float ratio, Rec& rec)
{
    auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    int64_t srcShape[] = {1, 3, h, w}, one[] = {1}, z[] = {1, 1, 1, 1};
    float zero = 0;
    std::vector<Ort::Value> in;
    in.push_back(Ort::Value::CreateTensor<float>(mem, const_cast<float*>(src.data()), src.size(), srcShape, 4));
    for (int r = 0; r < 4; ++r)
        in.push_back(rec.d[r].empty() ? Ort::Value::CreateTensor<float>(mem, &zero, 1, z, 4)
                                      : Ort::Value::CreateTensor<float>(mem, rec.d[r].data(), rec.d[r].size(), rec.s[r].data(), rec.s[r].size()));
    in.push_back(Ort::Value::CreateTensor<float>(mem, &ratio, 1, one, 1));
    const char* inNames[] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
    const char* outNames[] = {"fgr", "pha", "r1o", "r2o", "r3o", "r4o"};
    auto out = s.Run(Ort::RunOptions{nullptr}, inNames, in.data(), in.size(), outNames, 6);
    for (int r = 0; r < 4; ++r)
    {
        auto info = out[2 + r].GetTensorTypeAndShapeInfo();
        const float* d = out[2 + r].GetTensorData<float>();
        rec.d[r].assign(d, d + info.GetElementCount());
        rec.s[r] = info.GetShape();
    }
    const float* p = out[1].GetTensorData<float>();
    return std::vector<float>(p, p + size_t(w) * h);
}

// Cut / DirectML models: inputs src_small, r1-4 -> pha_small.
static std::vector<float> RunSmall(Ort::Session& s, const std::vector<float>& small_, int sw, int sh, Rec& rec)
{
    auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    int64_t shape[] = {1, 3, sh, sw}, z[] = {1, 1, 1, 1};
    float zero = 0;
    std::vector<Ort::Value> in;
    in.push_back(Ort::Value::CreateTensor<float>(mem, const_cast<float*>(small_.data()), small_.size(), shape, 4));
    for (int r = 0; r < 4; ++r)
        in.push_back(rec.d[r].empty() ? Ort::Value::CreateTensor<float>(mem, &zero, 1, z, 4)
                                      : Ort::Value::CreateTensor<float>(mem, rec.d[r].data(), rec.d[r].size(), rec.s[r].data(), rec.s[r].size()));
    const char* inNames[] = {"src_small", "r1i", "r2i", "r3i", "r4i"};
    const char* outNames[] = {"pha_small", "r1o", "r2o", "r3o", "r4o"};
    auto out = s.Run(Ort::RunOptions{nullptr}, inNames, in.data(), in.size(), outNames, 5);
    for (int r = 0; r < 4; ++r)
    {
        auto info = out[1 + r].GetTensorTypeAndShapeInfo();
        const float* d = out[1 + r].GetTensorData<float>();
        rec.d[r].assign(d, d + info.GetElementCount());
        rec.s[r] = info.GetShape();
    }
    const float* p = out[0].GetTensorData<float>();
    return std::vector<float>(p, p + size_t(sw) * sh);
}

static void Diff(const char* what, const std::vector<float>& a, const std::vector<float>& b)
{
    double sum = 0, mx = 0; size_t over = 0;
    for (size_t i = 0; i < a.size(); ++i) { double d = std::fabs(a[i] - b[i]); sum += d; mx = std::max(mx, d); over += d > 0.02; }
    printf("  %-40s mean diff %.6f, max %.5f, %.3f%% of pixels differ by > 0.02\n", what, sum / a.size(), mx, 100.0 * over / a.size());
}

template <typename F> static double TimeIt(F f, int n)
{
    f(); // first run (DirectML compiles its shaders here)
    auto t0 = std::chrono::steady_clock::now();
    for (int k = 0; k < n; ++k) f();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / n;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 5) { printf("usage: dmltest <original.onnx> <dml_ref.onnx> <dml.onnx> <frame.ppm>\n"); return 2; }
    for (const wchar_t* dll : {L"vcruntime140.dll", L"msvcp140.dll"})
        LoadLibraryExW((std::wstring(kPr) + dll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    g_ort = LoadLibraryExW((std::wstring(kPr) + L"onnxruntime.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    using GetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)();
    Ort::Global<void>::api_ = reinterpret_cast<GetApiBaseFn>(GetProcAddress(g_ort, "OrtGetApiBase"))()->GetApi(13);

    int fw, fh;
    std::vector<unsigned char> frame;
    if (!ReadPPM(argv[4], fw, fh, frame)) { printf("cannot read frame\n"); return 1; }
    const int W = 384, H = int(std::lround(fh * 384.0 / fw / 4)) * 4;
    const float ratio = 256.0f / 384.0f;
    std::vector<float> src = Planar(frame, fw, fh, W, H);
    int sw, sh;
    std::vector<float> smallImg = ResizeLikeRVM(src, W, H, ratio, sw, sh);
    printf("model input %dx%d -> small %dx%d\n", W, H, sw, sh);

    auto wpath = [](const char* p) { return std::wstring(p, p + strlen(p)); };
    try
    {
        Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "dmltest");
        Ort::Session sOrig = MakeSession(env, wpath(argv[1]), false);
        Ort::Session sRef = MakeSession(env, wpath(argv[2]), false);
        Ort::Session sCpu = MakeSession(env, wpath(argv[3]), false);
        auto tS = std::chrono::steady_clock::now();
        Ort::Session sGpu = MakeSession(env, wpath(argv[3]), true);
        auto msSince = [](std::chrono::steady_clock::time_point t) {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        };
        printf("GPU session created in %.0f ms\n", msSince(tS));
        {
            // First GPU runs: empty memory (1x1x1x1) first, then full-size memory, then again.
            Rec rf;
            for (int k = 0; k < 4; ++k)
            {
                auto t0 = std::chrono::steady_clock::now();
                RunSmall(sGpu, smallImg, sw, sh, rf);
                printf("GPU run %d (%s memory): %.0f ms\n", k + 1, k == 0 ? "empty" : "full-size", msSince(t0));
            }
            // A fresh session whose very first run already gets full-size memory (taken from a CPU run).
            Ort::Session sGpu2 = MakeSession(env, wpath(argv[3]), true);
            Rec rcpu;
            RunSmall(sCpu, smallImg, sw, sh, rcpu);
            for (int k = 0; k < 3; ++k)
            {
                auto t0 = std::chrono::steady_clock::now();
                RunSmall(sGpu2, smallImg, sw, sh, rcpu);
                printf("GPU session 2, run %d (full-size memory from the start): %.0f ms\n", k + 1, msSince(t0));
            }
        }

        Rec rr, rc, rg;
        std::vector<float> ar, ac, ag;
        for (int k = 0; k < 3; ++k)
        {
            ar = RunSmall(sRef, smallImg, sw, sh, rr);
            ac = RunSmall(sCpu, smallImg, sw, sh, rc);
            ag = RunSmall(sGpu, smallImg, sw, sh, rg);
        }
        printf("low-res mask after 3 chained frames:\n");
        Diff("cut+Resize (CPU) vs cut+ConvTranspose (CPU):", ar, ac);
        Diff("cut+ConvTranspose: CPU vs DirectML:", ac, ag);

        Rec ro, r1, r2;
        double tOrig = TimeIt([&] { RunOriginal(sOrig, src, W, H, ratio, ro); }, 20);
        double tCpu = TimeIt([&] { RunSmall(sCpu, smallImg, sw, sh, r1); }, 20);
        double tGpu = TimeIt([&] { RunSmall(sGpu, smallImg, sw, sh, r2); }, 20);
        printf("speed per frame: original model CPU %.1f ms | new model CPU %.1f ms | new model DirectML %.1f ms\n",
            tOrig, tCpu, tGpu);
    }
    catch (const Ort::Exception& e)
    {
        printf("ORT error: %.300s\n", e.what());
        return 1;
    }
    return 0;
}
