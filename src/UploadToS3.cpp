#include <windows.h>
#include <shlobj.h>
#include <uxtheme.h>
#pragma comment(lib, "uxtheme.lib")
#include <commctrl.h>
#include <dwmapi.h>
#include <objbase.h>
#include <process.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl_core.h>
#include <strsafe.h>
#include <wincrypt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <new>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")

#include <objidl.h>
using std::min;
using std::max;
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")

namespace fs = std::filesystem;

namespace
{
constexpr wchar_t kWindowClassName[] = L"UploadToS3.ProgressWindow";
constexpr wchar_t kAppTitle[] = L"Upload to S3";
constexpr wchar_t kMenuTitle[] = L"Upload to my S3";
constexpr wchar_t kPackageName[] = L"Balazs.UploadToS3";
constexpr wchar_t kPackagePublisher[] = L"CN=UploadToS3 Local Sparse Package";
constexpr wchar_t kPublisherDisplayName[] = L"UploadToS3";
constexpr wchar_t kApplicationId[] = L"UploadToS3App";
constexpr wchar_t kPowerShellPath[] = L"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
constexpr wchar_t kInstallLogName[] = L"UploadToS3.install.log";
constexpr wchar_t kRuntimeLogName[] = L"UploadToS3.runtime.log";
constexpr UINT WMU_SET_CURRENT = WM_APP + 1;
constexpr UINT WMU_SET_STATUS = WM_APP + 2;
constexpr UINT WMU_SET_PROGRESS = WM_APP + 3;
constexpr UINT WMU_RESULT = WM_APP + 4;
constexpr UINT WMU_SET_FILE_PROGRESS = WM_APP + 7;
constexpr DWORD kComServerIdleTimeoutMs = 15000;
constexpr DWORD kUploadStallTimeoutMs = 120000;
constexpr DWORD kUploadFinalizeTimeoutMs = 600000;
constexpr size_t kProcessOutputLimit = 65536;
constexpr int kCancelButtonId = 1001;
constexpr int kOpenLogButtonId = 1002;
constexpr int kCopyLinksButtonId = 1003;
constexpr int kRetryButtonId = 1004;
constexpr wchar_t kUploadMutexName[] = L"Local\\UploadToS3.ActiveUpload";
constexpr wchar_t kCancellationMessage[] = L"Upload canceled.";
constexpr char kPlaceholderPngBase64[] = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGNgAAAAAgAB5SfUogAAAABJRU5ErkJggg==";
constexpr COLORREF kWindowBackgroundColor = RGB(16, 25, 38);
constexpr COLORREF kPrimaryTextColor = RGB(229, 239, 249);

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

const CLSID CLSID_UploadToS3Command =
{ 0x3c5027d1, 0x67f7, 0x4c8c, { 0x84, 0x4e, 0xf8, 0x38, 0x3c, 0x72, 0x9a, 0x5f } };

const GUID GUID_UploadToS3CanonicalName =
{ 0x9ae483e1, 0x51d8, 0x4b34, { 0x90, 0x17, 0x73, 0x13, 0xc5, 0xbf, 0x77, 0x39 } };

std::atomic<long> g_comObjectCount = 0;
std::atomic<long> g_comLockCount = 0;
std::atomic<ULONGLONG> g_comLastActivity = 0;

HBRUSH GetWindowBackgroundBrush()
{
    static HBRUSH brush = CreateSolidBrush(kWindowBackgroundColor);
    return brush;
}

void EnableDarkTitleBar(HWND hwnd)
{
    const BOOL enabled = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &enabled, sizeof(enabled));
}

struct CaseInsensitiveLess
{
    bool operator()(const std::wstring& left, const std::wstring& right) const
    {
        return _wcsicmp(left.c_str(), right.c_str()) < 0;
    }
};

struct ProcessResult
{
    DWORD exitCode = 0;
    std::wstring output;
};

struct AppConfig
{
    fs::path baseDir;
    fs::path exePath;
    fs::path s5cmdPath;
    fs::path configPath;
    fs::path credentialsPath;
    std::wstring endpointUrl;
    std::wstring publicBaseUrl;
    std::wstring bucket;
    std::wstring region;
    std::wstring prefix;
    std::wstring acl;
    std::wstring s5cmdConcurrency;
    std::wstring s5cmdPartSize;
    DWORD stallSeconds = 120, finalizeSeconds = 600;
    std::wstring overwrite = L"replace";
    std::map<std::wstring, std::wstring, CaseInsensitiveLess> protectedKeys;
    bool resume = true, batch = true, verify = false;
    uintmax_t resumeThreshold = 512ULL << 20;
    DWORD partMiB = 32;
};

struct UploadEntry
{
    fs::path sourcePath;
    std::wstring objectKey;
    std::wstring finalUrl;
};

struct BatchResult
{
    size_t planned = 0;
    size_t skipped = 0;
    std::vector<UploadEntry> pending;
    size_t attempted = 0;
    std::vector<UploadEntry> uploaded;
    std::optional<UploadEntry> interruptedItem;
    bool cancelled = false;
    bool parallelFailure = false;
    std::wstring error;
};

struct UploadWindowState
{
    HWND hwnd = nullptr;
    std::wstring current = L"Preparing upload...";
    std::wstring status = L"Starting...";
    int filePercent = -1;
    int overall = 0;
    bool glass = false;
    HWND details = nullptr;
    HWND buttonCancel = nullptr;
    HWND buttonOpenLog = nullptr;
    HWND retryButton = nullptr;
    ITaskbarList3* taskbar = nullptr;
    std::vector<UploadEntry>* retry = nullptr;
    HWND buttonCopyLinks = nullptr;
    HANDLE cancelEvent = nullptr;
    HANDLE instanceMutex = nullptr;
    HANDLE workerHandle = nullptr;
    std::atomic<bool> finished = false;
    std::atomic<bool> cancelRequested = false;
    std::unique_ptr<BatchResult> result;
};

struct UploadRunContext
{
    UploadWindowState* ui = nullptr;
    AppConfig config;
    std::vector<fs::path> selections;
    std::vector<UploadEntry> pending;
};

struct ProgressPayload
{
    int current = 0;
    int total = 0;
};

struct ParsedProgressUpdate
{
    int percentage = 0;
    double exactPercentage = 0;
    long double transferredBytes = 0;
    std::wstring summary;
};

struct UploadTimeoutPolicy
{
    std::chrono::milliseconds transfer{ kUploadStallTimeoutMs };
    std::chrono::milliseconds finalizing{ kUploadFinalizeTimeoutMs };
};

class UploadWatchdog
{
public:
    using Clock = std::chrono::steady_clock;

    explicit UploadWatchdog(Clock::time_point now, UploadTimeoutPolicy policy = {})
        : lastAdvance_(now), policy_(policy) {}

    void Observe(const ParsedProgressUpdate& update, Clock::time_point now)
    {
        if (update.exactPercentage > highestPercentage_ || update.transferredBytes > highestBytes_)
        {
            highestPercentage_ = std::max(highestPercentage_, update.exactPercentage);
            highestBytes_ = std::max(highestBytes_, update.transferredBytes);
            lastAdvance_ = now;
        }
        if (!finalizing_ && update.exactPercentage >= 100.0)
        {
            finalizing_ = true;
            lastAdvance_ = now;
        }
    }

    bool IsFinalizing() const { return finalizing_; }
    bool TimedOut(Clock::time_point now) const
    {
        return now - lastAdvance_ >= (finalizing_ ? policy_.finalizing : policy_.transfer);
    }

private:
    Clock::time_point lastAdvance_;
    UploadTimeoutPolicy policy_;
    double highestPercentage_ = 0;
    long double highestBytes_ = 0;
    bool finalizing_ = false;
};

struct ParsedArguments
{
    enum class Mode
    {
        Upload,
        Install,
        Uninstall,
        ComServer,
        Usage,
        Invalid
    };

    Mode mode = Mode::Upload;
    fs::path manifestPath;
    bool ownedManifest = false;
    std::vector<std::wstring> selections;
};

std::wstring Utf8OrAnsiToWide(const std::string& value)
{
    if (value.empty())
    {
        return {};
    }

    auto convert = [&](UINT codePage) -> std::optional<std::wstring>
    {
        const int required = MultiByteToWideChar(codePage, codePage == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0,
            value.c_str(), static_cast<int>(value.size()), nullptr, 0);
        if (required <= 0)
        {
            return std::nullopt;
        }

        std::wstring result(required, L'\0');
        if (MultiByteToWideChar(codePage, codePage == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0,
            value.c_str(), static_cast<int>(value.size()), result.data(), required) <= 0)
        {
            return std::nullopt;
        }
        return result;
    };

    if (auto utf8 = convert(CP_UTF8))
    {
        return *utf8;
    }
    if (auto ansi = convert(CP_ACP))
    {
        return *ansi;
    }
    return L"";
}

std::string WideToUtf8(const std::wstring& value)
{
    if (value.empty())
    {
        return {};
    }

    const int required = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0)
    {
        return {};
    }

    std::string result(required, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), result.data(), required, nullptr, nullptr);
    return result;
}

std::runtime_error MakeError(const std::wstring& message)
{
    return std::runtime_error(WideToUtf8(message));
}

std::wstring Trim(const std::wstring& value)
{
    size_t start = 0;
    while (start < value.size() && iswspace(value[start]) != 0)
    {
        ++start;
    }

    size_t end = value.size();
    while (end > start && iswspace(value[end - 1]) != 0)
    {
        --end;
    }

    return value.substr(start, end - start);
}

std::wstring TrimSlashes(std::wstring value)
{
    while (!value.empty() && (value.front() == L'/' || value.front() == L'\\'))
    {
        value.erase(value.begin());
    }

    while (!value.empty() && (value.back() == L'/' || value.back() == L'\\'))
    {
        value.pop_back();
    }

    return value;
}

std::wstring ReplaceAll(std::wstring value, wchar_t from, wchar_t to)
{
    std::replace(value.begin(), value.end(), from, to);
    return value;
}

std::wstring NormalizeObjectKeyPath(std::wstring value)
{
    value = ReplaceAll(value, L'\\', L'/');
    for (wchar_t& ch : value)
    {
        if (ch == L' ' || ch == L'%')
        {
            ch = L'_';
        }
    }

    std::wstring collapsed;
    collapsed.reserve(value.size());
    bool previousSlash = false;
    for (wchar_t ch : value)
    {
        if (ch == L'/')
        {
            if (!previousSlash)
            {
                collapsed.push_back(ch);
            }
            previousSlash = true;
        }
        else
        {
            collapsed.push_back(ch);
            previousSlash = false;
        }
    }

    return TrimSlashes(collapsed);
}

std::wstring EncodeUrlPath(const std::wstring& value)
{
    const std::string utf8 = WideToUtf8(value);
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring encoded;
    for (unsigned char ch : utf8)
    {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~' || ch == '/')
        {
            encoded.push_back(static_cast<wchar_t>(ch));
        }
        else
        {
            encoded.push_back(L'%');
            encoded.push_back(hex[ch >> 4]);
            encoded.push_back(hex[ch & 15]);
        }
    }
    return encoded;
}

std::wstring JoinUrl(const std::wstring& base, const std::vector<std::wstring>& parts)
{
    std::wstring result = base;
    while (!result.empty() && result.back() == L'/')
    {
        result.pop_back();
    }

    for (const auto& part : parts)
    {
        const std::wstring trimmed = TrimSlashes(part);
        if (trimmed.empty())
        {
            continue;
        }
        result += L"/";
        result += EncodeUrlPath(trimmed);
    }

    return result;
}

std::wstring FormatByteCount(uintmax_t bytes)
{
    static constexpr const wchar_t* kUnits[] = { L"B", L"KB", L"MB", L"GB", L"TB" };
    double value = static_cast<double>(bytes);
    size_t unitIndex = 0;
    while (value >= 1024.0 && unitIndex + 1 < std::size(kUnits))
    {
        value /= 1024.0;
        ++unitIndex;
    }

    wchar_t buffer[64] = {};
    if (unitIndex == 0)
    {
        StringCchPrintfW(buffer, std::size(buffer), L"%llu %s", static_cast<unsigned long long>(bytes), kUnits[unitIndex]);
    }
    else
    {
        StringCchPrintfW(buffer, std::size(buffer), L"%.1f %s", value, kUnits[unitIndex]);
    }
    return buffer;
}

std::wstring FormatElapsed(std::chrono::seconds elapsed)
{
    const long long totalSeconds = elapsed.count();
    const long long hours = totalSeconds / 3600;
    const long long minutes = (totalSeconds % 3600) / 60;
    const long long seconds = totalSeconds % 60;

    wchar_t buffer[32] = {};
    StringCchPrintfW(buffer, std::size(buffer), L"%02lld:%02lld:%02lld", hours, minutes, seconds);
    return buffer;
}

std::wstring StripAnsiSequences(const std::wstring& value)
{
    std::wstring cleaned;
    cleaned.reserve(value.size());

    for (size_t index = 0; index < value.size(); ++index)
    {
        const wchar_t ch = value[index];
        if (ch == 0x1B && index + 1 < value.size() && value[index + 1] == L'[')
        {
            index += 2;
            while (index < value.size())
            {
                const wchar_t ansiChar = value[index];
                if (ansiChar >= 0x40 && ansiChar <= 0x7E)
                {
                    break;
                }
                ++index;
            }
            continue;
        }

        if ((ch < 0x20 && ch != L'\r' && ch != L'\n' && ch != L'\t') || ch == 0x7F)
        {
            continue;
        }

        cleaned.push_back(ch);
    }

    return cleaned;
}

std::wstring CollapseWhitespace(const std::wstring& value)
{
    std::wstring collapsed;
    collapsed.reserve(value.size());
    bool previousWhitespace = false;
    for (wchar_t ch : value)
    {
        if (iswspace(ch) != 0)
        {
            if (!previousWhitespace)
            {
                collapsed.push_back(L' ');
            }
            previousWhitespace = true;
            continue;
        }

        collapsed.push_back(ch);
        previousWhitespace = false;
    }
    return Trim(collapsed);
}

std::wstring SimplifyProgressSummary(const std::wstring& value)
{
    std::wstring simplified;
    simplified.reserve(value.size());
    for (wchar_t ch : value)
    {
        if (iswalnum(ch) != 0 || iswspace(ch) != 0 || wcschr(L"%./()?-:+", ch) != nullptr)
        {
            simplified.push_back(ch);
        }
    }

    return CollapseWhitespace(simplified);
}

std::optional<long double> ByteUnitMultiplier(std::wstring unit)
{
    std::transform(unit.begin(), unit.end(), unit.begin(), [](wchar_t ch) { return towupper(ch); });
    if (unit == L"B")
    {
        return 1;
    }
    const size_t power = std::wstring(L"KMGTPE").find(unit.empty() ? L'\0' : unit[0]);
    if (power == std::wstring::npos || (unit.substr(1) != L"B" && unit.substr(1) != L"IB"))
    {
        return std::nullopt;
    }
    return std::pow(unit.substr(1) == L"IB" ? 1024.0L : 1000.0L, power + 1);
}

std::optional<ParsedProgressUpdate> TryParseS5cmdProgress(const std::wstring& output)
{
    const std::wstring cleaned = StripAnsiSequences(output);
    size_t searchEnd = cleaned.size();
    while (searchEnd > 0)
    {
        const size_t percentPos = cleaned.rfind(L'%', searchEnd - 1);
        if (percentPos == std::wstring::npos)
        {
            break;
        }
        searchEnd = percentPos;
        size_t start = percentPos;
        while (start > 0 && ((cleaned[start - 1] >= L'0' && cleaned[start - 1] <= L'9') || cleaned[start - 1] == L'.'))
        {
            --start;
        }
        if (start == percentPos || (start > 0 && (iswalnum(cleaned[start - 1]) != 0 || cleaned[start - 1] == L'-')))
        {
            continue;
        }
        size_t end = cleaned.find_first_of(L"\r\n", percentPos);
        if (end == std::wstring::npos)
        {
            end = cleaned.size();
        }
        const std::wstring segment = SimplifyProgressSummary(cleaned.substr(start, end - start));
        try
        {
            size_t consumed = 0;
            const std::wstring percentText = cleaned.substr(start, percentPos - start);
            const double value = std::stod(percentText, &consumed);
            long double transferred = 0, total = 0;
            std::wstring unit, separator, totalUnit;
            std::wistringstream sizes(segment.substr(segment.find(L'%') + 1));
            if (consumed != percentText.size() || !std::isfinite(value) || value < 0 || value > 100 ||
                !(sizes >> transferred >> unit >> separator >> total >> totalUnit) || separator != L"/" ||
                !std::isfinite(transferred) || transferred < 0 || !std::isfinite(total) || total < 0)
            {
                continue;
            }
            const auto multiplier = ByteUnitMultiplier(unit);
            if (!multiplier || !ByteUnitMultiplier(totalUnit))
            {
                continue;
            }
            ParsedProgressUpdate update;
            update.exactPercentage = value;
            update.percentage = static_cast<int>(value);
            update.transferredBytes = transferred * *multiplier;
            update.summary = segment;
            return update;
        }
        catch (const std::exception&)
        {
        }
    }
    return std::nullopt;
}
std::wstring GetLastErrorMessage(DWORD error)
{
    LPWSTR buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        error,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer),
        0,
        nullptr);

    std::wstring message;
    if (length > 0 && buffer != nullptr)
    {
        message.assign(buffer, length);
        LocalFree(buffer);
        message = Trim(message);
    }
    else
    {
        wchar_t fallback[64] = {};
        StringCchPrintfW(fallback, std::size(fallback), L"Windows error %lu", error);
        message = fallback;
    }
    return message;
}

std::wstring GetModulePath()
{
    std::wstring path(MAX_PATH, L'\0');
    while (true)
    {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0)
        {
            throw MakeError(L"GetModuleFileNameW failed: " + GetLastErrorMessage(GetLastError()));
        }
        if (length < path.size() - 1)
        {
            path.resize(length);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

fs::path GetBaseDirectory()
{
    return fs::path(GetModulePath()).parent_path();
}

std::wstring GetTimestamp()
{
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t buffer[64] = {};
    StringCchPrintfW(buffer, std::size(buffer), L"[%04u-%02u-%02u %02u:%02u:%02u]",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    return buffer;
}

fs::path DataDirectory()
{
#ifdef PACKAGE_BUILD
    auto dir = GetBaseDirectory() / L"test-data";
#else
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) return GetBaseDirectory();
    auto dir = fs::path(local) / L"UploadToS3";
    CoTaskMemFree(local);
#endif
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

void AppendLog(const fs::path& path, const std::wstring& text)
{
    std::error_code ec;
    if (fs::file_size(path, ec) >= 2 * 1024 * 1024 && !ec)
        MoveFileExW(path.c_str(), (path.wstring() + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
    std::ofstream stream(path, std::ios::binary | std::ios::app);
    if (!stream)
    {
        return;
    }
    stream << WideToUtf8(GetTimestamp() + L" " + text + L"\r\n");
}

void AppendInstallerLog(const std::wstring& text)
{
    AppendLog(DataDirectory() / kInstallLogName, text);
}

void AppendRuntimeLog(const std::wstring& text)
{
    AppendLog(DataDirectory() / kRuntimeLogName, text);
}

std::wstring ReadTextFile(const fs::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
    {
        throw MakeError(L"Missing file: " + path.wstring());
    }

    std::string content((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF)
    {
        content.erase(0, 3);
    }
    return Utf8OrAnsiToWide(content);
}

void WriteUtf8File(const fs::path& path, const std::wstring& content)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
    {
        throw MakeError(L"Failed to write file: " + path.wstring());
    }
    const std::string utf8 = WideToUtf8(content);
    stream.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
}

void WriteBinaryFile(const fs::path& path, const std::vector<unsigned char>& bytes)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream)
    {
        throw MakeError(L"Failed to write file: " + path.wstring());
    }
    stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

std::wstring EscapePowerShellSingleQuoted(const std::wstring& value)
{
    std::wstring escaped;
    escaped.reserve(value.size() + 8);
    for (wchar_t ch : value)
    {
        escaped.push_back(ch);
        if (ch == L'\'')
        {
            escaped.push_back(ch);
        }
    }
    return escaped;
}

std::map<std::wstring, std::wstring> ReadKeyValueConfig(const fs::path& path)
{
    std::map<std::wstring, std::wstring> values;
    std::wstringstream stream(ReadTextFile(path));
    std::wstring line;
    while (std::getline(stream, line))
    {
        line = Trim(line);
        if (line.empty() || line[0] == L'#' || line[0] == L';')
        {
            continue;
        }

        const size_t separator = line.find(L'=');
        if (separator == std::wstring::npos)
        {
            continue;
        }

        values[Trim(line.substr(0, separator))] = Trim(line.substr(separator + 1));
    }
    return values;
}

DWORD TimeoutSeconds(const std::wstring& value, DWORD fallback)
{
    if (value.empty()) return fallback;
    if (value.size() <= 5 && value.find_first_not_of(L"0123456789") == std::wstring::npos)
    {
        const auto seconds = std::stoul(value);
        if (seconds && seconds <= 86400) return seconds;
    }
    throw MakeError(L"Invalid timeout. Use 1 to 86400 seconds.");
}

int OverallPercent(long double done, long double current, double percent, long double total)
{
    if (total <= 0) return 0;
    return std::clamp(static_cast<int>((done * 100 + current * percent) / total), 0, 99);
}

std::wstring AlternateKey(const std::wstring& key, unsigned index)
{
    auto dot = key.rfind(L'.');
    const auto start = key.rfind(L'/') + 1;
    if (dot == std::wstring::npos || dot <= start) dot = key.size();
    return key.substr(0, dot) + L"_" + std::to_wstring(index) + key.substr(dot);
}

std::vector<unsigned char> DecodeBase64(const std::string& base64);
#include "transfer.h"

AppConfig LoadAppConfig(const fs::path& exePath = GetModulePath())
{
    AppConfig config;
    config.exePath = exePath;
    config.baseDir = fs::path(config.exePath).parent_path();
    config.s5cmdPath = config.baseDir / L"s5cmd.exe";
    config.configPath = config.baseDir / L"s5cmdconfig.txt";
    config.credentialsPath = config.baseDir / L"s5cmd-credentials.ini";

    if (!fs::exists(config.s5cmdPath))
    {
        throw MakeError(L"Missing executable: " + config.s5cmdPath.wstring());
    }
    if (fs::exists(config.credentialsPath.wstring() + L".dpapi")) ReadProtectedProfile(config);
    else if (!fs::exists(config.credentialsPath))
    {
        throw MakeError(L"Missing credentials file: " + config.credentialsPath.wstring());
    }

    const auto values = ReadKeyValueConfig(config.configPath);
    auto getValue = [&](const wchar_t* key) -> std::wstring
    {
        auto it = values.find(key);
        return it == values.end() ? std::wstring() : it->second;
    };

    config.endpointUrl = getValue(L"endpoint_url");
    auto flag = [&](const wchar_t* key, bool fallback) {
        const auto value = getValue(key);
        if (value.empty()) return fallback;
        if (value == L"true" || value == L"false") return value == L"true";
        throw MakeError(std::wstring(key) + L" must be true or false");
    };
    config.verify = flag(L"verify_after_upload", false);
    config.batch = flag(L"batch_small_files", true);
    config.resume = flag(L"resume_large_files", true);
    config.resumeThreshold = static_cast<uintmax_t>(TimeoutSeconds(getValue(L"resume_threshold_mib"),512)) << 20;
    config.partMiB = TimeoutSeconds(getValue(L"resume_part_mib"),32);
    if (config.partMiB < 5 || config.partMiB > 256) throw MakeError(L"resume_part_mib must be 5 to 256");
    config.publicBaseUrl = getValue(L"public_base_url");
    config.bucket = getValue(L"bucket");
    config.region = getValue(L"region");
    config.prefix = TrimSlashes(getValue(L"prefix"));
    config.acl = getValue(L"acl");
    config.stallSeconds = TimeoutSeconds(getValue(L"stall_timeout_seconds"), 120);
    config.finalizeSeconds = TimeoutSeconds(getValue(L"finalize_timeout_seconds"), 600);
    const auto policy = getValue(L"overwrite");
    if (!policy.empty()) config.overwrite = policy;
    if (config.overwrite != L"replace" && config.overwrite != L"skip" && config.overwrite != L"rename")
        throw MakeError(L"overwrite must be replace, skip or rename.");
    config.s5cmdConcurrency = getValue(L"s5cmd_concurrency");
    config.s5cmdPartSize = getValue(L"s5cmd_part_size");

    if (config.endpointUrl.empty())
    {
        throw MakeError(L"Missing endpoint_url in s5cmdconfig.txt");
    }
    if (config.bucket.empty())
    {
        throw MakeError(L"Missing bucket in s5cmdconfig.txt");
    }
    if (config.region.empty())
    {
        config.region = L"us-east-1";
    }
    if (config.publicBaseUrl.empty())
    {
        config.publicBaseUrl = config.endpointUrl;
    }

    return config;
}
std::vector<wchar_t> BuildEnvironmentBlock(const std::map<std::wstring, std::wstring, CaseInsensitiveLess>& overrides)
{
    std::map<std::wstring, std::wstring, CaseInsensitiveLess> values;
    LPWCH environment = GetEnvironmentStringsW();
    if (environment != nullptr)
    {
        for (LPWCH entry = environment; *entry != L'\0'; entry += wcslen(entry) + 1)
        {
            const std::wstring line(entry);
            const size_t separator = line.find(L'=');
            if (separator != std::wstring::npos)
            {
                values[line.substr(0, separator)] = line.substr(separator + 1);
            }
        }
        FreeEnvironmentStringsW(environment);
    }

    for (const auto& [key, value] : overrides)
    {
        values[key] = value;
    }

    std::vector<wchar_t> block;
    for (const auto& [key, value] : values)
    {
        const std::wstring entry = key + L"=" + value;
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

std::wstring QuoteCommandLineArgument(const std::wstring& argument)
{
    if (argument.empty())
    {
        return L"\"\"";
    }

    const bool needsQuotes = argument.find_first_of(L" \t\"") != std::wstring::npos;
    if (!needsQuotes)
    {
        return argument;
    }

    std::wstring quoted = L"\"";
    size_t backslashes = 0;
    for (wchar_t ch : argument)
    {
        if (ch == L'\\')
        {
            ++backslashes;
            continue;
        }

        if (ch == L'\"')
        {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(ch);
            backslashes = 0;
            continue;
        }

        quoted.append(backslashes, L'\\');
        backslashes = 0;
        quoted.push_back(ch);
    }

    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'\"');
    return quoted;
}

std::wstring JoinCommandLine(const std::wstring& executable, const std::vector<std::wstring>& arguments)
{
    std::wstring commandLine = QuoteCommandLineArgument(executable);
    for (const auto& argument : arguments)
    {
        commandLine += L" ";
        commandLine += QuoteCommandLineArgument(argument);
    }
    return commandLine;
}

void AppendCapturedOutput(std::string& captured, const char* data, size_t size)
{
    captured.append(data, size);
    if (captured.size() > kProcessOutputLimit)
    {
        size_t remove = captured.size() - kProcessOutputLimit;
        while (remove < captured.size() && (static_cast<unsigned char>(captured[remove]) & 0xC0) == 0x80)
        {
            ++remove;
        }
        captured.erase(0, remove);
    }
}

template <typename TickCallback, typename OutputCallback>
ProcessResult RunProcessWithHeartbeat(const std::wstring& executable,
    const std::vector<std::wstring>& arguments,
    const fs::path& workingDirectory,
    const std::map<std::wstring, std::wstring, CaseInsensitiveLess>& environmentOverrides,
    HANDLE cancelEvent,
    TickCallback onTick,
    OutputCallback onOutput,
    bool monitorUpload = false,
    UploadTimeoutPolicy timeoutPolicy = {})
{
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &attributes, 0))
    {
        throw MakeError(L"CreatePipe failed: " + GetLastErrorMessage(GetLastError()));
    }

    auto cleanup = [&]()
    {
        if (readPipe != nullptr)
        {
            CloseHandle(readPipe);
            readPipe = nullptr;
        }
        if (writePipe != nullptr)
        {
            CloseHandle(writePipe);
            writePipe = nullptr;
        }
    };

    if (!SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0))
    {
        cleanup();
        throw MakeError(L"SetHandleInformation failed: " + GetLastErrorMessage(GetLastError()));
    }

    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startupInfo.wShowWindow = SW_HIDE;
    startupInfo.hStdOutput = writePipe;
    startupInfo.hStdError = writePipe;
    startupInfo.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION processInfo{};
    std::wstring commandLine = JoinCommandLine(executable, arguments);
    std::vector<wchar_t> commandLineBuffer(commandLine.begin(), commandLine.end());
    commandLineBuffer.push_back(L'\0');
    std::vector<wchar_t> environmentBlock = BuildEnvironmentBlock(environmentOverrides);

    const BOOL created = CreateProcessW(
        executable.c_str(),
        commandLineBuffer.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        environmentBlock.data(),
        workingDirectory.empty() ? nullptr : workingDirectory.c_str(),
        &startupInfo,
        &processInfo);
    const DWORD creationError = created ? ERROR_SUCCESS : GetLastError();

    CloseHandle(writePipe);
    writePipe = nullptr;

    if (!created)
    {
        const std::wstring message = GetLastErrorMessage(creationError);
        cleanup();
        throw MakeError(L"CreateProcess failed: " + message);
    }

    std::string captured;
    char buffer[4096];
    UploadWatchdog watchdog(std::chrono::steady_clock::now(), timeoutPolicy);

    auto reportOutput = [&]()
    {
        const std::wstring output = Utf8OrAnsiToWide(captured);
        if (monitorUpload)
        {
            if (const auto progress = TryParseS5cmdProgress(output))
            {
                watchdog.Observe(*progress, std::chrono::steady_clock::now());
            }
        }
        onOutput(output);
    };

    auto terminateChild = [&](UINT exitCode)
    {
        if (WaitForSingleObject(processInfo.hProcess, 0) == WAIT_TIMEOUT)
        {
            TerminateProcess(processInfo.hProcess, exitCode);
            WaitForSingleObject(processInfo.hProcess, 5000);
        }
    };

    auto buildDiagnosticMessage = [&](const std::wstring& baseMessage)
    {
        std::wstring message = baseMessage;
        const std::wstring output = Trim(Utf8OrAnsiToWide(captured));
        if (!output.empty())
        {
            message += L"\r\n\r\nLast s5cmd output:\r\n" + output;
        }
        return message;
    };

    auto drainOutput = [&]()
    {
        bool hadOutput = false;
        DWORD available = 0;
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr))
        {
            size_t drained = 0;
            while (available > 0 && drained < kProcessOutputLimit)
            {
                DWORD bytesRead = 0;
                const DWORD chunkSize = std::min<DWORD>(available, sizeof(buffer));
                if (!ReadFile(readPipe, buffer, chunkSize, &bytesRead, nullptr) || bytesRead == 0)
                {
                    break;
                }
                AppendCapturedOutput(captured, buffer, bytesRead);
                drained += bytesRead;
                hadOutput = true;
                if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr))
                {
                    break;
                }
            }
        }
        if (hadOutput)
        {
            reportOutput();
        }
    };

    try
    {
        while (true)
        {
            drainOutput();

            HANDLE handles[2] = { processInfo.hProcess, cancelEvent };
            const DWORD handleCount = cancelEvent == nullptr ? 1 : 2;
            const DWORD waitResult = WaitForMultipleObjects(handleCount, handles, FALSE, 1000);
            if (waitResult == WAIT_OBJECT_0)
            {
                break;
            }
            if (cancelEvent != nullptr && waitResult == WAIT_OBJECT_0 + 1)
            {
                terminateChild(ERROR_CANCELLED);
                throw MakeError(kCancellationMessage);
            }
            if (waitResult != WAIT_TIMEOUT)
            {
                terminateChild(ERROR_GEN_FAILURE);
                throw MakeError(L"WaitForMultipleObjects failed: " + GetLastErrorMessage(GetLastError()));
            }

            drainOutput();
            onTick();

            if (monitorUpload && watchdog.TimedOut(std::chrono::steady_clock::now()))
            {
                terminateChild(ERROR_TIMEOUT);
                const std::wstring message = watchdog.IsFinalizing()
                    ? L"Transfer reported 100%, but the server did not confirm completion within " +
                        FormatElapsed(std::chrono::duration_cast<std::chrono::seconds>(timeoutPolicy.finalizing)) +
                        L". The object may already exist. Check the destination before retrying."
                    : L"Upload appears stalled: no advancing transfer progress for " +
                        FormatElapsed(std::chrono::duration_cast<std::chrono::seconds>(timeoutPolicy.transfer)) +
                        L". Check the network and endpoint. Repeated progress redraws do not count as progress.";
                throw MakeError(buildDiagnosticMessage(message));
            }
        }

        DWORD bytesRead = 0;
        while (ReadFile(readPipe, buffer, sizeof(buffer), &bytesRead, nullptr) && bytesRead > 0)
        {
            AppendCapturedOutput(captured, buffer, bytesRead);
        }
        reportOutput();

        ProcessResult result;
        GetExitCodeProcess(processInfo.hProcess, &result.exitCode);
        result.output = Utf8OrAnsiToWide(captured);

        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        cleanup();
        return result;
    }
    catch (...)
    {
        terminateChild(ERROR_GEN_FAILURE);
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        cleanup();
        throw;
    }
}

ProcessResult RunProcess(const std::wstring& executable,
    const std::vector<std::wstring>& arguments,
    const fs::path& workingDirectory = {},
    const std::map<std::wstring, std::wstring, CaseInsensitiveLess>& environmentOverrides = {})
{
    return RunProcessWithHeartbeat(executable, arguments, workingDirectory, environmentOverrides, nullptr, []() {}, [](const std::wstring&) {});
}

void ShowErrorBox(const std::wstring& message, HWND owner = nullptr)
{
    MessageBoxW(owner, message.c_str(), L"Upload to S3 - Error", MB_OK | MB_ICONERROR);
}

void ShowInfoBox(const std::wstring& message, HWND owner = nullptr)
{
    MessageBoxW(owner, message.c_str(), L"Upload to S3", MB_OK | MB_ICONINFORMATION);
}

bool CopyToClipboard(HWND owner, const std::wstring& text)
{
    if (owner == nullptr || !IsWindow(owner))
    {
        return false;
    }
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (memory == nullptr)
    {
        return false;
    }

    void* destination = GlobalLock(memory);
    if (destination == nullptr)
    {
        GlobalFree(memory);
        return false;
    }
    memcpy(destination, text.c_str(), bytes);
    GlobalUnlock(memory);

    bool opened = false;
    for (int attempt = 0; attempt < 5; ++attempt)
    {
        if (OpenClipboard(owner))
        {
            opened = true;
            break;
        }
        Sleep(25);
    }
    if (!opened)
    {
        GlobalFree(memory);
        return false;
    }
    const bool copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
    CloseClipboard();
    if (!copied)
    {
        GlobalFree(memory);
    }
    return copied;
}

template <typename Payload>
void PostOwnedMessage(HWND hwnd, UINT message, std::unique_ptr<Payload> payload)
{
    if (PostMessageW(hwnd, message, 0, reinterpret_cast<LPARAM>(payload.get())))
    {
        payload.release();
    }
}

void PostTextMessage(HWND hwnd, UINT message, const std::wstring& text)
{
    PostOwnedMessage(hwnd, message, std::make_unique<std::wstring>(text));
}

void PostProgressMessage(HWND hwnd, int current, int total)
{
    PostOwnedMessage(hwnd, WMU_SET_PROGRESS, std::make_unique<ProgressPayload>(ProgressPayload{ current, total }));
}

void PostFileProgressMessage(HWND hwnd, int percentage)
{
    PostOwnedMessage(hwnd, WMU_SET_FILE_PROGRESS,
        std::make_unique<ProgressPayload>(ProgressPayload{ std::clamp(percentage, 0, 100), 100 }));
}

void RequestUploadCancellation(UploadWindowState* state)
{
    if (state == nullptr || state->finished.load())
    {
        return;
    }

    if (state->cancelRequested.exchange(true))
    {
        return;
    }

    if (state->buttonCancel != nullptr)
    {
        EnableWindow(state->buttonCancel, FALSE);
        SetWindowTextW(state->buttonCancel, L"Canceling...");
    }
    state->status = L"Canceling upload...";
    InvalidateRect(state->hwnd, nullptr, FALSE);
    if (state->cancelEvent != nullptr)
    {
        SetEvent(state->cancelEvent);
    }
}

fs::path GetSelectionTempRoot()
{
    wchar_t path[MAX_PATH] = {};
    const DWORD length = GetTempPathW(std::size(path), path);
    if (length == 0 || length >= std::size(path))
    {
        throw MakeError(L"Could not resolve the selection temporary directory.");
    }
    return fs::path(path);
}

bool IsOwnedSelectionManifest(const fs::path& manifestPath)
{
    try
    {
        const fs::path absolute = fs::absolute(manifestPath).lexically_normal();
        const fs::path parent = absolute.parent_path();
        const std::wstring name = parent.filename().wstring();
        const std::wstring prefix = L"UploadToS3-selection-";
        if (absolute.filename() != L"manifest.txt" || name.size() != prefix.size() + 32 ||
            name.compare(0, prefix.size(), prefix) != 0 ||
            name.find_first_not_of(L"0123456789abcdefABCDEF", prefix.size()) != std::wstring::npos ||
            _wcsicmp(fs::weakly_canonical(parent.parent_path()).c_str(), fs::weakly_canonical(GetSelectionTempRoot()).c_str()) != 0)
        {
            return false;
        }
        const DWORD parentAttributes = GetFileAttributesW(parent.c_str());
        const DWORD fileAttributes = GetFileAttributesW(absolute.c_str());
        return parentAttributes != INVALID_FILE_ATTRIBUTES && fileAttributes != INVALID_FILE_ATTRIBUTES &&
            (parentAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
            (parentAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
            (fileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0;
    }
    catch (const std::exception&)
    {
        return false;
    }
}

void CleanupOwnedSelectionManifest(const fs::path& manifestPath)
{
    if (IsOwnedSelectionManifest(manifestPath))
    {
        std::error_code error;
        fs::remove(manifestPath, error);
        if (!error)
        {
            fs::remove(manifestPath.parent_path(), error);
        }
    }
}

std::vector<fs::path> ReadManifestSelections(const fs::path& manifestPath, bool ownedManifest = false)
{
    if (ownedManifest && !IsOwnedSelectionManifest(manifestPath))
    {
        throw MakeError(L"Refusing to delete a selection manifest that is not an app-owned temporary file.");
    }
    std::vector<fs::path> selections;
    std::wstringstream stream(ReadTextFile(manifestPath));
    std::wstring line;
    while (std::getline(stream, line))
    {
        line = Trim(line);
        if (!line.empty())
        {
            selections.emplace_back(line);
        }
    }

    if (ownedManifest)
    {
        CleanupOwnedSelectionManifest(manifestPath);
    }
    return selections;
}

std::vector<fs::path> ResolveSelections(const ParsedArguments& arguments)
{
    std::vector<fs::path> selections;
    if (!arguments.manifestPath.empty())
    {
        selections = ReadManifestSelections(arguments.manifestPath, arguments.ownedManifest);
    }
    else
    {
        for (const auto& value : arguments.selections)
        {
            selections.emplace_back(value);
        }
    }

    std::vector<fs::path> resolved;
    std::set<std::wstring, CaseInsensitiveLess> seen;
    for (const auto& selection : selections)
    {
        std::error_code error;
        fs::path absolute = fs::absolute(selection, error);
        if (error)
        {
            absolute = selection;
        }
        if (!fs::exists(absolute))
        {
            throw MakeError(L"Selection no longer exists: " + absolute.wstring());
        }
        const std::wstring key = absolute.wstring();
        if (seen.insert(key).second)
        {
            resolved.push_back(absolute);
        }
    }
    return resolved;
}

std::wstring BuildObjectKey(const AppConfig& config, const std::wstring& relativePath)
{
    const std::wstring normalized = NormalizeObjectKeyPath(relativePath);
    if (config.prefix.empty())
    {
        return normalized;
    }
    return NormalizeObjectKeyPath(config.prefix + L"/" + normalized);
}

void CheckUploadCancellation(HANDLE cancelEvent)
{
    if (cancelEvent != nullptr && WaitForSingleObject(cancelEvent, 0) == WAIT_OBJECT_0)
    {
        throw MakeError(kCancellationMessage);
    }
}

std::vector<UploadEntry> BuildUploadPlan(const std::vector<fs::path>& selections, const AppConfig& config,
    HANDLE cancelEvent = nullptr, const std::function<void(size_t)>& onScan = {})
{
    std::vector<UploadEntry> plan;
    std::set<std::wstring> keys;

    auto addEntry = [&](const fs::path& sourcePath, const std::wstring& relativePath)
    {
        CheckUploadCancellation(cancelEvent);
        const std::wstring objectKey = BuildObjectKey(config, relativePath);
        if (objectKey.empty())
        {
            return;
        }
        if (!keys.insert(objectKey).second)
        {
            throw MakeError(L"Upload would overwrite a duplicate S3 key: " + objectKey);
        }
        plan.push_back({ sourcePath, objectKey, JoinUrl(config.publicBaseUrl, { config.bucket, objectKey }) });
        if (onScan && plan.size() % 128 == 0)
        {
            onScan(plan.size());
        }
    };

    for (const auto& selection : selections)
    {
        CheckUploadCancellation(cancelEvent);
        if (fs::is_regular_file(selection))
        {
            addEntry(selection, selection.filename().wstring());
            continue;
        }

        if (fs::is_directory(selection))
        {
            const std::wstring folderName = selection.filename().wstring();
            for (const auto& entry : fs::recursive_directory_iterator(selection))
            {
                CheckUploadCancellation(cancelEvent);
                if (!entry.is_regular_file())
                {
                    continue;
                }

                const fs::path relative = fs::relative(entry.path(), selection);
                addEntry(entry.path(), folderName + L"/" + relative.generic_wstring());
            }
            continue;
        }

        throw MakeError(L"Unsupported selection: " + selection.wstring());
    }

    if (plan.empty())
    {
        throw MakeError(L"No files were found to upload.");
    }

    return plan;
}

std::wstring BuildUploadedUrls(const BatchResult& result)
{
    std::wstring urls;
    for (const auto& item : result.uploaded)
    {
        if (!urls.empty())
        {
            urls += L"\r\n";
        }
        urls += item.finalUrl;
    }
    return urls;
}

std::wstring BuildBatchSummary(const BatchResult& result, bool copied)
{
    std::wstring summary;
    if (!result.error.empty())
    {
        summary = result.error.substr(0,2000) + L"\r\n";
        if (result.error.size() > 2000) summary += L"Full diagnostic output is in the log.\r\n";
    }
    if (result.parallelFailure) summary += L"Unconfirmed entries available for retry.\r\n";
    else if (result.planned > result.attempted)
        summary += L"Not attempted: " + std::to_wstring(result.planned-result.attempted) + L" file(s).\r\n";
    if (result.interruptedItem)
        summary += L"Interrupted: " + result.interruptedItem->sourcePath.wstring() + L"\r\nCheck the destination before retrying.\r\n";
    if (!result.uploaded.empty())
    {
        summary += copied ? L"Successful links" :
            L"\r\n\r\nCould not copy links to the clipboard. Use Copy Links to try again, or Open Log.";
        const size_t shown = std::min<size_t>(result.uploaded.size(), 5);
        for (size_t index = 0; index < shown; ++index)
        {
            summary += L"\r\n" + result.uploaded[index].finalUrl;
        }
        if (shown < result.uploaded.size())
        {
            summary += L"\r\n[More links are available through Copy Links and the log.]";
        }
    }
    return summary;
}

void ReleaseUploadMutex(UploadWindowState* state)
{
    if (state->instanceMutex != nullptr)
    {
        ReleaseMutex(state->instanceMutex);
        CloseHandle(state->instanceMutex);
        state->instanceMutex = nullptr;
    }
}

void OpenRuntimeLog(HWND owner, bool history = false)
{
    try
    {
        const fs::path path = DataDirectory() / (history ? L"history.txt" : kRuntimeLogName);
        if (!fs::exists(path))
        {
            if (history) { ShowInfoBox(L"No upload history yet.", owner); return; }
            AppendRuntimeLog(L"Runtime log opened.");
        }
        auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(owner, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        if (result <= 32)
        {
            const std::wstring parameters = QuoteCommandLineArgument(path.wstring());
            result = reinterpret_cast<INT_PTR>(ShellExecuteW(owner, L"open", L"notepad.exe", parameters.c_str(), nullptr, SW_SHOWNORMAL));
        }
        if (result <= 32)
        {
            ShowErrorBox(L"Could not open the runtime log:\r\n" + path.wstring(), owner);
        }
    }
    catch (const std::exception& exception)
    {
        ShowErrorBox(Utf8OrAnsiToWide(exception.what()), owner);
    }
}

#include "TransferView.h"

LRESULT CALLBACK ProgressWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    auto* state = reinterpret_cast<UploadWindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (message)
    {
    case WM_CREATE:
    {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<UploadWindowState*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        state->hwnd = hwnd;
        return TransferView::Create(hwnd, *state) ? 0 : -1;
    }

    case WM_COMMAND:
        if (state != nullptr && HIWORD(wParam) == BN_CLICKED)
        {
            switch (LOWORD(wParam))
            {
            case kCancelButtonId:
                if (state->finished.load())
                {
                    DestroyWindow(hwnd);
                }
                else
                {
                    RequestUploadCancellation(state);
                }
                return 0;
            case kRetryButtonId:
                if (state->retry && state->result && !state->result->pending.empty())
                {
                    if (HANDLE active = OpenMutexW(SYNCHRONIZE, FALSE, kUploadMutexName))
                    {
                        CloseHandle(active);
                        ShowInfoBox(L"Please wait until the other upload finishes.", hwnd);
                        return 0;
                    }
                    *state->retry = std::move(state->result->pending);
                    DestroyWindow(hwnd);
                }
                return 0;
            case kOpenLogButtonId:
                OpenRuntimeLog(hwnd);
                return 0;
            case kCopyLinksButtonId:
                if (state->result && !state->result->uploaded.empty())
                {
                    const bool copied = CopyToClipboard(hwnd, BuildUploadedUrls(*state->result));
                    state->status = copied ? L"Links copied to clipboard" : L"Clipboard unavailable. Try Copy Links again.";
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
        }
        break;

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
        SetBkColor(reinterpret_cast<HDC>(wParam), kWindowBackgroundColor);
        SetTextColor(reinterpret_cast<HDC>(wParam), kPrimaryTextColor);
        return reinterpret_cast<LRESULT>(GetWindowBackgroundBrush());
    case WM_DRAWITEM:
        return TransferView::Button(*reinterpret_cast<DRAWITEMSTRUCT*>(lParam));
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER:
        if (state && !IsIconic(hwnd) && !state->finished && state->filePercent < 0)
        {
            RECT bar{26, 93, 530, 106};
            InvalidateRect(hwnd, &bar, FALSE);
        }
        return 0;
    case WM_PRINTCLIENT:
    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        HDC dc = message == WM_PAINT ? BeginPaint(hwnd, &ps) : reinterpret_cast<HDC>(wParam);
        if (state && dc) TransferView::Paint(dc, *state, message == WM_PAINT && state->glass);
        if (message == WM_PAINT) EndPaint(hwnd, &ps);
        return 0;
    }

    case WMU_SET_CURRENT:
    case WMU_SET_STATUS:
    {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
        if (state == nullptr || text == nullptr)
        {
            return 0;
        }
        if (state->finished.load() || state->cancelRequested.load())
        {
            return 0;
        }
        if (message == WMU_SET_CURRENT)
        {
            state->current = *text;
            state->filePercent = -1;
            SetTimer(hwnd,1,50,nullptr);
            state->status.clear();
        }
        else state->status = *text;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WMU_SET_PROGRESS:
    {
        std::unique_ptr<ProgressPayload> payload(reinterpret_cast<ProgressPayload*>(lParam));
        if (state == nullptr || payload == nullptr || payload->total <= 0)
        {
            return 0;
        }
        const int percentage = std::min(100, static_cast<int>((payload->current * 100.0) / payload->total));
        state->overall = percentage;
        InvalidateRect(hwnd, nullptr, FALSE);
        const auto title = std::to_wstring(percentage) + L"%  |  Upload to S3";
        SetWindowTextW(hwnd, title.c_str());
        if (state->taskbar) state->taskbar->SetProgressValue(hwnd, percentage, 100);
        return 0;
    }

    case WMU_SET_FILE_PROGRESS:
    {
        std::unique_ptr<ProgressPayload> payload(reinterpret_cast<ProgressPayload*>(lParam));
        if (state == nullptr || payload == nullptr || payload->total <= 0)
        {
            return 0;
        }
        const int percentage = std::min(100, static_cast<int>((payload->current * 100.0) / payload->total));
        state->filePercent = percentage;
        KillTimer(hwnd,1);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WMU_RESULT:
    {
        std::unique_ptr<BatchResult> result(reinterpret_cast<BatchResult*>(lParam));
        if (state == nullptr || result == nullptr)
        {
            return 0;
        }
        SetWindowTextW(hwnd, kAppTitle);
        state->result = std::move(result);
        if (!state->result->pending.empty()) ShowWindow(state->retryButton, SW_SHOW);
        if (state->taskbar) state->taskbar->SetProgressState(hwnd, TBPF_NOPROGRESS);
        state->finished = true;
        EnableWindow(state->buttonCancel, TRUE);
        SetWindowTextW(state->buttonCancel, L"Close");
        EnableWindow(state->buttonCopyLinks, !state->result->uploaded.empty());
        ReleaseUploadMutex(state);
        const bool copied = !state->result->uploaded.empty() && CopyToClipboard(hwnd, BuildUploadedUrls(*state->result));
        if (!state->result->uploaded.empty())
        {
            AppendRuntimeLog(copied ? L"Successful upload links copied to clipboard." :
                L"Clipboard copy failed. Successful links remain available in the results and log.");
        }
        const bool complete = !state->result->cancelled && state->result->error.empty();
        KillTimer(hwnd, 1);
        state->current = complete ? L"Upload complete" :
            state->result->cancelled ? L"Upload canceled" : L"Upload stopped";
        state->status = state->result->uploaded.empty() ? L"Transfer summary" :
            copied ? L"Links copied to clipboard" : L"Clipboard unavailable. Try Copy Links again.";
        const std::wstring status = std::to_wstring(state->result->uploaded.size()) + L" of " +
            std::to_wstring(state->result->planned) + L" uploaded    /    " +
            std::to_wstring(state->result->skipped) + L" skipped";
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        auto summary = BuildBatchSummary(*state->result, copied);
        if (summary.empty()) summary = status;
        SetWindowTextW(state->details, summary.c_str());
        ShowWindow(state->details, SW_SHOW);
        if (!state->result->uploaded.empty()) ShowWindow(state->buttonCopyLinks, SW_SHOW);
        InvalidateRect(hwnd, nullptr, FALSE);
        if (IsIconic(hwnd))
        {
            NOTIFYICONDATAW notice{ };
            notice.cbSize = sizeof(notice);
            notice.hWnd = hwnd;
            notice.uID = 1;
            notice.uFlags = NIF_ICON | NIF_TIP;
            notice.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
            StringCchCopyW(notice.szTip, std::size(notice.szTip), kAppTitle);
            Shell_NotifyIconW(NIM_ADD, &notice);
            notice.uFlags = NIF_INFO;
            notice.dwInfoFlags = complete ? NIIF_INFO : NIIF_WARNING;
            StringCchCopyW(notice.szInfoTitle, std::size(notice.szInfoTitle),
                complete ? L"Upload complete" : L"Upload stopped");
            StringCchCopyW(notice.szInfo, std::size(notice.szInfo), status.c_str());
            Shell_NotifyIconW(NIM_MODIFY, &notice);
            FlashWindow(hwnd, TRUE);
            return 0;
        }
        SetFocus(state->buttonCancel);
        return 0;
    }

    case WM_CLOSE:
        if (state != nullptr && !state->finished.load())
        {
            RequestUploadCancellation(state);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (state != nullptr)
        {
            NOTIFYICONDATAW notice{};
            notice.cbSize = sizeof(notice);
            notice.hWnd = hwnd;
            notice.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &notice);
            if (state->taskbar) state->taskbar->Release();
            if (state->cancelEvent != nullptr)
            {
                SetEvent(state->cancelEvent);
            }
            if (state->workerHandle != nullptr)
            {
                // The worker owns references to this state until it has fully exited.
                WaitForSingleObject(state->workerHandle, INFINITE);
                CloseHandle(state->workerHandle);
                state->workerHandle = nullptr;
            }
            ReleaseUploadMutex(state);
            if (state->cancelEvent != nullptr)
            {
                CloseHandle(state->cancelEvent);
                state->cancelEvent = nullptr;
            }
            delete state;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            MSG pending{};
            while (PeekMessageW(&pending, hwnd, WMU_SET_CURRENT, WMU_SET_FILE_PROGRESS, PM_REMOVE))
            {
                if (pending.message == WMU_RESULT)
                {
                    delete reinterpret_cast<BatchResult*>(pending.lParam);
                }
                else if (pending.message == WMU_SET_CURRENT || pending.message == WMU_SET_STATUS)
                {
                    delete reinterpret_cast<std::wstring*>(pending.lParam);
                }
                else if (pending.message == WMU_SET_PROGRESS || pending.message == WMU_SET_FILE_PROGRESS)
                {
                    delete reinterpret_cast<ProgressPayload*>(pending.lParam);
                }
            }
        }
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool SelectDestination(UploadEntry& item, const AppConfig& config, HANDLE cancel, std::set<std::wstring>& reserved)
{
    if (config.overwrite == L"replace") return true;
    const auto original = item.objectKey;
    for (unsigned index = 0; index < 100; ++index)
    {
        CheckUploadCancellation(cancel);
        auto key = index ? AlternateKey(original, index) : original;
        if (index && reserved.count(key)) continue;
        auto args = S5Arguments(config);
        args.insert(args.end(), {L"head", L"--raw", L"s3://" + config.bucket + L"/" + key});
        auto probe = RunProcessWithHeartbeat(config.s5cmdPath.wstring(), args, config.baseDir,
            TransferEnvironment(config), cancel, [] {}, [](const std::wstring&) {}, true,
            {std::chrono::seconds(config.stallSeconds), std::chrono::seconds(config.finalizeSeconds)});
        if (probe.exitCode == 0)
        {
            if (config.overwrite == L"skip") return false;
            continue;
        }
        const auto missing = L"given object s3://" + config.bucket + L"/" + key + L" not found";
        if (!Trim(probe.output).ends_with(missing) && probe.output.find(L"status code: 404") == std::wstring::npos &&
            probe.output.find(L"NoSuchKey:") == std::wstring::npos &&
            probe.output.find(L"NotFound:") == std::wstring::npos)
            throw MakeError(L"Cannot verify destination. Upload stopped.\r\n" + probe.output);
        reserved.insert(key);
        item.objectKey = key;
        item.finalUrl = JoinUrl(config.publicBaseUrl, {config.bucket, key});
        return true;
    }
    throw MakeError(L"No available name after 100 attempts.");
}

fs::path CreateUniqueTempDirectory(const wchar_t* prefix);
void BestEffortCleanupDirectory(const fs::path& path, const std::wstring& context);

unsigned __stdcall UploadWorkerThread(void* parameter)
{
    std::unique_ptr<UploadRunContext> context(reinterpret_cast<UploadRunContext*>(parameter));
    auto batch = std::make_unique<BatchResult>();

    try
    {
        AppendRuntimeLog(L"----- Upload started -----");
        PostTextMessage(context->ui->hwnd, WMU_SET_CURRENT, L"Preparing upload...");
        auto& plan = batch->pending;
        plan = !context->pending.empty() ? std::move(context->pending) : BuildUploadPlan(context->selections, context->config, context->ui->cancelEvent,
            [&](size_t count)
            {
                PostTextMessage(context->ui->hwnd, WMU_SET_STATUS, L"Scanning folders: found " +
                    std::to_wstring(count) + L" file(s). Cancel is available.");
            });
        batch->planned = plan.size();
        AppendRuntimeLog(L"Selections: " + std::to_wstring(context->selections.size()) +
            L", planned files: " + std::to_wstring(plan.size()) +
            L", endpoint: " + context->config.endpointUrl +
            L", bucket: " + context->config.bucket +
            L", region: " + context->config.region);

        batch->uploaded.reserve(plan.size());
        std::set<std::wstring> reserved;
        std::vector<uintmax_t> sizes;
        long double totalBytes = 0, doneBytes = 0;
        for (const auto& entry : plan)
        {
            CheckUploadCancellation(context->ui->cancelEvent);
            reserved.insert(entry.objectKey);
            sizes.push_back(fs::file_size(entry.sourcePath));
            totalBytes += sizes.back();
        }

        for (size_t index = 0; index < plan.size(); ++index)
        {
            if (context->ui->cancelRequested.load())
            {
                throw MakeError(kCancellationMessage);
            }

            size_t end = index;
            while (end < plan.size() && end-index < 128 && sizes[end] <= 1024*1024 &&
                !UseResume(context->config, sizes[end])) ++end;
            if (UseBatch(context->config, end-index))
            {
                const auto& cfg = context->config;
                const auto dir = CreateUniqueTempDirectory(L"UTB");
                const auto list = dir / L"batch.tsv";
                std::wstring rows;
                for (auto k=index; k<end; ++k)
                    rows += plan[k].sourcePath.wstring() + L"\t" + plan[k].objectKey + L"\t" + std::to_wstring(sizes[k]) + L"\n";
                WriteUtf8File(list, rows);
                auto args = TransferArguments(cfg,L"batch");
                args.push_back(list.wstring());
                PostTextMessage(context->ui->hwnd, WMU_SET_CURRENT, L"Uploading " + std::to_wstring(end-index) + L" small files");
                std::set<size_t> completed;
                auto update = [&] {
                    std::ifstream journal(list.wstring()+L".ok");
                    size_t n;
                    while (journal >> n && n < end-index && journal.peek() == '\n')
                        if (completed.insert(n).second) doneBytes += sizes[index+n];
                    PostProgressMessage(context->ui->hwnd, OverallPercent(doneBytes,0,0,totalBytes),100);
                    PostFileProgressMessage(context->ui->hwnd, static_cast<int>(completed.size()*100/(end-index)));
                    PostTextMessage(context->ui->hwnd, WMU_SET_STATUS, std::to_wstring(index + completed.size()) +
                        L" of " + std::to_wstring(plan.size()) + L" files complete");
                };
                std::exception_ptr error;
                try
                {
                    auto result = RunProcessWithHeartbeat((cfg.baseDir/L"runtime"/L"Transfer.exe").wstring(),
                        args,cfg.baseDir,TransferEnvironment(cfg),context->ui->cancelEvent,update,
                        [](const std::wstring&){},true,{std::chrono::seconds(cfg.stallSeconds),std::chrono::seconds(cfg.finalizeSeconds)});
                    if (result.exitCode) throw MakeError(L"Batch error: " + result.output);
                }
                catch (...) { error = std::current_exception(); }
                update();
                BestEffortCleanupDirectory(dir,L"batch");
                // Keep the completed prefix contiguous so retry only includes unfinished entries.
                size_t next=index;
                for (auto n : completed)
                {
                    std::swap(plan[next],plan[index+n]);
                    const auto& success=plan[next++];
                    batch->uploaded.push_back(success);
                    AppendLog(DataDirectory()/L"history.txt",success.finalUrl);
                    AppendRuntimeLog(L"Upload succeeded: "+success.finalUrl);
                }
                batch->attempted += completed.size();
                if (error || next != end) batch->parallelFailure = true;
                if (error) std::rethrow_exception(error);
                if (next != end) throw MakeError(L"Missing batch confirmations. Check the destination before retrying.");
                index=end-1;
                continue;
            }

            auto& item = plan[index];
            batch->interruptedItem = item;
            ++batch->attempted;
            const std::wstring fileName = item.sourcePath.filename().wstring();
            auto overall = [&](double percent)
            {
                const int value = totalBytes ? OverallPercent(doneBytes, static_cast<long double>(sizes[index]), percent, totalBytes) :
                    OverallPercent(static_cast<long double>(index), 1, percent, static_cast<long double>(plan.size()));
                PostProgressMessage(context->ui->hwnd, value, 100);
            };
            overall(0);
            if (!SelectDestination(item, context->config, context->ui->cancelEvent, reserved))
            {
                ++batch->skipped;
                AppendRuntimeLog(L"Skipped existing object: " + item.objectKey);
                batch->interruptedItem.reset();
                overall(100);
                doneBytes += sizes[index];
                continue;
            }
            batch->interruptedItem = item;
            const std::wstring s3Target = L"s3://" + context->config.bucket + L"/" + item.objectKey;
            const auto uploadStart = std::chrono::steady_clock::now();
            std::error_code fileSizeError;
            const uintmax_t fileSize = fs::file_size(item.sourcePath, fileSizeError);
            const std::wstring fileSizeText = fileSizeError ? L"size unknown" : FormatByteCount(fileSize);

            PostTextMessage(context->ui->hwnd, WMU_SET_CURRENT, L"Uploading: " + fileName);

            bool hasLiveProgress = false;
            bool finalizing = false;
            auto lastLiveProgressAt = uploadStart;
            auto postHeartbeat = [&]()
            {
                const auto now = std::chrono::steady_clock::now();
                const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - uploadStart);
                if (finalizing)
                {
                    PostTextMessage(context->ui->hwnd, WMU_SET_STATUS,
                        L"Transfer reported 100%; waiting for server confirmation.\r\nElapsed " + FormatElapsed(elapsed) +
                        L". Upload is not complete until the server confirms it.");
                    return;
                }
                if (hasLiveProgress && now - lastLiveProgressAt < std::chrono::seconds(3))
                {
                    return;
                }

                PostTextMessage(
                    context->ui->hwnd,
                    WMU_SET_STATUS,
                    L"File " + std::to_wstring(index + 1) + L" of " + std::to_wstring(plan.size()) +
                    L" | " + fileSizeText +
                    L" | elapsed " + FormatElapsed(elapsed));
            };
            postHeartbeat();

            AppendRuntimeLog(L"Uploading item " + std::to_wstring(index + 1) + L"/" + std::to_wstring(plan.size()) +
                L": source=" + item.sourcePath.wstring() +
                L", target=" + s3Target +
                L", size=" + fileSizeText);

            int lastProgressPercentage = -1;
            double initialPercent = 0;
            auto rateStart = uploadStart;
            std::wstring lastProgressSummary;
            auto handleOutput = [&](const std::wstring& output)
            {
                const auto progress = TryParseS5cmdProgress(output);
                if (!progress)
                {
                    return;
                }

                overall(std::min(99.99, progress->exactPercentage));
                hasLiveProgress = true;
                finalizing = finalizing || progress->exactPercentage >= 100.0;
                lastLiveProgressAt = std::chrono::steady_clock::now();
                if (progress->percentage != lastProgressPercentage)
                {
                    lastProgressPercentage = progress->percentage;
                    PostFileProgressMessage(context->ui->hwnd, std::min(99, progress->percentage));
                }
                if (finalizing)
                {
                    postHeartbeat();
                }
                else if (progress->summary != lastProgressSummary)
                {
                    if (lastProgressSummary.empty() && UseResume(context->config, sizes[index]))
                    {
                        initialPercent = progress->exactPercentage;
                        rateStart = lastLiveProgressAt;
                    }
                    lastProgressSummary = progress->summary;
                    const double seconds = std::chrono::duration<double>(lastLiveProgressAt-rateStart).count();
                    const double delta = progress->exactPercentage - initialPercent;
                    std::wstring rate;
                    if (delta > 0 && seconds >= 0.1)
                    {
                        const auto speed = static_cast<uintmax_t>(static_cast<double>(sizes[index])*delta/(100*seconds));
                        const auto eta = static_cast<long long>((100-progress->exactPercentage)*seconds/delta);
                        rate = L"   |   " + FormatByteCount(speed) + L"/s   |   ETA " + FormatElapsed(std::chrono::seconds(eta));
                    }
                    PostTextMessage(
                        context->ui->hwnd,
                        WMU_SET_STATUS,
                        L"File " + std::to_wstring(index + 1) + L" of " + std::to_wstring(plan.size()) +
                        L"   |   " + FormatByteCount(static_cast<uintmax_t>(fileSize * progress->exactPercentage / 100.0)) +
                        L" / " + fileSizeText + L"\r\n" + progress->summary.substr(0,progress->summary.find(L'%')+1) +
                        L"   |   Elapsed " + FormatElapsed(std::chrono::duration_cast<std::chrono::seconds>(lastLiveProgressAt-uploadStart)) +
                        rate);
                }
            };

            auto arguments = S5Arguments(context->config);
            arguments.insert(arguments.end(), { L"cp", L"--show-progress" });

            if (!context->config.s5cmdConcurrency.empty())
            {
                arguments.push_back(L"--concurrency");
                arguments.push_back(context->config.s5cmdConcurrency);
            }

            if (!context->config.s5cmdPartSize.empty())
            {
                arguments.push_back(L"--part-size");
                arguments.push_back(context->config.s5cmdPartSize);
            }

            if (context->config.overwrite != L"replace") arguments.push_back(L"--no-clobber");
            if (!context->config.acl.empty())
            {
                arguments.push_back(L"--acl");
                arguments.push_back(context->config.acl);
            }

            if (item.sourcePath.wstring().find_first_of(L"*?[") != std::wstring::npos ||
                item.objectKey.find_first_of(L"*?[") != std::wstring::npos)
            {
                arguments.push_back(L"--raw");
            }

            arguments.push_back(item.sourcePath.wstring());
            arguments.push_back(s3Target);

            const auto& cfg = context->config;
            const auto helper = (cfg.baseDir / L"runtime" / L"Transfer.exe").wstring();
            const bool resume = UseResume(cfg, sizes[index]);
            if (resume)
            {
                arguments = TransferArguments(cfg, L"resume");
                arguments.insert(arguments.end(), {item.sourcePath.wstring(),item.objectKey,std::to_wstring(cfg.partMiB)});
                PostTextMessage(context->ui->hwnd, WMU_SET_STATUS, L"Checking saved parts...");
            }
            ProcessResult result = RunProcessWithHeartbeat(
                resume ? helper : cfg.s5cmdPath.wstring(),
                arguments,
                context->config.baseDir,
                TransferEnvironment(cfg),
                context->ui->cancelEvent,
                postHeartbeat,
                handleOutput,
                true, { std::chrono::seconds(context->config.stallSeconds),
                        std::chrono::seconds(context->config.finalizeSeconds) });

            AppendRuntimeLog(L"Transfer exit code: " + std::to_wstring(result.exitCode));
            const std::wstring cleanedOutput = StripAnsiSequences(result.output);
            if (result.exitCode == 0)
            {
                if (const auto progress = TryParseS5cmdProgress(cleanedOutput))
                {
                    AppendRuntimeLog(L"Transfer final progress: " + progress->summary);
                }
            }
            else if (!cleanedOutput.empty())
            {
                AppendRuntimeLog(L"Transfer output:\r\n" + cleanedOutput);
            }

            if (result.exitCode != 0)
            {
                std::wstring message = L"Upload failed for:\r\n" + item.sourcePath.wstring();
                if (!cleanedOutput.empty())
                {
                    message += L"\r\n\r\n" + Trim(cleanedOutput);
                }
                throw MakeError(message);
            }

            if (!resume && cfg.verify)
            {
                PostTextMessage(context->ui->hwnd, WMU_SET_STATUS, L"Verifying remote size...");
                auto args = TransferArguments(cfg, L"verify");
                args.insert(args.end(), {item.objectKey,std::to_wstring(sizes[index])});
                auto check = RunProcessWithHeartbeat(helper, args, cfg.baseDir, TransferEnvironment(cfg),
                    context->ui->cancelEvent, []{}, [](const std::wstring&){}, true);
                if (check.exitCode) throw MakeError(L"Remote verification failed: " + check.output);
            }
            batch->uploaded.push_back(item);
            batch->interruptedItem.reset();
            AppendRuntimeLog(L"Upload succeeded: " + item.finalUrl);
            AppendLog(DataDirectory() / L"history.txt", item.finalUrl);
            PostFileProgressMessage(context->ui->hwnd, 100);
            overall(100);
            doneBytes += sizes[index];
            PostTextMessage(context->ui->hwnd, WMU_SET_STATUS,
                L"Uploaded " + std::to_wstring(index + 1) + L" of " + std::to_wstring(plan.size()));
        }

    }
    catch (const std::exception& exception)
    {
        const std::wstring message = Utf8OrAnsiToWide(exception.what());
        if (message == kCancellationMessage)
        {
            batch->cancelled = true;
            AppendRuntimeLog(L"Upload canceled by user.");
        }
        else
        {
            batch->error = message;
            AppendRuntimeLog(L"Upload worker failed: " + message);
        }
    }
    batch->pending.erase(batch->pending.begin(), batch->pending.begin() + batch->uploaded.size() + batch->skipped);
    AppendRuntimeLog(L"Batch result: uploaded=" + std::to_wstring(batch->uploaded.size()) +
        L", planned=" + std::to_wstring(batch->planned) + L", attempted=" + std::to_wstring(batch->attempted) +
        L", cancelled=" + (batch->cancelled ? L"yes" : L"no"));
    const unsigned exitCode = batch->error.empty() ? 0 : 1;
    PostOwnedMessage(context->ui->hwnd, WMU_RESULT, std::move(batch));
    return exitCode;
}

void RunUploadUi(std::vector<fs::path> selections, std::vector<UploadEntry>& retry, const AppConfig& config)
{
    auto context = std::make_unique<UploadRunContext>();
    context->config = config;
    context->selections = std::move(selections);
    INITCOMMONCONTROLSEX controls{};
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_PROGRESS_CLASS;
    InitCommonControlsEx(&controls);

    auto* state = new UploadWindowState();
    state->cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (state->cancelEvent == nullptr)
    {
        delete state;
        throw MakeError(L"CreateEventW failed: " + GetLastErrorMessage(GetLastError()));
    }

    state->instanceMutex = CreateMutexW(nullptr, TRUE, kUploadMutexName);
    if (state->instanceMutex == nullptr)
    {
        const std::wstring message = GetLastErrorMessage(GetLastError());
        CloseHandle(state->cancelEvent);
        delete state;
        throw MakeError(L"CreateMutexW failed: " + message);
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        CloseHandle(state->instanceMutex);
        CloseHandle(state->cancelEvent);
        delete state;
        throw MakeError(L"Another upload is already running. Please wait for it to finish or cancel it first.");
    }

    context->ui = state;
    context->pending.swap(retry);
    state->retry = &retry;

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = ProgressWindowProc;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
    windowClass.hbrBackground = nullptr;
    windowClass.lpszClassName = kWindowClassName;
    RegisterClassExW(&windowClass);

    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kWindowClassName,
        kAppTitle,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        560,
        300,
        nullptr,
        nullptr,
        GetModuleHandleW(nullptr),
        state);

    if (hwnd == nullptr)
    {
        ReleaseMutex(state->instanceMutex);
        CloseHandle(state->instanceMutex);
        CloseHandle(state->cancelEvent);
        delete state;
        throw MakeError(L"CreateWindowExW failed: " + GetLastErrorMessage(GetLastError()));
    }

    RECT rect{};
    GetWindowRect(hwnd, &rect);
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    const int x = (GetSystemMetrics(SM_CXSCREEN) - width) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - height) / 2;
    if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&state->taskbar))))
        state->taskbar->HrInit();
    SetWindowPos(hwnd, HWND_TOP, x, y, width, height, SWP_SHOWWINDOW);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    uintptr_t worker = _beginthreadex(nullptr, 0, UploadWorkerThread, context.get(), 0, nullptr);
    if (worker == 0)
    {
        DestroyWindow(hwnd);
        throw MakeError(L"Failed to start the upload worker thread.");
    }
    context.release();
    state->workerHandle = reinterpret_cast<HANDLE>(worker);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        if (!IsDialogMessageW(hwnd, &message))
        {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
}
fs::path CreateUniqueTempDirectory(const wchar_t* prefix)
{
    wchar_t tempPath[MAX_PATH] = {};
    const DWORD length = GetTempPathW(std::size(tempPath), tempPath);
    if (length == 0 || length >= std::size(tempPath))
    {
        throw MakeError(L"GetTempPathW failed: " + GetLastErrorMessage(GetLastError()));
    }

    wchar_t tempFile[MAX_PATH] = {};
    if (GetTempFileNameW(tempPath, prefix, 0, tempFile) == 0)
    {
        throw MakeError(L"GetTempFileNameW failed: " + GetLastErrorMessage(GetLastError()));
    }

    std::error_code error;
    fs::remove(tempFile, error);
    if (!fs::create_directory(tempFile, error) || error)
    {
        throw MakeError(L"Failed to create temp directory: " + std::wstring(tempFile));
    }
    return fs::path(tempFile);
}

void BestEffortCleanupDirectory(const fs::path& path, const std::wstring& context)
{
    std::error_code error;
    fs::remove_all(path, error);
    if (error)
    {
        AppendInstallerLog(L"Cleanup warning (" + context + L"): " + Utf8OrAnsiToWide(error.message()) + L": " + path.wstring());
    }
}

std::vector<unsigned char> DecodeBase64(const std::string& base64)
{
    DWORD required = 0;
    if (!CryptStringToBinaryA(base64.c_str(), static_cast<DWORD>(base64.size()), CRYPT_STRING_BASE64, nullptr, &required, nullptr, nullptr))
    {
        throw MakeError(L"CryptStringToBinaryA size query failed: " + GetLastErrorMessage(GetLastError()));
    }

    std::vector<unsigned char> bytes(required);
    if (!CryptStringToBinaryA(base64.c_str(), static_cast<DWORD>(base64.size()), CRYPT_STRING_BASE64, bytes.data(), &required, nullptr, nullptr))
    {
        throw MakeError(L"CryptStringToBinaryA decode failed: " + GetLastErrorMessage(GetLastError()));
    }
    bytes.resize(required);
    return bytes;
}

std::wstring GuidToString(const GUID& guid, bool withBraces)
{
    wchar_t buffer[64] = {};
    if (StringFromGUID2(guid, buffer, static_cast<int>(std::size(buffer))) == 0)
    {
        throw MakeError(L"StringFromGUID2 failed.");
    }

    std::wstring value(buffer);
    if (!withBraces && value.size() >= 2 && value.front() == L'{' && value.back() == L'}')
    {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

#ifdef PACKAGE_BUILD
std::wstring BuildPackageManifestXml()
{
    const std::wstring clsid = GuidToString(CLSID_UploadToS3Command, false);
    std::wostringstream xml;
    xml << LR"(<?xml version="1.0" encoding="utf-8"?>
<Package IgnorableNamespaces="uap uap10 desktop4 desktop5 com rescap"
  xmlns="http://schemas.microsoft.com/appx/manifest/foundation/windows10"
  xmlns:uap="http://schemas.microsoft.com/appx/manifest/uap/windows10"
  xmlns:uap10="http://schemas.microsoft.com/appx/manifest/uap/windows10/10"
  xmlns:desktop4="http://schemas.microsoft.com/appx/manifest/desktop/windows10/4"
  xmlns:desktop5="http://schemas.microsoft.com/appx/manifest/desktop/windows10/5"
  xmlns:com="http://schemas.microsoft.com/appx/manifest/com/windows10"
  xmlns:rescap="http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities">
  <Identity Name=")" << kPackageName << LR"(" Publisher=")" << kPackagePublisher << LR"(" Version="2.0.0.0" ProcessorArchitecture="neutral" />
  <Properties>
    <DisplayName>Upload to S3</DisplayName>
    <PublisherDisplayName>)" << kPublisherDisplayName << LR"(</PublisherDisplayName>
    <Logo>Assets\StoreLogo.png</Logo>
    <uap10:AllowExternalContent>true</uap10:AllowExternalContent>
  </Properties>
  <Resources>
    <Resource Language="en-us" />
  </Resources>
  <Dependencies>
    <TargetDeviceFamily Name="Windows.Desktop" MinVersion="10.0.19041.0" MaxVersionTested="10.0.26100.0" />
  </Dependencies>
  <Capabilities>
    <rescap:Capability Name="runFullTrust" />
    <rescap:Capability Name="unvirtualizedResources" />
  </Capabilities>
  <Applications>
    <Application Id=")" << kApplicationId << LR"(" Executable="UploadToS3.exe" uap10:TrustLevel="mediumIL" uap10:RuntimeBehavior="win32App">
      <uap:VisualElements AppListEntry="none" DisplayName="Upload to S3" Description="Upload to S3" BackgroundColor="transparent" Square150x150Logo="Assets\Square150x150Logo.png" Square44x44Logo="Assets\Square44x44Logo.png" />
      <Extensions>
        <com:Extension Category="windows.comServer">
          <com:ComServer>
            <com:ExeServer Executable="UploadToS3.exe" DisplayName="Upload to S3">
              <com:Class Id=")" << clsid << LR"(" DisplayName="Upload to my S3" />
            </com:ExeServer>
          </com:ComServer>
        </com:Extension>
        <desktop4:Extension Category="windows.fileExplorerContextMenus">
          <desktop4:FileExplorerContextMenus>
            <desktop5:ItemType Type="*">
              <desktop5:Verb Id="UploadToS3Files" Clsid=")" << clsid << LR"(" />
            </desktop5:ItemType>
            <desktop5:ItemType Type="Directory">
              <desktop5:Verb Id="UploadToS3Folders" Clsid=")" << clsid << LR"(" />
            </desktop5:ItemType>
          </desktop4:FileExplorerContextMenus>
        </desktop4:Extension>
      </Extensions>
    </Application>
  </Applications>
</Package>
)";
    return xml.str();
}

void CreatePackageAssets(const fs::path& packageDir)
{
    const fs::path assetsDir = packageDir / L"Assets";
    fs::create_directories(assetsDir);
    const auto png = DecodeBase64(kPlaceholderPngBase64);
    WriteBinaryFile(assetsDir / L"StoreLogo.png", png);
    WriteBinaryFile(assetsDir / L"Square44x44Logo.png", png);
    WriteBinaryFile(assetsDir / L"Square150x150Logo.png", png);
    WriteUtf8File(packageDir / L"AppxManifest.xml", BuildPackageManifestXml());
}

ProcessResult PackIdentityPackage(const fs::path& makeAppx, const fs::path& packageDir,
    const fs::path& msixPath, const fs::path& workingDirectory)
{
    // Sparse-package executables are external; normal payload validation rejects them.
    return RunProcess(makeAppx.wstring(),
        { L"pack", L"/o", L"/nv", L"/d", packageDir.wstring(), L"/p", msixPath.wstring() }, workingDirectory);
}

fs::path FindWindowsKitTool(const wchar_t* toolName)
{
    wchar_t programFilesX86[MAX_PATH] = {};
    DWORD count = GetEnvironmentVariableW(L"ProgramFiles(x86)", programFilesX86, std::size(programFilesX86));
    if (count == 0 || count >= std::size(programFilesX86))
    {
        throw MakeError(L"Could not resolve ProgramFiles(x86).");
    }

    const fs::path base = fs::path(programFilesX86) / L"Windows Kits" / L"10" / L"bin";
    std::vector<fs::path> candidates;
    if (fs::exists(base / L"x64" / toolName))
    {
        candidates.push_back(base / L"x64" / toolName);
    }

    for (const auto& entry : fs::directory_iterator(base))
    {
        if (!entry.is_directory())
        {
            continue;
        }
        const fs::path candidate = entry.path() / L"x64" / toolName;
        if (fs::exists(candidate))
        {
            candidates.push_back(candidate);
        }
    }

    if (candidates.empty())
    {
        throw MakeError(std::wstring(L"Could not find ") + toolName + L" in the Windows Kits directory.");
    }

    std::sort(candidates.begin(), candidates.end(), [](const fs::path& left, const fs::path& right)
    {
        return left.wstring() > right.wstring();
    });
    return candidates.front();
}

#endif

std::vector<unsigned char> EmbeddedBytes(int id)
{
    auto resource = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    auto size = SizeofResource(nullptr, resource);
    auto bytes = static_cast<const unsigned char*>(LockResource(LoadResource(nullptr, resource)));
    if (!bytes || !size) throw MakeError(L"Missing embedded installer resource.");
    return { bytes, bytes + size };
}

void ManageTrust(bool add)
{
    const auto data = EmbeddedBytes(202);
    auto store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
        CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_OPEN_EXISTING_FLAG, L"TrustedPeople");
    if (!store) throw MakeError(GetLastErrorMessage(GetLastError()));
    bool ok = true;
    if (add)
        ok = CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, data.data(),
            static_cast<DWORD>(data.size()), CERT_STORE_ADD_USE_EXISTING, nullptr) != FALSE;
    else
    {
        PCCERT_CONTEXT cert = nullptr;
        while ((cert = CertEnumCertificatesInStore(store, cert)) != nullptr)
        {
            if (cert->cbCertEncoded == data.size() && !memcmp(cert->pbCertEncoded, data.data(), data.size()))
            {
                ok = CertDeleteCertificateFromStore(cert) != FALSE;
                break;
            }
        }
    }
    const DWORD error = GetLastError();
    CertCloseStore(store, 0);
    if (!ok) throw MakeError(GetLastErrorMessage(error));
}

std::wstring PackageCommand(const std::wstring& command)
{
    // A PowerShell 7 parent can put incompatible modules ahead of the Windows inbox modules.
    const auto modules = fs::path(kPowerShellPath).parent_path() / L"Modules";
    const auto result = RunProcess(kPowerShellPath,
        { L"-NoProfile", L"-NonInteractive", L"-Command", L"$ErrorActionPreference='Stop'; $env:PSModulePath=$PSHOME+'\\Modules'; " + command },
        {}, {{ L"PSModulePath", modules.wstring() }});
    if (result.exitCode) throw MakeError(Trim(result.output));
    return Trim(result.output);
}

bool IsProcessElevated()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    {
        throw MakeError(L"OpenProcessToken failed: " + GetLastErrorMessage(GetLastError()));
    }

    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
    CloseHandle(token);
    if (!ok)
    {
        throw MakeError(L"GetTokenInformation(TokenElevation) failed: " + GetLastErrorMessage(GetLastError()));
    }
    return elevation.TokenIsElevated != 0;
}

DWORD RelaunchSelfElevated(const std::wstring& arguments)
{
    SHELLEXECUTEINFOW executeInfo{};
    executeInfo.cbSize = sizeof(executeInfo);
    executeInfo.fMask = SEE_MASK_NOCLOSEPROCESS;
    executeInfo.lpVerb = L"runas";
    const std::wstring modulePath = GetModulePath();
    executeInfo.lpFile = modulePath.c_str();
    executeInfo.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
    executeInfo.nShow = SW_SHOWNORMAL;

    if (!ShellExecuteExW(&executeInfo))
    {
        const DWORD error = GetLastError();
        if (error == ERROR_CANCELLED)
        {
            AppendInstallerLog(L"Elevation was cancelled by the user.");
            throw MakeError(L"Administrator approval was cancelled.");
        }
        throw MakeError(L"ShellExecuteExW failed: " + GetLastErrorMessage(error));
    }

    AppendInstallerLog(L"Elevation request accepted. Waiting for elevated installer instance.");
    WaitForSingleObject(executeInfo.hProcess, INFINITE);
    DWORD exitCode = 0;
    GetExitCodeProcess(executeInfo.hProcess, &exitCode);
    CloseHandle(executeInfo.hProcess);
    return exitCode;
}

void SetTrust(bool add)
{
    if (IsProcessElevated()) ManageTrust(add);
    else if (RelaunchSelfElevated(add ? L"--trust" : L"--untrust") != 0)
        throw MakeError(L"Could not update package certificate trust.");
}

void ConfigureMenu(bool install)
{
    const auto base = GetBaseDirectory();
    if (install && _wcsicmp(fs::path(GetModulePath()).filename().c_str(), L"UploadToS3.exe"))
        throw MakeError(L"Install from UploadToS3.exe in its permanent directory.");
    const auto dir = CreateUniqueTempDirectory(L"UTS");
    try
    {
        if (install)
        {
            const auto file = dir / L"identity.msix";
            WriteBinaryFile(file, EmbeddedBytes(201));
            SetTrust(true);
            const auto path = EscapePowerShellSingleQuoted(file.wstring());
            const auto location = EscapePowerShellSingleQuoted(base.wstring());
            PackageCommand(L"$f='" + path + L"'; $loc='" + location + L"'; "
                L"if ((Get-AuthenticodeSignature -LiteralPath $f).Status -ne 'Valid') {throw 'MSIX signature verification failed'}; "
                L"$old=Get-AppxPackage -Name Balazs.UploadToS3; "
                L"if ($old -and $old.Version -eq [version]'2.0.0.0') {Remove-AppxPackage -Package $old.PackageFullName}; "
                L"Add-AppxPackage -Path $f -ExternalLocation $loc; "
                L"if (!(Get-AppxPackage -Name Balazs.UploadToS3)) {throw 'Registration missing'}");
        }
        else
        {
            PackageCommand(L"Get-AppxPackage -Name Balazs.UploadToS3 | Remove-AppxPackage");
            SetTrust(false);
        }
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        AppendInstallerLog(install ? L"Install complete." : L"Uninstall complete.");
    }
    catch (const std::exception& e)
    {
        BestEffortCleanupDirectory(dir, L"package");
        AppendInstallerLog(Utf8OrAnsiToWide(e.what()));
        throw;
    }
    BestEffortCleanupDirectory(dir, L"package");
    ShowInfoBox(install ? L"Menu installed. If needed, restart Explorer to refresh the menu." :
        L"Menu removed. If needed, restart Explorer to refresh the menu.");
}

PWSTR AllocCoTaskMemString(const std::wstring& value)
{
    const size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    auto* buffer = static_cast<PWSTR>(CoTaskMemAlloc(bytes));
    if (buffer == nullptr)
    {
        throw MakeError(L"CoTaskMemAlloc failed.");
    }
    memcpy(buffer, value.c_str(), bytes);
    return buffer;
}

void TouchComActivity()
{
    g_comLastActivity = GetTickCount64();
}

fs::path WriteSelectionManifest(const std::vector<fs::path>& selections)
{
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid)))
    {
        throw MakeError(L"Could not create a selection manifest identifier.");
    }
    std::wstring identifier = GuidToString(guid, false);
    identifier.erase(std::remove(identifier.begin(), identifier.end(), L'-'), identifier.end());
    const fs::path tempDir = GetSelectionTempRoot() / (L"UploadToS3-selection-" + identifier);
    if (!fs::create_directory(tempDir))
    {
        throw MakeError(L"Could not create a selection manifest directory.");
    }
    const fs::path manifestPath = tempDir / L"manifest.txt";
    std::wstring content;
    for (const auto& selection : selections)
    {
        content += selection.wstring();
        content += L"\r\n";
    }
    try
    {
        WriteUtf8File(manifestPath, content);
    }
    catch (...)
    {
        CleanupOwnedSelectionManifest(manifestPath);
        std::error_code error;
        fs::remove(tempDir, error);
        throw;
    }
    return manifestPath;
}

void LaunchUploadProcess(const std::vector<fs::path>& selections)
{
    if (selections.empty())
    {
        return;
    }

    const fs::path manifestPath = WriteSelectionManifest(selections);
    const std::wstring executable = GetModulePath();
    const std::wstring commandLine = JoinCommandLine(executable, { L"--owned-manifest", manifestPath.wstring() });
    std::vector<wchar_t> buffer(commandLine.begin(), commandLine.end());
    buffer.push_back(L'\0');

    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    if (!CreateProcessW(executable.c_str(), buffer.data(), nullptr, nullptr, FALSE, 0, nullptr,
        GetBaseDirectory().c_str(), &startupInfo, &processInfo))
    {
        const DWORD error = GetLastError();
        CleanupOwnedSelectionManifest(manifestPath);
        throw MakeError(L"CreateProcess failed: " + GetLastErrorMessage(error));
    }

    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
}

std::vector<fs::path> CollectSelectionPaths(IShellItemArray* itemArray)
{
    std::vector<fs::path> selections;
    if (itemArray == nullptr)
    {
        return selections;
    }

    DWORD count = 0;
    if (FAILED(itemArray->GetCount(&count)))
    {
        return selections;
    }

    for (DWORD index = 0; index < count; ++index)
    {
        IShellItem* item = nullptr;
        if (FAILED(itemArray->GetItemAt(index, &item)) || item == nullptr)
        {
            continue;
        }

        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr)
        {
            selections.emplace_back(path);
            CoTaskMemFree(path);
        }
        item->Release();
    }

    return selections;
}

class UploadToS3ExplorerCommand final : public IExplorerCommand
{
public:
    UploadToS3ExplorerCommand()
    {
        InterlockedIncrement(&referenceCount_);
        ++g_comObjectCount;
        TouchComActivity();
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** object) override
    {
        if (object == nullptr)
        {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == __uuidof(IExplorerCommand))
        {
            *object = static_cast<IExplorerCommand*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override
    {
        TouchComActivity();
        return static_cast<ULONG>(InterlockedIncrement(&referenceCount_));
    }

    IFACEMETHODIMP_(ULONG) Release() override
    {
        TouchComActivity();
        const long value = InterlockedDecrement(&referenceCount_);
        if (value == 0)
        {
            --g_comObjectCount;
            delete this;
            return 0;
        }
        return static_cast<ULONG>(value);
    }

    IFACEMETHODIMP GetTitle(IShellItemArray*, PWSTR* name) override
    {
        if (name == nullptr)
        {
            return E_POINTER;
        }
        try
        {
            *name = AllocCoTaskMemString(kMenuTitle);
            return S_OK;
        }
        catch (...)
        {
            return E_OUTOFMEMORY;
        }
    }

    IFACEMETHODIMP GetIcon(IShellItemArray*, PWSTR* icon) override
    {
        if (icon == nullptr)
        {
            return E_POINTER;
        }
        try
        {
            *icon = AllocCoTaskMemString(GetModulePath() + L",0");
            return S_OK;
        }
        catch (...)
        {
            return E_OUTOFMEMORY;
        }
    }

    IFACEMETHODIMP GetToolTip(IShellItemArray*, PWSTR*) override
    {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP GetCanonicalName(GUID* commandName) override
    {
        if (commandName == nullptr)
        {
            return E_POINTER;
        }
        *commandName = GUID_UploadToS3CanonicalName;
        return S_OK;
    }

    IFACEMETHODIMP GetState(IShellItemArray*, BOOL, EXPCMDSTATE* commandState) override
    {
        if (commandState == nullptr)
        {
            return E_POINTER;
        }
        *commandState = ECS_ENABLED;
        return S_OK;
    }

    IFACEMETHODIMP Invoke(IShellItemArray* itemArray, IBindCtx*) override
    {
        TouchComActivity();
        try
        {
            const auto selections = CollectSelectionPaths(itemArray);
            LaunchUploadProcess(selections);
            return S_OK;
        }
        catch (const std::exception& exception)
        {
            ShowErrorBox(Utf8OrAnsiToWide(exception.what()));
            return E_FAIL;
        }
    }

    IFACEMETHODIMP GetFlags(EXPCMDFLAGS* flags) override
    {
        if (flags == nullptr)
        {
            return E_POINTER;
        }
        *flags = static_cast<EXPCMDFLAGS>(0);
        return S_OK;
    }

    IFACEMETHODIMP EnumSubCommands(IEnumExplorerCommand** enumerator) override
    {
        if (enumerator != nullptr)
        {
            *enumerator = nullptr;
        }
        return E_NOTIMPL;
    }

private:
    ~UploadToS3ExplorerCommand() = default;
    long referenceCount_ = 0;
};

class UploadToS3ClassFactory final : public IClassFactory
{
public:
    UploadToS3ClassFactory()
    {
        TouchComActivity();
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** object) override
    {
        if (object == nullptr)
        {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IClassFactory)
        {
            *object = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override
    {
        TouchComActivity();
        return static_cast<ULONG>(InterlockedIncrement(&referenceCount_));
    }

    IFACEMETHODIMP_(ULONG) Release() override
    {
        TouchComActivity();
        const long value = InterlockedDecrement(&referenceCount_);
        if (value == 0)
        {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(value);
    }

    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** object) override
    {
        if (object == nullptr)
        {
            return E_POINTER;
        }
        *object = nullptr;
        if (outer != nullptr)
        {
            return CLASS_E_NOAGGREGATION;
        }

        auto* command = new (std::nothrow) UploadToS3ExplorerCommand();
        if (command == nullptr)
        {
            return E_OUTOFMEMORY;
        }

        const HRESULT hr = command->QueryInterface(riid, object);
        command->Release();
        return hr;
    }

    IFACEMETHODIMP LockServer(BOOL lock) override
    {
        if (lock)
        {
            ++g_comLockCount;
        }
        else
        {
            --g_comLockCount;
        }
        TouchComActivity();
        return S_OK;
    }

private:
    ~UploadToS3ClassFactory() = default;
    long referenceCount_ = 1;
};

int RunComServer(const CLSID& classId = CLSID_UploadToS3Command, DWORD idleTimeoutMs = kComServerIdleTimeoutMs)
{
    TouchComActivity();
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(init))
    {
        throw MakeError(L"CoInitializeEx failed: 0x" + std::to_wstring(static_cast<unsigned long>(init)));
    }

    auto* factory = new UploadToS3ClassFactory();
    DWORD cookie = 0;
    const HRESULT hr = CoRegisterClassObject(classId, static_cast<IClassFactory*>(factory),
        CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &cookie);
    factory->Release();
    if (FAILED(hr))
    {
        CoUninitialize();
        throw MakeError(L"CoRegisterClassObject failed: 0x" + std::to_wstring(static_cast<unsigned long>(hr)));
    }

    MSG message{};
    while (true)
    {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
            {
                CoRevokeClassObject(cookie);
                CoUninitialize();
                return 0;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (g_comObjectCount.load() == 0 && g_comLockCount.load() == 0)
        {
            const ULONGLONG lastActivity = g_comLastActivity.load();
            if (GetTickCount64() - lastActivity >= idleTimeoutMs)
            {
                const HRESULT suspended = CoSuspendClassObjects();
                if (FAILED(suspended))
                {
                    CoRevokeClassObject(cookie);
                    CoUninitialize();
                    throw MakeError(L"Could not suspend the idle COM server.");
                }
                if (g_comObjectCount.load() == 0 && g_comLockCount.load() == 0)
                {
                    break;
                }
                CoResumeClassObjects();
            }
        }

        MsgWaitForMultipleObjectsEx(0, nullptr, 250, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }

    CoRevokeClassObject(cookie);
    CoUninitialize();
    return 0;
}

std::wstring GetUsageText()
{
    return L"Usage:\r\n"
        L"  UploadToS3.exe <files or folders...>\r\n"
        L"  UploadToS3.exe --manifest <path>\r\n"
        L"  UploadToS3.exe --install\r\n"
        L"  UploadToS3.exe --uninstall\r\n"
        L"  UploadToS3.exe --setup-credentials | --diagnose | --version | --history";
}

ParsedArguments ParseArguments(int argc, wchar_t* argv[])
{
    ParsedArguments parsed;
    if (argc <= 1)
    {
        parsed.mode = ParsedArguments::Mode::Usage;
        return parsed;
    }

    for (int index = 1; index < argc; ++index)
    {
        const std::wstring argument = argv[index];
        if (argument == L"--install")
        {
            parsed.mode = ParsedArguments::Mode::Install;
            return parsed;
        }
        if (argument == L"--uninstall")
        {
            parsed.mode = ParsedArguments::Mode::Uninstall;
            return parsed;
        }
        if (argument == L"--com-server" || argument == L"-Embedding" || argument == L"/Embedding")
        {
            parsed.mode = ParsedArguments::Mode::ComServer;
            return parsed;
        }
        if (argument == L"--help" || argument == L"/?")
        {
            parsed.mode = ParsedArguments::Mode::Usage;
            return parsed;
        }
        if (argument == L"--manifest" || argument == L"--owned-manifest")
        {
            if (index + 1 >= argc || !parsed.manifestPath.empty())
            {
                parsed.mode = ParsedArguments::Mode::Invalid;
                return parsed;
            }
            parsed.ownedManifest = argument == L"--owned-manifest";
            parsed.manifestPath = argv[++index];
            continue;
        }
        if (argument.rfind(L"--", 0) == 0)
        {
            parsed.mode = ParsedArguments::Mode::Invalid;
            return parsed;
        }
        parsed.selections.push_back(argument);
    }

    parsed.mode = (parsed.manifestPath.empty() && parsed.selections.empty())
        ? ParsedArguments::Mode::Usage
        : ParsedArguments::Mode::Upload;
    return parsed;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    try
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv == nullptr)
        {
            throw MakeError(L"CommandLineToArgvW failed: " + GetLastErrorMessage(GetLastError()));
        }

        if (argc == 2)
        {
            const std::wstring arg = argv[1];
            if (arg == L"--setup-credentials")
            {
                LocalFree(argv);
                if (MessageBoxW(nullptr, L"Protect the default profile with Windows DPAPI? The verified encrypted file will replace the plaintext INI. Keep a separate secure backup. Only this Windows account can decrypt it.", kAppTitle, MB_YESNO | MB_DEFBUTTON2) == IDYES)
                {
                    ProtectProfile(GetBaseDirectory() / L"s5cmd-credentials.ini");
                    ShowInfoBox(L"Protected credentials verified. The plaintext INI was removed.");
                }
                return 0;
            }
            if (arg == L"--version" || arg == L"--diagnose" || arg == L"--history")
            {
                LocalFree(argv);
                if (arg == L"--history") { OpenRuntimeLog(nullptr, true); return 0; }
                std::wstring report = L"UploadToS3 2.1.0";
                bool healthy = true;
                if (arg == L"--diagnose")
                {
                    report += L"\r\nLogs: " + DataDirectory().wstring();
                    try
                    {
                        const auto config = LoadAppConfig();
                        const auto version = RunProcess(config.s5cmdPath.wstring(), {L"version"}, config.baseDir);
                        if (version.exitCode) throw MakeError(L"s5cmd version check failed");
                        report += L"\r\ns5cmd " + Trim(version.output) + L"\r\nConfiguration and credentials file present.";
                        if (!fs::exists(config.baseDir / L"runtime" / L"Transfer.exe")) { healthy=false; report+=L"\r\nMissing runtime/Transfer.exe"; }
                        report += config.protectedKeys.empty() ? L"\r\nCredentials: INI" : L"\r\nCredentials: DPAPI";
                        report += config.verify ? L"\r\nSize verification: enabled" : L"\r\nSize verification: optional";
                        if (config.endpointUrl.starts_with(L"http://")) report += L"\r\nWarning: HTTP upload endpoint.";
                        report += L"\r\nOverwrite: " + config.overwrite;
                    }
                    catch (const std::exception& e) { healthy = false; report += L"\r\n" + Utf8OrAnsiToWide(e.what()); }
                    try
                    {
                        EmbeddedBytes(201);
                        EmbeddedBytes(202);
                        const auto name = PackageCommand(L"(Get-AppxPackage -Name Balazs.UploadToS3).PackageFullName");
                        report += L"\r\nMenu: " + (name.empty() ? L"not registered" : name);
                        if (name.empty()) healthy = false;
                    }
                    catch (const std::exception& e) { healthy = false; report += L"\r\n" + Utf8OrAnsiToWide(e.what()); }
                }
                const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
                if (output && output != INVALID_HANDLE_VALUE && GetFileType(output) == FILE_TYPE_PIPE)
                {
                    DWORD written = 0;
                    const auto text = WideToUtf8(report + L"\r\n");
                    WriteFile(output, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
                }
                else ShowInfoBox(report);
                return healthy ? 0 : 1;
            }
            if (arg == L"--trust" || arg == L"--untrust")
            {
                LocalFree(argv);
                if (!IsProcessElevated()) return 1;
                ManageTrust(arg == L"--trust");
                return 0;
            }
        }
        const ParsedArguments arguments = ParseArguments(argc, argv);
        LocalFree(argv);

        switch (arguments.mode)
        {
        case ParsedArguments::Mode::Install:
        case ParsedArguments::Mode::Uninstall:
            ConfigureMenu(arguments.mode == ParsedArguments::Mode::Install);
            return 0;

        case ParsedArguments::Mode::ComServer:
            return RunComServer();

        case ParsedArguments::Mode::Upload:
        {
            auto selections = ResolveSelections(arguments);
            if (selections.empty())
            {
                ShowErrorBox(L"No valid files or folders were provided.");
                return 1;
            }
            const auto init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            std::vector<UploadEntry> retry;
            const auto config = LoadAppConfig();
            do { RunUploadUi(std::move(selections), retry, config); } while (!retry.empty());
            if (SUCCEEDED(init)) CoUninitialize();
            return 0;
        }

        case ParsedArguments::Mode::Usage:
            ShowInfoBox(GetUsageText());
            return 0;

        case ParsedArguments::Mode::Invalid:
        default:
            ShowErrorBox(GetUsageText());
            return 1;
        }
    }
    catch (const std::exception& exception)
    {
        ShowErrorBox(Utf8OrAnsiToWide(exception.what()));
        return 1;
    }
}
