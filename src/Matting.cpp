// Matting.cpp - finds the person: runs the RVM model with Premiere's own ONNX Runtime (1.13).
//
// Why Premiere's copy: Premiere 2023 forces its old (2015) C++ runtime on every DLL it loads, and a newer
// ONNX Runtime crashes with it. Its bundled onnxruntime.dll 1.13.1 works. We load it by its full path and look
// up its single entry point (OrtGetApiBase) ourselves, so no other onnxruntime.dll can be picked up by mistake.
// These headers MUST be the 1.13.1 ones (deps\onnxruntime-1.13-headers); newer headers crash against this DLL.
#include "Matting.h"
#include "Log.h"

#include <windows.h>

#define ORT_API_MANUAL_INIT
#include "onnxruntime_cxx_api.h"
#undef ORT_API_MANUAL_INIT

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <map>
#include <tuple>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>

static_assert(ORT_API_VERSION == 13, "Compile against the ONNX Runtime 1.13.1 headers (deps\\onnxruntime-1.13-headers)");

namespace
{


struct State
{
    bool attempted = false;
    bool ok = false;
    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::Session> session;    // CPU
    std::unique_ptr<Ort::Session> gpuSession; // DirectML (Intel GPU), created on first use
    bool gpuTried = false;                    // creation attempted (success or not)
    bool gpuBroken = false;                   // failed to create or failed while running -> CPU from now on
    bool smallInput = false;                  // DirectML-ready model (tools\rvm_dml.py): input src_small, output pha_small
    HMODULE ort = nullptr;
    std::wstring modelPath;
    std::mutex runMutex; // one inference at a time; ONNX Runtime already uses several threads per run
    long long frameCount = 0;
    // How frames were handled (for the log): continued / short gap / warm-up / fresh start / cached matte.
    std::atomic<long long> nContinued{0}, nGap{0}, nWarm{0}, nFresh{0}, nCached{0};
};

// Created on first use and intentionally never deleted: at Premiere shutdown the ONNX Runtime DLL may already be
// unloaded, and destroying ORT objects then would crash. Windows frees the memory when the process exits.
State& GetState()
{
    static State* s = new State();
    return *s;
}

std::mutex g_loadMutex;

std::string Wide2Narrow(const std::wstring& w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring DirOf(const std::wstring& path)
{
    size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? L"." : path.substr(0, p);
}

std::wstring HostExeDir()
{
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return DirOf(buf);
}

std::wstring PluginDir()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&PluginDir), &self);
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(self, buf, MAX_PATH);
    return DirOf(buf);
}

bool Load(State& s)
{
    // 1. Premiere's ONNX Runtime, next to Adobe Premiere Pro.exe.
    //    (Test programs can point elsewhere with the environment variable BGBLUR_ORT_DIR.)
    std::wstring ortDir = HostExeDir();
    wchar_t overrideDir[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"BGBLUR_ORT_DIR", overrideDir, MAX_PATH) > 0)
        ortDir = overrideDir;
    std::wstring ortPath = ortDir + L"\\onnxruntime.dll";
    HMODULE ort = LoadLibraryExW(ortPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!ort)
    {
        BgLog("Matting: cannot load %s (error %lu)", Wide2Narrow(ortPath).c_str(), GetLastError());
        return false;
    }
    using GetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)();
    auto getApiBase = reinterpret_cast<GetApiBaseFn>(GetProcAddress(ort, "OrtGetApiBase"));
    if (!getApiBase)
    {
        BgLog("Matting: OrtGetApiBase not found in %s", Wide2Narrow(ortPath).c_str());
        return false;
    }
    const OrtApiBase* base = getApiBase();
    const OrtApi* api = base->GetApi(ORT_API_VERSION);
    if (!api)
    {
        BgLog("Matting: ONNX Runtime %s does not offer API version %d", base->GetVersionString(), ORT_API_VERSION);
        return false;
    }
    Ort::Global<void>::api_ = api;
    BgLog("Matting: using ONNX Runtime %s from %s", base->GetVersionString(), Wide2Narrow(ortPath).c_str());

    s.ort = ort;

    // 2. The model, in the BgBlur folder next to BgBlur.aex. Preferred: the DirectML-ready version made by
    //    tools\rvm_dml.py (runs on the Intel GPU); otherwise the original RVM file (CPU only).
    //    Test programs can force a file name with the environment variable BGBLUR_MODEL.
    const std::wstring dir = PluginDir() + L"\\BgBlur\\";
    std::vector<std::wstring> candidates = {L"rvm_mobilenetv3_bgblur.onnx", L"rvm_mobilenetv3_fp32.onnx"};
    wchar_t forced[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"BGBLUR_MODEL", forced, MAX_PATH) > 0)
        candidates = {forced};
    for (const auto& c : candidates)
        if (GetFileAttributesW((dir + c).c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            s.modelPath = dir + c;
            break;
        }
    if (s.modelPath.empty())
    {
        BgLog("Matting: no model found in %s", Wide2Narrow(dir).c_str());
        return false;
    }

    auto t0 = std::chrono::steady_clock::now();
    s.env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_WARNING, "BgBlur");
    Ort::SessionOptions opts;
    int threads = static_cast<int>(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u)); // physical cores
    opts.SetIntraOpNumThreads(threads);
    opts.SetInterOpNumThreads(1);
    opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    // Do not let ONNX Runtime's threads spin on the CPU while waiting; BgBlur's own work needs those cores.
    opts.AddConfigEntry("session.intra_op.allow_spinning", "0");
    s.session = std::make_unique<Ort::Session>(*s.env, s.modelPath.c_str(), opts);

    Ort::AllocatorWithDefaultOptions alloc;
    for (size_t i = 0; i < s.session->GetInputCount(); ++i)
        if (std::string(s.session->GetInputNameAllocated(i, alloc).get()) == "src_small")
            s.smallInput = true;

    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    BgLog("Matting: model loaded in %.0f ms (%d CPU threads, %s): %s", ms, threads,
        s.smallInput ? "DirectML-ready" : "original, CPU only", Wide2Narrow(s.modelPath).c_str());
    return true;
}

// DirectML session on the Intel GPU, created on first use. Caller holds runMutex. Returns nullptr (and remembers
// it) if the GPU cannot be used; BgBlur then stays on the CPU for the rest of the Premiere session.
Ort::Session* GpuSession(State& s)
{
    if (s.gpuSession)
        return s.gpuSession.get();
    if (s.gpuTried || s.gpuBroken || !s.smallInput)
        return nullptr;
    s.gpuTried = true;
    try
    {
        using AppendDmlFn = OrtStatus*(ORT_API_CALL*)(OrtSessionOptions*, int);
        auto appendDml = reinterpret_cast<AppendDmlFn>(GetProcAddress(s.ort, "OrtSessionOptionsAppendExecutionProvider_DML"));
        if (!appendDml)
        {
            BgLog("Matting: this ONNX Runtime has no DirectML - using CPU");
            s.gpuBroken = true;
            return nullptr;
        }
        auto t0 = std::chrono::steady_clock::now();
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(1); // the work happens on the GPU
        opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        opts.DisableMemPattern(); // required by DirectML
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        if (OrtStatus* st = appendDml(opts, 0))
        {
            BgLog("Matting: DirectML not available (%s) - using CPU", Ort::GetApi().GetErrorMessage(st));
            Ort::GetApi().ReleaseStatus(st);
            s.gpuBroken = true;
            return nullptr;
        }
        s.gpuSession = std::make_unique<Ort::Session>(*s.env, s.modelPath.c_str(), opts);
        BgLog("Matting: GPU (DirectML) session ready in %.0f ms",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return s.gpuSession.get();
    }
    catch (const Ort::Exception& e)
    {
        BgLog("Matting: could not start the GPU session (%s) - using CPU", e.what());
        s.gpuBroken = true;
        return nullptr;
    }
}

} // namespace

bool Matting::EnsureLoaded()
{
    State& s = GetState();
    std::lock_guard<std::mutex> lock(g_loadMutex);
    if (!s.attempted)
    {
        s.attempted = true; // only try once; a failure is logged, not retried every frame
        try
        {
            s.ok = Load(s);
        }
        catch (const Ort::Exception& e)
        {
            BgLog("Matting: ONNX Runtime error while loading: %s", e.what());
            s.ok = false;
        }
    }
    return s.ok;
}

namespace
{

// RVM's recurrent memory: four tensors (r1..r4). Empty = "no memory yet" (fed to the model as 1x1x1x1 zeros).
struct RecState
{
    std::vector<float> data[4];
    std::vector<int64_t> shape[4];
    bool Empty() const { return data[0].empty(); }
    size_t Bytes() const
    {
        size_t n = 0;
        for (int r = 0; r < 4; ++r)
            n += data[r].size() * sizeof(float);
        return n;
    }
};

// One model run on one session. Updates `state` with the model's new memory and, if alpha is given, writes the
// matte. Throws Ort::Exception on error (e.g. a memory tensor of the wrong size).
//   original model : inputs src, r1i..r4i, downsample_ratio -> fgr, pha, r1o..r4o
//   DirectML-ready : inputs src_small (rgb is already RVM's internal size; ratio unused), r1i..r4i
//                    -> pha_small, r1o..r4o
void RunOn(Ort::Session& session, bool smallInput, const float* rgb, int w, int h, float ratio, RecState& state,
    std::vector<float>* alpha)
{
    auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    int64_t srcShape[] = {1, 3, h, w};
    int64_t ratioShape[] = {1};
    int64_t zeroShape[] = {1, 1, 1, 1};
    float zero = 0.0f;

    std::vector<Ort::Value> inputs;
    inputs.push_back(Ort::Value::CreateTensor<float>(
        mem, const_cast<float*>(rgb), static_cast<size_t>(3) * w * h, srcShape, 4));
    for (int r = 0; r < 4; ++r)
    {
        if (state.Empty())
            inputs.push_back(Ort::Value::CreateTensor<float>(mem, &zero, 1, zeroShape, 4));
        else
            inputs.push_back(Ort::Value::CreateTensor<float>(
                mem, state.data[r].data(), state.data[r].size(), state.shape[r].data(), state.shape[r].size()));
    }
    if (!smallInput)
        inputs.push_back(Ort::Value::CreateTensor<float>(mem, &ratio, 1, ratioShape, 1));

    const char* inOrig[] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
    const char* inSmall[] = {"src_small", "r1i", "r2i", "r3i", "r4i"};
    const char* outOrig[] = {"fgr", "pha", "r1o", "r2o", "r3o", "r4o"};
    const char* outSmall[] = {"pha_small", "r1o", "r2o", "r3o", "r4o"};
    auto out = smallInput
        ? session.Run(Ort::RunOptions{nullptr}, inSmall, inputs.data(), inputs.size(), outSmall, 5)
        : session.Run(Ort::RunOptions{nullptr}, inOrig, inputs.data(), inputs.size(), outOrig, 6);
    const int phaIdx = smallInput ? 0 : 1, recIdx = smallInput ? 1 : 2;

    if (alpha)
    {
        const float* pha = out[phaIdx].GetTensorData<float>();
        alpha->assign(pha, pha + static_cast<size_t>(w) * h);
    }
    RecState next;
    for (int r = 0; r < 4; ++r)
    {
        auto info = out[recIdx + r].GetTensorTypeAndShapeInfo();
        const float* d = out[recIdx + r].GetTensorData<float>();
        next.data[r].assign(d, d + info.GetElementCount());
        next.shape[r] = info.GetShape();
    }
    state = std::move(next);
}

// One model run on the GPU if wanted and possible, else the CPU. Caller must hold State::runMutex.
// A GPU failure is logged once, the GPU is switched off for the rest of the session, and the run is redone on
// the CPU, so a GPU problem never loses a frame.
void RunOnce(State& s, bool useGpu, const float* rgb, int w, int h, float ratio, RecState& state,
    std::vector<float>* alpha)
{
    if (useGpu)
        if (Ort::Session* gpu = GpuSession(s))
        {
            RecState backup = state;
            try
            {
                RunOn(*gpu, s.smallInput, rgb, w, h, ratio, state, alpha);
                return;
            }
            catch (const Ort::Exception& e)
            {
                BgLog("Matting: GPU run failed (%s) - switching to CPU", e.what());
                s.gpuBroken = true;
                s.gpuSession.reset();
                state = std::move(backup);
            }
        }
    RunOn(*s.session, s.smallInput, rgb, w, h, ratio, state, alpha);
}

void LogFrame(State& s, const char* how, int w, int h, float ratio, double ms)
{
    ++s.frameCount;
    if (s.frameCount <= 5 || s.frameCount % 50 == 0)
        BgLog("Matting: frame %lld, model input %dx%d, ratio %.3f, %s: %.0f ms | so far: continued %lld, "
              "short gap %lld, warm-up %lld, fresh %lld, cached %lld",
            s.frameCount, w, h, ratio, how, ms, s.nContinued.load(), s.nGap.load(), s.nWarm.load(), s.nFresh.load(),
            s.nCached.load());
}

// ---------------------------------------------------------------------------------------------------------
// Temporal cache: per clip, the model's memory and matte after each recently computed frame.
// ---------------------------------------------------------------------------------------------------------
struct CacheKey
{
    uint64_t clipId;
    int w, h; // model input size (differs between Draft and Final, whose memories are not interchangeable)
    bool operator<(const CacheKey& o) const
    {
        return std::tie(clipId, w, h) < std::tie(o.clipId, o.w, o.h);
    }
};

struct CacheEntry
{
    bool inProgress = true;    // a thread has reserved / is computing this frame right now
    DWORD owner = 0;           // that thread's id
    RecState after;            // model memory after this frame
    std::vector<float> alpha;  // the matte for this frame
    uint64_t inputHash = 0;    // fingerprint of the exact model input (same picture => same matte)
    std::vector<float> thumb;  // tiny greyscale version, to spot a cut between "consecutive" frames
    uint64_t lastUse = 0;
};

const int kThumbW = 16, kThumbH = 28;
const int kMaxEntries = 32;          // whole cache; ~4-5 MB per entry at Final
const int kWarmupFrames = 3;
const int kReuseWindow = 4;          // reuse memory from up to this many frames back
const float kCutThreshold = 0.10f;   // mean brightness difference of thumbnails above this = a different shot

struct Cache
{
    std::mutex m;
    std::condition_variable cv;
    std::map<CacheKey, std::map<long long, CacheEntry>> clips;
    uint64_t useCounter = 0;
};

Cache& GetCache()
{
    static Cache* c = new Cache(); // never freed: safe at Premiere shutdown
    return *c;
}

uint64_t HashFloats(const std::vector<float>& v)
{
    uint64_t h = 1469598103934665603ull; // FNV-1a over the raw bytes
    const unsigned char* p = reinterpret_cast<const unsigned char*>(v.data());
    const size_t n = v.size() * sizeof(float);
    for (size_t i = 0; i < n; ++i)
    {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

std::vector<float> Thumb(const std::vector<float>& rgb, int w, int h)
{
    std::vector<float> t(kThumbW * kThumbH, 0.0f);
    std::vector<int> cnt(kThumbW * kThumbH, 0);
    const size_t plane = static_cast<size_t>(w) * h;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            const size_t i = static_cast<size_t>(y) * w + x;
            const int ti = (y * kThumbH / h) * kThumbW + (x * kThumbW / w);
            t[ti] += 0.299f * rgb[i] + 0.587f * rgb[plane + i] + 0.114f * rgb[2 * plane + i];
            ++cnt[ti];
        }
    for (int i = 0; i < kThumbW * kThumbH; ++i)
        t[i] /= std::max(1, cnt[i]);
    return t;
}

float ThumbDiff(const std::vector<float>& a, const std::vector<float>& b)
{
    if (a.size() != b.size() || a.empty())
        return 1.0f;
    float d = 0;
    for (size_t i = 0; i < a.size(); ++i)
        d += std::fabs(a[i] - b[i]);
    return d / a.size();
}

// Drop the least recently used finished entries until the cache is small enough. Caller holds cache.m.
void Evict(Cache& c)
{
    size_t total = 0;
    for (auto& kv : c.clips)
        total += kv.second.size();
    while (total > static_cast<size_t>(kMaxEntries))
    {
        std::map<long long, CacheEntry>* bestClip = nullptr;
        long long bestIdx = 0;
        uint64_t bestUse = UINT64_MAX;
        for (auto& kv : c.clips)
            for (auto& e : kv.second)
                if (!e.second.inProgress && e.second.lastUse < bestUse)
                {
                    bestUse = e.second.lastUse;
                    bestClip = &kv.second;
                    bestIdx = e.first;
                }
        if (!bestClip)
            break;
        bestClip->erase(bestIdx);
        --total;
    }
    for (auto it = c.clips.begin(); it != c.clips.end();)
        it = it->second.empty() ? c.clips.erase(it) : std::next(it);
}

} // namespace

bool Matting::ComputeAlpha(const std::vector<float>& rgb, int w, int h, float downsampleRatio, int iterations, bool useGpu,
    std::vector<float>& alpha)
{
    if (!EnsureLoaded())
        return false;
    State& s = GetState();
    if (w <= 0 || h <= 0 || rgb.size() < static_cast<size_t>(3) * w * h)
        return false;
    try
    {
        std::lock_guard<std::mutex> lock(s.runMutex);
        auto t0 = std::chrono::steady_clock::now();
        RecState state;
        for (int it = 0; it < std::max(1, iterations); ++it)
            RunOnce(s, useGpu, rgb.data(), w, h, downsampleRatio, state, it + 1 >= iterations ? &alpha : nullptr);
        LogFrame(s, iterations > 1 ? "self warm-up" : "single",
            w, h, downsampleRatio, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
    }
    catch (const Ort::Exception& e)
    {
        BgLog("Matting: ONNX Runtime error while running: %s", e.what());
        return false;
    }
}

bool Matting::ComputeAlphaTemporal(const FrameRequest& req, std::vector<float>& alpha)
{
    if (!EnsureLoaded())
        return false;
    State& s = GetState();
    const int w = req.w, h = req.h;
    if (!req.rgb || w <= 0 || h <= 0 || req.rgb->size() < static_cast<size_t>(3) * w * h)
        return false;

    Cache& c = GetCache();
    const CacheKey key{req.clipId, w, h};
    const long long idx = req.frameIndex;
    const uint64_t hash = HashFloats(*req.rgb);
    std::vector<float> thumb = Thumb(*req.rgb, w, h);

    RecState start;
    int startFrom = 0; // number of earlier frames to warm up on (0 = none)
    {
        std::unique_lock<std::mutex> lock(c.m);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (;;)
        {
            auto& frames = c.clips[key];

            // Same frame, same picture, already computed: reuse the matte, no model run at all.
            auto self = frames.find(idx);
            if (self != frames.end() && !self->second.inProgress && self->second.inputHash == hash)
            {
                alpha = self->second.alpha;
                self->second.lastUse = ++c.useCounter;
                ++s.nCached;
                return true;
            }

            // If a nearby earlier frame (or this one) is reserved / being computed by another thread, wait for it.
            bool pending = false;
            for (long long j = idx - kReuseWindow; j <= idx; ++j)
            {
                auto it = frames.find(j);
                if (it != frames.end() && it->second.inProgress && it->second.owner != GetCurrentThreadId())
                    pending = true;
            }
            auto prev = frames.find(idx - 1);
            const bool prevReady = prev != frames.end() && !prev->second.inProgress;
            if (prevReady || !pending)
                break;
            if (c.cv.wait_until(lock, deadline) == std::cv_status::timeout)
                break;
        }

        // Start from the nearest finished earlier frame that looks like the same shot.
        auto& frames = c.clips[key];
        for (long long j = idx - 1; j >= idx - kReuseWindow; --j)
        {
            auto it = frames.find(j);
            if (it == frames.end() || it->second.inProgress)
                continue;
            if (ThumbDiff(it->second.thumb, thumb) < kCutThreshold)
            {
                start = it->second.after;
                startFrom = static_cast<int>(idx - 1 - j);
                it->second.lastUse = ++c.useCounter;
            }
            break;
        }
        if (start.Empty())
            startFrom = kWarmupFrames;

        CacheEntry& mine = frames[idx]; // mark this frame as being computed
        mine = CacheEntry();
        mine.owner = GetCurrentThreadId();
        mine.lastUse = ++c.useCounter;
    }

    // Fetch the earlier frames needed for warm-up BEFORE taking the model lock (fetching makes Premiere decode
    // video). They run at low resolution: input = RVM's internal size, ratio 1, so the memory has the same size.
    const int lw = std::max(16, static_cast<int>(std::floor(w * req.downsampleRatio)));
    const int lh = std::max(16, static_cast<int>(std::floor(h * req.downsampleRatio)));
    std::vector<std::vector<float>> warm;
    try
    {
        for (int k = startFrom; k >= 1; --k)
        {
            std::vector<float> f;
            if (req.fetchEarlier && req.fetchEarlier(k, lw, lh, f))
                warm.push_back(std::move(f));
        }
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock(c.m);
        c.clips[key].erase(idx);
        c.cv.notify_all();
        throw;
    }

    bool ok = false;
    RecState after;
    const char* how = "";
    try
    {
        std::lock_guard<std::mutex> lock(s.runMutex);
        auto t0 = std::chrono::steady_clock::now();
        RecState state = start;
        try
        {
            for (auto& f : warm)
                RunOnce(s, req.useGpu, f.data(), lw, lh, 1.0f, state, nullptr);
            RunOnce(s, req.useGpu, req.rgb->data(), w, h, req.downsampleRatio, state, &alpha);
        }
        catch (const Ort::Exception& e)
        {
            // E.g. the warm-up memory turned out to have a different size: fall back to a fresh start.
            BgLog("Matting: memory not usable (%s) - starting fresh for this frame", e.what());
            state = RecState();
            warm.clear();
            start = RecState();
            RunOnce(s, req.useGpu, req.rgb->data(), w, h, req.downsampleRatio, state, &alpha);
        }
        // Nothing earlier to learn from (first frame of a clip): let the model see this frame twice.
        if (start.Empty() && warm.empty() && !req.draft)
            RunOnce(s, req.useGpu, req.rgb->data(), w, h, req.downsampleRatio, state, &alpha);

        how = !start.Empty() ? (startFrom == 0 ? "continued from previous frame" : "continued after a short gap")
            : !warm.empty() ? "warm-up on earlier frames" : "fresh start";
        (!start.Empty() ? (startFrom == 0 ? s.nContinued : s.nGap) : !warm.empty() ? s.nWarm : s.nFresh)++;
        after = std::move(state);
        ok = true;
        LogFrame(s, how, w, h, req.downsampleRatio,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    catch (const Ort::Exception& e)
    {
        BgLog("Matting: ONNX Runtime error while running: %s", e.what());
    }
    catch (...)
    {
        // Make sure waiting threads are released, then let the caller report the error.
        std::lock_guard<std::mutex> lock(c.m);
        c.clips[key].erase(idx);
        c.cv.notify_all();
        throw;
    }

    {
        std::lock_guard<std::mutex> lock(c.m);
        auto& frames = c.clips[key];
        if (ok)
        {
            CacheEntry& e = frames[idx];
            e.inProgress = false;
            e.after = std::move(after);
            e.alpha = alpha;
            e.inputHash = hash;
            e.thumb = std::move(thumb);
            e.lastUse = ++c.useCounter;
        }
        else
            frames.erase(idx);
        Evict(c);
        c.cv.notify_all();
    }
    return ok;
}

bool Matting::ReserveFrame(uint64_t clipId, int w, int h, long long frameIndex)
{
    Cache& c = GetCache();
    std::lock_guard<std::mutex> lock(c.m);
    auto& frames = c.clips[CacheKey{clipId, w, h}];
    if (frames.count(frameIndex))
        return false; // already computed or reserved by someone else
    CacheEntry& e = frames[frameIndex];
    e.owner = GetCurrentThreadId();
    e.lastUse = ++c.useCounter;
    return true;
}

void Matting::CancelReservation(uint64_t clipId, int w, int h, long long frameIndex)
{
    Cache& c = GetCache();
    std::lock_guard<std::mutex> lock(c.m);
    auto& frames = c.clips[CacheKey{clipId, w, h}];
    auto it = frames.find(frameIndex);
    if (it != frames.end() && it->second.inProgress && it->second.owner == GetCurrentThreadId())
    {
        frames.erase(it);
        c.cv.notify_all();
    }
}

bool Matting::UsesSmallInput()
{
    return EnsureLoaded() && GetState().smallInput;
}
