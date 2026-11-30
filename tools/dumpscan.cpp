// dumpscan.cpp - minimal crash-dump reader (no debugger needed).
//   dumpscan.exe <crash.dmp> [BgBlur.aex with matching BgBlur.pdb next to it]
// Prints the exception, then scans the stack of the crashing thread (and, with --all, every thread) for
// values that point into loaded modules - a rough call stack. Addresses inside BgBlur.aex are turned into
// function names using the plugin's PDB.
#include <windows.h>
#include <dbghelp.h>

#include <cstdio>
#include <string>
#include <vector>

#pragma comment(lib, "dbghelp.lib")

struct Mod
{
    ULONG64 base, size;
    std::wstring name;
};

static const void* g_base = nullptr;
static ULONG64 g_aexDumpBase = 0, g_aexSymBase = 0;
static HANDLE g_proc = GetCurrentProcess();

static std::wstring ShortName(const std::wstring& p)
{
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

static void PrintAddr(ULONG64 a, const std::vector<Mod>& mods)
{
    for (auto& m : mods)
        if (a >= m.base && a < m.base + m.size)
        {
            wprintf(L"    %s+0x%llx", m.name.c_str(), a - m.base);
            if (g_aexSymBase && m.base == g_aexDumpBase)
            {
                char buf[sizeof(SYMBOL_INFO) + 512] = {};
                auto* si = reinterpret_cast<SYMBOL_INFO*>(buf);
                si->SizeOfStruct = sizeof(SYMBOL_INFO);
                si->MaxNameLen = 500;
                DWORD64 disp = 0;
                if (SymFromAddr(g_proc, g_aexSymBase + (a - m.base), &disp, si))
                    printf("   <-- %s+0x%llx", si->Name, disp);
            }
            wprintf(L"\n");
            return;
        }
}

static void ScanThread(const MINIDUMP_THREAD& t, const std::vector<Mod>& mods, int maxHits)
{
    const BYTE* p = static_cast<const BYTE*>(g_base) + t.Stack.Memory.Rva;
    const size_t n = t.Stack.Memory.DataSize / 8;
    int hits = 0;
    for (size_t i = 0; i < n && hits < maxHits; ++i)
    {
        ULONG64 v = reinterpret_cast<const ULONG64*>(p)[i];
        for (auto& m : mods)
            if (v >= m.base && v < m.base + m.size)
            {
                PrintAddr(v, mods);
                ++hits;
                break;
            }
    }
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        wprintf(L"usage: dumpscan <dump> [BgBlur.aex] [--all]\n");
        return 2;
    }
    bool all = false;
    for (int i = 1; i < argc; ++i)
        if (std::wstring(argv[i]) == L"--all") all = true;

    HANDLE f = CreateFileW(argv[1], GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { wprintf(L"cannot open dump\n"); return 1; }
    HANDLE map = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    g_base = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);

    std::vector<Mod> mods;
    MINIDUMP_DIRECTORY* dir = nullptr;
    void* stream = nullptr;
    ULONG size = 0;
    if (MiniDumpReadDumpStream(const_cast<void*>(g_base), ModuleListStream, &dir, &stream, &size))
    {
        auto* ml = static_cast<MINIDUMP_MODULE_LIST*>(stream);
        for (ULONG i = 0; i < ml->NumberOfModules; ++i)
        {
            const auto& m = ml->Modules[i];
            auto* nm = reinterpret_cast<const MINIDUMP_STRING*>(static_cast<const BYTE*>(g_base) + m.ModuleNameRva);
            std::wstring full(nm->Buffer, nm->Length / 2);
            mods.push_back({m.BaseOfImage, m.SizeOfImage, ShortName(full)});
            if (_wcsicmp(ShortName(full).c_str(), L"BgBlur.aex") == 0)
            {
                g_aexDumpBase = m.BaseOfImage;
                wprintf(L"BgBlur.aex loaded at 0x%llx (%s)\n", m.BaseOfImage, full.c_str());
            }
        }
    }

    if (argc > 2 && std::wstring(argv[2]) != L"--all" && g_aexDumpBase)
    {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        SymInitializeW(g_proc, nullptr, FALSE);
        g_aexSymBase = SymLoadModuleExW(g_proc, nullptr, argv[2], nullptr, 0x10000000, 0, nullptr, 0);
        wprintf(L"symbols for BgBlur.aex: %s\n", g_aexSymBase ? L"loaded" : L"NOT loaded");
    }

    DWORD crashTid = 0;
    if (MiniDumpReadDumpStream(const_cast<void*>(g_base), ExceptionStream, &dir, &stream, &size))
    {
        auto* es = static_cast<MINIDUMP_EXCEPTION_STREAM*>(stream);
        crashTid = es->ThreadId;
        wprintf(L"Exception 0x%08lX in thread %lu at:\n", es->ExceptionRecord.ExceptionCode, crashTid);
        PrintAddr(es->ExceptionRecord.ExceptionAddress, mods);
    }
    else
        wprintf(L"(no exception stream)\n");

    if (MiniDumpReadDumpStream(const_cast<void*>(g_base), ThreadListStream, &dir, &stream, &size))
    {
        auto* tl = static_cast<MINIDUMP_THREAD_LIST*>(stream);
        wprintf(L"%lu threads in dump\n", tl->NumberOfThreads);
        for (ULONG i = 0; i < tl->NumberOfThreads; ++i)
        {
            const auto& t = tl->Threads[i];
            if (t.ThreadId == crashTid)
            {
                wprintf(L"\nCrashing thread %lu, values on its stack that point into modules (newest first):\n", t.ThreadId);
                ScanThread(t, mods, 60);
            }
        }
        if (all && g_aexDumpBase)
        {
            wprintf(L"\nOther threads with BgBlur.aex on their stack:\n");
            for (ULONG i = 0; i < tl->NumberOfThreads; ++i)
            {
                const auto& t = tl->Threads[i];
                const BYTE* p = static_cast<const BYTE*>(g_base) + t.Stack.Memory.Rva;
                bool has = false;
                for (size_t k = 0; k < t.Stack.Memory.DataSize / 8; ++k)
                {
                    ULONG64 v = reinterpret_cast<const ULONG64*>(p)[k];
                    if (v >= g_aexDumpBase && v < g_aexDumpBase + 0x100000) { has = true; break; }
                }
                if (has && t.ThreadId != crashTid)
                {
                    wprintf(L"  thread %lu:\n", t.ThreadId);
                    ScanThread(t, mods, 25);
                }
            }
        }
    }
    return 0;
}
