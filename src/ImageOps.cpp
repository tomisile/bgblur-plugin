// ImageOps.cpp - image processing that does not depend on the Adobe SDK.
#include "ImageOps.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

namespace
{

// ---------------------------------------------------------------------------
// Pixel channel conversion: every type <-> float where 1.0 == white.
// ---------------------------------------------------------------------------
template <typename T> struct Chan;

template <> struct Chan<uint8_t>
{
    static float ToF(uint8_t v) { return v * (1.0f / 255.0f); }
    static uint8_t FromF(float f)
    {
        float v = f * 255.0f + 0.5f;
        return static_cast<uint8_t>(v <= 0.0f ? 0.0f : (v >= 255.0f ? 255.0f : v));
    }
};

template <> struct Chan<uint16_t> // After Effects 16-bit: 0..32768
{
    static float ToF(uint16_t v) { return v * (1.0f / 32768.0f); }
    static uint16_t FromF(float f)
    {
        float v = f * 32768.0f + 0.5f;
        return static_cast<uint16_t>(v <= 0.0f ? 0.0f : (v >= 32768.0f ? 32768.0f : v));
    }
};

template <> struct Chan<float> // Premiere 32-bit float: no clamping, super-whites are kept
{
    static float ToF(float v) { return v; }
    static float FromF(float f) { return f; }
};

template <typename T> inline T* Row(const ImageView& img, int y)
{
    return reinterpret_cast<T*>(static_cast<char*>(img.data) + static_cast<std::ptrdiff_t>(y) * img.rowBytes);
}

// Where R, G, B live inside a 4-channel pixel: Premiere BGRA (alpha at 3) or After Effects ARGB (alpha at 0).
struct RGBIndex
{
    int r, g, b;
};
RGBIndex IndicesFor(const ImageView& img)
{
    return img.alphaIndex == 0 ? RGBIndex{1, 2, 3} : RGBIndex{2, 1, 0};
}

size_t BytesPerPixel(ChannelType t)
{
    switch (t)
    {
    case ChannelType::U8: return 4;
    case ChannelType::U16: return 8;
    default: return 16;
    }
}

// ---------------------------------------------------------------------------
// Run fn(chunk, begin, end) over [0, n) split across CPU threads.
// ---------------------------------------------------------------------------
int ThreadCount()
{
    static const int n = [] {
        if (const char* e = getenv("BGBLUR_THREADS")) // profiling switch: BGBLUR_THREADS=1 runs every step on one thread
            if (atoi(e) > 0)
                return atoi(e);
        return static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1u, 16u));
    }();
    return n;
}

// One shared team of worker threads for the whole plugin, created on first use. Premiere renders several frames
// at once; previously every step of every frame started its own 8 threads, so dozens of threads fought over 4
// cores. Now all frames share these workers, and the calling thread works too, so nothing ever waits idle.
class WorkerPool
{
public:
    static WorkerPool& Get()
    {
        static WorkerPool* p = new WorkerPool(); // never freed: workers live until Premiere exits
        return *p;
    }
    void Submit(std::function<void()> task)
    {
        {
            std::lock_guard<std::mutex> lock(m_);
            q_.push_back(std::move(task));
        }
        cv_.notify_one();
    }
    int Size() const { return static_cast<int>(workers_.size()); }

private:
    WorkerPool()
    {
        // Keep BgBlur.aex loaded while its worker threads exist (they run code inside it).
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&WorkerPool::Get), &self);
        const int n = std::max(1, ThreadCount() - 1);
        for (int i = 0; i < n; ++i)
            workers_.emplace_back([this] {
                // Slightly lower priority than the AI model's threads: every frame queues for the model (it
                // needs the previous frame's memory), so the model should win the CPU when both want it.
                // (Measured: no throughput change in the benchmark, but it also leaves Premiere's own decode /
                // encode threads first in line during an export.)
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                Loop();
            });
        for (auto& t : workers_)
            t.detach();
    }
    void Loop()
    {
        for (;;)
        {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [this] { return !q_.empty(); });
                task = std::move(q_.front());
                q_.pop_front();
            }
            task();
        }
    }
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    std::vector<std::thread> workers_;
};

// Run fn(chunk, begin, end) for `numChunks` equal pieces of [0, n), using the shared workers plus this thread.
void ParallelFor(int n, int numChunks, const std::function<void(int chunk, int begin, int end)>& fn)
{
    numChunks = std::max(1, std::min(numChunks, n));
    if (numChunks == 1)
    {
        fn(0, 0, n);
        return;
    }
    struct Job
    {
        std::atomic<int> next{0};
        std::atomic<int> done{0};
        std::mutex m;
        std::condition_variable cv;
        std::exception_ptr error;
    };
    auto job = std::make_shared<Job>();
    auto work = [job, n, numChunks, &fn]() {
        for (int c; (c = job->next++) < numChunks;)
        {
            try
            {
                const int begin = static_cast<int>(static_cast<long long>(n) * c / numChunks);
                const int end = static_cast<int>(static_cast<long long>(n) * (c + 1) / numChunks);
                fn(c, begin, end);
            }
            catch (...)
            {
                std::lock_guard<std::mutex> lock(job->m);
                if (!job->error)
                    job->error = std::current_exception();
            }
            if (++job->done == numChunks)
            {
                std::lock_guard<std::mutex> lock(job->m);
                job->cv.notify_all();
            }
        }
    };
    // Helpers only take chunks while there are some left; a helper that starts late simply finds none and returns.
    // (They capture `fn` by reference, which is safe: they never touch it once all chunks are taken, and this
    // function does not return before every chunk is done.)
    const int helpers = std::min(numChunks - 1, WorkerPool::Get().Size());
    for (int i = 0; i < helpers; ++i)
        WorkerPool::Get().Submit(work);
    work();
    std::unique_lock<std::mutex> lock(job->m);
    job->cv.wait(lock, [&] { return job->done.load() == numChunks; });
    if (job->error)
        std::rethrow_exception(job->error);
}

// ---------------------------------------------------------------------------
// Gamma 2.2 <-> linear light, via lookup tables with interpolation on 0..1 (pow() beyond).
// ---------------------------------------------------------------------------
const int kLutSize = 4096;

struct GammaLuts
{
    float toLin[kLutSize + 1];
    float toGamma[kLutSize + 1];
    float toLin8[256];
    GammaLuts()
    {
        for (int i = 0; i <= kLutSize; ++i)
        {
            const double v = static_cast<double>(i) / kLutSize;
            toLin[i] = static_cast<float>(std::pow(v, 2.2));
            // toGamma is indexed by sqrt(linear value): pow(x, 1/2.2) is very steep near 0, sqrt spreads those
            // dark values over more table entries so dark tones convert accurately.
            toGamma[i] = static_cast<float>(std::pow(v * v, 1.0 / 2.2));
        }
        for (int i = 0; i < 256; ++i)
            toLin8[i] = static_cast<float>(std::pow(i / 255.0, 2.2));
    }
};

const GammaLuts& Luts()
{
    static const GammaLuts* luts = new GammaLuts(); // never freed: safe at Premiere shutdown
    return *luts;
}

inline float LutLookup(const float* lut, float v)
{
    const float f = v * kLutSize;
    const int i = static_cast<int>(f);
    const float t = f - i;
    return lut[i] + (lut[i + 1] - lut[i]) * t;
}

inline float ToLinear(float v)
{
    if (v <= 0.0f)
        return 0.0f;
    if (v >= 1.0f)
        return std::pow(v, 2.2f);
    return LutLookup(Luts().toLin, v);
}

inline float ToGamma(float v)
{
    if (v <= 0.0f)
        return 0.0f;
    if (v >= 1.0f)
        return std::pow(v, 1.0f / 2.2f);
    return LutLookup(Luts().toGamma, std::sqrt(v));
}

template <typename T> inline float ChanToLinear(T v) { return ToLinear(Chan<T>::ToF(v)); }
template <> inline float ChanToLinear<uint8_t>(uint8_t v) { return Luts().toLin8[v]; }

// ---------------------------------------------------------------------------
// Final composite: person (src) over the enlarged bokeh image.
// ---------------------------------------------------------------------------
template <typename T>
void CompositeBokehT(const ImageView& src, const ImageView& dst, const float* alpha, const std::vector<float>& bokeh,
    int bw, int bh, float mix)
{
    const RGBIndex ix = IndicesFor(src);
    const int w = std::min(src.width, dst.width);
    const int h = std::min(src.height, dst.height);
    const size_t plane = static_cast<size_t>(bw) * bh;
    const float sx = static_cast<float>(bw) / src.width;
    const float sy = static_cast<float>(bh) / src.height;
    const int a = src.alphaIndex;

    ParallelFor(h, ThreadCount(), [&](int, int y0, int y1) {
        for (int y = y0; y < y1; ++y)
        {
            float fy = std::clamp((y + 0.5f) * sy - 0.5f, 0.0f, static_cast<float>(bh - 1));
            int ya = static_cast<int>(fy);
            int yb = std::min(ya + 1, bh - 1);
            float wy = fy - ya;
            const T* s = Row<T>(src, y);
            T* d = Row<T>(dst, y);
            const float* al = alpha ? alpha + static_cast<size_t>(y) * src.width : nullptr;
            for (int x = 0; x < w; ++x)
            {
                if (al && al[x] >= 1.0f)
                {
                    // Fully the person (or protected): the original pixel, no background needed.
                    for (int c = 0; c < 4; ++c)
                        d[4 * x + c] = s[4 * x + c];
                    continue;
                }
                float fx = std::clamp((x + 0.5f) * sx - 0.5f, 0.0f, static_cast<float>(bw - 1));
                int xa = static_cast<int>(fx);
                int xb = std::min(xa + 1, bw - 1);
                float wx = fx - xa;
                const size_t i00 = static_cast<size_t>(ya) * bw + xa, i01 = static_cast<size_t>(ya) * bw + xb;
                const size_t i10 = static_cast<size_t>(yb) * bw + xa, i11 = static_cast<size_t>(yb) * bw + xb;
                const int chan[3] = {ix.r, ix.g, ix.b};
                const float keep = al ? std::clamp(al[x], 0.0f, 1.0f) : 0.0f;
                const float m = al ? mix : 1.0f;
                for (int c = 0; c < 3; ++c)
                {
                    const float* P = bokeh.data() + c * plane;
                    float top = P[i00] + (P[i01] - P[i00]) * wx;
                    float bot = P[i10] + (P[i11] - P[i10]) * wx;
                    const float b = top + (bot - top) * wy;
                    const float o = Chan<T>::ToF(s[4 * x + chan[c]]);
                    const float res = keep * o + (1.0f - keep) * b;
                    d[4 * x + chan[c]] = Chan<T>::FromF(o + m * (res - o));
                }
                d[4 * x + a] = s[4 * x + a];
            }
        }
    });
}

template <typename T>
void ResizeToPlanarLinearT(const ImageView& src, int outW, int outH, float* rgb, const std::vector<float>* only)
{
    const RGBIndex ix = IndicesFor(src);
    const size_t plane = static_cast<size_t>(outW) * outH;
    const double sx = static_cast<double>(src.width) / outW;
    const double sy = static_cast<double>(src.height) / outH;
    // This image is only used for the background, which gets blurred heavily afterwards, so it is enough to
    // average about every 2nd (3rd...) pixel of each block in each direction once blocks are >= ~2.25 px.
    const int step = std::max(1, static_cast<int>(std::lround(std::min(sx, sy) / 1.5)));

    ParallelFor(outH, ThreadCount(), [&](int, int oy0, int oy1) {
        for (int oy = oy0; oy < oy1; ++oy)
        {
            int y0 = std::min(static_cast<int>(oy * sy), src.height - 1);
            int y1 = std::clamp(static_cast<int>((oy + 1) * sy), y0 + 1, src.height);
            for (int ox = 0; ox < outW; ++ox)
            {
                const size_t oi = static_cast<size_t>(oy) * outW + ox;
                if (only && (*only)[oi] <= 0.0f)
                {
                    rgb[oi] = rgb[plane + oi] = rgb[2 * plane + oi] = 0.0f; // not needed (painted out later)
                    continue;
                }
                int x0 = std::min(static_cast<int>(ox * sx), src.width - 1);
                int x1 = std::clamp(static_cast<int>((ox + 1) * sx), x0 + 1, src.width);
                float sr = 0, sg = 0, sb = 0;
                int count = 0;
                for (int y = y0; y < y1; y += step)
                {
                    const T* p = Row<T>(src, y);
                    for (int x = x0; x < x1; x += step)
                    {
                        sr += ChanToLinear<T>(p[4 * x + ix.r]);
                        sg += ChanToLinear<T>(p[4 * x + ix.g]);
                        sb += ChanToLinear<T>(p[4 * x + ix.b]);
                        ++count;
                    }
                }
                const float inv = 1.0f / static_cast<float>(count);
                const size_t i = static_cast<size_t>(oy) * outW + ox;
                rgb[i] = sr * inv;
                rgb[plane + i] = sg * inv;
                rgb[2 * plane + i] = sb * inv;
            }
        }
    });
}

template <typename T> void FillSolidT(const ImageView& dst, float r, float g, float b)
{
    const RGBIndex ix = IndicesFor(dst);
    T px[4];
    px[ix.r] = Chan<T>::FromF(r);
    px[ix.g] = Chan<T>::FromF(g);
    px[ix.b] = Chan<T>::FromF(b);
    px[dst.alphaIndex] = Chan<T>::FromF(1.0f);
    for (int y = 0; y < dst.height; ++y)
    {
        T* d = Row<T>(dst, y);
        for (int x = 0; x < dst.width; ++x)
            for (int c = 0; c < 4; ++c)
                d[4 * x + c] = px[c];
    }
}

template <typename T> void ResizeToPlanarRGBT(const ImageView& src, int outW, int outH, float* rgb)
{
    const RGBIndex ix = IndicesFor(src);
    const size_t plane = static_cast<size_t>(outW) * outH;
    const double sx = static_cast<double>(src.width) / outW;
    const double sy = static_cast<double>(src.height) / outH;

    ParallelFor(outH, ThreadCount(), [&](int, int oy0, int oy1) {
        for (int oy = oy0; oy < oy1; ++oy)
        {
            // Block of source rows/columns that this output pixel covers (at least one).
            int y0 = std::min(static_cast<int>(oy * sy), src.height - 1);
            int y1 = std::clamp(static_cast<int>((oy + 1) * sy), y0 + 1, src.height);
            for (int ox = 0; ox < outW; ++ox)
            {
                int x0 = std::min(static_cast<int>(ox * sx), src.width - 1);
                int x1 = std::clamp(static_cast<int>((ox + 1) * sx), x0 + 1, src.width);
                float sr = 0, sg = 0, sb = 0;
                for (int y = y0; y < y1; ++y)
                {
                    const T* p = Row<T>(src, y);
                    for (int x = x0; x < x1; ++x)
                    {
                        sr += Chan<T>::ToF(p[4 * x + ix.r]);
                        sg += Chan<T>::ToF(p[4 * x + ix.g]);
                        sb += Chan<T>::ToF(p[4 * x + ix.b]);
                    }
                }
                const float inv = 1.0f / static_cast<float>((y1 - y0) * (x1 - x0));
                const size_t i = static_cast<size_t>(oy) * outW + ox;
                rgb[i] = std::clamp(sr * inv, 0.0f, 1.0f); // the model expects 0..1
                rgb[plane + i] = std::clamp(sg * inv, 0.0f, 1.0f);
                rgb[2 * plane + i] = std::clamp(sb * inv, 0.0f, 1.0f);
            }
        }
    });
}

template <typename T> void WriteGrayViewT(const float* alpha, const ImageView& dst)
{
    const RGBIndex ix = IndicesFor(dst);
    const T opaque = Chan<T>::FromF(1.0f);
    ParallelFor(dst.height, ThreadCount(), [&](int, int y0, int y1) {
        for (int y = y0; y < y1; ++y)
        {
            const float* a = alpha + static_cast<size_t>(y) * dst.width;
            T* d = Row<T>(dst, y);
            for (int x = 0; x < dst.width; ++x)
            {
                const T v = Chan<T>::FromF(std::clamp(a[x], 0.0f, 1.0f));
                d[4 * x + ix.r] = v;
                d[4 * x + ix.g] = v;
                d[4 * x + ix.b] = v;
                d[4 * x + dst.alphaIndex] = opaque;
            }
        }
    });
}

// Luminance (0..1) of each full-resolution pixel times the guided-filter coefficients, upsampled bilinearly.
template <typename T>
void GuidedApplyT(const std::vector<float>& A, const std::vector<float>& B, int lw, int lh, const ImageView& hi,
    float* out)
{
    const RGBIndex ix = IndicesFor(hi);
    const float sx = static_cast<float>(lw) / hi.width;
    const float sy = static_cast<float>(lh) / hi.height;
    ParallelFor(hi.height, ThreadCount(), [&](int, int y0, int y1) {
        for (int y = y0; y < y1; ++y)
        {
            float fy = std::clamp((y + 0.5f) * sy - 0.5f, 0.0f, static_cast<float>(lh - 1));
            int ya = static_cast<int>(fy);
            int yb = std::min(ya + 1, lh - 1);
            float wy = fy - ya;
            const float* Aa = &A[static_cast<size_t>(ya) * lw];
            const float* Ab = &A[static_cast<size_t>(yb) * lw];
            const float* Ba = &B[static_cast<size_t>(ya) * lw];
            const float* Bb = &B[static_cast<size_t>(yb) * lw];
            const T* p = Row<T>(hi, y);
            float* o = out + static_cast<size_t>(y) * hi.width;
            for (int x = 0; x < hi.width; ++x)
            {
                float fx = std::clamp((x + 0.5f) * sx - 0.5f, 0.0f, static_cast<float>(lw - 1));
                int xa = static_cast<int>(fx);
                int xb = std::min(xa + 1, lw - 1);
                float wx = fx - xa;
                float a0 = Aa[xa] + (Aa[xb] - Aa[xa]) * wx, a1 = Ab[xa] + (Ab[xb] - Ab[xa]) * wx;
                float b0 = Ba[xa] + (Ba[xb] - Ba[xa]) * wx, b1 = Bb[xa] + (Bb[xb] - Bb[xa]) * wx;
                float a = a0 + (a1 - a0) * wy;
                float b = b0 + (b1 - b0) * wy;
                if (std::fabs(a) < 1e-4f)
                {
                    // Away from edges the fit is flat (a ~ 0): brightness does not matter, skip reading the pixel.
                    o[x] = std::clamp(b, 0.0f, 1.0f);
                    continue;
                }
                float lum = std::clamp(0.299f * Chan<T>::ToF(p[4 * x + ix.r]) + 0.587f * Chan<T>::ToF(p[4 * x + ix.g]) +
                                           0.114f * Chan<T>::ToF(p[4 * x + ix.b]),
                    0.0f, 1.0f);
                o[x] = std::clamp(a * lum + b, 0.0f, 1.0f);
            }
        }
    });
}

// ---------------------------------------------------------------------------
// Single-channel helpers
// ---------------------------------------------------------------------------

// Sliding-window max (or min) over each row, window [x - r, x + r] clipped to the row. O(1) per pixel.
void RowsExtreme(const float* in, float* out, int w, int h, int r, bool isMax)
{
    ParallelFor(h, ThreadCount(), [&](int, int y0, int y1) {
        std::vector<int> dq(static_cast<size_t>(w)); // monotonic deque of indices
        for (int y = y0; y < y1; ++y)
        {
            const float* s = in + static_cast<size_t>(y) * w;
            float* d = out + static_cast<size_t>(y) * w;
            int head = 0, tail = 0, next = 0;
            auto better = [&](float a, float b) { return isMax ? a >= b : a <= b; };
            for (int x = 0; x < w; ++x)
            {
                const int hiIdx = std::min(x + r, w - 1);
                for (; next <= hiIdx; ++next)
                {
                    while (tail > head && better(s[next], s[dq[tail - 1]]))
                        --tail;
                    dq[tail++] = next;
                }
                while (dq[head] < x - r)
                    ++head;
                d[x] = s[dq[head]];
            }
        }
    });
}

void Transpose(const float* in, float* out, int w, int h)
{
    const int B = 32;
    const int blocksY = (h + B - 1) / B;
    ParallelFor(blocksY, ThreadCount(), [&](int, int b0, int b1) {
        for (int by = b0; by < b1; ++by)
            for (int bx = 0; bx < w; bx += B)
                for (int y = by * B; y < std::min((by + 1) * B, h); ++y)
                    for (int x = bx; x < std::min(bx + B, w); ++x)
                        out[static_cast<size_t>(x) * h + y] = in[static_cast<size_t>(y) * w + x];
    });
}

void ExtremeFilterGray(std::vector<float>& img, int w, int h, int r, bool isMax)
{
    if (r <= 0 || w <= 0 || h <= 0)
        return;
    std::vector<float> a(img.size()), b(img.size());
    RowsExtreme(img.data(), a.data(), w, h, r, isMax);
    Transpose(a.data(), b.data(), w, h);      // columns become rows (image is now h wide, w tall)
    RowsExtreme(b.data(), a.data(), h, w, r, isMax);
    Transpose(a.data(), img.data(), h, w);
}

// Label 4-connected regions where inside(i) is true. Returns label per pixel (-1 = outside) and region sizes,
// and whether each region touches the image border.
struct Regions
{
    std::vector<int> label;
    std::vector<int> size;
    std::vector<bool> touchesBorder;
};

template <typename Pred> Regions LabelRegions(int w, int h, Pred inside)
{
    Regions R;
    R.label.assign(static_cast<size_t>(w) * h, -1);
    std::vector<int> stack;
    for (int start = 0; start < w * h; ++start)
    {
        if (R.label[start] != -1 || !inside(start))
            continue;
        const int id = static_cast<int>(R.size.size());
        R.size.push_back(0);
        R.touchesBorder.push_back(false);
        stack.clear();
        stack.push_back(start);
        R.label[start] = id;
        while (!stack.empty())
        {
            const int i = stack.back();
            stack.pop_back();
            ++R.size[id];
            const int x = i % w, y = i / w;
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1)
                R.touchesBorder[id] = true;
            const int nb[4] = {x > 0 ? i - 1 : -1, x < w - 1 ? i + 1 : -1, y > 0 ? i - w : -1, y < h - 1 ? i + w : -1};
            for (int j : nb)
                if (j >= 0 && R.label[j] == -1 && inside(j))
                {
                    R.label[j] = id;
                    stack.push_back(j);
                }
        }
    }
    return R;
}

} // namespace

// =============================================================================================
// Public functions
// =============================================================================================

void CompositeBokeh(const ImageView& src, const ImageView& dst, const float* alpha, const std::vector<float>& bokeh,
    int bw, int bh, float mix)
{
    if (bw <= 0 || bh <= 0 || bokeh.size() < static_cast<size_t>(3) * bw * bh)
    {
        CopyImage(src, dst);
        return;
    }
    mix = std::clamp(mix, 0.0f, 1.0f);
    switch (src.type)
    {
    case ChannelType::U8: CompositeBokehT<uint8_t>(src, dst, alpha, bokeh, bw, bh, mix); break;
    case ChannelType::U16: CompositeBokehT<uint16_t>(src, dst, alpha, bokeh, bw, bh, mix); break;
    case ChannelType::F32: CompositeBokehT<float>(src, dst, alpha, bokeh, bw, bh, mix); break;
    }
}

void ResizeToPlanarLinear(
    const ImageView& src, int outW, int outH, std::vector<float>& rgb, const std::vector<float>* onlyWhere)
{
    rgb.resize(static_cast<size_t>(3) * outW * outH); // may throw std::bad_alloc
    if (onlyWhere && onlyWhere->size() < static_cast<size_t>(outW) * outH)
        onlyWhere = nullptr;
    switch (src.type)
    {
    case ChannelType::U8: ResizeToPlanarLinearT<uint8_t>(src, outW, outH, rgb.data(), onlyWhere); break;
    case ChannelType::U16: ResizeToPlanarLinearT<uint16_t>(src, outW, outH, rgb.data(), onlyWhere); break;
    case ChannelType::F32: ResizeToPlanarLinearT<float>(src, outW, outH, rgb.data(), onlyWhere); break;
    }
}

void ResizeGray(const std::vector<float>& in, int w, int h, int outW, int outH, std::vector<float>& out)
{
    out.assign(static_cast<size_t>(outW) * outH, 0.0f);
    const double sx = static_cast<double>(w) / outW;
    const double sy = static_cast<double>(h) / outH;
    const int step = std::max(1, static_cast<int>(std::min(sx, sy) / 2.0)); // sparse sampling for big factors
    ParallelFor(outH, ThreadCount(), [&](int, int oy0, int oy1) {
        for (int oy = oy0; oy < oy1; ++oy)
        {
            int y0 = std::min(static_cast<int>(oy * sy), h - 1);
            int y1 = std::clamp(static_cast<int>((oy + 1) * sy), y0 + 1, h);
            for (int ox = 0; ox < outW; ++ox)
            {
                int x0 = std::min(static_cast<int>(ox * sx), w - 1);
                int x1 = std::clamp(static_cast<int>((ox + 1) * sx), x0 + 1, w);
                float s = 0;
                int count = 0;
                for (int y = y0; y < y1; y += step)
                    for (int x = x0; x < x1; x += step, ++count)
                        s += in[static_cast<size_t>(y) * w + x];
                out[static_cast<size_t>(oy) * outW + ox] = s / static_cast<float>(count);
            }
        }
    });
}

void ApplyProtectBottom(std::vector<float>& alpha, int w, int h, float fraction, float fadeFraction)
{
    if (fraction <= 0.0f)
        return;
    const float line = h * (1.0f - std::min(fraction, 1.0f)); // rows at or below this are fully protected
    const float fade = std::max(1.0f, h * fadeFraction);
    for (int y = 0; y < h; ++y)
    {
        float t = std::clamp((y - (line - fade)) / fade, 0.0f, 1.0f);
        t = t * t * (3.0f - 2.0f * t); // smoothstep: gentle start and end of the fade
        if (t <= 0.0f)
            continue;
        float* a = &alpha[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x)
            a[x] = std::max(a[x], t);
    }
}

void PushPullFill(std::vector<float>& rgb, const std::vector<float>& weight, int w, int h)
{
    // Level 0 is the image itself; each next level halves the size. "Push" builds weighted averages of the
    // known pixels going down to 1x1; "pull" comes back up, filling each level's unknown pixels from the
    // coarser level, so holes get a smooth blend of the colours all around them.
    struct Level
    {
        int w, h;
        std::vector<float> col; // planar RGB
        std::vector<float> wt;  // 0..1
    };
    std::vector<Level> L;
    L.push_back({w, h, rgb, std::vector<float>(weight.begin(), weight.begin() + static_cast<size_t>(w) * h)});
    for (float& v : L[0].wt)
        v = std::clamp(v, 0.0f, 1.0f);

    while (L.back().w > 1 || L.back().h > 1)
    {
        const Level& f = L.back();
        Level c;
        c.w = (f.w + 1) / 2;
        c.h = (f.h + 1) / 2;
        const size_t fp = static_cast<size_t>(f.w) * f.h, cp = static_cast<size_t>(c.w) * c.h;
        c.col.assign(3 * cp, 0.0f);
        c.wt.assign(cp, 0.0f);
        for (int y = 0; y < c.h; ++y)
            for (int x = 0; x < c.w; ++x)
            {
                float sw = 0, s[3] = {0, 0, 0};
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx)
                    {
                        int fx = 2 * x + dx, fy = 2 * y + dy;
                        if (fx >= f.w || fy >= f.h)
                            continue;
                        const size_t i = static_cast<size_t>(fy) * f.w + fx;
                        const float wt = f.wt[i];
                        sw += wt;
                        for (int k = 0; k < 3; ++k)
                            s[k] += wt * f.col[k * fp + i];
                    }
                const size_t o = static_cast<size_t>(y) * c.w + x;
                for (int k = 0; k < 3; ++k)
                    c.col[k * cp + o] = sw > 0 ? s[k] / sw : 0.0f;
                c.wt[o] = std::min(1.0f, sw);
            }
        L.push_back(std::move(c));
    }

    for (int l = static_cast<int>(L.size()) - 2; l >= 0; --l)
    {
        Level& f = L[l];
        const Level& c = L[l + 1];
        const size_t fp = static_cast<size_t>(f.w) * f.h, cp = static_cast<size_t>(c.w) * c.h;
        ParallelFor(f.h, ThreadCount(), [&](int, int y0, int y1) {
            for (int y = y0; y < y1; ++y)
            {
                float fy = std::clamp((y + 0.5f) * 0.5f - 0.5f, 0.0f, static_cast<float>(c.h - 1));
                int ya = static_cast<int>(fy), yb = std::min(ya + 1, c.h - 1);
                float wy = fy - ya;
                for (int x = 0; x < f.w; ++x)
                {
                    const size_t i = static_cast<size_t>(y) * f.w + x;
                    const float wt = f.wt[i];
                    if (wt >= 1.0f)
                        continue;
                    float fx = std::clamp((x + 0.5f) * 0.5f - 0.5f, 0.0f, static_cast<float>(c.w - 1));
                    int xa = static_cast<int>(fx), xb = std::min(xa + 1, c.w - 1);
                    float wx = fx - xa;
                    for (int k = 0; k < 3; ++k)
                    {
                        const float* P = c.col.data() + k * cp;
                        float top = P[ya * c.w + xa] + (P[ya * c.w + xb] - P[ya * c.w + xa]) * wx;
                        float bot = P[yb * c.w + xa] + (P[yb * c.w + xb] - P[yb * c.w + xa]) * wx;
                        float up = top + (bot - top) * wy;
                        f.col[k * fp + i] = wt * f.col[k * fp + i] + (1.0f - wt) * up;
                    }
                }
            }
        });
    }
    rgb = std::move(L[0].col);
}

void LensBlur(std::vector<float>& rgb, int w, int h, float radius, float highlight, const std::vector<float>* onlyWhere)
{
    const size_t n = static_cast<size_t>(w) * h;
    if (onlyWhere && onlyWhere->size() < n)
        onlyWhere = nullptr;
    if (n == 0)
        return;

    // Highlight boost: pixels brighter than kThreshold (linear light) are multiplied by up to 1 + kMaxBoost,
    // so after blurring they still stand out as bright discs instead of fading into the surroundings.
    const float kThreshold = 0.45f; // linear; about 0.70 in normal (gamma) brightness
    const float kMaxBoost = 8.0f;
    const float k = std::clamp(highlight, 0.0f, 1.0f) * kMaxBoost;
    auto lumOf = [](float r, float g, float b) { return 0.2126f * r + 0.7152f * g + 0.0722f * b; };
    auto gain = [&](float L) {
        float t = std::clamp((L - kThreshold) / (1.0f - kThreshold), 0.0f, 1.0f);
        return 1.0f + k * t * t * (3.0f - 2.0f * t);
    };
    float* R = rgb.data();
    float* G = R + n;
    float* B = G + n;
    if (k > 0.0f)
        ParallelFor(h, ThreadCount(), [&](int, int y0, int y1) {
            for (size_t i = static_cast<size_t>(y0) * w; i < static_cast<size_t>(y1) * w; ++i)
            {
                const float g = gain(lumOf(R[i], G[i], B[i]));
                R[i] *= g;
                G[i] *= g;
                B[i] *= g;
            }
        });

    // Disc blur. Each disc row is a horizontal segment of half-width sqrt(r^2 - dy^2); segments are summed with
    // per-row prefix sums, and the two end pixels get fractional weights so the disc edge is smooth.
    if (radius >= 0.5f)
    {
        const int Ri = static_cast<int>(std::ceil(radius));
        std::vector<int> segK(2 * Ri + 1);
        std::vector<float> segF(2 * Ri + 1);
        std::vector<char> segOn(2 * Ri + 1);
        double total = 0;
        for (int dy = -Ri; dy <= Ri; ++dy)
        {
            // Row dy covers the pixels with dx^2 + dy^2 <= r^2 (so the disc is equally tall and wide), plus a
            // fractional pixel at each end for a smooth edge.
            const float hw2 = radius * radius - static_cast<float>(dy * dy);
            const float hw = hw2 > 0 ? std::sqrt(hw2) : 0.0f;
            const int j = dy + Ri;
            segOn[j] = hw2 >= 0.0f;
            segK[j] = std::min(Ri, static_cast<int>(hw));
            segF[j] = std::min(1.0f, hw - segK[j]);
            if (segK[j] >= Ri)
                segF[j] = 0.0f; // never reach outside the padded row
            if (segOn[j])
                total += 2.0 * segK[j] + 1.0 + 2.0 * segF[j];
        }
        const float norm = static_cast<float>(1.0 / total);
        const int pad = Ri + 1;
        const int pw = w + 2 * pad; // padded row length (edges repeated)

        std::vector<double> prefix(static_cast<size_t>(h) * (pw + 1));
        std::vector<float> padded(static_cast<size_t>(h) * pw);
        std::vector<float> out(n);
        for (int c = 0; c < 3; ++c)
        {
            float* P = rgb.data() + c * n;
            ParallelFor(h, ThreadCount(), [&](int, int y0, int y1) {
                for (int y = y0; y < y1; ++y)
                {
                    float* row = &padded[static_cast<size_t>(y) * pw];
                    double* pre = &prefix[static_cast<size_t>(y) * (pw + 1)];
                    const float* s = P + static_cast<size_t>(y) * w;
                    for (int i = 0; i < pw; ++i)
                        row[i] = s[std::clamp(i - pad, 0, w - 1)];
                    pre[0] = 0;
                    for (int i = 0; i < pw; ++i)
                        pre[i + 1] = pre[i] + row[i];
                }
            });
            ParallelFor(h, ThreadCount(), [&](int, int y0, int y1) {
                std::vector<std::pair<int, int>> spans; // runs of pixels on this row that must be computed
                for (int y = y0; y < y1; ++y)
                {
                    float* o = &out[static_cast<size_t>(y) * w];
                    const float* in = P + static_cast<size_t>(y) * w;
                    spans.clear();
                    if (!onlyWhere)
                        spans.push_back({0, w});
                    else
                    {
                        const float* vis = onlyWhere->data() + static_cast<size_t>(y) * w;
                        for (int x = 0; x < w;)
                        {
                            while (x < w && vis[x] <= 0.0f)
                                ++x;
                            const int s0 = x;
                            while (x < w && vis[x] > 0.0f)
                                ++x;
                            if (x > s0)
                                spans.push_back({s0, x});
                        }
                        std::copy(in, in + w, o); // hidden pixels keep their unblurred value (never shown)
                    }
                    for (auto& sp : spans)
                        std::fill(o + sp.first, o + sp.second, 0.0f);
                    for (int dy = -Ri; dy <= Ri && !spans.empty(); ++dy)
                    {
                        const int j = dy + Ri;
                        if (!segOn[j])
                            continue;
                        const int yy = std::clamp(y + dy, 0, h - 1);
                        const float* row = &padded[static_cast<size_t>(yy) * pw];
                        const double* pre = &prefix[static_cast<size_t>(yy) * (pw + 1)];
                        const int kk = segK[j];
                        const float ff = segF[j];
                        for (auto& sp : spans)
                            for (int x = sp.first; x < sp.second; ++x)
                            {
                                const int cx = x + pad;
                                float v = static_cast<float>(pre[cx + kk + 1] - pre[cx - kk]);
                                if (ff > 0.0f)
                                    v += ff * (row[cx - kk - 1] + row[cx + kk + 1]);
                                o[x] += v;
                            }
                    }
                    for (auto& sp : spans)
                        for (int x = sp.first; x < sp.second; ++x)
                            o[x] *= norm;
                }
            });
            std::copy(out.begin(), out.end(), P);
        }
    }

    // Undo the boost: find the original brightness L whose boosted value L * gain(L) equals the blurred
    // brightness, and scale back. Ordinary areas are unchanged; spread-out highlights stay brighter than before.
    if (k > 0.0f)
        ParallelFor(h, ThreadCount(), [&](int, int y0, int y1) {
            for (size_t i = static_cast<size_t>(y0) * w; i < static_cast<size_t>(y1) * w; ++i)
            {
                const float L2 = lumOf(R[i], G[i], B[i]);
                if (L2 <= kThreshold)
                    continue;
                float lo = kThreshold, hi = L2; // L * gain(L) is increasing, and L <= L2
                for (int it = 0; it < 14; ++it)
                {
                    const float mid = 0.5f * (lo + hi);
                    if (mid * gain(mid) < L2)
                        lo = mid;
                    else
                        hi = mid;
                }
                const float s = 0.5f * (lo + hi) / L2;
                R[i] *= s;
                G[i] *= s;
                B[i] *= s;
            }
        });
}

void LinearToGamma(std::vector<float>& rgb)
{
    const int rows = static_cast<int>(std::min<size_t>(rgb.size(), 1u << 30) / 4096 + 1);
    ParallelFor(rows, ThreadCount(), [&](int, int r0, int r1) {
        const size_t a = static_cast<size_t>(r0) * 4096, b = std::min(rgb.size(), static_cast<size_t>(r1) * 4096);
        for (size_t i = a; i < b; ++i)
            rgb[i] = ToGamma(rgb[i]);
    });
}

void CopyImage(const ImageView& src, const ImageView& dst)
{
    const int w = std::min(src.width, dst.width);
    const int h = std::min(src.height, dst.height);
    const size_t rowLen = static_cast<size_t>(w) * BytesPerPixel(src.type);
    for (int y = 0; y < h; ++y)
        std::memcpy(Row<char>(dst, y), Row<char>(src, y), rowLen);
}

void FillSolid(const ImageView& dst, float r, float g, float b)
{
    switch (dst.type)
    {
    case ChannelType::U8: FillSolidT<uint8_t>(dst, r, g, b); break;
    case ChannelType::U16: FillSolidT<uint16_t>(dst, r, g, b); break;
    case ChannelType::F32: FillSolidT<float>(dst, r, g, b); break;
    }
}

void ResizeToPlanarRGB(const ImageView& src, int outW, int outH, std::vector<float>& rgb)
{
    rgb.resize(static_cast<size_t>(3) * outW * outH); // may throw std::bad_alloc
    switch (src.type)
    {
    case ChannelType::U8: ResizeToPlanarRGBT<uint8_t>(src, outW, outH, rgb.data()); break;
    case ChannelType::U16: ResizeToPlanarRGBT<uint16_t>(src, outW, outH, rgb.data()); break;
    case ChannelType::F32: ResizeToPlanarRGBT<float>(src, outW, outH, rgb.data()); break;
    }
}

void WriteGrayView(const float* alpha, const ImageView& dst)
{
    switch (dst.type)
    {
    case ChannelType::U8: WriteGrayViewT<uint8_t>(alpha, dst); break;
    case ChannelType::U16: WriteGrayViewT<uint16_t>(alpha, dst); break;
    case ChannelType::F32: WriteGrayViewT<float>(alpha, dst); break;
    }
}

void BoxBlurGray(std::vector<float>& img, int w, int h, int r)
{
    if (r <= 0 || w <= 0 || h <= 0)
        return;
    std::vector<float> tmp(img.size());
    const float norm = 1.0f / (2 * r + 1);

    ParallelFor(h, ThreadCount(), [&](int, int y0, int y1) {
        for (int y = y0; y < y1; ++y)
        {
            const float* s = &img[static_cast<size_t>(y) * w];
            float* o = &tmp[static_cast<size_t>(y) * w];
            double sum = 0;
            for (int i = -r; i <= r; ++i)
                sum += s[std::clamp(i, 0, w - 1)];
            for (int x = 0; x < w; ++x)
            {
                o[x] = static_cast<float>(sum) * norm;
                sum += s[std::min(x + r + 1, w - 1)] - s[std::max(x - r, 0)];
            }
        }
    });

    const int strips = std::max(1, std::min(ThreadCount(), w));
    std::vector<std::vector<double>> sums(strips);
    for (int t = 0; t < strips; ++t)
        sums[t].assign(static_cast<size_t>(w) / strips + 2, 0.0);
    ParallelFor(w, strips, [&](int t, int x0, int x1) {
        double* sum = sums[t].data();
        const int n = x1 - x0;
        auto row = [&](int y) { return &tmp[static_cast<size_t>(std::clamp(y, 0, h - 1)) * w + x0]; };
        std::fill(sum, sum + n, 0.0);
        for (int i = -r; i <= r; ++i)
        {
            const float* p = row(i);
            for (int k = 0; k < n; ++k)
                sum[k] += p[k];
        }
        for (int y = 0; y < h; ++y)
        {
            float* d = &img[static_cast<size_t>(y) * w + x0];
            for (int k = 0; k < n; ++k)
                d[k] = static_cast<float>(sum[k]) * norm;
            const float* add = row(y + r + 1);
            const float* sub = row(y - r);
            for (int k = 0; k < n; ++k)
                sum[k] += add[k] - sub[k];
        }
    });
}

void MaxFilterGray(std::vector<float>& img, int w, int h, int radius) { ExtremeFilterGray(img, w, h, radius, true); }
void MinFilterGray(std::vector<float>& img, int w, int h, int radius) { ExtremeFilterGray(img, w, h, radius, false); }

void CleanupMatte(std::vector<float>& alpha, int w, int h, float protectBottom, float protectFade)
{
    const int n = w * h;
    if (n <= 0)
        return;

    // 1. Remove separate foreground blobs smaller than 0.1% of the frame (stray specks).
    {
        Regions fg = LabelRegions(w, h, [&](int i) { return alpha[i] >= 0.5f; });
        const int minArea = std::max(1, n / 1000);
        for (int i = 0; i < n; ++i)
            if (fg.label[i] >= 0 && fg.size[fg.label[i]] < minArea)
                alpha[i] = 0.0f;
    }

    // 2. Fill background holes enclosed by the person (e.g. a dark microphone in front of the body).
    //    - The Protect Bottom area, including its fade zone, counts as "person" here, so a hole closed off at the
    //      bottom by it is enclosed.
    //    - Holes touching the protected area may be up to 6% of the frame (things in front of the person at the
    //      bottom: mic, hands, desk items); other holes up to 2%. Larger enclosed areas are kept as background.
    {
        const int protectRow = protectBottom > 0.0f
            ? std::clamp(static_cast<int>(std::ceil(h * (1.0f - std::min(protectBottom + protectFade, 1.0f)))), 0, h)
            : h; // rows at or below this are protected
        Regions bg = LabelRegions(w, h, [&](int i) { return alpha[i] < 0.5f && i / w < protectRow; });
        std::vector<char> touchesProtect(bg.size.size(), 0);
        if (protectRow > 0 && protectRow < h)
            for (int x = 0; x < w; ++x)
            {
                const int l = bg.label[static_cast<size_t>(protectRow - 1) * w + x];
                if (l >= 0)
                    touchesProtect[l] = 1;
            }
        std::vector<char> filled(bg.size.size(), 0);
        for (int i = 0; i < n; ++i)
        {
            const int l = bg.label[i];
            if (l < 0 || bg.touchesBorder[l])
                continue;
            const int maxHole = touchesProtect[l] ? n * 6 / 100 : n / 50;
            if (bg.size[l] <= maxHole)
            {
                alpha[i] = 1.0f;
                filled[l] = 1;
            }
        }
        // A filled hole that touches the protected area continues straight down into it (through the fade zone),
        // so the base of e.g. the microphone does not get partly blurred where the protection is still fading in.
        if (protectRow > 0 && protectRow < h)
            for (int x = 0; x < w; ++x)
            {
                const int l = bg.label[static_cast<size_t>(protectRow - 1) * w + x];
                if (l < 0 || !filled[l])
                    continue;
                for (int y = protectRow; y < h && alpha[static_cast<size_t>(y) * w + x] < 0.5f; ++y)
                    alpha[static_cast<size_t>(y) * w + x] = 1.0f;
            }
    }

    std::vector<float> solid(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        solid[i] = alpha[i] >= 0.5f ? 1.0f : 0.0f;

    // 3. Faint haze more than 6 px (low-res) away from the person -> pure background.
    {
        std::vector<float> nearPerson = solid;
        MaxFilterGray(nearPerson, w, h, 6);
        for (int i = 0; i < n; ++i)
            if (nearPerson[i] == 0.0f)
                alpha[i] = 0.0f;
    }

    // 4. More than 3 px (low-res) inside the outline -> fully opaque (no grey patches inside the body).
    {
        std::vector<float> core = solid;
        MinFilterGray(core, w, h, 3);
        for (int i = 0; i < n; ++i)
            if (core[i] == 1.0f)
                alpha[i] = 1.0f;
    }
}

void GuidedUpsample(const std::vector<float>& alphaLo, const std::vector<float>& rgbLo, int lw, int lh,
    const ImageView& guideHi, std::vector<float>& alphaHi)
{
    // Fast guided filter (He & Sun 2015): fit alpha ~ a * brightness + b in small windows at low resolution,
    // then apply the smoothed a, b to the full-resolution brightness so the edge follows the real outline.
    // Where brightness hardly varies (dark shirt against a dark chair) a -> 0 and this becomes a plain upscale.
    const int r = 2;            // window radius in low-res pixels (~20 px at 4K)
    const float eps = 1.0e-3f;  // smaller = follows brightness edges more closely (and more texture)
    const size_t n = static_cast<size_t>(lw) * lh;
    const size_t plane = n;

    std::vector<float> I(n), p(alphaLo.begin(), alphaLo.begin() + n), Ip(n), II(n);
    for (size_t i = 0; i < n; ++i)
    {
        I[i] = 0.299f * rgbLo[i] + 0.587f * rgbLo[plane + i] + 0.114f * rgbLo[2 * plane + i];
        Ip[i] = I[i] * p[i];
        II[i] = I[i] * I[i];
    }
    std::vector<float> meanI = I, meanP = p;
    BoxBlurGray(meanI, lw, lh, r);
    BoxBlurGray(meanP, lw, lh, r);
    BoxBlurGray(Ip, lw, lh, r);
    BoxBlurGray(II, lw, lh, r);

    std::vector<float> A(n), B(n);
    for (size_t i = 0; i < n; ++i)
    {
        const float varI = II[i] - meanI[i] * meanI[i];
        const float covIp = Ip[i] - meanI[i] * meanP[i];
        A[i] = covIp / (varI + eps);
        B[i] = meanP[i] - A[i] * meanI[i];
    }
    BoxBlurGray(A, lw, lh, r);
    BoxBlurGray(B, lw, lh, r);

    alphaHi.resize(static_cast<size_t>(guideHi.width) * guideHi.height); // may throw std::bad_alloc
    switch (guideHi.type)
    {
    case ChannelType::U8: GuidedApplyT<uint8_t>(A, B, lw, lh, guideHi, alphaHi.data()); break;
    case ChannelType::U16: GuidedApplyT<uint16_t>(A, B, lw, lh, guideHi, alphaHi.data()); break;
    case ChannelType::F32: GuidedApplyT<float>(A, B, lw, lh, guideHi, alphaHi.data()); break;
    }
}
