/// @file main.cpp
/// @brief 独立更新助手：等待主程序退出、校验安装包、解压到 staging、
///        备份旧文件、原子替换、失败回滚，最后重启主程序。
///
/// 这是原生 Win32 程序，不依赖 Qt DLL，因此可以在主程序退出后独立运行，
/// 也能替换程序目录里的 Qt 插件和 mvp_updater.exe 自身（它从 Data/update
/// 的临时副本启动）。
#include <windows.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "miniz.h"

namespace fs = std::filesystem;

namespace {

constexpr DWORD kWaitProcessMillis = 60000;
constexpr long long kMaxJobBytes = 64 * 1024;
constexpr long long kMaxFilesJsonBytes = 16 * 1024 * 1024;
constexpr int kProgressWindowWidth = 380;
constexpr int kProgressWindowHeight = 150;

/// 主程序退出后，由更新助手显示的安装阶段小窗。
///
/// 更新助手是原生 Win32 程序，不链接 Qt；这里只使用静态文本和进度条，
/// 避免为了一个安装进度窗再引入 Qt 依赖。窗口不接受关闭，更新期间由
/// 助手自己控制生命周期。
class ProgressWindow
{
public:
    ~ProgressWindow() { close(); }

    void show()
    {
        INITCOMMONCONTROLSEX controls{};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_PROGRESS_CLASS;
        InitCommonControlsEx(&controls);

        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = &ProgressWindow::windowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = L"MVPUpdaterProgressWindow";
        windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
        windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassExW(&windowClass);

        RECT workArea{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
        const int width = kProgressWindowWidth;
        const int height = kProgressWindowHeight;
        const int x = workArea.left + (workArea.right - workArea.left - width) / 2;
        const int y = workArea.top + (workArea.bottom - workArea.top - height) / 2;
        m_hwnd = CreateWindowExW(
            WS_EX_APPWINDOW | WS_EX_TOPMOST, L"MVPUpdaterProgressWindow",
            L"正在更新 MusicVideoPlayer", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
            x, y, width, height, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (m_hwnd == nullptr)
            return;

        const HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        m_stage = CreateWindowExW(0, L"STATIC", L"正在准备更新……",
                                  WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 18, 16,
                                  width - 36, 22, m_hwnd, nullptr,
                                  GetModuleHandleW(nullptr), nullptr);
        m_progress = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                                     WS_CHILD | WS_VISIBLE | PBS_SMOOTH, 18, 48,
                                     width - 36, 20, m_hwnd, nullptr,
                                     GetModuleHandleW(nullptr), nullptr);
        HWND hint = CreateWindowExW(
            0, L"STATIC", L"更新期间请勿关闭此窗口；完成后会自动重启主程序。",
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 18, 82, width - 36, 20, m_hwnd,
            nullptr, GetModuleHandleW(nullptr), nullptr);
        for (HWND control : {m_stage, m_progress, hint}) {
            if (control != nullptr)
                SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        }
        SendMessageW(m_progress, PBM_SETRANGE32, 0, 100);
        SendMessageW(m_progress, PBM_SETPOS, 0, 0);

        ShowWindow(m_hwnd, SW_SHOWNORMAL);
        UpdateWindow(m_hwnd);
        SetForegroundWindow(m_hwnd);
        pumpMessages();
    }

    void setStage(const std::wstring &stage, int percent)
    {
        if (m_hwnd == nullptr || m_stage == nullptr)
            return;
        int safePercent = percent;
        if (safePercent < 0)
            safePercent = 0;
        if (safePercent > 100)
            safePercent = 100;
        wchar_t text[320];
        std::swprintf(text, 320, L"%ls  %d%%", stage.c_str(), safePercent);
        SetWindowTextW(m_stage, text);
        SendMessageW(m_progress, PBM_SETPOS, safePercent, 0);
        UpdateWindow(m_hwnd);
        pumpMessages();
    }

    void close()
    {
        if (m_hwnd == nullptr)
            return;
        HWND window = m_hwnd;
        m_hwnd = nullptr;
        m_stage = nullptr;
        m_progress = nullptr;
        DestroyWindow(window);
        pumpMessages();
    }

private:
    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam,
                                       LPARAM lParam)
    {
        if (message == WM_CLOSE)
            return 0; // 更新期间不允许用户关闭进度窗。
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    void pumpMessages()
    {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }

    HWND m_hwnd = nullptr;
    HWND m_stage = nullptr;
    HWND m_progress = nullptr;
};

ProgressWindow *g_progressWindow = nullptr;

void reportProgress(const std::wstring &stage, int percent)
{
    if (g_progressWindow != nullptr)
        g_progressWindow->setStage(stage, percent);
}

struct Job
{
    std::wstring version;
    std::wstring package;
    std::wstring sha256;
    std::wstring target;
    std::wstring app;
    DWORD pid = 0;
    bool restart = false;
};

struct BackupEntry
{
    std::wstring relative;
    bool existed = false;
};

std::wstring g_logPath;

std::wstring trim(const std::wstring &text)
{
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos)
        return std::wstring();
    const size_t last = text.find_last_not_of(L" \t\r\n");
    return text.substr(first, last - first + 1);
}

std::wstring toLower(std::wstring text)
{
    for (wchar_t &ch : text)
        ch = static_cast<wchar_t>(std::towlower(ch));
    return text;
}

std::wstring utf8ToWide(const std::string &text)
{
    if (text.empty())
        return std::wstring();
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.c_str(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0)
        return std::wstring();
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.c_str(),
                        static_cast<int>(text.size()), result.data(), length);
    return result;
}

std::string wideToUtf8(const std::wstring &text)
{
    if (text.empty())
        return std::string();
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                           static_cast<int>(text.size()), nullptr, 0,
                                           nullptr, nullptr);
    if (length <= 0)
        return std::string();
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                        result.data(), length, nullptr, nullptr);
    return result;
}

std::wstring pathJoin(const std::wstring &left, const std::wstring &right)
{
    if (left.empty())
        return right;
    wchar_t last = left.back();
    if (last == L'\\' || last == L'/')
        return left + right;
    return left + L"\\" + right;
}

std::wstring parentPath(const std::wstring &path)
{
    return fs::path(path).parent_path().wstring();
}

bool fileExists(const std::wstring &path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool directoryExists(const std::wstring &path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool ensureDirectory(const std::wstring &path, std::wstring *error)
{
    std::error_code ec;
    fs::create_directories(fs::path(path), ec);
    if (ec) {
        if (error != nullptr)
            *error = L"无法创建目录：" + path;
        return false;
    }
    return true;
}

void logLine(const std::wstring &text)
{
    if (g_logPath.empty())
        return;
    const std::string line = wideToUtf8(text) + "\r\n";
    HANDLE file = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    WriteFile(file, line.data(), static_cast<DWORD>(line.size()), nullptr, nullptr);
    CloseHandle(file);
}

/// 更新日志按 2 MB 轮转一次，只保留上一份 .1，避免每次更新无限追加。
void rotateLogIfNeeded(const std::wstring &path)
{
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes))
        return;
    const long long size =
        (static_cast<long long>(attributes.nFileSizeHigh) << 32)
        | static_cast<long long>(attributes.nFileSizeLow);
    if (size < 2LL * 1024 * 1024)
        return;
    const std::wstring previous = path + L".1";
    DeleteFileW(previous.c_str());
    MoveFileExW(path.c_str(), previous.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void initLog(const std::wstring &target)
{
    const std::wstring dir = pathJoin(target, L"Data\\update");
    std::wstring error;
    if (ensureDirectory(dir, &error)) {
        g_logPath = pathJoin(dir, L"updater.log");
        rotateLogIfNeeded(g_logPath);
    }
}

bool readFileBytes(const std::wstring &path, std::string &bytes, long long maxBytes,
                   std::wstring *error)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr)
            *error = L"无法读取文件：" + path;
        return false;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart > maxBytes) {
        CloseHandle(file);
        if (error != nullptr)
            *error = L"文件过大或无法获取大小：" + path;
        return false;
    }

    bytes.assign(static_cast<size_t>(size.QuadPart), '\0');
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset,
                                                         4 * 1024 * 1024));
        DWORD read = 0;
        if (!ReadFile(file, bytes.data() + offset, chunk, &read, nullptr)) {
            CloseHandle(file);
            if (error != nullptr)
                *error = L"读取文件失败：" + path;
            return false;
        }
        if (read == 0)
            break;
        offset += read;
    }
    CloseHandle(file);
    bytes.resize(offset);
    return true;
}

bool writeFileBytes(const std::wstring &path, const std::string &bytes,
                    std::wstring *error)
{
    if (!ensureDirectory(parentPath(path), error))
        return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr)
            *error = L"无法写入文件：" + path;
        return false;
    }
    bool ok = true;
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset,
                                                         4 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(file, bytes.data() + offset, chunk, &written, nullptr)
            || written == 0) {
            ok = false;
            break;
        }
        offset += written;
    }
    CloseHandle(file);
    if (!ok && error != nullptr)
        *error = L"写入文件失败：" + path;
    return ok;
}

bool waitForProcess(DWORD pid, std::wstring *error)
{
    if (pid == 0)
        return true;
    HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                 FALSE, pid);
    if (process == nullptr) {
        // 进程已经退出时 OpenProcess 会报 ERROR_INVALID_PARAMETER，视为已退出。
        if (GetLastError() == ERROR_INVALID_PARAMETER)
            return true;
        if (error != nullptr)
            *error = L"无法打开主程序进程";
        return false;
    }
    const DWORD start = GetTickCount();
    DWORD result = WAIT_TIMEOUT;
    while (GetTickCount() - start < kWaitProcessMillis) {
        result = WaitForSingleObject(process, 250);
        if (result == WAIT_OBJECT_0)
            break;
        reportProgress(L"等待主程序退出", 0);
    }
    CloseHandle(process);
    if (result != WAIT_OBJECT_0) {
        if (error != nullptr)
            *error = L"等待主程序退出超时";
        return false;
    }
    return true;
}

bool sha256File(const std::wstring &path, std::string &hex, std::wstring *error)
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    HANDLE file = INVALID_HANDLE_VALUE;
    std::vector<unsigned char> object;
    std::vector<unsigned char> digest;
    std::vector<unsigned char> buffer;
    DWORD objectSize = 0;
    DWORD resultSize = 0;
    bool ok = false;

    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM,
                                                    nullptr, 0))) {
        if (error != nullptr)
            *error = L"无法初始化 SHA-256";
        goto cleanup;
    }
    if (!BCRYPT_SUCCESS(BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                                         reinterpret_cast<PUCHAR>(&objectSize),
                                         sizeof(objectSize), &resultSize, 0))) {
        if (error != nullptr)
            *error = L"无法读取 SHA-256 参数";
        goto cleanup;
    }
    object.resize(objectSize);
    digest.resize(32);
    if (!BCRYPT_SUCCESS(BCryptCreateHash(algorithm, &hash, object.data(),
                                         static_cast<ULONG>(object.size()), nullptr, 0,
                                         0))) {
        if (error != nullptr)
            *error = L"无法创建 SHA-256 上下文";
        goto cleanup;
    }

    file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr)
            *error = L"无法打开安装包";
        goto cleanup;
    }

    buffer.assign(1024 * 1024, 0);
    while (true) {
        DWORD read = 0;
        if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                      nullptr)) {
            if (error != nullptr)
                *error = L"读取安装包失败";
            goto cleanup;
        }
        if (read == 0)
            break;
        if (!BCRYPT_SUCCESS(BCryptHashData(hash, buffer.data(), read, 0))) {
            if (error != nullptr)
                *error = L"SHA-256 计算失败";
            goto cleanup;
        }
    }
    if (!BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(),
                                        static_cast<ULONG>(digest.size()), 0))) {
        if (error != nullptr)
            *error = L"SHA-256 收尾失败";
        goto cleanup;
    }

    hex.clear();
    for (unsigned char byte : digest) {
        char text[3];
        std::snprintf(text, sizeof(text), "%02x", static_cast<int>(byte));
        hex.append(text, 2);
    }
    ok = true;

cleanup:
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);
    if (hash != nullptr)
        BCryptDestroyHash(hash);
    if (algorithm != nullptr)
        BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
}

bool isSafeRelative(const std::wstring &relative, std::wstring *normalized,
                    std::wstring *error)
{
    std::wstring text = relative;
    std::replace(text.begin(), text.end(), L'/', L'\\');
    while (text.size() >= 2 && text[0] == L'.' && text[1] == L'\\')
        text = text.substr(2);
    if (text.empty() || text[0] == L'\\' || text.find(L':') != std::wstring::npos) {
        if (error != nullptr)
            *error = L"安装包包含非法绝对路径：" + relative;
        return false;
    }

    const std::vector<std::wstring> segments = [&text]() {
        std::vector<std::wstring> result;
        size_t start = 0;
        while (start <= text.size()) {
            const size_t end = text.find(L'\\', start);
            const std::wstring part = text.substr(start, end == std::wstring::npos
                                                            ? std::wstring::npos
                                                            : end - start);
            result.push_back(part);
            if (end == std::wstring::npos)
                break;
            start = end + 1;
        }
        return result;
    }();

    for (const std::wstring &part : segments) {
        if (part.empty() || part == L"." || part == L"..") {
            if (error != nullptr)
                *error = L"安装包包含非法相对路径：" + relative;
            return false;
        }
    }
    if (toLower(segments.front()) == L"data" || toLower(segments.front()) == L"log"
        || toLower(segments.front()) == L"icons") {
        if (error != nullptr)
            *error = L"安装包试图覆盖用户数据目录：" + relative;
        return false;
    }

    if (normalized != nullptr)
        *normalized = text;
    return true;
}

bool isSafeVersion(const std::wstring &version)
{
    if (version.empty())
        return false;
    int segments = 1;
    size_t start = 0;
    for (size_t i = 0; i <= version.size(); ++i) {
        if (i == version.size() || version[i] == L'.') {
            if (i == start)
                return false;
            for (size_t j = start; j < i; ++j) {
                if (version[j] < L'0' || version[j] > L'9')
                    return false;
            }
            if (i < version.size())
                ++segments;
            start = i + 1;
        }
    }
    return segments >= 1 && segments <= 3;
}

bool loadJob(const std::wstring &path, Job &job, std::wstring *error)
{
    std::string bytes;
    if (!readFileBytes(path, bytes, kMaxJobBytes, error))
        return false;
    if (!bytes.empty() && static_cast<unsigned char>(bytes[0]) == 0xEF) {
        if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[1]) == 0xBB
            && static_cast<unsigned char>(bytes[2]) == 0xBF) {
            bytes.erase(0, 3);
        }
    }

    size_t start = 0;
    while (start < bytes.size()) {
        const size_t end = bytes.find('\n', start);
        const std::string raw = bytes.substr(start, end == std::string::npos
                                                        ? std::string::npos
                                                        : end - start);
        start = end == std::string::npos ? bytes.size() : end + 1;
        const size_t equal = raw.find('=');
        if (equal == std::string::npos)
            continue;
        const std::string key = raw.substr(0, equal);
        std::string value = raw.substr(equal + 1);
        if (!value.empty() && value.back() == '\r')
            value.pop_back();
        const std::wstring wideValue = utf8ToWide(value);
        if (key == "version")
            job.version = wideValue;
        else if (key == "pid")
            job.pid = static_cast<DWORD>(std::wcstoul(wideValue.c_str(), nullptr, 10));
        else if (key == "package")
            job.package = wideValue;
        else if (key == "sha256")
            job.sha256 = toLower(wideValue);
        else if (key == "target")
            job.target = wideValue;
        else if (key == "app")
            job.app = wideValue;
        else if (key == "restart")
            job.restart = wideValue == L"1";
    }

    if (job.version.empty() || job.package.empty() || job.sha256.empty()
        || job.target.empty()) {
        if (error != nullptr)
            *error = L"更新任务缺少必要字段";
        return false;
    }
    if (!isSafeVersion(job.version)) {
        if (error != nullptr)
            *error = L"更新任务中的版本号非法";
        return false;
    }
    if (job.sha256.size() != 64) {
        if (error != nullptr)
            *error = L"更新任务中的 SHA-256 长度非法";
        return false;
    }
    if (!directoryExists(job.target) || !fileExists(job.package)) {
        if (error != nullptr)
            *error = L"更新目标目录或安装包不存在";
        return false;
    }
    job.target = fs::path(job.target).lexically_normal().wstring();
    if (job.app.empty())
        job.app = pathJoin(job.target, L"MusicVideoPlayer.exe");
    return true;
}

bool extractZip(const std::wstring &zipPath, const std::wstring &staging,
                std::wstring *error)
{
    FILE *file = _wfopen(zipPath.c_str(), L"rb");
    if (file == nullptr) {
        if (error != nullptr)
            *error = L"无法打开安装包 ZIP";
        return false;
    }

    mz_zip_archive archive{};
    if (!mz_zip_reader_init_cfile(&archive, file, 0, 0)) {
        fclose(file);
        if (error != nullptr)
            *error = L"安装包不是合法 ZIP";
        return false;
    }

    bool ok = true;
    const mz_uint count = mz_zip_reader_get_num_files(&archive);
    reportProgress(L"解压安装包", 15);
    for (mz_uint index = 0; index < count && ok; ++index) {
        reportProgress(L"解压安装包",
                       15 + static_cast<int>(40 * (index + 1) / count));
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&archive, index, &stat)) {
            *error = L"读取 ZIP 条目失败";
            ok = false;
            break;
        }
        if (stat.m_is_directory)
            continue;
        if (stat.m_is_encrypted || !stat.m_is_supported) {
            *error = L"安装包包含加密或不支持的 ZIP 条目";
            ok = false;
            break;
        }

        std::wstring relative;
        if (!isSafeRelative(utf8ToWide(stat.m_filename), &relative, error)) {
            ok = false;
            break;
        }

        const std::wstring destination = pathJoin(staging, relative);
        if (!ensureDirectory(parentPath(destination), error)) {
            ok = false;
            break;
        }
        FILE *out = _wfopen(destination.c_str(), L"wb");
        if (out == nullptr) {
            *error = L"无法创建解压文件：" + relative;
            ok = false;
            break;
        }
        if (!mz_zip_reader_extract_to_cfile(&archive, index, out, 0)) {
            fclose(out);
            *error = L"解压 ZIP 条目失败：" + relative;
            ok = false;
            break;
        }
        fclose(out);
    }

    mz_zip_reader_end(&archive);
    fclose(file);
    return ok;
}

void appendUtf8(std::string &out, unsigned int codepoint)
{
    if (codepoint <= 0x7F) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
}

bool parseJsonString(const std::string &json, size_t &pos, std::string &out,
                     std::wstring *error)
{
    if (pos >= json.size() || json[pos] != '"')
        return false;
    ++pos;
    while (pos < json.size()) {
        const char ch = json[pos++];
        if (ch == '"')
            return true;
        if (ch == '\\') {
            if (pos >= json.size())
                break;
            const char escaped = json[pos++];
            switch (escaped) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (pos + 4 > json.size())
                    break;
                unsigned int cp = 0;
                for (int i = 0; i < 4; ++i) {
                    const char hex = json[pos++];
                    cp <<= 4;
                    if (hex >= '0' && hex <= '9')
                        cp += static_cast<unsigned int>(hex - '0');
                    else if (hex >= 'a' && hex <= 'f')
                        cp += static_cast<unsigned int>(hex - 'a' + 10);
                    else if (hex >= 'A' && hex <= 'F')
                        cp += static_cast<unsigned int>(hex - 'A' + 10);
                    else {
                        if (error != nullptr)
                            *error = L"files.json 包含非法 Unicode 转义";
                        return false;
                    }
                }
                appendUtf8(out, cp);
                break;
            }
            default:
                if (error != nullptr)
                    *error = L"files.json 包含非法转义";
                return false;
            }
        } else {
            out.push_back(ch);
        }
    }
    if (error != nullptr)
        *error = L"files.json 字符串未闭合";
    return false;
}

bool parseFilesJson(const std::wstring &path, std::vector<std::wstring> &files,
                    std::wstring *error)
{
    std::string bytes;
    if (!readFileBytes(path, bytes, kMaxFilesJsonBytes, error))
        return false;
    const size_t key = bytes.find("\"files\"");
    if (key == std::string::npos) {
        if (error != nullptr)
            *error = L"files.json 缺少 files 数组";
        return false;
    }
    size_t pos = bytes.find('[', key);
    if (pos == std::string::npos) {
        if (error != nullptr)
            *error = L"files.json 缺少 files 数组";
        return false;
    }
    ++pos;

    files.clear();
    while (pos < bytes.size()) {
        while (pos < bytes.size()
               && (bytes[pos] == ' ' || bytes[pos] == '\t'
                   || bytes[pos] == '\r' || bytes[pos] == '\n'
                   || bytes[pos] == ',')) {
            ++pos;
        }
        if (pos >= bytes.size())
            break;
        if (bytes[pos] == ']') {
            if (files.empty() && error != nullptr)
                *error = L"files.json 的 files 数组为空";
            return !files.empty();
        }
        if (bytes[pos] != '"') {
            if (error != nullptr)
                *error = L"files.json 的 files 数组只能包含字符串";
            return false;
        }
        std::string raw;
        if (!parseJsonString(bytes, pos, raw, error))
            return false;
        std::wstring relative;
        if (!isSafeRelative(utf8ToWide(raw), &relative, error))
            return false;
        if (toLower(relative) != L"files.json")
            files.push_back(relative);
    }

    if (error != nullptr)
        *error = L"files.json 的 files 数组未闭合";
    return false;
}

bool copyWithParents(const std::wstring &source, const std::wstring &destination,
                     std::wstring *error)
{
    if (!ensureDirectory(parentPath(destination), error))
        return false;
    if (GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES)
        SetFileAttributesW(destination.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!CopyFileW(source.c_str(), destination.c_str(), FALSE)) {
        if (error != nullptr)
            *error = L"复制文件失败：" + source;
        return false;
    }
    return true;
}

bool replaceFile(const std::wstring &source, const std::wstring &destination,
                 std::wstring *error)
{
    if (!ensureDirectory(parentPath(destination), error))
        return false;
    const std::wstring temporary = destination + L".mvpnew";
    DeleteFileW(temporary.c_str());
    if (!CopyFileW(source.c_str(), temporary.c_str(), FALSE)) {
        if (error != nullptr)
            *error = L"写入临时文件失败：" + destination;
        return false;
    }
    if (GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES)
        SetFileAttributesW(destination.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!MoveFileExW(temporary.c_str(), destination.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        if (error != nullptr)
            *error = L"替换文件失败：" + destination;
        return false;
    }
    return true;
}

bool writeBackupManifest(const std::wstring &backupDir,
                         const std::vector<BackupEntry> &entries,
                         std::wstring *error)
{
    std::string text;
    for (const BackupEntry &entry : entries) {
        text += entry.existed ? "existing\t" : "missing\t";
        text += wideToUtf8(entry.relative);
        text += "\r\n";
    }
    return writeFileBytes(pathJoin(backupDir, L"backup.txt"), text, error);
}

bool rollback(const std::wstring &target, const std::wstring &backupDir,
              std::wstring *error)
{
    std::string bytes;
    if (!readFileBytes(pathJoin(backupDir, L"backup.txt"), bytes, kMaxFilesJsonBytes,
                       error))
        return false;

    bool ok = true;
    size_t start = 0;
    while (start < bytes.size() && ok) {
        const size_t end = bytes.find('\n', start);
        std::string line = bytes.substr(start, end == std::string::npos
                                                    ? std::string::npos
                                                    : end - start);
        start = end == std::string::npos ? bytes.size() : end + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const size_t tab = line.find('\t');
        if (tab == std::string::npos) {
            // 备份清单损坏时不能跳过该行继续“成功”回滚：跳过会让部分
            // 文件留在新版本、部分留在旧版本，最后还删掉恢复标记。
            if (error != nullptr)
                *error = L"备份清单行格式错误";
            ok = false;
            break;
        }
        const std::string kind = line.substr(0, tab);
        std::wstring relative;
        if (!isSafeRelative(utf8ToWide(line.substr(tab + 1)), &relative, error)) {
            ok = false;
            break;
        }
        const std::wstring destination = pathJoin(target, relative);
        if (kind == "existing") {
            if (!copyWithParents(pathJoin(backupDir, relative), destination, error)) {
                ok = false;
                break;
            }
        } else if (kind == "missing") {
            if (GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES)
                SetFileAttributesW(destination.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!DeleteFileW(destination.c_str())
                && GetLastError() != ERROR_FILE_NOT_FOUND) {
                if (error != nullptr)
                    *error = L"回滚删除文件失败：" + relative;
                ok = false;
                break;
            }
        } else {
            if (error != nullptr)
                *error = L"备份清单包含未知条目类型：" + utf8ToWide(kind);
            ok = false;
            break;
        }
    }
    if (!ok)
        return false;

    const std::wstring marker = pathJoin(target, L"Data\\update\\inprogress.txt");
    SetFileAttributesW(marker.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!DeleteFileW(marker.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
        // 回滚已经完成，但标记删不掉会导致下次启动再次回滚；必须把失败
        // 传回主程序，让启动清理继续保留备份而不是误判为已收尾。
        if (error != nullptr)
            *error = L"回滚完成但无法删除更新标记：" + marker;
        return false;
    }
    return true;
}

bool allNewFilesExist(const std::wstring &staging,
                      const std::vector<std::wstring> &files, std::wstring *error)
{
    for (const std::wstring &relative : files) {
        if (!fileExists(pathJoin(staging, relative))) {
            if (error != nullptr)
                *error = L"ZIP 缺少 files.json 声明的文件：" + relative;
            return false;
        }
    }
    return true;
}

bool applyNewFiles(const std::wstring &staging, const std::wstring &target,
                   const std::vector<std::wstring> &files, std::wstring *error)
{
    const size_t total = files.size();
    for (size_t index = 0; index < total; ++index) {
        reportProgress(L"替换程序文件",
                       70 + static_cast<int>(20 * (index + 1) / total));
        if (!replaceFile(pathJoin(staging, files[index]), pathJoin(target, files[index]),
                         error)) {
            return false;
        }
    }
    return true;
}

bool deleteOldFiles(const std::wstring &target,
                    const std::vector<std::wstring> &oldFiles,
                    const std::vector<std::wstring> &newFiles, std::wstring *error)
{
    std::set<std::wstring> keep;
    for (const std::wstring &file : newFiles)
        keep.insert(toLower(file));

    for (const std::wstring &relative : oldFiles) {
        if (keep.count(toLower(relative)) != 0)
            continue;
        const std::wstring path = pathJoin(target, relative);
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
            continue;
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!DeleteFileW(path.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
            if (error != nullptr)
                *error = L"删除旧文件失败：" + relative;
            return false;
        }
    }
    return true;
}

std::wstring timestamp()
{
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t buffer[32];
    std::swprintf(buffer, 32, L"%04u%02u%02u-%02u%02u%02u",
                  time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
                  time.wSecond);
    return buffer;
}

bool isPathInside(const std::wstring &child, const std::wstring &parent)
{
    const std::wstring normalizedChild =
        toLower(fs::path(child).lexically_normal().wstring());
    std::wstring normalizedParent =
        toLower(fs::path(parent).lexically_normal().wstring());
    if (!normalizedParent.empty() && normalizedParent.back() != L'\\')
        normalizedParent.push_back(L'\\');
    return normalizedChild.rfind(normalizedParent, 0) == 0;
}

/// 成功安装后删除本次下载包所在的版本目录（含残留 .part），
/// 但只允许删除 Data\update 下的路径，避免被篡改的 job.txt 指向别处。
void removeInstalledPackage(const std::wstring &package, const std::wstring &updateDir)
{
    if (!isPathInside(package, updateDir))
        return;
    std::error_code ec;
    const std::wstring versionDir = parentPath(package);
    if (isPathInside(versionDir, updateDir) && toLower(versionDir) != toLower(updateDir)) {
        fs::remove_all(fs::path(versionDir), ec);
        if (ec)
            logLine(L"删除更新包目录失败：" + versionDir);
        return;
    }
    DeleteFileW(package.c_str());
}

/// 备份目录按名称（版本-时间戳）排序，只保留最新 keep 份；
/// 安装成功时 keep=1：保留本次刚生成的、也就是「被替换的上一版本」备份，
/// 用户更新完成后仍能回退到前一版本；更早的备份照旧清掉，避免每次更新都
/// 多留一份 250MB 级的旧副本。更新失败时 rollback 先使用本次备份再返回，
/// 因此这里的裁剪不影响失败回滚。
void pruneBackups(const std::wstring &updateDir, size_t keep)
{
    const std::wstring backupRoot = pathJoin(updateDir, L"backup");
    std::error_code ec;
    if (!fs::is_directory(fs::path(backupRoot), ec))
        return;

    std::vector<std::wstring> names;
    for (fs::directory_iterator it(fs::path(backupRoot), ec), end; !ec && it != end;
         it.increment(ec)) {
        if (it->is_directory(ec))
            names.push_back(it->path().filename().wstring());
    }
    if (names.size() <= keep)
        return;
    std::sort(names.begin(), names.end(), std::greater<std::wstring>());
    for (size_t i = keep; i < names.size(); ++i) {
        std::error_code removeError;
        fs::remove_all(fs::path(pathJoin(backupRoot, names[i])), removeError);
        if (removeError)
            logLine(L"删除旧备份失败：" + names[i]);
    }
    if (keep > 0 && !names.empty())
        logLine(L"保留回退备份：" + names.front());
}

/// @brief 取 Data/update/backup 下名字最大的备份目录；没有时返回空串。
/// @note 目录名是“版本-时间戳”，与 pruneBackups 的倒序口径保持一致。
std::wstring newestBackupName(const std::wstring &updateDir)
{
    const std::wstring backupRoot = pathJoin(updateDir, L"backup");
    std::error_code ec;
    if (!fs::is_directory(fs::path(backupRoot), ec))
        return std::wstring();

    std::wstring newest;
    for (fs::directory_iterator it(fs::path(backupRoot), ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_directory(ec))
            continue;
        const std::wstring name = it->path().filename().wstring();
        if (newest.empty() || name > newest)
            newest = name;
    }
    return newest;
}

/// @brief 用安装时保留下来的备份把程序目录还原成上一版本。
/// @note 备份清单语义与安装时一致：existing 回写旧文件、missing 删除新版本新增的
///       文件；回退成功后删掉这份已消费的备份，避免再白占一份安装体积。
bool rollbackToLatestBackup(const std::wstring &target, DWORD waitPid,
                            std::wstring *error)
{
    std::wstring waitError;
    if (!waitForProcess(waitPid, &waitError)) {
        if (error != nullptr)
            *error = waitError;
        return false;
    }

    const std::wstring updateDir = pathJoin(target, L"Data\\update");
    const std::wstring name = newestBackupName(updateDir);
    if (name.empty()) {
        if (error != nullptr)
            *error = L"没有可回退的备份：只有更新成功后才会保留一份上一版本备份";
        return false;
    }
    const std::wstring backupRoot = pathJoin(updateDir, L"backup");
    const std::wstring backupDir = pathJoin(backupRoot, name);
    if (!isPathInside(backupDir, backupRoot) || !directoryExists(backupDir)) {
        if (error != nullptr)
            *error = L"回退备份目录无效：" + backupDir;
        return false;
    }
    if (!fileExists(pathJoin(backupDir, L"backup.txt"))) {
        if (error != nullptr)
            *error = L"回退备份缺少清单：" + backupDir;
        return false;
    }

    reportProgress(L"回退上一版本", 0);
    if (!rollback(target, backupDir, error))
        return false;
    reportProgress(L"回退上一版本", 100);

    std::error_code ec;
    fs::remove_all(fs::path(backupDir), ec);
    if (ec)
        logLine(L"回退完成但备份删除失败：" + backupDir);
    logLine(L"已回退到备份：" + name);
    return true;
}

bool runUpdate(const Job &job, std::wstring *error)
{
    reportProgress(L"准备安装", 0);
    std::wstring waitError;
    if (!waitForProcess(job.pid, &waitError)) {
        *error = waitError;
        return false;
    }

    reportProgress(L"校验安装包", 5);
    std::string actual;
    std::wstring hashError;
    if (!sha256File(job.package, actual, &hashError)) {
        *error = hashError;
        return false;
    }
    if (toLower(utf8ToWide(actual)) != job.sha256) {
        *error = L"安装包 SHA-256 与更新任务不一致";
        return false;
    }
    reportProgress(L"校验安装包", 15);

    const std::wstring updateDir = pathJoin(job.target, L"Data\\update");
    const std::wstring staging = pathJoin(updateDir, L"staging-" + job.version);
    std::error_code ec;
    fs::remove_all(fs::path(staging), ec);
    if (!ensureDirectory(staging, error))
        return false;
    if (!extractZip(job.package, staging, error))
        return false;
    reportProgress(L"读取文件清单", 55);

    std::vector<std::wstring> newFiles;
    if (!parseFilesJson(pathJoin(staging, L"files.json"), newFiles, error))
        return false;
    if (!allNewFilesExist(staging, newFiles, error))
        return false;

    std::vector<std::wstring> oldFiles;
    const std::wstring installedManifest = pathJoin(job.target, L"files.json");
    if (fileExists(installedManifest)) {
        std::wstring ignored;
        if (!parseFilesJson(installedManifest, oldFiles, &ignored))
            oldFiles.clear(); // 旧清单坏了就只覆盖，不主动删除旧文件。
    }

    const std::wstring backupDir =
        pathJoin(updateDir, L"backup\\" + job.version + L"-" + timestamp());
    if (!ensureDirectory(backupDir, error))
        return false;

    std::vector<BackupEntry> backupEntries;
    auto backupOne = [&](const std::wstring &relative) -> bool {
        const std::wstring source = pathJoin(job.target, relative);
        BackupEntry entry;
        entry.relative = relative;
        entry.existed = fileExists(source);
        if (entry.existed
            && !copyWithParents(source, pathJoin(backupDir, relative), error)) {
            return false;
        }
        backupEntries.push_back(entry);
        return true;
    };

    reportProgress(L"备份旧文件", 55);
    for (const std::wstring &relative : newFiles) {
        reportProgress(L"备份旧文件",
                       55 + static_cast<int>(10 * (backupEntries.size() + 1)
                                             / (newFiles.size() + oldFiles.size() + 1)));
        if (!backupOne(relative))
            return false;
    }
    if (!backupOne(L"files.json"))
        return false;
    for (const std::wstring &relative : oldFiles) {
        bool already = false;
        for (const BackupEntry &entry : backupEntries) {
            if (toLower(entry.relative) == toLower(relative)) {
                already = true;
                break;
            }
        }
        if (!already && !backupOne(relative))
            return false;
    }
    if (!writeBackupManifest(backupDir, backupEntries, error))
        return false;

    const std::wstring marker = pathJoin(updateDir, L"inprogress.txt");
    if (!writeFileBytes(marker, wideToUtf8(backupDir), error))
        return false;

    reportProgress(L"替换程序文件", 70);
    bool ok = applyNewFiles(staging, job.target, newFiles, error);
    if (ok) {
        ok = replaceFile(pathJoin(staging, L"files.json"), installedManifest, error);
    }
    if (ok) {
        reportProgress(L"删除旧文件", 90);
        ok = deleteOldFiles(job.target, oldFiles, newFiles, error);
    }
    if (!ok) {
        reportProgress(L"正在回滚", 0);
        std::wstring rollbackError;
        if (rollback(job.target, backupDir, &rollbackError))
            *error += L"；已回滚";
        else
            *error += L"；回滚失败：" + rollbackError;
        return false;
    }

    reportProgress(L"清理临时文件", 96);
    SetFileAttributesW(marker.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!DeleteFileW(marker.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
        // 标记删不掉就不能先把 backup 和 job.txt 清掉：否则下次启动会
        // 看到标记却没有回滚材料，更新状态再也无法判定。
        if (error != nullptr)
            *error = L"程序文件已替换，但无法删除更新标记：" + marker;
        return false;
    }
    fs::remove_all(fs::path(staging), ec);
    // 安装成功后不再保留下载包；回退备份只留最新一份，也就是刚被替换的
    // 上一版本，保证更新完成后还能回退，同时不让旧副本长期堆积。
    // 这里失败不影响更新结果，只写日志。
    removeInstalledPackage(job.package, updateDir);
    pruneBackups(updateDir, 1);
    DeleteFileW(pathJoin(updateDir, L"job.txt").c_str());
    logLine(L"更新安装完成：" + job.version);
    reportProgress(L"更新完成", 100);
    return true;
}

bool recover(const std::wstring &target, DWORD waitPid, std::wstring *error)
{
    // 主程序启动时只能“发现标记并退出”，不能在自己进程里替换已经加载的
    // Qt/MinGW DLL；这里的 pid 是刚才退出的主程序，等它完全退出后再回滚。
    std::wstring waitError;
    if (!waitForProcess(waitPid, &waitError)) {
        *error = waitError;
        return false;
    }

    const std::wstring marker = pathJoin(target, L"Data\\update\\inprogress.txt");
    std::string bytes;
    if (!fileExists(marker)) {
        logLine(L"没有发现未完成的更新标记，无需恢复");
        return true;
    }
    if (!readFileBytes(marker, bytes, kMaxJobBytes, error))
        return false;
    const std::wstring backupDir = trim(utf8ToWide(bytes));
    const std::wstring normalized = fs::path(backupDir).lexically_normal().wstring();
    const std::wstring backupRoot = pathJoin(target, L"Data\\update\\backup");
    // 必须按“完整目录边界”判断，不能只比字符串前缀：`backup-evil` 也能
    // 通过 find(prefix)==0，随后 rollback 会读取其中的伪造 backup.txt。
    if (!isPathInside(normalized, backupRoot)) {
        if (error != nullptr)
            *error = L"恢复标记中的备份目录不在 Data/update/backup 下";
        return false;
    }
    return rollback(target, normalized, error);
}

/// @brief 回退模式：等主程序退出后，把程序目录还原成上一版本并重新启动。
/// @note 与 recover 的分工：recover 只处理“装到一半失败”留下的 inprogress 标记；
///       这里处理的是已经装好、用户主动要求退回旧版本的情况，没有那个标记。
int runRollback(const std::wstring &targetPath, DWORD waitPid, bool silent)
{
    const std::wstring target = fs::path(targetPath).lexically_normal().wstring();
    initLog(target);
    logLine(L"回退助手启动");

    ProgressWindow progressWindow;
    if (!silent) {
        g_progressWindow = &progressWindow;
        progressWindow.show();
        reportProgress(L"准备回退", 0);
    }

    std::wstring error;
    const bool rolledBack = rollbackToLatestBackup(target, waitPid, &error);
    if (!silent) {
        if (rolledBack)
            Sleep(300); // 让用户看到 100% 和“回退完成”，再关闭进度窗。
        g_progressWindow = nullptr;
        progressWindow.close();
    }
    if (!rolledBack) {
        logLine(L"回退失败：" + error);
        if (!silent)
            MessageBoxW(nullptr, error.c_str(), L"回退失败", MB_ICONERROR);
        return 1;
    }

    const std::wstring app = pathJoin(target, L"MusicVideoPlayer.exe");
    if (fileExists(app)) {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        std::wstring command = L"\"" + app + L"\"";
        if (!CreateProcessW(app.c_str(), command.data(), nullptr, nullptr, FALSE,
                            0, nullptr, target.c_str(), &startup, &process)) {
            logLine(L"回退成功，但重启主程序失败");
            if (!silent)
                MessageBoxW(nullptr, L"已回退到上一版本，但无法自动重启，请手动启动。",
                            L"回退完成", MB_ICONWARNING);
            return 0;
        }
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    logLine(L"回退完成");
    return 0;
}

int runJob(const std::wstring &jobPath, bool silent)
{
    Job job;
    std::wstring error;
    if (!loadJob(jobPath, job, &error)) {
        if (!silent)
            MessageBoxW(nullptr, error.c_str(), L"更新失败", MB_ICONERROR);
        return 1;
    }
    initLog(job.target);
    logLine(L"更新助手启动，版本 " + job.version);

    ProgressWindow progressWindow;
    if (!silent) {
        g_progressWindow = &progressWindow;
        progressWindow.show();
        reportProgress(L"准备安装", 0);
    }

    const bool updated = runUpdate(job, &error);
    if (!silent) {
        if (updated)
            Sleep(300); // 让用户看到 100% 和“更新完成”，再关闭进度窗。
        g_progressWindow = nullptr;
        progressWindow.close();
    }
    if (!updated) {
        logLine(L"更新失败：" + error);
        if (!silent)
            MessageBoxW(nullptr, error.c_str(), L"更新失败", MB_ICONERROR);
        return 1;
    }

    if (job.restart && fileExists(job.app)) {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        std::wstring command = L"\"" + job.app + L"\"";
        if (!CreateProcessW(job.app.c_str(), command.data(), nullptr, nullptr, FALSE,
                            0, nullptr, job.target.c_str(), &startup, &process)) {
            logLine(L"更新成功，但重启主程序失败");
            if (!silent)
                MessageBoxW(nullptr, L"更新已完成，但无法自动重启，请手动启动。",
                            L"更新完成", MB_ICONWARNING);
            return 0;
        }
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr)
        return 1;

    bool silent = false;
    std::wstring jobPath;
    std::wstring recoverTarget;
    std::wstring rollbackTarget;
    DWORD waitPid = 0;
    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        if (argument == L"--silent") {
            silent = true;
        } else if (argument == L"--job" && i + 1 < argc) {
            jobPath = argv[i + 1];
            ++i;
        } else if (argument == L"--recover" && i + 1 < argc) {
            recoverTarget = argv[i + 1];
            ++i;
        } else if (argument == L"--rollback" && i + 1 < argc) {
            rollbackTarget = argv[i + 1];
            ++i;
        } else if (argument == L"--wait-pid" && i + 1 < argc) {
            waitPid = static_cast<DWORD>(std::wcstoul(argv[i + 1], nullptr, 10));
            ++i;
        }
    }

    int result = 1;
    if (!recoverTarget.empty()) {
        const std::wstring target = fs::path(recoverTarget).lexically_normal().wstring();
        initLog(target);
        std::wstring error;
        if (recover(target, waitPid, &error)) {
            logLine(L"恢复完成");
            result = 0;
        } else {
            logLine(L"恢复失败：" + error);
            if (!silent)
                MessageBoxW(nullptr, error.c_str(), L"更新恢复失败", MB_ICONERROR);
        }
    } else if (!rollbackTarget.empty()) {
        result = runRollback(rollbackTarget, waitPid, silent);
    } else if (!jobPath.empty()) {
        result = runJob(jobPath, silent);
    }

    LocalFree(argv);
    return result;
}
