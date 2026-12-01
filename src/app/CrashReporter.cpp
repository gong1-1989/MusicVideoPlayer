/// @file CrashReporter.cpp
/// @brief 用 Win32 结构化异常过滤器记录无日志的原生崩溃。
/// @note 崩溃线程里不能依赖 Qt 日志系统：它可能正持有锁，也可能还没落盘。
///       这里只用 Win32 API 写独立文本并生成 minidump，之后交回系统默认处理。
#include "CrashReporter.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>

#include <cstdlib>
#include <cwchar>
#include <exception>

#include "util/Logging.h"

namespace {

constexpr DWORD kPathChars = 32768;
wchar_t g_crashDir[kPathChars] = {};
wchar_t g_appPath[kPathChars] = {};
bool g_installed = false;

/// @brief 取可写的崩溃目录：优先程序目录 log/crash，失败退回用户本地目录。
void resolveCrashDir()
{
    wchar_t exe[kPathChars] = {};
    if (GetModuleFileNameW(nullptr, exe, kPathChars) > 0) {
        wcscpy(g_appPath, exe);
        wchar_t *slash = wcsrchr(exe, L'\\');
        if (slash != nullptr) {
            *slash = L'\0';
            wchar_t logDir[kPathChars] = {};
            swprintf(logDir, kPathChars, L"%s\\log", exe);
            CreateDirectoryW(logDir, nullptr);
            swprintf(g_crashDir, kPathChars, L"%s\\crash", logDir);
            if (CreateDirectoryW(g_crashDir, nullptr) != 0
                || GetLastError() == ERROR_ALREADY_EXISTS) {
                return;
            }
        }
    }

    wchar_t local[kPathChars] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, kPathChars) > 0) {
        wchar_t appDir[kPathChars] = {};
        swprintf(appDir, kPathChars, L"%s\\MusicVideoPlayer", local);
        CreateDirectoryW(appDir, nullptr);
        swprintf(g_crashDir, kPathChars, L"%s\\crash", appDir);
        CreateDirectoryW(g_crashDir, nullptr);
    }
}

/// @brief 生成本次崩溃的文本和转储路径。
void buildCrashPaths(wchar_t *textPath, wchar_t *dumpPath, const wchar_t *prefix)
{
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    swprintf(textPath, kPathChars, L"%s\\%s-%04u%02u%02u-%02u%02u%02u-%lu.txt",
             g_crashDir, prefix, now.wYear, now.wMonth, now.wDay, now.wHour,
             now.wMinute, now.wSecond, GetCurrentProcessId());
    swprintf(dumpPath, kPathChars, L"%s\\%s-%04u%02u%02u-%02u%02u%02u-%lu.dmp",
             g_crashDir, prefix, now.wYear, now.wMonth, now.wDay, now.wHour,
             now.wMinute, now.wSecond, GetCurrentProcessId());
}

/// @brief 以 UTF-8 覆盖写文本；崩溃路径上失败只能放弃，不能再次抛异常。
void writeUtf8(const wchar_t *path, const wchar_t *text)
{
    if (path == nullptr || path[0] == L'\0' || text == nullptr)
        return;
    char utf8[65536] = {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8,
                                           static_cast<int>(sizeof(utf8)), nullptr,
                                           nullptr);
    if (length <= 0)
        return;

    HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(file, utf8, static_cast<DWORD>(length - 1), &written, nullptr);
    CloseHandle(file);
}

/// @brief 记录异常码、地址、所属模块和访问类型，并尝试生成 minidump。
void writeCrashRecord(EXCEPTION_POINTERS *info)
{
    wchar_t textPath[kPathChars] = {};
    wchar_t dumpPath[kPathChars] = {};
    buildCrashPaths(textPath, dumpPath, L"crash");

    const EXCEPTION_RECORD *record = info != nullptr ? info->ExceptionRecord : nullptr;
    const DWORD code = record != nullptr ? record->ExceptionCode : 0;
    const void *address = record != nullptr ? record->ExceptionAddress : nullptr;

    wchar_t module[4096] = {};
    if (address != nullptr) {
        HMODULE handle = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                   | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(address), &handle)) {
            GetModuleFileNameW(handle, module, 4096);
        }
    }

    wchar_t access[128] = {};
    if (record != nullptr && code == EXCEPTION_ACCESS_VIOLATION
        && record->NumberParameters >= 2) {
        const ULONG_PTR kind = record->ExceptionInformation[0];
        const wchar_t *verb = kind == 0 ? L"读取" : (kind == 1 ? L"写入" : L"执行");
        swprintf(access, 128, L"\n访问类型: %s\n目标地址: 0x%p", verb,
                 reinterpret_cast<void *>(record->ExceptionInformation[1]));
    }

    wchar_t text[8192] = {};
    // 时间必须在调用点取到结构体；直接写进格式化参数无法稳定表达。
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    swprintf(text, 8192,
             L"MusicVideoPlayer 原生崩溃\n"
             L"时间: %04u-%02u-%02u %02u:%02u:%02u\n"
             L"异常代码: 0x%08lX\n"
             L"异常地址: 0x%p\n"
             L"所属模块: %s%s\n"
             L"进程: %lu\n"
             L"线程: %lu\n"
             L"程序: %s\n"
             L"转储: %s\n",
             now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
             code, address, module[0] != L'\0' ? module : L"(未知模块)", access,
             GetCurrentProcessId(), GetCurrentThreadId(), g_appPath, dumpPath);

    HANDLE dump = CreateFileW(dumpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dump != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION exceptionInfo = {};
        exceptionInfo.ThreadId = GetCurrentThreadId();
        exceptionInfo.ExceptionPointers = info;
        exceptionInfo.ClientPointers = FALSE;
        const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(
            MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
        if (!MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), dump, type,
                               info != nullptr ? &exceptionInfo : nullptr, nullptr,
                               nullptr)) {
            const DWORD error = GetLastError();
            wcscat(text, L"\n转储写入失败，Win32 错误: ");
            wchar_t suffix[64] = {};
            swprintf(suffix, 64, L"%lu", error);
            wcscat(text, suffix);
        }
        CloseHandle(dump);
    } else {
        wcscat(text, L"\n无法创建转储文件");
    }

    writeUtf8(textPath, text);
}

LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS *info)
{
    writeCrashRecord(info);
    // 保留系统默认处理，让 Windows 错误报告和退出行为不变。
    return EXCEPTION_CONTINUE_SEARCH;
}

void onTerminate()
{
    wchar_t textPath[kPathChars] = {};
    wchar_t dumpPath[kPathChars] = {};
    buildCrashPaths(textPath, dumpPath, L"terminate");
    wchar_t text[1024] = {};
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    swprintf(text, 1024,
             L"MusicVideoPlayer 终止：std::terminate 被调用\n"
             L"时间: %04u-%02u-%02u %02u:%02u:%02u\n进程: %lu\n",
             now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
             GetCurrentProcessId());
    writeUtf8(textPath, text);
    std::abort();
}

} // namespace

void CrashReporter::install()
{
    if (g_installed)
        return;
    g_installed = true;
    resolveCrashDir();
    SetUnhandledExceptionFilter(unhandledExceptionFilter);
    std::set_terminate(onTerminate);
    MVP_LOG_INFO(lcApp) << "原生崩溃记录器已安装，转储目录："
                        << QString::fromWCharArray(g_crashDir);
}

#else

void CrashReporter::install() {}

#endif
