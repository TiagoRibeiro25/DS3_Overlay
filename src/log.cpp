#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace
{
std::mutex g_logMutex;
std::wstring g_logPath;
}

void LogInit(HMODULE module)
{
    wchar_t path[MAX_PATH] = {};
    std::wstring fullPath;
    if (GetModuleFileNameW(module, path, MAX_PATH) == 0)
    {
        fullPath = L"DS3ConnectionInfo.log";
    }
    else
    {
        fullPath = path;
        const size_t slash = fullPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            fullPath.resize(slash + 1);
        else
            fullPath.clear();

        fullPath += L"DS3ConnectionInfo.log";
    }

    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logPath = std::move(fullPath);

    // Start each DLL run with a fresh log instead of appending to old sessions.
    FILE* file = _wfopen(g_logPath.c_str(), L"w");
    if (file)
        fclose(file);
}

void Log(const char* format, ...)
{
    char message[1024] = {};
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    SYSTEMTIME now = {};
    GetLocalTime(&now);

    char line[1200] = {};
    snprintf(line, sizeof(line), "[%04u-%02u-%02u %02u:%02u:%02u] %s\n",
             static_cast<unsigned>(now.wYear),
             static_cast<unsigned>(now.wMonth),
             static_cast<unsigned>(now.wDay),
             static_cast<unsigned>(now.wHour),
             static_cast<unsigned>(now.wMinute),
             static_cast<unsigned>(now.wSecond),
             message);

    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logPath.empty())
        return;

    FILE* file = _wfopen(g_logPath.c_str(), L"a");
    if (!file)
        return;

    fwrite(line, 1, strlen(line), file);
    fclose(file);
}
