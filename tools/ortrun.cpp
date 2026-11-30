// ortrun.cpp - run any ONNX model with fixed input shapes on Premiere 2023's ONNX Runtime (CPU or DirectML),
// feeding random inputs. Prints OK / the error, and the first output's values for comparison.
//   ortrun.exe <model.onnx> cpu|dml
#include <windows.h>

#define ORT_API_MANUAL_INIT
#include "onnxruntime_cxx_api.h"
#undef ORT_API_MANUAL_INIT

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv)
{
    if (argc < 3) { printf("usage: ortrun <model.onnx> cpu|dml\n"); return 2; }
    const wchar_t* pr = L"C:\\Program Files\\Adobe\\Adobe Premiere Pro 2023\\";
    for (const wchar_t* dll : {L"vcruntime140.dll", L"msvcp140.dll"})
        LoadLibraryExW((std::wstring(pr) + dll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE ort = LoadLibraryExW((std::wstring(pr) + L"onnxruntime.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    using GetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)();
    Ort::Global<void>::api_ = reinterpret_cast<GetApiBaseFn>(GetProcAddress(ort, "OrtGetApiBase"))()->GetApi(13);
    const bool dml = std::string(argv[2]) == "dml";
    try
    {
        Ort::Env env(ORT_LOGGING_LEVEL_FATAL, "ortrun");
        Ort::SessionOptions o;
        if (dml)
        {
            using Fn = OrtStatus*(ORT_API_CALL*)(OrtSessionOptions*, int);
            o.DisableMemPattern();
            o.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
            reinterpret_cast<Fn>(GetProcAddress(ort, "OrtSessionOptionsAppendExecutionProvider_DML"))(o, 0);
        }
        std::wstring path(argv[1], argv[1] + strlen(argv[1]));
        Ort::Session s(env, path.c_str(), o);
        Ort::AllocatorWithDefaultOptions alloc;
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        std::vector<std::vector<float>> bufs;
        std::vector<std::vector<int64_t>> shapes;
        std::vector<Ort::Value> in;
        std::vector<std::string> names;
        for (size_t i = 0; i < s.GetInputCount(); ++i)
        {
            names.push_back(s.GetInputNameAllocated(i, alloc).get());
            shapes.push_back(s.GetInputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape());
            size_t n = 1;
            for (auto& d : shapes.back()) { if (d < 0) d = 1; n *= size_t(d); }
            bufs.emplace_back(n);
            for (size_t k = 0; k < n; ++k) bufs.back()[k] = float((k * 2654435761u + i * 977) % 1000) / 1000.0f;
        }
        for (size_t i = 0; i < bufs.size(); ++i)
            in.push_back(Ort::Value::CreateTensor<float>(mem, bufs[i].data(), bufs[i].size(), shapes[i].data(), shapes[i].size()));
        std::vector<const char*> inNames;
        for (auto& n : names) inNames.push_back(n.c_str());
        std::string outName = s.GetOutputNameAllocated(0, alloc).get();
        const char* outNames[] = {outName.c_str()};
        auto out = s.Run(Ort::RunOptions{nullptr}, inNames.data(), in.data(), in.size(), outNames, 1);
        auto info = out[0].GetTensorTypeAndShapeInfo();
        const float* d = out[0].GetTensorData<float>();
        double sum = 0;
        for (size_t k = 0; k < info.GetElementCount(); ++k) sum += d[k];
        printf("OK  %s  %zu values, sum %.4f\n", dml ? "dml" : "cpu", info.GetElementCount(), sum);
    }
    catch (const Ort::Exception& e)
    {
        std::string m = e.what();
        printf("FAIL %s  %s\n", dml ? "dml" : "cpu", m.substr(0, 120).c_str());
        return 1;
    }
    return 0;
}
