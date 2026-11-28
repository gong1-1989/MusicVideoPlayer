/// @file main.cpp
/// @brief 独立更新助手：等待主程序退出、校验安装包、解压到 staging、
///        备份旧文件、原子替换、失败回滚，最后重启主程序。
///
/// 这是原生 Win32 程序，不依赖 Qt DLL，因此可以在主程序退出后独立运行，
/// 也能替换程序目录里的 Qt 插件和 mvp_updater.exe 自身（它从 Data/update
/// 的临时副本启动）。
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "miniz.h"

namespace fs = std::filesystem;

namespace {

constexpr DWORD kWaitProcessMillis = 60000;
constexpr long long kMaxJobBytes = 64 * 1024;
constexpr long long kMaxFilesJsonBytes = 16 * 1024 * 1024;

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

void initLog(const std::wstring &target)
{
    const std::wstring dir = pathJoin(target, L"Data\\update");
    std::wstring error;
    if (ensureDirectory(dir, &error))
        g_logPath = pathJoin(dir, L"updater.log");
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
    const DWORD result = WaitForSingleObject(process, kWaitProcessMillis);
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
    for (mz_uint index = 0; index < count && ok; ++index) {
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
        if (tab == std::string::npos)
            continue;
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
        }
    }
    if (!ok)
        return false;

    DeleteFileW(pathJoin(target, L"Data\\update\\inprogress.txt").c_str());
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
    for (const std::wstring &relative : files) {
        if (!replaceFile(pathJoin(staging, relative), pathJoin(target, relative),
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

bool runUpdate(const Job &job, std::wstring *error)
{
    std::wstring waitError;
    if (!waitForProcess(job.pid, &waitError)) {
        *error = waitError;
        return false;
    }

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

    const std::wstring updateDir = pathJoin(job.target, L"Data\\update");
    const std::wstring staging = pathJoin(updateDir, L"staging-" + job.version);
    std::error_code ec;
    fs::remove_all(fs::path(staging), ec);
    if (!ensureDirectory(staging, error))
        return false;
    if (!extractZip(job.package, staging, error))
        return false;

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

    for (const std::wstring &relative : newFiles) {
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

    bool ok = applyNewFiles(staging, job.target, newFiles, error);
    if (ok) {
        ok = replaceFile(pathJoin(staging, L"files.json"), installedManifest, error);
    }
    if (ok)
        ok = deleteOldFiles(job.target, oldFiles, newFiles, error);
    if (!ok) {
        std::wstring rollbackError;
        if (rollback(job.target, backupDir, &rollbackError))
            *error += L"；已回滚";
        else
            *error += L"；回滚失败：" + rollbackError;
        return false;
    }

    DeleteFileW(marker.c_str());
    fs::remove_all(fs::path(staging), ec);
    logLine(L"更新安装完成：" + job.version);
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
    const std::wstring prefix = toLower(pathJoin(target, L"Data\\update\\backup"));
    if (toLower(normalized).find(prefix) != 0) {
        if (error != nullptr)
            *error = L"恢复标记中的备份目录不在 Data/update/backup 下";
        return false;
    }
    return rollback(target, normalized, error);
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
    if (!runUpdate(job, &error)) {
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
    } else if (!jobPath.empty()) {
        result = runJob(jobPath, silent);
    }

    LocalFree(argv);
    return result;
}
