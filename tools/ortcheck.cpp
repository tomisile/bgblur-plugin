// ortcheck.cpp - standalone check that our ONNX Runtime + the RVM model work the way the plugin will use them.
//
//   ortcheck.exe <onnxruntime folder> <model.onnx> [--simulate-premiere]
//
// --simulate-premiere first loads Premiere 2023's own old msvcp140.dll / vcruntime140.dll / onnxruntime.dll,
// exactly as they are already loaded inside Premiere, so we see what our copy of ONNX Runtime binds to.
#include <windows.h>
#include <psapi.h>

#define ORT_API_MANUAL_INIT
#include "onnxruntime_cxx_api.h"
#undef ORT_API_MANUAL_INIT

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

static const wchar_t* kPremiereDir = L"C:\\Program Files\\Adobe\\Adobe Premiere Pro 2023\\";

static void ListModules(const wchar_t* const* names, int count)
{
    HMODULE mods[1024];
    DWORD needed = 0;
    EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed);
    for (DWORD i = 0; i < needed / sizeof(HMODULE); ++i)
    {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(mods[i], path, MAX_PATH);
        std::wstring p(path);
        for (int n = 0; n < count; ++n)
        {
            std::wstring lower = p;
            for (auto& c : lower) c = towlower(c);
            if (lower.size() >= wcslen(names[n]) && lower.compare(lower.size() - wcslen(names[n]), wcslen(names[n]), names[n]) == 0)
                wprintf(L"  loaded: %s\n", path);
        }
    }
}

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3)
    {
        wprintf(L"usage: ortcheck <ort dir> <model.onnx> [--simulate-premiere]\n");
        return 2;
    }
    std::wstring ortDir = argv[1];
    std::wstring model = argv[2];
    bool simulate = argc > 3 && std::wstring(argv[3]) == L"--simulate-premiere";

    if (simulate)
    {
        for (const wchar_t* dll : {L"vcruntime140.dll", L"msvcp140.dll", L"onnxruntime.dll"})
        {
            std::wstring p = std::wstring(kPremiereDir) + dll;
            HMODULE h = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            wprintf(L"pre-load Premiere %s: %s\n", dll, h ? L"ok" : L"FAILED");
        }
    }

    std::wstring ortPath = ortDir + L"\\onnxruntime.dll";
    HMODULE ort = LoadLibraryExW(ortPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!ort)
    {
        wprintf(L"FAILED to load %s (error %lu)\n", ortPath.c_str(), GetLastError());
        return 1;
    }
    const wchar_t* watch[] = {L"\\msvcp140.dll", L"\\msvcp140_1.dll", L"\\vcruntime140.dll", L"\\onnxruntime.dll"};
    wprintf(L"Modules after loading our ONNX Runtime:\n");
    ListModules(watch, 4);

    using GetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)();
    auto getApiBase = reinterpret_cast<GetApiBaseFn>(GetProcAddress(ort, "OrtGetApiBase"));
    if (!getApiBase)
    {
        wprintf(L"OrtGetApiBase not found\n");
        return 1;
    }
    const OrtApiBase* base = getApiBase();
    printf("ONNX Runtime version: %s\n", base->GetVersionString());
    int apiVersion = ORT_API_VERSION;
    for (int a = 3; a + 1 < argc; ++a)
        if (std::wstring(argv[a]) == L"--api") apiVersion = _wtoi(argv[a + 1]);
    const OrtApi* api = base->GetApi(apiVersion);
    if (!api)
    {
        printf("GetApi(%d) returned null\n", ORT_API_VERSION);
        return 1;
    }
#if ORT_API_VERSION <= 13
    Ort::Global<void>::api_ = api; // 1.13 headers: no InitApi(const OrtApi*)
#else
    Ort::InitApi(api);
#endif
    {
        char** provs = nullptr; int np = 0;
        if (!api->GetAvailableProviders(&provs, &np))
        {
            printf("Providers:");
            for (int i = 0; i < np; ++i) printf(" %s", provs[i]);
            printf("\n");
            api->ReleaseAvailableProviders(provs, np);
        }
    }

    try
    {
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "ortcheck");
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(4);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        bool dml = false;
        for (int a = 3; a < argc; ++a)
            if (std::wstring(argv[a]) == L"--dml") dml = true;
        if (dml)
        {
            using AppendDmlFn = OrtStatus*(ORT_API_CALL*)(OrtSessionOptions*, int);
            auto appendDml = reinterpret_cast<AppendDmlFn>(GetProcAddress(ort, "OrtSessionOptionsAppendExecutionProvider_DML"));
            opts.DisableMemPattern();
            opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
            OrtStatus* st = appendDml ? appendDml(opts, 0) : nullptr;
            printf("DirectML: %s\n", !appendDml ? "no entry point" : st ? api->GetErrorMessage(st) : "enabled");
        }
        Ort::Session session(env, model.c_str(), opts);

        Ort::AllocatorWithDefaultOptions alloc;
        printf("Inputs:\n");
        for (size_t i = 0; i < session.GetInputCount(); ++i)
        {
            auto name = session.GetInputNameAllocated(i, alloc);
            auto shape = session.GetInputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape();
            printf("  %s [", name.get());
            for (auto d : shape) printf(" %lld", (long long)d);
            printf(" ]\n");
        }
        printf("Outputs:\n");
        for (size_t i = 0; i < session.GetOutputCount(); ++i)
        {
            auto name = session.GetOutputNameAllocated(i, alloc);
            printf("  %s\n", name.get());
        }

        // Portrait frame at model resolution: 512 wide (short side) x 912 tall.
        const int64_t W = 512, H = 912;
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        std::vector<float> src(3 * W * H);
        for (size_t i = 0; i < src.size(); ++i) src[i] = float((i * 2654435761u) % 1000) / 1000.0f;
        int64_t srcShape[] = {1, 3, H, W};
        int64_t recShape[] = {1, 1, 1, 1};
        int64_t ratioShape[] = {1};

        for (float ratio : {1.0f, 0.5f, 0.25f})
        try
        {
            std::vector<std::vector<float>> rec(4, std::vector<float>(1, 0.0f));
            std::vector<std::vector<int64_t>> recShapes(4, std::vector<int64_t>(recShape, recShape + 4));
            for (int run = 0; run < 4; ++run)
            {
                std::vector<Ort::Value> inputs;
                inputs.push_back(Ort::Value::CreateTensor<float>(mem, src.data(), src.size(), srcShape, 4));
                for (int r = 0; r < 4; ++r)
                    inputs.push_back(Ort::Value::CreateTensor<float>(
                        mem, rec[r].data(), rec[r].size(), recShapes[r].data(), recShapes[r].size()));
                float ratioVal = ratio;
                inputs.push_back(Ort::Value::CreateTensor<float>(mem, &ratioVal, 1, ratioShape, 1));

                const char* inNames[] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
                const char* outNames[] = {"fgr", "pha", "r1o", "r2o", "r3o", "r4o"};
                auto t0 = std::chrono::steady_clock::now();
                auto out = session.Run(Ort::RunOptions{nullptr}, inNames, inputs.data(), inputs.size(), outNames, 6);
                double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

                auto phaShape = out[1].GetTensorTypeAndShapeInfo().GetShape();
                const float* pha = out[1].GetTensorData<float>();
                size_t n = out[1].GetTensorTypeAndShapeInfo().GetElementCount();
                double mn = 1e9, mx = -1e9;
                for (size_t i = 0; i < n; ++i) { mn = std::min<double>(mn, pha[i]); mx = std::max<double>(mx, pha[i]); }
                printf("ratio %.2f run %d: %.0f ms, pha [%lld,%lld,%lld,%lld] range %.3f..%.3f\n", ratio, run, ms,
                    (long long)phaShape[0], (long long)phaShape[1], (long long)phaShape[2], (long long)phaShape[3], mn, mx);

                // Feed the recurrent state back in, as the plugin will for consecutive frames.
                for (int r = 0; r < 4; ++r)
                {
                    auto info = out[2 + r].GetTensorTypeAndShapeInfo();
                    const float* d = out[2 + r].GetTensorData<float>();
                    rec[r].assign(d, d + info.GetElementCount());
                    recShapes[r] = info.GetShape();
                }
            }
        }
        catch (const Ort::Exception& e)
        {
            printf("ratio %.2f FAILED: %.160s\n", ratio, e.what());
        }
        printf("ALL OK\n");
    }
    catch (const Ort::Exception& e)
    {
        printf("ORT error: %s\n", e.what());
        return 1;
    }
    return 0;
}
