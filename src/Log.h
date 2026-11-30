// Log.h - tiny thread-safe debug log written to %TEMP%\bgblur.log
#pragma once

#include <Windows.h>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

inline void BgLog(const char* fmt, ...)
{
    static std::mutex s_mutex;
    std::lock_guard<std::mutex> lock(s_mutex);

    wchar_t tempDir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tempDir) == 0)
        return;
    std::wstring path = std::wstring(tempDir) + L"bgblur.log";

    FILE* f = _wfopen(path.c_str(), L"a");
    if (!f)
        return;

    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d.%03d [tid %lu] ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
        t.wSecond, t.wMilliseconds, GetCurrentThreadId());

    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);

    fputc('\n', f);
    fclose(f);
}
