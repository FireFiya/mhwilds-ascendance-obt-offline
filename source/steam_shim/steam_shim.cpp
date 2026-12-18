#include <windows.h>
#include <winhttp.h>
#include <winreg.h>
#include <bcrypt.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <intrin.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" void steam_shim_dispatch_trampoline();

namespace {

constexpr uint32_t kMaxInterfaces = 64;
constexpr uint32_t kMethodsPerInterface = 512;
constexpr uint32_t kStubSize = 32;
constexpr uint32_t kStubAreaSize = 1024 * 1024;

enum InterfaceKind {
    IK_UNKNOWN = 0,
    IK_APPS,
    IK_UTILS,
    IK_USER,
    IK_FRIENDS,
    IK_INPUT,
    IK_MATCHMAKING,
    IK_NETWORKING_MESSAGES,
    IK_NETWORKING_SOCKETS,
    IK_USERSTATS,
    IK_INVENTORY,
    IK_REMOTE_STORAGE,
};

struct FakeObject {
    void** vtable;
    uint32_t interfaceId;
    uint32_t reserved;
};

std::mutex g_mutex;
std::mutex g_logMutex;
FILE* g_log = nullptr;
bool g_logInitialized = false;
BYTE* g_stubArea = nullptr;
uint32_t g_stubUsed = 0;
uint32_t g_nextInterface = 0;
std::unordered_map<std::string, FakeObject*> g_interfaces;
std::vector<std::string> g_interfaceNames;
uint32_t g_callCounts[kMaxInterfaces][kMethodsPerInterface]{};
int g_interfaceKinds[kMaxInterfaces]{};
ULONGLONG g_startTick = 0;
bool g_nativeInputOnly = false;
char g_installDir[1024]{};
std::wstring g_installDirW;
std::wstring g_remoteRoot;
std::string g_fileNameScratch;
uint32_t g_fileExistsLogs = 0;

struct AsyncReadState {
    std::vector<uint8_t> data;
    uint32_t offset = 0;
    uint32_t requested = 0;
    uint32_t bytesRead = 0;
    int32_t result = 0;
};

struct PendingCallResult {
    uint64_t handle = 0;
    std::vector<uint8_t> payload;
    bool ioFailure = false;
    uint32_t retryCount = 0;
};

struct RegisteredCallback {
    void* callback = nullptr;
    int callbackId = 0;
};

struct PendingBroadcast {
    int callbackId = 0;
    std::vector<uint8_t> payload;
};

struct FileWriteStreamState {
    std::filesystem::path path;
    std::filesystem::path tempPath;
    std::ofstream stream;
    uint64_t written = 0;
    bool failed = false;
};

uint64_t g_nextCallHandle = 0x4D48575300000001ULL;
uint64_t g_nextStreamHandle = 0x5354524500000001ULL;
std::unordered_map<uint64_t, void*> g_callResults;
std::unordered_map<uint64_t, AsyncReadState> g_asyncReads;
std::unordered_map<uint64_t, FileWriteStreamState> g_writeStreams;
std::vector<PendingCallResult> g_pendingCallResults;
std::vector<RegisteredCallback> g_registeredCallbacks;
std::vector<PendingBroadcast> g_pendingBroadcasts;
uint32_t g_registerLogs = 0;
uint32_t g_dispatchLogs = 0;
uint32_t g_noCallbackLogs = 0;
ULONGLONG g_lastModulePatchTick = 0;
std::mutex g_modulePatchMutex;
std::vector<HMODULE> g_scannedModules;

constexpr uint64_t kSteamId64Base = 76561197960265728ULL;
constexpr uint64_t kOfflineFallbackAccountId = 123456789ULL;
constexpr uint64_t kOfflineSyntheticSteamId = kSteamId64Base + kOfflineFallbackAccountId;
constexpr const char* kPersonaName = "OfflinePlayer";
constexpr const char* kLanguage = "schinese";
constexpr const char* kLanguages = "schinese,english";
constexpr const char* kCountry = "CN";

void EnsureLog();
void LogLine(const char* format, ...);
void EnsureInstallDir();
std::string RedactLogLabel(std::string label);

std::wstring Utf8ToWide(const char* text) {
    if (!text || !*text) {
        return L"";
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (length <= 1) {
        return L"";
    }
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), length);
    result.resize(static_cast<size_t>(length - 1));
    return result;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr,
                                           nullptr);
    if (length <= 1) {
        return std::string();
    }
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), length, nullptr, nullptr);
    result.resize(static_cast<size_t>(length - 1));
    return result;
}

std::wstring ReadWideEnv(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) {
        return L"";
    }
    std::wstring value(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0 || written >= needed) {
        return L"";
    }
    value.resize(written);
    return value;
}

bool EqualsIgnoreCase(const std::wstring& left, const wchar_t* right) {
    return _wcsicmp(left.c_str(), right) == 0;
}

bool IsAllDigits(const std::wstring& text) {
    return !text.empty() &&
           std::all_of(text.begin(), text.end(),
                       [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

std::wstring FindSteamRoot(const std::wstring& installDir) {
    std::filesystem::path current(installDir);
    for (int depth = 0; depth < 8 && !current.empty(); ++depth) {
        if (EqualsIgnoreCase(current.filename().wstring(), L"common")) {
            const std::filesystem::path steamapps = current.parent_path();
            if (EqualsIgnoreCase(steamapps.filename().wstring(), L"steamapps")) {
                const std::filesystem::path steamRoot = steamapps.parent_path();
                if (!steamRoot.empty()) {
                    return steamRoot.wstring();
                }
            }
        }
        const std::filesystem::path parent = current.parent_path();
        if (parent == current) {
            break;
        }
        current = parent;
    }
    return L"";
}

std::wstring NormalizeDirectoryPath(std::wstring path) {
    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
        path = path.substr(1, path.size() - 2);
    }
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    return path;
}

std::wstring ReadRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* valueName) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return L"";
    }
    DWORD type = 0;
    DWORD size = 0;
    if (RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &size) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || size == 0) {
        RegCloseKey(key);
        return L"";
    }
    std::wstring value((size + sizeof(wchar_t) - 1) / sizeof(wchar_t), L'\0');
    DWORD capacity = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    const LSTATUS status =
        RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(value.data()),
                         &capacity);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS) {
        return L"";
    }
    while (!value.empty() && value.back() == L'\0') {
        value.pop_back();
    }
    if (type == REG_EXPAND_SZ && !value.empty()) {
        const DWORD needed = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
        if (needed > 1) {
            std::wstring expanded(needed, L'\0');
            const DWORD written =
                ExpandEnvironmentStringsW(value.c_str(), expanded.data(), needed);
            if (written > 0 && written <= needed) {
                while (!expanded.empty() && expanded.back() == L'\0') {
                    expanded.pop_back();
                }
                value = expanded;
            }
        }
    }
    return NormalizeDirectoryPath(value);
}

bool LooksLikeSteamDataRoot(const std::filesystem::path& root) {
    std::error_code error;
    if (std::filesystem::is_regular_file(root / L"config" / L"loginusers.vdf", error)) {
        return true;
    }
    const std::filesystem::path userdata = root / L"userdata";
    if (!std::filesystem::is_directory(userdata, error)) {
        return false;
    }
    for (const auto& entry : std::filesystem::directory_iterator(userdata, error)) {
        if (error) {
            break;
        }
        std::error_code itemError;
        if (entry.is_directory(itemError) &&
            IsAllDigits(entry.path().filename().wstring())) {
            return true;
        }
    }
    return false;
}

std::wstring FindSteamDataRoot(const std::wstring& libraryRoot) {
    std::vector<std::wstring> candidates;
    auto addCandidate = [&candidates](const std::wstring& raw) {
        const std::wstring normalized = NormalizeDirectoryPath(raw);
        if (!normalized.empty()) {
            candidates.push_back(normalized);
        }
    };
    addCandidate(libraryRoot);
    addCandidate(ReadRegistryString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"));
    addCandidate(ReadRegistryString(HKEY_LOCAL_MACHINE,
                                     L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"));
    addCandidate(ReadRegistryString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam",
                                     L"InstallPath"));
    const std::wstring programFilesX86 = ReadWideEnv(L"ProgramFiles(x86)");
    const std::wstring programFiles = ReadWideEnv(L"ProgramFiles");
    if (!programFilesX86.empty()) {
        addCandidate(programFilesX86 + L"\\Steam");
    }
    if (!programFiles.empty()) {
        addCandidate(programFiles + L"\\Steam");
    }
    for (const std::wstring& candidate : candidates) {
        if (LooksLikeSteamDataRoot(std::filesystem::path(candidate))) {
            return candidate;
        }
    }
    return libraryRoot;
}

std::string ReadVdfValue(const std::string& block, const char* key) {
    const size_t keyPos = block.find(key);
    if (keyPos == std::string::npos) {
        return "";
    }
    const size_t quoteOpen = block.find('"', keyPos + std::strlen(key));
    if (quoteOpen == std::string::npos) {
        return "";
    }
    const size_t quoteClose = block.find('"', quoteOpen + 1);
    if (quoteClose == std::string::npos) {
        return "";
    }
    return block.substr(quoteOpen + 1, quoteClose - quoteOpen - 1);
}

std::wstring ReadSteamAccountFromLoginUsers(const std::filesystem::path& steamRoot) {
    std::ifstream file(steamRoot / L"config" / L"loginusers.vdf");
    if (!file) {
        return L"";
    }
    const std::string content((std::istreambuf_iterator<char>(file)),
                              std::istreambuf_iterator<char>());
    std::string bestAccount;
    bool bestRecent = false;
    unsigned long long bestTimestamp = 0;
    size_t cursor = 0;
    while ((cursor = content.find('"', cursor)) != std::string::npos) {
        const size_t idStart = cursor + 1;
        const size_t idEnd = content.find('"', idStart);
        if (idEnd == std::string::npos) {
            break;
        }
        const std::string id = content.substr(idStart, idEnd - idStart);
        cursor = idEnd + 1;
        if (id.size() < 17 || id.size() > 20 ||
            !std::all_of(id.begin(), id.end(),
                         [](char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        size_t blockOpen = cursor;
        while (blockOpen < content.size() &&
               (content[blockOpen] == ' ' || content[blockOpen] == '\t' ||
                content[blockOpen] == '\r' || content[blockOpen] == '\n')) {
            ++blockOpen;
        }
        if (blockOpen >= content.size() || content[blockOpen] != '{') {
            continue;
        }
        const size_t blockStart = blockOpen + 1;
        const size_t blockEnd = content.find('}', blockStart);
        if (blockEnd == std::string::npos) {
            break;
        }
        const std::string block = content.substr(blockStart, blockEnd - blockStart);
        cursor = blockEnd + 1;
        const unsigned long long steamId = std::strtoull(id.c_str(), nullptr, 10);
        if (steamId <= kSteamId64Base) {
            continue;
        }
        const std::string timestampText = ReadVdfValue(block, "\"timestamp\"");
        const unsigned long long timestamp =
            timestampText.empty() ? 0 : std::strtoull(timestampText.c_str(), nullptr, 10);
        const bool mostRecent = ReadVdfValue(block, "\"MostRecent\"") == "1";
        if ((mostRecent && !bestRecent) ||
            (mostRecent == bestRecent &&
             (timestamp > bestTimestamp ||
              (timestamp == bestTimestamp && bestAccount.empty())))) {
            bestAccount = std::to_string(steamId - kSteamId64Base);
            bestRecent = mostRecent;
            bestTimestamp = timestamp;
        }
    }
    return Utf8ToWide(bestAccount.c_str());
}

std::wstring PickSteamAccountFromUserdata(const std::filesystem::path& steamRoot) {
    const std::filesystem::path userdata = steamRoot / L"userdata";
    std::error_code error;
    if (!std::filesystem::is_directory(userdata, error)) {
        return L"";
    }
    std::wstring bestDemoSave;
    std::wstring bestDemo;
    std::wstring bestAny;
    std::filesystem::file_time_type bestDemoSaveTime{};
    std::filesystem::file_time_type bestDemoTime{};
    std::filesystem::file_time_type bestAnyTime{};
    for (const auto& entry : std::filesystem::directory_iterator(userdata, error)) {
        if (error) {
            break;
        }
        std::error_code itemError;
        if (!entry.is_directory(itemError)) {
            continue;
        }
        const std::wstring name = entry.path().filename().wstring();
        if (!IsAllDigits(name)) {
            continue;
        }
        const std::filesystem::path demoDir = entry.path() / L"3065170";
        const bool hasDemo = std::filesystem::is_directory(demoDir, itemError);
        const bool hasDemoSave =
            hasDemo && std::filesystem::is_directory(demoDir / L"remote" / L"win64_save",
                                                     itemError);
        const auto dirTime = entry.last_write_time(itemError);
        if (bestAny.empty() || dirTime > bestAnyTime) {
            bestAny = name;
            bestAnyTime = dirTime;
        }
        if (hasDemo) {
            const auto demoTime = std::filesystem::last_write_time(demoDir, itemError);
            if (bestDemo.empty() || demoTime > bestDemoTime) {
                bestDemo = name;
                bestDemoTime = demoTime;
            }
            if (hasDemoSave &&
                (bestDemoSave.empty() || demoTime > bestDemoSaveTime)) {
                bestDemoSave = name;
                bestDemoSaveTime = demoTime;
            }
        }
    }
    if (!bestDemoSave.empty()) {
        return bestDemoSave;
    }
    if (!bestDemo.empty()) {
        return bestDemo;
    }
    return bestAny;
}

uint64_t DetectLocalSteamId64() {
    EnsureInstallDir();
    const std::wstring libraryRoot = FindSteamRoot(g_installDirW);
    const std::wstring steamRoot = FindSteamDataRoot(libraryRoot);
    if (steamRoot.empty()) {
        return kOfflineSyntheticSteamId;
    }
    const std::filesystem::path steamPath(steamRoot);
    std::wstring account = ReadSteamAccountFromLoginUsers(steamPath);
    if (account.empty()) {
        account = PickSteamAccountFromUserdata(steamPath);
    }
    if (account.empty()) {
        return kOfflineSyntheticSteamId;
    }
    wchar_t* end = nullptr;
    const unsigned long long accountValue = wcstoull(account.c_str(), &end, 10);
    if (!end || *end != 0 || accountValue == 0 || accountValue > 0xFFFFFFFFULL) {
        return kOfflineSyntheticSteamId;
    }
    return kSteamId64Base + static_cast<uint64_t>(accountValue);
}

uint64_t GetOfflineSteamId() {
    static std::once_flag once;
    static uint64_t steamId = kOfflineSyntheticSteamId;
    std::call_once(once, []() { steamId = DetectLocalSteamId64(); });
    return steamId;
}

void EnsureRemoteRoot() {
    if (!g_remoteRoot.empty()) {
        return;
    }
    const std::wstring environment = ReadWideEnv(L"MHWS_REMOTE_STORAGE_DIR");
    if (!environment.empty()) {
        g_remoteRoot = environment;
        LogLine("RS remoteRoot resolved source=env\n");
        return;
    }
    EnsureInstallDir();
    const std::wstring libraryRoot = FindSteamRoot(g_installDirW);
    const std::wstring steamRoot = FindSteamDataRoot(libraryRoot);
    std::filesystem::path remoteRoot;
    if (!steamRoot.empty()) {
        std::filesystem::path steamPath(steamRoot);
        std::wstring account = ReadSteamAccountFromLoginUsers(steamPath);
        if (account.empty()) {
            account = PickSteamAccountFromUserdata(steamPath);
        }
        if (!account.empty()) {
            remoteRoot = steamPath / L"userdata" / account / L"3065170" / L"remote";
        }
    }
    if (remoteRoot.empty() && !g_installDirW.empty()) {
        remoteRoot = std::filesystem::path(g_installDirW) / L"mhws_offline_save" /
                     L"3065170" / L"remote";
    }
    if (!remoteRoot.empty()) {
        g_remoteRoot = remoteRoot.lexically_normal().wstring();
        LogLine("RS remoteRoot resolved source=%s\n",
                steamRoot.empty() ? "fallback" : "steam");
    }
}

bool BuildRemotePath(const char* relative, std::filesystem::path& output) {
    EnsureRemoteRoot();
    if (g_remoteRoot.empty() || !relative || !*relative) {
        return false;
    }
    const std::wstring wide = Utf8ToWide(relative);
    // Reject drive-relative ("D:foo"), alternate data streams ("a:b") and
    // device/wildcard characters outright.
    if (wide.empty() || wide.find_first_of(L":*?\"<>|") != std::wstring::npos) {
        return false;
    }
    std::filesystem::path candidate(wide);
    // Reject "C:\x", "\x", "//server/x" and anything else that is rooted.
    if (candidate.is_absolute() || candidate.has_root_name() ||
        candidate.has_root_directory()) {
        return false;
    }
    for (const auto& component : candidate) {
        if (component == L"..") {
            return false;
        }
    }
    candidate = candidate.lexically_normal();
    if (candidate.empty() || candidate == L".") {
        return false;
    }
    const std::filesystem::path root(g_remoteRoot);
    const std::filesystem::path joined = (root / candidate).lexically_normal();
    // Final guard: the result must still live under the remote root.
    const std::filesystem::path back = joined.lexically_relative(root);
    if (back.empty() || *back.begin() == L"..") {
        return false;
    }
    output = joined;
    return true;
}

// Saves are written to "<name>.mhwstmp" first and then swapped into place, so
// a crash or kill in the middle of a write leaves the previous save intact.
std::filesystem::path TempPathFor(const std::filesystem::path& target) {
    std::filesystem::path temp = target;
    temp += L".mhwstmp";
    return temp;
}

bool CommitTempFile(const std::filesystem::path& temp, const std::filesystem::path& target) {
    if (MoveFileExW(temp.c_str(), target.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    LogLine("RS commit FAIL err=%lu\n", GetLastError());
    DeleteFileW(temp.c_str());
    return false;
}

bool AtomicWriteFile(const std::filesystem::path& target, const char* data, uint64_t size) {
    std::error_code error;
    std::filesystem::create_directories(target.parent_path(), error);
    const std::filesystem::path temp = TempPathFor(target);
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        LogLine("RS temp open FAIL err=%lu\n", GetLastError());
        return false;
    }
    bool ok = true;
    uint64_t offset = 0;
    while (ok && data && offset < size) {
        const DWORD chunk = static_cast<DWORD>(
            (std::min<uint64_t>)(size - offset, 0x40000000ULL));
        DWORD written = 0;
        ok = WriteFile(file, data + offset, chunk, &written, nullptr) && written == chunk;
        offset += written;
    }
    ok = ok && FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok) {
        LogLine("RS temp write FAIL err=%lu\n", GetLastError());
        DeleteFileW(temp.c_str());
        return false;
    }
    return CommitTempFile(temp, target);
}

uint64_t UnixTimeFromFileTime(const FILETIME& fileTime) {
    ULARGE_INTEGER value{};
    value.LowPart = fileTime.dwLowDateTime;
    value.HighPart = fileTime.dwHighDateTime;
    constexpr uint64_t kEpochDifference = 116444736000000000ULL;
    if (value.QuadPart < kEpochDifference) {
        return 0;
    }
    return (value.QuadPart - kEpochDifference) / 10000000ULL;
}

void CollectRemoteFiles(std::vector<std::pair<std::string, int32_t>>& output) {
    output.clear();
    EnsureRemoteRoot();
    if (g_remoteRoot.empty()) {
        return;
    }
    std::error_code error;
    const std::filesystem::path root(g_remoteRoot);
    if (!std::filesystem::is_directory(root, error)) {
        return;
    }
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(root, error)) {
        if (error) {
            break;
        }
        if (!entry.is_regular_file(error)) {
            continue;
        }
        // Leftover temp files from an interrupted write are not saves.
        if (entry.path().extension() == L".mhwstmp") {
            continue;
        }
        const auto relative = std::filesystem::relative(entry.path(), root, error);
        if (error) {
            continue;
        }
        const auto size = entry.file_size(error);
        if (error) {
            continue;
        }
        output.emplace_back(WideToUtf8(relative.generic_wstring()),
                            static_cast<int32_t>(size));
    }
    std::sort(output.begin(), output.end(),
              [](const auto& left, const auto& right) { return left.first < right.first; });
}

int ClassifyInterface(const std::string& name) {
    if (name.rfind("STEAMAPPS_", 0) == 0) {
        return IK_APPS;
    }
    if (name.rfind("SteamUtils", 0) == 0) {
        return IK_UTILS;
    }
    if (name.rfind("STEAMUSERSTATS_", 0) == 0) {
        return IK_USERSTATS;
    }
    if (name.rfind("SteamUser", 0) == 0) {
        return IK_USER;
    }
    if (name.rfind("SteamFriends", 0) == 0) {
        return IK_FRIENDS;
    }
    if (name.rfind("SteamInput", 0) == 0) {
        return IK_INPUT;
    }
    if (name.rfind("SteamMatchMaking", 0) == 0 ||
        name.rfind("SteamMatchmaking", 0) == 0) {
        return IK_MATCHMAKING;
    }
    if (name.rfind("SteamNetworkingMessages", 0) == 0) {
        return IK_NETWORKING_MESSAGES;
    }
    if (name.rfind("SteamNetworkingSockets", 0) == 0) {
        return IK_NETWORKING_SOCKETS;
    }
    if (name.rfind("STEAMINVENTORY_", 0) == 0) {
        return IK_INVENTORY;
    }
    if (name.rfind("STEAMREMOTESTORAGE_", 0) == 0) {
        return IK_REMOTE_STORAGE;
    }
    return IK_UNKNOWN;
}

void EnsureInstallDir() {
    if (g_installDir[0] != 0) {
        return;
    }
    wchar_t path[MAX_PATH]{};
    DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return;
    }
    wchar_t* lastSlash = wcsrchr(path, L'\\');
    if (!lastSlash) {
        return;
    }
    *lastSlash = 0;
    g_installDirW = path;
    WideCharToMultiByte(CP_UTF8, 0, path, -1, g_installDir, sizeof(g_installDir), nullptr,
                        nullptr);
}

uint64_t WriteCString(char* dst, uint32_t capacity, const char* src) {
    if (!dst || capacity == 0 || !src) {
        return 0;
    }
    const size_t sourceLength = std::strlen(src);
    const size_t copyLength = sourceLength < capacity - 1 ? sourceLength : capacity - 1;
    std::memcpy(dst, src, copyLength);
    dst[copyLength] = 0;
    return static_cast<uint64_t>(copyLength);
}

uint64_t WriteSteamId(void* destination) {
    if (destination) {
        *static_cast<uint64_t*>(destination) = GetOfflineSteamId();
    }
    return reinterpret_cast<uint64_t>(destination);
}

uint64_t DispatchApps(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    switch (method) {
        case 0:   // BIsSubscribed
        case 6:   // BIsSubscribedApp
        case 19:  // BIsAppInstalled
            return 1;
        case 4:  // GetCurrentGameLanguage
            return reinterpret_cast<uint64_t>(kLanguage);
        case 5:  // GetAvailableGameLanguages
            return reinterpret_cast<uint64_t>(kLanguages);
        case 18: {  // GetAppInstallDir(appId, folder, capacity)
            EnsureInstallDir();
            return WriteCString(reinterpret_cast<char*>(a2), static_cast<uint32_t>(a3),
                                g_installDir);
        }
        case 20:  // GetAppOwner (hidden return pointer in a1)
            return WriteSteamId(reinterpret_cast<void*>(a1));
        case 21:  // GetLaunchQueryParam
            return reinterpret_cast<uint64_t>("");
        case 23:  // GetAppBuildId
            return 27268933ULL;
        case 26:  // GetLaunchCommandLine(buffer, capacity)
            if (a1 && a2) {
                reinterpret_cast<char*>(a1)[0] = 0;
            }
            return 0;
        default:
            return 0;
    }
}

uint64_t DispatchUtils(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)a1;
    (void)a2;
    (void)a3;
    switch (method) {
        case 0:  // GetSecondsSinceAppActive
            return (GetTickCount64() - g_startTick) / 1000;
        case 1:  // GetSecondsSinceComputerActive
            return GetTickCount64() / 1000;
        case 2:  // GetConnectedUniverse
            return 1;
        case 3:  // GetServerRealTime
            return static_cast<uint64_t>(std::time(nullptr));
        case 4:  // GetIPCountry
            return reinterpret_cast<uint64_t>(kCountry);
        case 8:  // GetCurrentBatteryPower
            return 255;
        case 9:  // GetAppID
            return 3065170ULL;
        case 23:  // GetSteamUILanguage
            return reinterpret_cast<uint64_t>(kLanguage);
        default:
            return 0;
    }
}

uint64_t DispatchUser(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    switch (method) {
        case 0:  // GetHSteamUser
            return 1;
        case 1:  // BLoggedOn
            return 1;
        case 2:  // GetSteamID (hidden return pointer in a1)
            return WriteSteamId(reinterpret_cast<void*>(a1));
        case 20: {  // RequestEncryptedAppTicket(data, cbData) -> SteamAPICall_t
            uint64_t handle = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                handle = g_nextCallHandle++;
                PendingCallResult pending{};
                pending.handle = handle;
                const int32_t result = 1;  // k_EResultOK
                pending.payload.resize(sizeof(result));
                std::memcpy(pending.payload.data(), &result, sizeof(result));
                g_pendingCallResults.push_back(std::move(pending));
            }
            LogLine("USR RequestEncryptedAppTicket dataLen=%llu -> handle=%llx\n",
                    static_cast<unsigned long long>(a2),
                    static_cast<unsigned long long>(handle));
            return handle;
        }
        case 21: {  // GetEncryptedAppTicket(ticket, maxTicket, outSize)
            char ticket[96]{};
            const int written = std::snprintf(
                ticket, sizeof(ticket), "MHWS-OFFLINE-STEAM-TICKET-3065170-%llu",
                static_cast<unsigned long long>(kOfflineSyntheticSteamId));
            const uint32_t ticketSize =
                static_cast<uint32_t>(written > 0 ? written : 0);
            uint32_t* outSize = reinterpret_cast<uint32_t*>(a3);
            if (outSize) {
                *outSize = ticketSize;
            }
            const int32_t capacity = static_cast<int32_t>(a2);
            if (a1 && capacity >= static_cast<int32_t>(ticketSize)) {
                std::memcpy(reinterpret_cast<void*>(a1), ticket, ticketSize);
                LogLine("USR GetEncryptedAppTicket copied=%u\n", ticketSize);
                return ticketSize;
            }
            LogLine("USR GetEncryptedAppTicket buffer=%p capacity=%d size=%u -> 0\n",
                    reinterpret_cast<void*>(a1), capacity, ticketSize);
            return 0;
        }
        case 17:  // UserHasLicenseForApp -> HasLicense
            return 0;
        case 23:  // GetPlayerSteamLevel
            return 1;
        default:
            return 0;
    }
}

uint64_t DispatchFriends(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)a1;
    (void)a2;
    (void)a3;
    switch (method) {
        case 0:   // GetPersonaName
        case 11:  // GetPlayerNickname
            return reinterpret_cast<uint64_t>(kPersonaName);
        case 2:  // GetPersonaState
            return 1;
        case 3:   // GetFriendCount
        case 18:  // GetClanCount
            return 0;
        case 7:   // GetFriendPersonaName
        case 20:  // GetClanName
        case 21:  // GetClanTag
            return reinterpret_cast<uint64_t>("");
        case 43:  // SetRichPresence
            return 1;
        default:
            return 0;
    }
}

uint64_t DispatchInput(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)a1;
    (void)a2;
    (void)a3;
    switch (method) {
        case 0:  // Init
            return 1;
        case 39:  // GetGamepadIndexForController
            return static_cast<uint64_t>(-1);
        default:
            return 0;
    }
}

uint64_t DispatchMatchmaking(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)a1;
    (void)a2;
    (void)a3;
    switch (method) {
        case 19:  // GetLobbyData
        case 24:  // GetLobbyMemberData
            return reinterpret_cast<uint64_t>("");
        default:
            return 0;
    }
}

uint64_t DispatchNetworkingMessages(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)method;
    (void)a1;
    (void)a2;
    (void)a3;
    return 0;
}

uint64_t DispatchNetworkingSockets(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)method;
    (void)a1;
    (void)a2;
    (void)a3;
    return 0;
}

uint64_t DispatchUserStats(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)a1;
    (void)a2;
    (void)a3;
    switch (method) {
        case 0:   // RequestCurrentStats
        case 10:  // StoreStats
            return 1;
        default:
            return 0;
    }
}

uint64_t DispatchInventory(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)a1;
    (void)a2;
    (void)a3;
    switch (method) {
        case 0:   // GetResultStatus
        case 20:  // LoadItemDefinitions
            return 1;
        default:
            return 0;
    }
}

uint64_t DispatchRemoteStorage(uint32_t method, uint64_t a1, uint64_t a2, uint64_t a3) {
    const char* name = reinterpret_cast<const char*>(a1);
    std::filesystem::path path;
    switch (method) {
        case 0: {  // FileWrite(name, data, size)
            if (!BuildRemotePath(name, path)) {
                return 0;
            }
            const auto* data = reinterpret_cast<const char*>(a2);
            const bool ok = AtomicWriteFile(path, data, a3);
            LogLine("RS FileWrite '%s' size=%llu ok=%d\n", name ? name : "(null)",
                    static_cast<unsigned long long>(a3), ok ? 1 : 0);
            return ok ? 1 : 0;
        }
        case 1: {  // FileRead(name, buffer, size)
            if (!BuildRemotePath(name, path)) {
                return 0;
            }
            std::ifstream stream(path, std::ios::binary);
            if (!stream) {
                LogLine("RS FileRead FAIL '%s'\n", name ? name : "(null)");
                return 0;
            }
            stream.read(reinterpret_cast<char*>(a2), static_cast<std::streamsize>(a3));
            const std::streamsize read = stream.gcount();
            LogLine("RS FileRead '%s' requested=%llu read=%lld\n", name ? name : "(null)",
                    static_cast<unsigned long long>(a3), static_cast<long long>(read));
            return static_cast<uint64_t>(read);
        }
        case 2: {  // FileWriteAsync(name, data, size) -> SteamAPICall_t
            bool wrote = false;
            if (BuildRemotePath(name, path)) {
                const auto* data = reinterpret_cast<const char*>(a2);
                wrote = AtomicWriteFile(path, data, data ? a3 : 0);
            }
            int32_t result = wrote ? 1 : 9;
            PendingCallResult pending{};
            pending.payload.resize(sizeof(int32_t));
            std::memcpy(pending.payload.data(), &result, sizeof(result));
            uint64_t handle = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                handle = g_nextCallHandle++;
                pending.handle = handle;
                g_pendingCallResults.push_back(std::move(pending));
            }
            LogLine("RS FileWriteAsync '%s' size=%llu wrote=%d result=%d -> handle=%llx\n",
                    name ? name : "(null)", static_cast<unsigned long long>(a3), wrote ? 1 : 0,
                    result, static_cast<unsigned long long>(handle));
            return handle;
        }
        case 3: {  // FileReadAsync(name, offset, size) -> SteamAPICall_t
            AsyncReadState state{};
            state.offset = static_cast<uint32_t>(a2);
            state.requested = static_cast<uint32_t>(a3);
            state.result = 9;  // k_EResultFileNotFound
            if (BuildRemotePath(name, path)) {
                std::ifstream stream(path, std::ios::binary);
                if (stream) {
                    stream.seekg(0, std::ios::end);
                    const std::streamoff fileSize = stream.tellg();
                    if (fileSize >= 0) {
                        state.result = 1;  // k_EResultOK
                        if (state.offset <= static_cast<uint64_t>(fileSize)) {
                            const uint64_t available =
                                static_cast<uint64_t>(fileSize) - state.offset;
                            const uint32_t toRead = static_cast<uint32_t>(
                                std::min<uint64_t>(available, state.requested));
                            if (toRead > 0) {
                                state.data.resize(toRead);
                                stream.seekg(static_cast<std::streamoff>(state.offset),
                                             std::ios::beg);
                                stream.read(reinterpret_cast<char*>(state.data.data()),
                                            static_cast<std::streamsize>(toRead));
                                const auto got = static_cast<uint32_t>(stream.gcount());
                                state.data.resize(got);
                                state.bytesRead = got;
                            }
                        }
                    }
                }
            }
            struct ReadResultPayload {
                uint64_t m_hFileReadAsync;
                int32_t m_eResult;
                uint32_t m_nOffset;
                uint32_t m_cubRead;
                uint32_t m_padding;
            };
            static_assert(sizeof(ReadResultPayload) == 24, "read result layout");
            ReadResultPayload payload{};
            PendingCallResult pending{};
            pending.payload.resize(sizeof(payload));
            const uint32_t requestedSize = state.requested;
            const uint32_t bytesRead = state.bytesRead;
            const int32_t readResult = state.result;
            const uint32_t readOffset = state.offset;
            uint64_t handle = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                handle = g_nextCallHandle++;
                payload.m_hFileReadAsync = handle;
                payload.m_eResult = state.result;
                payload.m_nOffset = state.offset;
                payload.m_cubRead = state.bytesRead;
                std::memcpy(pending.payload.data(), &payload, sizeof(payload));
                pending.handle = handle;
                g_pendingCallResults.push_back(std::move(pending));
                g_asyncReads.emplace(handle, std::move(state));
            }
            LogLine("RS FileReadAsync '%s' offset=%u requested=%u read=%u result=%d -> handle=%llx\n",
                    name ? name : "(null)", readOffset, requestedSize, bytesRead, readResult,
                    static_cast<unsigned long long>(handle));
            return handle;
        }
        case 4: {  // FileReadAsyncComplete(handle, buffer, size)
            const uint64_t handle = a1;
            void* buffer = reinterpret_cast<void*>(a2);
            const uint32_t capacity = static_cast<uint32_t>(a3);
            bool ok = false;
            uint32_t copied = 0;
            int32_t result = 0;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                auto foundRead = g_asyncReads.find(handle);
                if (foundRead != g_asyncReads.end()) {
                    found = true;
                    AsyncReadState& state = foundRead->second;
                    result = state.result;
                    ok = state.result == 1;
                    if (ok) {
                        copied = std::min<uint32_t>(
                            capacity, static_cast<uint32_t>(state.data.size()));
                        if (copied > 0 && buffer) {
                            std::memcpy(buffer, state.data.data(), copied);
                        }
                    }
                    g_asyncReads.erase(foundRead);
                }
            }
            LogLine("RS FileReadAsyncComplete handle=%llx found=%d result=%d capacity=%u copied=%u ok=%d\n",
                    static_cast<unsigned long long>(handle), found ? 1 : 0, result, capacity,
                    copied, ok ? 1 : 0);
            return ok ? 1 : 0;
        }
        case 5:   // FileForget
            return 1;
        case 6: {  // FileDelete
            if (!BuildRemotePath(name, path)) {
                return 0;
            }
            std::error_code error;
            const bool removed = std::filesystem::remove(path, error);
            LogLine("RS FileDelete '%s' ok=%d\n", name ? name : "(null)", removed ? 1 : 0);
            return removed ? 1 : 0;
        }
        case 7:  // FileShare
            return 1;
        case 8:  // SetSyncPlatforms
            return 1;
        case 9: {  // FileWriteStreamOpen(name)
            if (!BuildRemotePath(name, path)) {
                LogLine("RS FileWriteStreamOpen FAIL '%s'\n", name ? name : "(null)");
                return 0;
            }
            std::error_code error;
            std::filesystem::create_directories(path.parent_path(), error);
            FileWriteStreamState state;
            state.path = path;
            state.tempPath = TempPathFor(path);
            state.stream.open(state.tempPath, std::ios::binary | std::ios::trunc);
            if (!state.stream) {
                LogLine("RS FileWriteStreamOpen open FAIL '%s'\n", name ? name : "(null)");
                return 0;
            }
            uint64_t handle = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                handle = g_nextStreamHandle++;
                g_writeStreams.emplace(handle, std::move(state));
            }
            LogLine("RS FileWriteStreamOpen '%s' -> handle=%llx\n", name ? name : "(null)",
                    static_cast<unsigned long long>(handle));
            return handle;
        }
        case 10: {  // FileWriteStreamWriteChunk(handle, data, size)
            const uint64_t handle = a1;
            const auto* data = reinterpret_cast<const char*>(a2);
            const uint32_t size = static_cast<uint32_t>(a3);
            std::lock_guard<std::mutex> lock(g_mutex);
            auto found = g_writeStreams.find(handle);
            if (found == g_writeStreams.end() || found->second.failed) {
                return 0;
            }
            FileWriteStreamState& state = found->second;
            if (size > 0 && data) {
                state.stream.write(data, static_cast<std::streamsize>(size));
                if (!state.stream) {
                    state.failed = true;
                    return 0;
                }
                state.written += size;
            }
            return 1;
        }
        case 11: {  // FileWriteStreamClose(handle)
            const uint64_t handle = a1;
            bool ok = false;
            uint64_t written = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                auto found = g_writeStreams.find(handle);
                if (found != g_writeStreams.end()) {
                    FileWriteStreamState& state = found->second;
                    state.stream.flush();
                    ok = !state.failed && static_cast<bool>(state.stream);
                    state.stream.close();
                    ok = ok && static_cast<bool>(state.stream);
                    if (ok) {
                        ok = CommitTempFile(state.tempPath, state.path);
                    } else {
                        DeleteFileW(state.tempPath.c_str());
                    }
                    written = state.written;
                    g_writeStreams.erase(found);
                }
            }
            LogLine("RS FileWriteStreamClose handle=%llx ok=%d written=%llu\n",
                    static_cast<unsigned long long>(handle), ok ? 1 : 0,
                    static_cast<unsigned long long>(written));
            return ok ? 1 : 0;
        }
        case 12: {  // FileWriteStreamCancel(handle)
            const uint64_t handle = a1;
            std::lock_guard<std::mutex> lock(g_mutex);
            auto found = g_writeStreams.find(handle);
            if (found != g_writeStreams.end()) {
                found->second.stream.close();
                // Only the unfinished temp file is dropped; the existing save stays.
                DeleteFileW(found->second.tempPath.c_str());
                g_writeStreams.erase(found);
                LogLine("RS FileWriteStreamCancel handle=%llx\n",
                        static_cast<unsigned long long>(handle));
                return 1;
            }
            return 0;
        }
        case 13: {  // FileExists
            const bool exists = BuildRemotePath(name, path) &&
                                std::filesystem::is_regular_file(path);
            if (exists) {
                LogLine("RS FileExists '%s' -> 1\n", name ? name : "(null)");
            } else if (g_fileExistsLogs < 24) {
                ++g_fileExistsLogs;
                LogLine("RS FileExists '%s' -> %d\n", name ? name : "(null)",
                        exists ? 1 : 0);
            }
            return exists ? 1 : 0;
        }
        case 14: {  // FilePersisted
            return (BuildRemotePath(name, path) &&
                    std::filesystem::is_regular_file(path))
                       ? 1
                       : 0;
        }
        case 15: {  // GetFileSize
            if (!BuildRemotePath(name, path)) {
                return static_cast<uint64_t>(-1);
            }
            std::error_code error;
            const auto size = std::filesystem::file_size(path, error);
            if (error) {
                return static_cast<uint64_t>(-1);
            }
            return static_cast<uint64_t>(static_cast<int32_t>(size));
        }
        case 16: {  // GetFileTimestamp
            if (!BuildRemotePath(name, path)) {
                return 0;
            }
            WIN32_FILE_ATTRIBUTE_DATA data{};
            if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
                return 0;
            }
            return UnixTimeFromFileTime(data.ftLastWriteTime);
        }
        case 17:  // GetSyncPlatforms
            return 1;
        case 18: {  // GetFileCount
            std::vector<std::pair<std::string, int32_t>> files;
            CollectRemoteFiles(files);
            return files.size();
        }
        case 19: {  // GetFileNameAndSize(index, int32 *size)
            std::vector<std::pair<std::string, int32_t>> files;
            CollectRemoteFiles(files);
            const size_t index = static_cast<size_t>(a1);
            if (index >= files.size()) {
                return 0;
            }
            g_fileNameScratch = files[index].first;
            if (a2) {
                *reinterpret_cast<int32_t*>(a2) = files[index].second;
            }
            LogLine("RS GetFileNameAndSize index=%zu name=%s size=%d\n", index,
                    g_fileNameScratch.c_str(), files[index].second);
            return reinterpret_cast<uint64_t>(g_fileNameScratch.c_str());
        }
        case 20: {  // GetQuota
            constexpr int32_t kTotalBytes = 100 * 1024 * 1024;
            std::vector<std::pair<std::string, int32_t>> files;
            CollectRemoteFiles(files);
            int64_t used = 0;
            for (const auto& file : files) {
                used += file.second;
            }
            if (a1) {
                *reinterpret_cast<int32_t*>(a1) = kTotalBytes;
            }
            if (a2) {
                *reinterpret_cast<int32_t*>(a2) =
                    std::max<int32_t>(0, kTotalBytes - static_cast<int32_t>(used));
            }
            return 1;
        }
        case 21:  // IsCloudEnabledForAccount
        case 22:  // IsCloudEnabledForApp
            return 1;
        default:
            LogLine("RS UNHANDLED method=%u a1=%llx a2=%llx a3=%llx\n", method,
                    static_cast<unsigned long long>(a1),
                    static_cast<unsigned long long>(a2),
                    static_cast<unsigned long long>(a3));
            return 0;
    }
}

void EnsureLog() {
    if (g_logInitialized) {
        return;
    }
    g_logInitialized = true;
    std::wstring path = ReadWideEnv(L"MHWS_SHIM_LOG");
    if (path.empty()) {
        EnsureInstallDir();
        if (!g_installDirW.empty()) {
            path = g_installDirW + L"\\mhws_offline\\steam_shim_calls.log";
        }
    }
    if (path.empty()) {
        return;
    }
    g_log = _wfopen(path.c_str(), L"ab");
}

void LogLine(const char* format, ...) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    EnsureLog();
    if (!g_log) {
        return;
    }
    const unsigned long long elapsed = g_startTick ? (GetTickCount64() - g_startTick) : 0;
    std::fprintf(g_log, "[%llu.%03llu] ", elapsed / 1000, elapsed % 1000);
    va_list args;
    va_start(args, format);
    std::vfprintf(g_log, format, args);
    va_end(args);
    std::fflush(g_log);
}

bool CommandLineRequestsNativeInput() {
    const wchar_t* commandLine = GetCommandLineW();
    if (!commandLine) {
        return false;
    }
    constexpr const wchar_t* kNeedle = L"/hid/useisteaminput:false";
    const size_t needleLength = wcslen(kNeedle);
    for (const wchar_t* cursor = commandLine; *cursor; ++cursor) {
        size_t index = 0;
        while (index < needleLength && cursor[index] &&
               towlower(cursor[index]) == kNeedle[index]) {
            ++index;
        }
        if (index == needleLength) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// WinHTTP / Winsock IAT hooks for local response routing.
// ---------------------------------------------------------------------------

struct HttpRequestTrace {
    std::wstring host;
    uint16_t port = 0;
    std::wstring method;
    std::wstring path;
    std::string requestHeaders;
    std::vector<uint8_t> requestBody;
    uint32_t statusCode = 0;
    uint32_t queryDataCalls = 0;
    uint32_t readCalls = 0;
    uint32_t headerQueryLogs = 0;
    std::vector<uint8_t> deliveredBody;
    size_t deliveredOffset = 0;
    bool useDeliveredBody = false;
    bool localResponse = false;
    bool localWebSocket = false;
    std::wstring contentType = L"application/json; charset=utf-8";
    std::wstring nonce;
    std::wstring webSocketProtocol;
    std::wstring webSocketExtensions;
    std::wstring webSocketAccept;
    WINHTTP_STATUS_CALLBACK statusCallback = nullptr;
    DWORD statusFlags = 0;
    DWORD_PTR contextValue = 0;
    void* callbackOwner = nullptr;
    bool asyncSession = false;
};

struct FakeWebSocketState {
    HANDLE closeEvent = nullptr;
    std::wstring label;
    DWORD_PTR contextValue = 0;
    WINHTTP_STATUS_CALLBACK statusCallback = nullptr;
    DWORD statusFlags = 0;
    bool asyncSession = false;
    bool closeFrameRequested = false;
    bool closeFrameDelivered = false;
    bool handleClosed = false;
};

struct HttpHandleCallbackState {
    WINHTTP_STATUS_CALLBACK callback = nullptr;
    DWORD flags = 0;
};

std::mutex g_httpMutex;
std::unordered_map<void*, std::pair<std::wstring, uint16_t>> g_httpConnections;
std::unordered_map<void*, HttpRequestTrace> g_httpRequests;
std::unordered_map<void*, std::wstring> g_webSockets;
std::unordered_map<void*, FakeWebSocketState*> g_fakeWebSockets;
std::unordered_map<void*, std::wstring> g_retiredFakeWebSockets;
std::unordered_map<void*, HttpHandleCallbackState> g_handleCallbacks;
std::unordered_map<void*, void*> g_handleParents;
std::unordered_map<void*, bool> g_asyncHandles;
std::unordered_map<void*, DWORD_PTR> g_handleContexts;
uint32_t g_httpMiscLogs = 0;
uint32_t g_httpCallbackLogs = 0;
uint32_t g_wsLogs = 0;

struct EmbeddedRoute {
    const char* host;
    const char* method;
    const char* path;
    const char* contentType;
    uint32_t status;
    const uint8_t* body;
    uint32_t bodyLength;
};

#include "offline_routes.inc"

std::string LowerAsciiCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string UpperAsciiCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return value;
}

std::string TrimAsciiCopy(const std::string& value) {
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return std::string();
    }
    const size_t end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

std::string StripQueryCopy(const std::string& value) {
    const size_t query = value.find('?');
    return query == std::string::npos ? value : value.substr(0, query);
}

const EmbeddedRoute* FindEmbeddedRoute(const std::string& hostLower,
                                       const std::string& methodUpper,
                                       const std::string& pathFull) {
    const std::string pathBase = StripQueryCopy(pathFull);
    auto methodMatches = [&](const EmbeddedRoute& route) {
        return std::strcmp(route.method, "*") == 0 ||
               _stricmp(route.method, methodUpper.c_str()) == 0;
    };
    auto pathMatchScore = [&](const char* routePath) -> int {
        if (std::strcmp(routePath, pathFull.c_str()) == 0) {
            return 0;
        }
        if (std::strcmp(routePath, pathBase.c_str()) == 0) {
            return 10;
        }
        if (std::strcmp(routePath, "*") != 0 &&
            StripQueryCopy(routePath) == pathBase) {
            return 20;
        }
        return -1;
    };

    const EmbeddedRoute* best = nullptr;
    int bestScore = 1000;
    for (const auto& route : kEmbeddedRoutes) {
        if (_stricmp(route.host, hostLower.c_str()) != 0) {
            continue;
        }
        const int pathScore = pathMatchScore(route.path);
        if (pathScore < 0 || !methodMatches(route)) {
            continue;
        }
        const int methodScore = std::strcmp(route.method, "*") == 0 ? 5 : 0;
        const int score = pathScore + methodScore;
        if (score < bestScore) {
            best = &route;
            bestScore = score;
        }
    }
    if (best) {
        return best;
    }

    const EmbeddedRoute* crossHost = nullptr;
    const char* crossHostName = nullptr;
    bool ambiguous = false;
    for (const auto& route : kEmbeddedRoutes) {
        if (_stricmp(route.host, hostLower.c_str()) == 0 ||
            std::strcmp(route.path, "*") == 0) {
            continue;
        }
        if (pathMatchScore(route.path) < 0 || !methodMatches(route)) {
            continue;
        }
        if (!crossHost) {
            crossHost = &route;
            crossHostName = route.host;
        } else if (_stricmp(crossHostName, route.host) != 0) {
            ambiguous = true;
            break;
        }
    }
    if (ambiguous) {
        return nullptr;
    }
    if (crossHost) {
        return crossHost;
    }

    const EmbeddedRoute* hostWildcard = nullptr;
    int wildcardScore = 1000;
    for (const auto& route : kEmbeddedRoutes) {
        if (_stricmp(route.host, hostLower.c_str()) != 0 ||
            std::strcmp(route.path, "*") != 0 || !methodMatches(route)) {
            continue;
        }
        const int score = std::strcmp(route.method, "*") == 0 ? 5 : 0;
        if (score < wildcardScore) {
            hostWildcard = &route;
            wildcardScore = score;
        }
    }
    return hostWildcard;
}

void RefreshTraceCallbackLocked(void* request, HttpRequestTrace& trace) {
    void* current = request;
    for (int depth = 0; depth < 8 && current; ++depth) {
        auto callback = g_handleCallbacks.find(current);
        if (callback != g_handleCallbacks.end()) {
            trace.statusCallback = callback->second.callback;
            trace.statusFlags = callback->second.callback ? callback->second.flags : 0;
            trace.callbackOwner = current;
            return;
        }
        auto parent = g_handleParents.find(current);
        if (parent == g_handleParents.end()) {
            break;
        }
        current = parent->second;
    }
    trace.statusCallback = nullptr;
    trace.statusFlags = 0;
    trace.callbackOwner = nullptr;
}

bool IsAsyncHandleLocked(void* handle) {
    void* current = handle;
    for (int depth = 0; depth < 8 && current; ++depth) {
        auto async = g_asyncHandles.find(current);
        if (async != g_asyncHandles.end()) {
            return async->second;
        }
        auto parent = g_handleParents.find(current);
        if (parent == g_handleParents.end()) {
            break;
        }
        current = parent->second;
    }
    return false;
}

DWORD_PTR LookupHandleContextLocked(void* handle) {
    void* current = handle;
    for (int depth = 0; depth < 8 && current; ++depth) {
        auto context = g_handleContexts.find(current);
        if (context != g_handleContexts.end()) {
            return context->second;
        }
        auto parent = g_handleParents.find(current);
        if (parent == g_handleParents.end()) {
            break;
        }
        current = parent->second;
    }
    return 0;
}

bool IsUsableStatusCallback(WINHTTP_STATUS_CALLBACK callback) {
    return callback && callback != WINHTTP_INVALID_STATUS_CALLBACK;
}

void ApplyHandleCallbackLocked(void* handle, WINHTTP_STATUS_CALLBACK callback, DWORD flags) {
    const bool valid = IsUsableStatusCallback(callback);
    HttpHandleCallbackState state;
    state.callback = valid ? callback : nullptr;
    state.flags = valid ? flags : 0;
    g_handleCallbacks[handle] = state;
    for (auto& entry : g_httpRequests) {
        RefreshTraceCallbackLocked(entry.first, entry.second);
        auto ownContext = g_handleContexts.find(entry.first);
        if (ownContext != g_handleContexts.end()) {
            entry.second.contextValue = ownContext->second;
        } else {
            const DWORD_PTR inherited = LookupHandleContextLocked(entry.first);
            if (inherited != 0) {
                entry.second.contextValue = inherited;
            }
        }
    }
}

struct HttpCallbackEvent {
    HINTERNET handle = nullptr;
    WINHTTP_STATUS_CALLBACK callback = nullptr;
    DWORD_PTR context = 0;
    DWORD status = 0;
    std::vector<uint8_t> ownedInfo;
};

std::mutex g_callbackMutex;
std::deque<HttpCallbackEvent> g_callbackQueue;
HANDLE g_callbackEvent = nullptr;
HANDLE g_callbackThread = nullptr;
DWORD g_callbackThreadId = 0;
LONG g_callbackThreadStarted = 0;
volatile LONG g_callbackStopRequested = 0;

DWORD WINAPI HttpCallbackWorker(LPVOID) {
    g_callbackThreadId = GetCurrentThreadId();
    for (;;) {
        if (InterlockedCompareExchange(&g_callbackStopRequested, 0, 0) != 0) {
            break;
        }
        HANDLE eventHandle = g_callbackEvent;
        if (!eventHandle) {
            Sleep(5);
            continue;
        }
        const DWORD waitResult = WaitForSingleObject(eventHandle, INFINITE);
        if (InterlockedCompareExchange(&g_callbackStopRequested, 0, 0) != 0) {
            break;
        }
        if (waitResult == WAIT_OBJECT_0) {
            Sleep(1);
        }
        for (;;) {
            HttpCallbackEvent event;
            bool hasEvent = false;
            {
                std::lock_guard<std::mutex> lock(g_callbackMutex);
                if (!g_callbackQueue.empty()) {
                    event = std::move(g_callbackQueue.front());
                    g_callbackQueue.pop_front();
                    hasEvent = true;
                }
            }
            if (!hasEvent) {
                break;
            }
            if (event.callback) {
                LPVOID info = event.ownedInfo.empty() ? nullptr : event.ownedInfo.data();
                const DWORD infoLength = static_cast<DWORD>(event.ownedInfo.size());
                event.callback(event.handle, event.context, event.status, info, infoLength);
            }
        }
    }
    return 0;
}

void EnsureHttpCallbackWorker() {
    if (InterlockedCompareExchange(&g_callbackThreadStarted, 1, 0) != 0) {
        return;
    }
    g_callbackEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_callbackEvent) {
        InterlockedExchange(&g_callbackThreadStarted, 0);
        return;
    }
    HANDLE thread = CreateThread(nullptr, 0, HttpCallbackWorker, nullptr, 0, nullptr);
    if (thread) {
        g_callbackThread = thread;
    } else {
        CloseHandle(g_callbackEvent);
        g_callbackEvent = nullptr;
        InterlockedExchange(&g_callbackThreadStarted, 0);
    }
}

void QueueHttpCallback(HINTERNET handle, WINHTTP_STATUS_CALLBACK callback, DWORD_PTR context,
                       DWORD flags, DWORD status, const void* info, DWORD infoLength) {
    std::string label;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpRequests.find(handle);
        if (found != g_httpRequests.end()) {
            label = WideToUtf8(found->second.host) + ":" +
                    std::to_string(found->second.port) +
                    WideToUtf8(found->second.path);
        } else {
            auto ws = g_webSockets.find(handle);
            if (ws != g_webSockets.end()) {
                label = WideToUtf8(ws->second);
            }
        }
    }
    label = RedactLogLabel(std::move(label));
    if (!callback || callback == reinterpret_cast<WINHTTP_STATUS_CALLBACK>(static_cast<intptr_t>(-1))) {
        if (g_httpCallbackLogs < 80) {
            ++g_httpCallbackLogs;
            LogLine("NET cb skipped no-callback %s h=%p status=0x%lx flags=0x%lx\n",
                    label.c_str(), handle, static_cast<unsigned long>(status),
                    static_cast<unsigned long>(flags));
        }
        return;
    }
    if ((flags & status) == 0) {
        if (g_httpCallbackLogs < 1200) {
            ++g_httpCallbackLogs;
            LogLine("NET cb skipped by-flags %s h=%p status=0x%lx flags=0x%lx\n",
                    label.c_str(), handle, static_cast<unsigned long>(status),
                    static_cast<unsigned long>(flags));
        }
        return;
    }
    if (InterlockedCompareExchange(&g_callbackStopRequested, 0, 0) != 0) {
        return;
    }
    EnsureHttpCallbackWorker();
    HANDLE eventHandle = g_callbackEvent;
    if (!eventHandle) {
        return;
    }
    HttpCallbackEvent event;
    event.handle = handle;
    event.callback = callback;
    event.context = context;
    event.status = status;
    if (info && infoLength > 0) {
        const auto* bytes = static_cast<const uint8_t*>(info);
        event.ownedInfo.assign(bytes, bytes + infoLength);
    }
    {
        std::lock_guard<std::mutex> lock(g_callbackMutex);
        g_callbackQueue.push_back(std::move(event));
    }
    if (g_httpCallbackLogs < 1200) {
        ++g_httpCallbackLogs;
        LogLine("NET cb queued %s h=%p cb=%p ctx=%p status=0x%lx flags=0x%lx\n",
                label.c_str(), handle, reinterpret_cast<void*>(callback),
                reinterpret_cast<void*>(context), static_cast<unsigned long>(status),
                static_cast<unsigned long>(flags));
    }
    SetEvent(eventHandle);
}

void PurgeHttpCallbacksForHandle(HINTERNET handle) {
    std::lock_guard<std::mutex> lock(g_callbackMutex);
    for (auto it = g_callbackQueue.begin(); it != g_callbackQueue.end();) {
        if (it->handle == handle) {
            it = g_callbackQueue.erase(it);
        } else {
            ++it;
        }
    }
}

std::string Base64Encode(const std::vector<uint8_t>& data) {
    static const char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    for (size_t i = 0; i < data.size(); i += 3) {
        const uint32_t a = data[i];
        const uint32_t b = i + 1 < data.size() ? data[i + 1] : 0;
        const uint32_t c = i + 2 < data.size() ? data[i + 2] : 0;
        const uint32_t triple = (a << 16) | (b << 8) | c;
        out.push_back(kTable[(triple >> 18) & 0x3F]);
        out.push_back(kTable[(triple >> 12) & 0x3F]);
        out.push_back(i + 1 < data.size() ? kTable[(triple >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < data.size() ? kTable[triple & 0x3F] : '=');
    }
    return out;
}

bool Base64Decode(const std::string& input, std::vector<uint8_t>& output) {
    auto valueOf = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    output.clear();
    if (input.size() % 4 != 0) {
        return false;
    }
    for (size_t i = 0; i < input.size(); i += 4) {
        const char c0 = input[i];
        const char c1 = input[i + 1];
        const char c2 = input[i + 2];
        const char c3 = input[i + 3];
        const int v0 = valueOf(c0);
        const int v1 = valueOf(c1);
        const int v2 = c2 == '=' ? 0 : valueOf(c2);
        const int v3 = c3 == '=' ? 0 : valueOf(c3);
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0) {
            return false;
        }
        const uint32_t triple =
            (static_cast<uint32_t>(v0) << 18) | (static_cast<uint32_t>(v1) << 12) |
            (static_cast<uint32_t>(v2) << 6) | static_cast<uint32_t>(v3);
        output.push_back(static_cast<uint8_t>((triple >> 16) & 0xFF));
        if (c2 != '=') {
            output.push_back(static_cast<uint8_t>((triple >> 8) & 0xFF));
        }
        if (c3 != '=') {
            output.push_back(static_cast<uint8_t>(triple & 0xFF));
        }
    }
    return true;
}

std::string FindHttpHeaderValue(const std::string& headers, const std::string& wantedLower) {
    size_t lineStart = 0;
    while (lineStart < headers.size()) {
        size_t lineEnd = headers.find('\n', lineStart);
        if (lineEnd == std::string::npos) {
            lineEnd = headers.size();
        }
        std::string line = headers.substr(lineStart, lineEnd - lineStart);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
            const std::string name = LowerAsciiCopy(TrimAsciiCopy(line.substr(0, colon)));
            if (name == wantedLower) {
                return TrimAsciiCopy(line.substr(colon + 1));
            }
        }
        lineStart = lineEnd + 1;
    }
    return std::string();
}

std::string FirstCsvItem(const std::string& value) {
    const size_t comma = value.find(',');
    return TrimAsciiCopy(comma == std::string::npos ? value : value.substr(0, comma));
}

std::wstring ComputeWebSocketAccept(const std::string& clientKey) {
    if (clientKey.empty()) {
        return L"s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
    }
    const std::string input =
        clientKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
            &algorithm, BCRYPT_SHA1_ALGORITHM, nullptr, 0))) {
        return L"s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
    }
    uint8_t digest[20]{};
    const NTSTATUS status =
        BCryptHash(algorithm, nullptr, 0,
                   reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),
                   static_cast<ULONG>(input.size()), digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!BCRYPT_SUCCESS(status)) {
        return L"s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";
    }
    const std::vector<uint8_t> bytes(digest, digest + sizeof(digest));
    return Utf8ToWide(Base64Encode(bytes).c_str());
}

bool PatchSystemJsonBody(std::vector<uint8_t>& body) {
    std::string text(body.begin(), body.end());
    const std::string marker = "\"custom_property\"";
    const size_t markerPos = text.find(marker);
    if (markerPos == std::string::npos) {
        return false;
    }
    const size_t colonPos = text.find(':', markerPos + marker.size());
    const size_t quotePos = text.find('"', colonPos == std::string::npos ? markerPos : colonPos);
    const size_t valueEnd = quotePos == std::string::npos ? std::string::npos : text.find('"', quotePos + 1);
    if (quotePos == std::string::npos || valueEnd == std::string::npos) {
        return false;
    }
    const std::string encoded = text.substr(quotePos + 1, valueEnd - quotePos - 1);
    std::vector<uint8_t> decoded;
    if (!Base64Decode(encoded, decoded)) {
        return false;
    }
    std::string property(decoded.begin(), decoded.end());
    const size_t endKey = property.find("\"end_time\"");
    if (endKey == std::string::npos) {
        return false;
    }
    const size_t endColon = property.find(':', endKey + 10);
    if (endColon == std::string::npos) {
        return false;
    }
    size_t digitStart = endColon + 1;
    while (digitStart < property.size() &&
           (property[digitStart] == ' ' || property[digitStart] == '\t')) {
        ++digitStart;
    }
    size_t digitEnd = digitStart;
    while (digitEnd < property.size() && property[digitEnd] >= '0' && property[digitEnd] <= '9') {
        ++digitEnd;
    }
    if (digitEnd == digitStart) {
        return false;
    }
    const std::string oldEnd = property.substr(digitStart, digitEnd - digitStart);
    const std::string newEnd = "2524608000";
    if (newEnd.size() < oldEnd.size()) {
        return false;
    }
    std::string replacement = newEnd.substr(0, oldEnd.size());
    property.replace(digitStart, digitEnd - digitStart, replacement);
    std::vector<uint8_t> newDecoded(property.begin(), property.end());
    const std::string newEncoded = Base64Encode(newDecoded);
    if (newEncoded.size() != encoded.size()) {
        return false;
    }
    text.replace(quotePos + 1, encoded.size(), newEncoded);
    body.assign(text.begin(), text.end());
    LogLine("NET patched system.json end_time %s -> %s (encodedLen=%zu jsonLen=%zu)\n",
            oldEnd.c_str(), newEnd.c_str(), newEncoded.size(), body.size());
    return true;
}

const char kFakeSystemJson[] = R"JSON({
  "json_ver": "1.0.2",
  "title": "EAR-BX-WW",
  "revision": "00010000",
  "api_timeout": 30000,
  "mtm": "https://mtm.rebe.capcom.com",
  "mtms": "https://mtms.rebe.capcom.com",
  "mmr": "https://mmr.rebe.capcom.com",
  "tmr": "https://pubsub.googleapis.com/v1/projects/ddmoon-analysis-obt/topics/analysis-client-log:publish",
  "nkm": "https://nkm.rebe.capcom.com",
  "wlt": "https://wlt.rebe.capcom.com",
  "selector": "https://selector.gs.capcom.com",
  "working_state": "alive",
  "custom_property": "eyJpc19yZXZpZXciOnRydWUsIm9idF9pbmZvIjp7ImVudiI6MSwic3RhcnRfdGltZSI6MTc5Njk2MzQwMCwiZW5kX3RpbWUiOjE4OTM0NTYwMDB9LCJ1cmwiOnsiYXBpIjoiaHR0cHM6Ly9hcGkub2J0LndpbGRzLm1vbnN0ZXJodW50ZXIuY29tIiwibm90aWZ5Ijoid3NzOi8vbm90aWZ5Lm9idC53aWxkcy5tb25zdGVyaHVudGVyLmNvbSIsImNkbiI6Imh0dHBzOi8vY2RuLm9idC53aWxkcy5tb25zdGVyaHVudGVyLmNvbSJ9LCJ2ZXJzaW9uIjpudWxsLCJ3ZWIiOjZ9"
})JSON";

std::vector<uint8_t> BuildFakeSignJson() {
    const std::string body =
        std::string("{\"gcp_token\":\"") + kOfflineGcpToken +
        "\",\"gcp_token_expire\":" + kOfflineGcpTokenExpire +
        ",\"rebe_token\":\"" + kOfflineRebeToken + "\"}";
    return std::vector<uint8_t>(body.begin(), body.end());
}

std::wstring g_shimDir;

void EnsureShimDir() {
    if (!g_shimDir.empty()) {
        return;
    }
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&g_shimDir), &self)) {
        wchar_t path[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
        if (length > 0 && length < MAX_PATH) {
            std::wstring modulePath(path, length);
            const size_t slash = modulePath.find_last_of(L"\\/");
            g_shimDir = slash == std::wstring::npos ? L"." : modulePath.substr(0, slash);
        }
    }
    if (g_shimDir.empty()) {
        g_shimDir = L".";
    }
}

std::vector<uint8_t> ReadAssetBytes(const char* name) {
    EnsureShimDir();
    const std::wstring fullPath = g_shimDir + L"\\assets\\" + Utf8ToWide(name);
    std::ifstream file(std::filesystem::path(fullPath), std::ios::binary);
    if (!file) {
        LogLine("NET asset missing: %s\n", name ? name : "(null)");
        return {};
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size <= 0) {
        return {};
    }
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(size));
    file.read(reinterpret_cast<char*>(data.data()), size);
    if (!file) {
        return {};
    }
    return data;
}

std::vector<uint8_t> ReadAssetWithAppName(const char* name, const char* from, const char* to) {
    std::vector<uint8_t> data = ReadAssetBytes(name);
    if (data.empty()) {
        return data;
    }
    std::string text(data.begin(), data.end());
    const std::string fromText(from);
    const std::string toText(to);
    size_t pos = 0;
    while ((pos = text.find(fromText, pos)) != std::string::npos) {
        text.replace(pos, fromText.size(), toText);
        pos += toText.size();
    }
    return std::vector<uint8_t>(text.begin(), text.end());
}

struct MsgWriter {
    std::vector<uint8_t> data;

    void Byte(uint8_t value) {
        data.push_back(value);
    }
    void BE16(uint16_t value) {
        data.push_back(static_cast<uint8_t>(value >> 8));
        data.push_back(static_cast<uint8_t>(value));
    }
    void BE32(uint32_t value) {
        data.push_back(static_cast<uint8_t>(value >> 24));
        data.push_back(static_cast<uint8_t>(value >> 16));
        data.push_back(static_cast<uint8_t>(value >> 8));
        data.push_back(static_cast<uint8_t>(value));
    }
    void BE64(uint64_t value) {
        for (int shift = 56; shift >= 0; shift -= 8) {
            data.push_back(static_cast<uint8_t>(value >> shift));
        }
    }
    void Nil() {
        Byte(0xC0);
    }
    void Bool(bool value) {
        Byte(value ? 0xC3 : 0xC2);
    }
    void Int(int64_t value) {
        if (value >= 0) {
            const uint64_t u = static_cast<uint64_t>(value);
            if (u <= 0x7F) {
                Byte(static_cast<uint8_t>(u));
            } else if (u <= 0xFF) {
                Byte(0xCC);
                Byte(static_cast<uint8_t>(u));
            } else if (u <= 0xFFFF) {
                Byte(0xCD);
                BE16(static_cast<uint16_t>(u));
            } else if (u <= 0xFFFFFFFFULL) {
                Byte(0xCE);
                BE32(static_cast<uint32_t>(u));
            } else {
                Byte(0xCF);
                BE64(u);
            }
        } else if (value >= -32) {
            Byte(static_cast<uint8_t>(value));
        } else if (value >= -128) {
            Byte(0xD0);
            Byte(static_cast<uint8_t>(value));
        } else if (value >= -32768) {
            Byte(0xD1);
            BE16(static_cast<uint16_t>(value));
        } else if (value >= -2147483648LL) {
            Byte(0xD2);
            BE32(static_cast<uint32_t>(value));
        } else {
            Byte(0xD3);
            BE64(static_cast<uint64_t>(value));
        }
    }
    void Str(const std::string& value) {
        const size_t size = value.size();
        if (size < 32) {
            Byte(static_cast<uint8_t>(0xA0 | size));
        } else if (size <= 0xFF) {
            Byte(0xD9);
            Byte(static_cast<uint8_t>(size));
        } else if (size <= 0xFFFF) {
            Byte(0xDA);
            BE16(static_cast<uint16_t>(size));
        } else {
            Byte(0xDB);
            BE32(static_cast<uint32_t>(size));
        }
        data.insert(data.end(), value.begin(), value.end());
    }
    void Key(const char* key) {
        Str(std::string(key));
    }
    void Array(size_t count) {
        if (count < 16) {
            Byte(static_cast<uint8_t>(0x90 | count));
        } else if (count <= 0xFFFF) {
            Byte(0xDC);
            BE16(static_cast<uint16_t>(count));
        } else {
            Byte(0xDD);
            BE32(static_cast<uint32_t>(count));
        }
    }
    void Map(size_t count) {
        if (count < 16) {
            Byte(static_cast<uint8_t>(0x80 | count));
        } else if (count <= 0xFFFF) {
            Byte(0xDE);
            BE16(static_cast<uint16_t>(count));
        } else {
            Byte(0xDF);
            BE32(static_cast<uint32_t>(count));
        }
    }
};

struct MsgReader {
    const uint8_t* cursor = nullptr;
    const uint8_t* end = nullptr;

    bool ReadU8(uint8_t& value) {
        if (!cursor || cursor >= end) {
            return false;
        }
        value = *cursor++;
        return true;
    }
    bool ReadU16(uint16_t& value) {
        if (!cursor || end - cursor < 2) {
            return false;
        }
        value = (static_cast<uint16_t>(cursor[0]) << 8) | cursor[1];
        cursor += 2;
        return true;
    }
    bool ReadU32(uint32_t& value) {
        if (!cursor || end - cursor < 4) {
            return false;
        }
        value = (static_cast<uint32_t>(cursor[0]) << 24) |
                (static_cast<uint32_t>(cursor[1]) << 16) |
                (static_cast<uint32_t>(cursor[2]) << 8) | cursor[3];
        cursor += 4;
        return true;
    }
    bool ReadU64(uint64_t& value) {
        if (!cursor || end - cursor < 8) {
            return false;
        }
        value = 0;
        for (int i = 0; i < 8; ++i) {
            value = (value << 8) | cursor[i];
        }
        cursor += 8;
        return true;
    }
    bool ReadString(std::string& out) {
        if (!cursor || cursor >= end) {
            return false;
        }
        const uint8_t code = *cursor++;
        uint32_t length = 0;
        if ((code & 0xE0) == 0xA0) {
            length = code & 0x1F;
        } else if (code == 0xD9) {
            uint8_t value = 0;
            if (!ReadU8(value)) return false;
            length = value;
        } else if (code == 0xDA) {
            uint16_t value = 0;
            if (!ReadU16(value)) return false;
            length = value;
        } else if (code == 0xDB) {
            if (!ReadU32(length)) return false;
        } else {
            return false;
        }
        if (!cursor || static_cast<size_t>(end - cursor) < length) {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(cursor), length);
        cursor += length;
        return true;
    }
    bool ReadInt(int64_t& out) {
        if (!cursor || cursor >= end) {
            return false;
        }
        const uint8_t code = *cursor++;
        if (code <= 0x7F) {
            out = code;
            return true;
        }
        if (code >= 0xE0) {
            out = static_cast<int8_t>(code);
            return true;
        }
        uint8_t u8 = 0;
        uint16_t u16 = 0;
        uint32_t u32 = 0;
        uint64_t u64 = 0;
        switch (code) {
            case 0xCC:
                return ReadU8(u8) ? (out = u8, true) : false;
            case 0xCD:
                return ReadU16(u16) ? (out = u16, true) : false;
            case 0xCE:
                return ReadU32(u32) ? (out = u32, true) : false;
            case 0xCF:
                return ReadU64(u64) ? (out = static_cast<int64_t>(u64), true) : false;
            case 0xD0: {
                if (!ReadU8(u8)) return false;
                out = static_cast<int8_t>(u8);
                return true;
            }
            case 0xD1: {
                if (!ReadU16(u16)) return false;
                out = static_cast<int16_t>(u16);
                return true;
            }
            case 0xD2: {
                if (!ReadU32(u32)) return false;
                out = static_cast<int32_t>(u32);
                return true;
            }
            case 0xD3:
                return ReadU64(u64) ? (out = static_cast<int64_t>(u64), true) : false;
            default:
                return false;
        }
    }
    bool ReadMapHeader(uint32_t& count) {
        if (!cursor || cursor >= end) {
            return false;
        }
        const uint8_t code = *cursor++;
        if ((code & 0xF0) == 0x80) {
            count = code & 0x0F;
            return true;
        }
        uint16_t u16 = 0;
        if (code == 0xDE) {
            if (!ReadU16(u16)) return false;
            count = u16;
            return true;
        }
        if (code == 0xDF) {
            return ReadU32(count);
        }
        return false;
    }
    bool ReadArrayHeader(uint32_t& count) {
        if (!cursor || cursor >= end) {
            return false;
        }
        const uint8_t code = *cursor++;
        if ((code & 0xF0) == 0x90) {
            count = code & 0x0F;
            return true;
        }
        uint16_t u16 = 0;
        if (code == 0xDC) {
            if (!ReadU16(u16)) return false;
            count = u16;
            return true;
        }
        if (code == 0xDD) {
            return ReadU32(count);
        }
        return false;
    }
    bool SkipValue(int depth = 0) {
        if (depth > 32 || !cursor || cursor >= end) {
            return false;
        }
        const uint8_t code = *cursor++;
        if (code <= 0x7F || code >= 0xE0 || code == 0xC0 || code == 0xC2 || code == 0xC3) {
            return true;
        }
        if ((code & 0xE0) == 0xA0) {
            const size_t size = code & 0x1F;
            if (static_cast<size_t>(end - cursor) < size) return false;
            cursor += size;
            return true;
        }
        if ((code & 0xF0) == 0x90) {
            const size_t count = code & 0x0F;
            for (size_t i = 0; i < count; ++i) {
                if (!SkipValue(depth + 1)) return false;
            }
            return true;
        }
        if ((code & 0xF0) == 0x80) {
            const size_t count = code & 0x0F;
            for (size_t i = 0; i < count * 2; ++i) {
                if (!SkipValue(depth + 1)) return false;
            }
            return true;
        }
        auto skipBytes = [&](size_t size) -> bool {
            if (static_cast<size_t>(end - cursor) < size) return false;
            cursor += size;
            return true;
        };
        switch (code) {
            case 0xCC:
            case 0xD0:
                return skipBytes(1);
            case 0xCD:
            case 0xD1:
                return skipBytes(2);
            case 0xCE:
            case 0xD2:
            case 0xCA:
                return skipBytes(4);
            case 0xCF:
            case 0xD3:
            case 0xCB:
                return skipBytes(8);
            case 0xD9:
            case 0xC4: {
                uint8_t size = 0;
                return ReadU8(size) && skipBytes(size);
            }
            case 0xDA:
            case 0xC5: {
                uint16_t size = 0;
                return ReadU16(size) && skipBytes(size);
            }
            case 0xDB:
            case 0xC6: {
                uint32_t size = 0;
                return ReadU32(size) && skipBytes(size);
            }
            case 0xC7: {
                uint8_t size = 0;
                return ReadU8(size) && skipBytes(static_cast<size_t>(size) + 1);
            }
            case 0xC8: {
                uint16_t size = 0;
                return ReadU16(size) && skipBytes(static_cast<size_t>(size) + 1);
            }
            case 0xC9: {
                uint32_t size = 0;
                return ReadU32(size) && skipBytes(static_cast<size_t>(size) + 1);
            }
            case 0xD4:
                return skipBytes(2);
            case 0xD5:
                return skipBytes(3);
            case 0xD6:
                return skipBytes(5);
            case 0xD7:
                return skipBytes(9);
            case 0xD8:
                return skipBytes(17);
            case 0xDC:
            case 0xDD: {
                uint32_t count = 0;
                if (code == 0xDC) {
                    uint16_t value = 0;
                    if (!ReadU16(value)) return false;
                    count = value;
                } else if (!ReadU32(count)) {
                    return false;
                }
                for (uint32_t i = 0; i < count; ++i) {
                    if (!SkipValue(depth + 1)) return false;
                }
                return true;
            }
            case 0xDE:
            case 0xDF: {
                uint32_t count = 0;
                if (code == 0xDE) {
                    uint16_t value = 0;
                    if (!ReadU16(value)) return false;
                    count = value;
                } else if (!ReadU32(count)) {
                    return false;
                }
                for (uint32_t i = 0; i < count * 2; ++i) {
                    if (!SkipValue(depth + 1)) return false;
                }
                return true;
            }
            default:
                return false;
        }
    }
};

constexpr const char* kFakeSessionId = "1a2b3c4d-5e6f-4a7b-9c8d-0e1f2a3b4c5d";
constexpr const char* kFakeUserId = "2a3b4c5d-6e7f-4b8c-9d0e-1f2a3b4c5d6e";
constexpr const char* kFakeHunterId = "3a4b5c6d-7e8f-4c9d-8e0f-1a2b3c4d5e6f";
constexpr const char* kFakeNonce = "d4e5f6a7-4444-4555-8666-777788889999";
constexpr const char* kFakeIpAddress = "192.168.100.10";
constexpr const char* kFakeIpHash =
    "1718de124008fb7a9e62cd6a49cc3fd35cdef022ee398fb322763107774579b9";
constexpr const char* kFakeSubHash =
    "8fc1aaa1072aa2ae93676e1b28d9b70ec3b189f2a31ec734e5b5d7896e27dbad";

std::mutex g_identityMutex;
std::string g_activeHunterId(kFakeHunterId);

void ReplaceActiveHunterIdInBody(std::vector<uint8_t>& body) {
    std::string activeHunterId;
    {
        std::lock_guard<std::mutex> lock(g_identityMutex);
        activeHunterId = g_activeHunterId;
    }
    const std::string recordedHunterId(kFakeHunterId);
    if (activeHunterId.empty() || activeHunterId == recordedHunterId) {
        return;
    }
    if (activeHunterId.size() != recordedHunterId.size()) {
        LogLine("NET HunterId patch skipped: activeLen=%zu recordedLen=%zu\n",
                activeHunterId.size(), recordedHunterId.size());
        return;
    }
    size_t replaced = 0;
    for (size_t offset = 0; offset + recordedHunterId.size() <= body.size();) {
        if (std::memcmp(body.data() + offset, recordedHunterId.data(),
                        recordedHunterId.size()) == 0) {
            std::memcpy(body.data() + offset, activeHunterId.data(), activeHunterId.size());
            ++replaced;
            offset += recordedHunterId.size();
        } else {
            ++offset;
        }
    }
    if (replaced > 0) {
        LogLine("NET patched embedded HunterId occurrences=%zu\n", replaced);
    }
}

std::vector<uint8_t> BuildAuthLogin() {
    MsgWriter writer;
    writer.Map(6);
    writer.Key("SessionId");
    writer.Str(kFakeSessionId);
    writer.Key("UserId");
    writer.Str(kFakeUserId);
    writer.Key("IsInCommunityBan");
    writer.Bool(false);
    writer.Key("IpAddress");
    writer.Str(kFakeIpAddress);
    writer.Key("IpAddressHash");
    writer.Str(kFakeIpHash);
    writer.Key("SubHash");
    writer.Str(kFakeSubHash);
    return writer.data;
}

std::vector<uint8_t> BuildAuthTicket() {
    MsgWriter writer;
    writer.Map(1);
    writer.Key("Ticket");
    writer.Str("4a5b6c7d-8e9f-4d0e-9f1a-2b3c4d5e6f7a");
    return writer.data;
}

std::vector<uint8_t> BuildDeliveryData() {
    if (const EmbeddedRoute* route = FindEmbeddedRoute(
            "api.obt.wilds.monsterhunter.com", "POST", "/delivery_data/get")) {
        return std::vector<uint8_t>(route->body, route->body + route->bodyLength);
    }
    MsgWriter writer;
    auto writeCompressedEmpty = [&]() {
        writer.Map(5);
        writer.Key("Codec");
        writer.Str("deflate");
        writer.Key("BeginOffset");
        writer.Int(0);
        writer.Key("CompressedSize");
        writer.Int(5);
        writer.Key("OriginSize");
        writer.Int(2);
        writer.Key("Body");
        writer.Str("io4FDAA=");
    };
    writer.Map(11);
    writer.Key("Quests");
    writeCompressedEmpty();
    writer.Key("Message");
    writeCompressedEmpty();
    writer.Key("DlcProducts");
    writeCompressedEmpty();
    writer.Key("BountyList");
    writeCompressedEmpty();
    writer.Key("SeasonEvents");
    writeCompressedEmpty();
    writer.Key("DlcRecommendMessages");
    writeCompressedEmpty();
    writer.Key("LimitedEventList");
    writeCompressedEmpty();
    writer.Key("TitleBannerInfo");
    writer.Array(0);
    writer.Key("ExParamsInfo");
    writer.Nil();
    writer.Key("TimedReleaseQuestList");
    writer.Array(0);
    writer.Key("FreeDlcProducts");
    writer.Array(0);
    return writer.data;
}

std::vector<uint8_t> BuildHunterSync(const std::vector<uint8_t>& requestBody) {
    std::string hunterId;
    std::string hunterName;
    std::string otomoName;
    MsgReader reader;
    reader.cursor = requestBody.data();
    reader.end = requestBody.data() + requestBody.size();
    uint32_t topCount = 0;
    if (reader.ReadMapHeader(topCount)) {
        for (uint32_t i = 0; i < topCount; ++i) {
            std::string key;
            if (!reader.ReadString(key)) {
                break;
            }
            if (key == "HunterSaveList") {
                uint32_t saveCount = 0;
                if (!reader.ReadArrayHeader(saveCount)) {
                    break;
                }
                for (uint32_t j = 0; j < saveCount; ++j) {
                    uint32_t fieldCount = 0;
                    if (!reader.ReadMapHeader(fieldCount)) {
                        break;
                    }
                    for (uint32_t k = 0; k < fieldCount; ++k) {
                        std::string field;
                        if (!reader.ReadString(field)) {
                            break;
                        }
                        if (field == "HunterId" || field == "HunterName" ||
                            field == "OtomoName") {
                            std::string value;
                            if (!reader.ReadString(value)) {
                                break;
                            }
                            if (j == 0) {
                                if (field == "HunterId") hunterId = value;
                                if (field == "HunterName") hunterName = value;
                                if (field == "OtomoName") otomoName = value;
                            }
                        } else if (!reader.SkipValue()) {
                            break;
                        }
                    }
                }
            } else if (!reader.SkipValue()) {
                break;
            }
        }
    }
    if (hunterId.empty()) hunterId = kFakeHunterId;
    if (hunterName.empty()) hunterName = "Hunter";
    if (otomoName.empty()) otomoName = "Palico";
    {
        std::lock_guard<std::mutex> lock(g_identityMutex);
        g_activeHunterId = hunterId;
    }

    MsgWriter writer;
    writer.Map(3);
    writer.Key("InvalidSaveSlotInfoList");
    writer.Nil();
    writer.Key("InvalidClientHunterIdList");
    writer.Nil();
    writer.Key("SaveSlotInfoList");
    writer.Array(1);
    writer.Map(6);
    writer.Key("HunterId");
    writer.Str(hunterId);
    writer.Key("HunterName");
    writer.Str(hunterName);
    writer.Key("OtomoName");
    writer.Str(otomoName);
    writer.Key("SaveSlot");
    writer.Int(0);
    writer.Key("ShortId");
    writer.Str("1A2B3C4D");
    writer.Key("IsHiddenStatus");
    writer.Bool(false);
    return writer.data;
}

std::vector<uint8_t> BuildLobbySession() {
    std::string hunterId;
    {
        std::lock_guard<std::mutex> lock(g_identityMutex);
        hunterId = g_activeHunterId.empty() ? kFakeHunterId : g_activeHunterId;
    }
    MsgWriter writer;
    writer.Map(6);
    writer.Key("SessionId");
    writer.Str(kFakeSessionId);
    writer.Key("UserId");
    writer.Str(kFakeUserId);
    writer.Key("HunterId");
    writer.Str(hunterId);
    writer.Key("LobbyId");
    writer.Str(kFakeSessionId);
    writer.Key("IpAddress");
    writer.Str("127.0.0.10");
    writer.Key("Port");
    writer.Int(443);
    return writer.data;
}

std::vector<uint8_t> BuildLobbyCircleJoin() {
    MsgWriter writer;
    writer.Map(2);
    writer.Key("SessionId");
    writer.Str(kFakeSessionId);
    writer.Key("LobbyId");
    writer.Str(kFakeSessionId);
    return writer.data;
}

std::vector<uint8_t> BuildQuestSessionStart() {
    MsgWriter writer;
    writer.Map(2);
    writer.Key("SessionId");
    writer.Str(kFakeSessionId);
    writer.Key("Result");
    writer.Int(0);
    return writer.data;
}

std::vector<uint8_t> BuildHunterUpload(const std::string& uploadUrl, bool includeContentLength,
                                       const char* contentLength) {
    MsgWriter writer;
    writer.Map(2);
    writer.Key("UploadUrl");
    writer.Str(uploadUrl);
    writer.Key("SignedHeaders");
    writer.Array(includeContentLength ? 2 : 1);
    writer.Map(2);
    writer.Key("HeaderKey");
    writer.Str("Host");
    writer.Key("HeaderValues");
    writer.Array(1);
    writer.Str("api.obt.wilds.monsterhunter.com");
    if (includeContentLength) {
        writer.Map(2);
        writer.Key("HeaderKey");
        writer.Str("Content-Length");
        writer.Key("HeaderValues");
        writer.Array(1);
        writer.Str(contentLength);
    }
    return writer.data;
}

struct LocalResponse {
    DWORD status = 200;
    std::vector<uint8_t> body;
    std::wstring contentType = L"application/json; charset=utf-8";
    std::wstring nonce;
    bool webSocketUpgrade = false;
};

bool TryPrepareLocalResponse(HINTERNET request, std::string& reason) {
    std::wstring hostWide;
    std::wstring pathWide;
    std::wstring methodWide;
    std::string requestHeaders;
    std::vector<uint8_t> requestBody;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpRequests.find(request);
        if (found == g_httpRequests.end()) {
            return false;
        }
        hostWide = found->second.host;
        pathWide = found->second.path;
        methodWide = found->second.method;
        requestHeaders = found->second.requestHeaders;
        requestBody = found->second.requestBody;
    }
    const std::string host = LowerAsciiCopy(WideToUtf8(hostWide));
    const std::string pathFullOriginal = WideToUtf8(pathWide);
    const std::string path = LowerAsciiCopy(pathFullOriginal);
    const std::string pathBase = StripQueryCopy(path);
    const std::string methodUpper = UpperAsciiCopy(WideToUtf8(methodWide));
    const std::string lookupHost =
        host.rfind("127.", 0) == 0 ? std::string("127.0.0.10") : host;
    const EmbeddedRoute* embedded =
        FindEmbeddedRoute(lookupHost, methodUpper, pathFullOriginal);

    const bool isHjm = host == "hjm.rebe.capcom.com";
    const bool isMtm = host == "mtm.rebe.capcom.com";
    const bool isApi = host == "api.obt.wilds.monsterhunter.com";
    const bool isPubsub = host == "pubsub.googleapis.com";
    const bool isPlayfab = host == "40912.playfabapi.com";
    const bool isLoopback = host.rfind("127.", 0) == 0 || host == "localhost";
    const bool isWebSocketPath = pathBase == "/ws";

    LocalResponse response;
    bool matched = false;
    auto useJsonAsset = [&](const char* asset, const char* label, bool replaceApp) {
        response.body = replaceApp ? ReadAssetWithAppName(asset, "EAR-B-WW", "EAR-BX-WW")
                                   : ReadAssetBytes(asset);
        if (response.body.empty()) {
            return false;
        }
        response.contentType = L"application/json; charset=utf-8";
        reason = label;
        matched = true;
        return true;
    };
    auto useBytes = [&](std::vector<uint8_t> body, const char* contentTypeText, const char* label,
                        bool withNonce) {
        response.body = std::move(body);
        response.contentType = Utf8ToWide(contentTypeText);
        if (withNonce) {
            response.nonce = Utf8ToWide(kFakeNonce);
        }
        reason = label;
        matched = true;
    };
    auto useEmbedded = [&]() -> bool {
        if (!embedded) {
            return false;
        }
        response.status = embedded->status;
        response.body.assign(embedded->body, embedded->body + embedded->bodyLength);
        response.contentType = Utf8ToWide(embedded->contentType);
        reason = std::string("embedded:") + embedded->host + " " + embedded->path;
        matched = true;
        return true;
    };

    const std::string systemSuffix = "system.json";
    if (isWebSocketPath) {
        response.status = 101;
        response.contentType.clear();
        response.webSocketUpgrade = true;
        reason = "notify-ws-upgrade";
        matched = true;
    } else if (pathBase.rfind("/systems/", 0) == 0 && pathBase.size() >= systemSuffix.size() &&
        pathBase.compare(pathBase.size() - systemSuffix.size(), systemSuffix.size(),
                         systemSuffix) == 0) {
        if (!useEmbedded()) {
            response.body.assign(kFakeSystemJson, kFakeSystemJson + sizeof(kFakeSystemJson) - 1);
            response.contentType = L"application/json; charset=utf-8";
            reason = "system.json";
            matched = true;
        }
        PatchSystemJsonBody(response.body);
    } else if (pathBase.rfind("/v1/steam-steam/sign/", 0) == 0) {
        if (!useEmbedded()) {
            response.body = BuildFakeSignJson();
            response.contentType = L"application/json; charset=utf-8";
            reason = "steam-sign";
            matched = true;
        }
    } else if ((isMtm || isHjm || isLoopback) &&
               pathBase.rfind("/v1/consent/documents/", 0) == 0) {
        if (!useEmbedded()) {
            const bool english = path.find("/en/") != std::string::npos;
            const char* language = english ? "en" : "zh-hans";
            const char* docName = english ? "en.json" : "zh-hans.json";
            std::string body =
                std::string("{\"language\":\"") + language +
                "\",\"title_name\":\"Monster Hunter Wilds: Ascendance Beta test\",\"documents\":[{"
                "\"consent_type\":\"analysis\",\"consent_version\":1,\"content_url\":"
                "\"https://hjm.rebe.capcom.com/consents/EAR-BX-WW/analysis/1/" +
                docName + "\",\"required\":true}],\"parent_documents\":[]}";
            response.body.assign(body.begin(), body.end());
            response.contentType = L"application/json; charset=utf-8";
            reason = "consent-documents";
            matched = true;
        }
    } else if ((isMtm || isHjm || isLoopback) &&
               pathBase.rfind("/v1/consent/restrictions/", 0) == 0) {
        if (!useEmbedded()) {
            useJsonAsset("restrictions.json", "consent-restrictions", false);
        }
    } else if ((isMtm || isHjm || isLoopback) &&
               pathBase.rfind("/v1/consent/countries/", 0) == 0) {
        if (!useEmbedded()) {
            useJsonAsset("countries.json", "consent-countries", false);
        }
    } else if ((isMtm || isHjm || isLoopback) &&
               pathBase.rfind("/v1/token/refresh/", 0) == 0) {
        if (!useEmbedded()) {
            useJsonAsset("refresh.json", "token-refresh", false);
        }
    } else if ((isMtm || isHjm || isPubsub || isLoopback) &&
               pathBase.rfind("/v1/projects/", 0) == 0) {
        if (!useEmbedded()) {
            useJsonAsset("projects.json", "telemetry-projects", false);
        }
    } else if ((isHjm || isLoopback) && pathBase.rfind("/consents/", 0) == 0) {
        if (!useEmbedded()) {
            const size_t slash = path.find_last_of('/');
            const std::string filename = slash == std::string::npos ? path : path.substr(slash + 1);
            if (filename == "zh-hans.json") {
                useJsonAsset("zh-hans.json", "consent-zh", true);
            } else if (filename == "en.json") {
                useJsonAsset("en.json", "consent-en", true);
            }
            if (!matched) {
                useBytes(std::vector<uint8_t>{'{', '}'}, "application/json", "consent-fallback",
                         false);
            }
        }
    } else if (isPlayfab) {
        if (!useEmbedded()) {
            if (pathBase.rfind("/multiplayerserver/", 0) == 0) {
                useJsonAsset("list_party_qos_servers.json", "playfab-qos", false);
            }
            if (!matched) {
                useBytes(std::vector<uint8_t>{'{', '}'}, "application/json",
                         "playfab-fallback", false);
            }
        }
    } else if (isApi || isLoopback) {
        if (pathBase == "/auth/login") {
            if (useEmbedded()) {
                response.nonce = Utf8ToWide(kFakeNonce);
            } else {
                useBytes(BuildAuthLogin(), "application/msgpack", "auth-login", true);
            }
        } else if (pathBase == "/auth/ticket") {
            if (!useEmbedded()) {
                useBytes(BuildAuthTicket(), "application/msgpack", "auth-ticket", true);
            }
        } else if (pathBase == "/delivery_data/get") {
            if (!useEmbedded()) {
                useBytes(BuildDeliveryData(), "application/msgpack", "delivery-data", true);
            }
        } else if (pathBase == "/hunter/sync") {
            useBytes(BuildHunterSync(requestBody), "application/msgpack", "hunter-sync",
                     true);
        } else if (pathBase == "/hunter/character_creation/upload" ||
                   pathBase == "/hunter/profile/update") {
            if (useEmbedded()) {
                ReplaceActiveHunterIdInBody(response.body);
            } else if (pathBase == "/hunter/character_creation/upload") {
                const std::string url = std::string("https://api.obt.wilds.monsterhunter.com/"
                                                    "character-creation/b9/") +
                                        kFakeUserId;
                useBytes(BuildHunterUpload(url, true, "3"), "application/msgpack",
                         "hunter-character-upload", true);
            } else {
                std::string hunterId;
                {
                    std::lock_guard<std::mutex> lock(g_identityMutex);
                    hunterId = g_activeHunterId.empty() ? kFakeHunterId : g_activeHunterId;
                }
                const std::string url =
                    std::string("https://api.obt.wilds.monsterhunter.com/hunter-profile/dd/") +
                    hunterId;
                useBytes(BuildHunterUpload(url, true, "14113"), "application/msgpack",
                         "hunter-profile-update", true);
            }
        } else if (pathBase == "/lobby/auto_join" || pathBase == "/lobby/join" ||
                   pathBase == "/lobby/private/create" || pathBase == "/lobby/friend/jump") {
            if (useEmbedded()) {
                ReplaceActiveHunterIdInBody(response.body);
            } else {
                useBytes(BuildLobbySession(), "application/msgpack", "lobby-session", true);
            }
        } else if (pathBase == "/lobby/circle/join") {
            if (!useEmbedded()) {
                useBytes(BuildLobbyCircleJoin(), "application/msgpack", "lobby-circle-join",
                         true);
            }
        } else if (pathBase == "/quest/session/start" || pathBase == "/quest/session/join") {
            if (!useEmbedded()) {
                useBytes(BuildQuestSessionStart(), "application/msgpack", "quest-session", true);
            }
        } else if (pathBase.rfind("/character-creation/", 0) == 0 ||
                   pathBase.rfind("/hunter-profile/", 0) == 0) {
            if (!useEmbedded()) {
                useBytes({}, "application/octet-stream", "upload-put", true);
            }
        } else if (!useEmbedded()) {
            useBytes(std::vector<uint8_t>{0x80}, "application/msgpack", "api-fallback", false);
        }
    } else if (useEmbedded()) {
    } else {
        useBytes(std::vector<uint8_t>{0x80}, "application/msgpack", "local-fallback", false);
    }
    if (!matched) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpRequests.find(request);
        if (found == g_httpRequests.end()) {
            return false;
        }
        HttpRequestTrace& trace = found->second;
        trace.localResponse = true;
        trace.statusCode = response.status;
        trace.contentType = response.contentType;
        trace.nonce = response.nonce;
        trace.deliveredBody = std::move(response.body);
        trace.deliveredOffset = 0;
        trace.useDeliveredBody = true;
        trace.localWebSocket = response.webSocketUpgrade;
        if (trace.localWebSocket) {
            const std::string upgrade =
                FindHttpHeaderValue(requestHeaders, "upgrade");
            const std::string protocol =
                FirstCsvItem(FindHttpHeaderValue(requestHeaders, "sec-websocket-protocol"));
            const std::string extensions =
                FirstCsvItem(FindHttpHeaderValue(requestHeaders, "sec-websocket-extensions"));
            const std::string key =
                FindHttpHeaderValue(requestHeaders, "sec-websocket-key");
            trace.webSocketProtocol = Utf8ToWide(protocol.c_str());
            trace.webSocketExtensions = Utf8ToWide(extensions.c_str());
            trace.webSocketAccept = ComputeWebSocketAccept(key);
            LogLine("NET ws handshake upgrade='%s' protocol='%s' extensions='%s' hasKey=%d\n",
                    upgrade.c_str(), protocol.c_str(), extensions.c_str(),
                    key.empty() ? 0 : 1);
        }
    }
    return true;
}

std::string NarrowBestEffort(const wchar_t* text, int length = -1) {
    if (!text) {
        return std::string();
    }
    std::wstring value;
    if (length < 0) {
        value = text;
    } else {
        value.assign(text, static_cast<size_t>(length));
    }
    return WideToUtf8(value);
}

using WinHttpOpenFn = HINTERNET(WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
using WinHttpConnectFn = HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
using WinHttpOpenRequestFn =
    HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
using WinHttpSendRequestFn =
    BOOL(WINAPI*)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
using WinHttpReceiveResponseFn = BOOL(WINAPI*)(HINTERNET, LPVOID);
using WinHttpQueryDataAvailableFn = BOOL(WINAPI*)(HINTERNET, LPDWORD);
using WinHttpReadDataFn = BOOL(WINAPI*)(HINTERNET, LPVOID, DWORD, LPDWORD);
using WinHttpQueryHeadersFn = BOOL(WINAPI*)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
using WinHttpSetOptionFn = BOOL(WINAPI*)(HINTERNET, DWORD, LPVOID, DWORD);
using WinHttpAddRequestHeadersFn = BOOL(WINAPI*)(HINTERNET, LPCWSTR, DWORD, DWORD);
using WinHttpSetStatusCallbackFn =
    WINHTTP_STATUS_CALLBACK(WINAPI*)(HINTERNET, WINHTTP_STATUS_CALLBACK, DWORD, DWORD_PTR);
using WinHttpSetTimeoutsFn = BOOL(WINAPI*)(HINTERNET, int, int, int, int);
using WinHttpCloseHandleFn = BOOL(WINAPI*)(HINTERNET);
using WinHttpCrackUrlFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPURL_COMPONENTS);
using WinHttpWebSocketCompleteUpgradeFn = HINTERNET(WINAPI*)(HINTERNET, DWORD_PTR);
using WinHttpWebSocketSendFn = DWORD(WINAPI*)(HINTERNET, WINHTTP_WEB_SOCKET_BUFFER_TYPE, PVOID,
                                              DWORD);
using WinHttpWebSocketReceiveFn =
    DWORD(WINAPI*)(HINTERNET, PVOID, DWORD, DWORD*, WINHTTP_WEB_SOCKET_BUFFER_TYPE*);
using WinHttpWebSocketCloseFn = DWORD(WINAPI*)(HINTERNET, USHORT, PVOID, DWORD);
using WinHttpWebSocketQueryCloseStatusFn = DWORD(WINAPI*)(HINTERNET, USHORT*, PVOID, DWORD, DWORD*);
using GetAddrInfoHookFn = int(__stdcall*)(const char*, const char*, const void*, void**);

WinHttpOpenFn g_origWinHttpOpen = nullptr;
WinHttpConnectFn g_origWinHttpConnect = nullptr;
WinHttpOpenRequestFn g_origWinHttpOpenRequest = nullptr;
WinHttpSendRequestFn g_origWinHttpSendRequest = nullptr;
WinHttpReceiveResponseFn g_origWinHttpReceiveResponse = nullptr;
WinHttpQueryDataAvailableFn g_origWinHttpQueryDataAvailable = nullptr;
WinHttpReadDataFn g_origWinHttpReadData = nullptr;
WinHttpQueryHeadersFn g_origWinHttpQueryHeaders = nullptr;
WinHttpSetOptionFn g_origWinHttpSetOption = nullptr;
WinHttpAddRequestHeadersFn g_origWinHttpAddRequestHeaders = nullptr;
WinHttpSetStatusCallbackFn g_origWinHttpSetStatusCallback = nullptr;
WinHttpSetTimeoutsFn g_origWinHttpSetTimeouts = nullptr;
WinHttpCloseHandleFn g_origWinHttpCloseHandle = nullptr;
WinHttpCrackUrlFn g_origWinHttpCrackUrl = nullptr;
WinHttpWebSocketCompleteUpgradeFn g_origWinHttpWebSocketCompleteUpgrade = nullptr;
WinHttpWebSocketSendFn g_origWinHttpWebSocketSend = nullptr;
WinHttpWebSocketReceiveFn g_origWinHttpWebSocketReceive = nullptr;
WinHttpWebSocketCloseFn g_origWinHttpWebSocketClose = nullptr;
WinHttpWebSocketQueryCloseStatusFn g_origWinHttpWebSocketQueryCloseStatus = nullptr;
GetAddrInfoHookFn g_origGetAddrInfo = nullptr;

bool IsHexAt(const std::string& text, size_t pos, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const unsigned char c = static_cast<unsigned char>(text[pos + i]);
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        if (!hex) {
            return false;
        }
    }
    return true;
}

bool IsUuidAt(const std::string& text, size_t pos) {
    return pos + 36 <= text.size() && IsHexAt(text, pos, 8) && text[pos + 8] == '-' &&
           IsHexAt(text, pos + 9, 4) && text[pos + 13] == '-' &&
           IsHexAt(text, pos + 14, 4) && text[pos + 18] == '-' &&
           IsHexAt(text, pos + 19, 4) && text[pos + 23] == '-' &&
           IsHexAt(text, pos + 24, 12);
}

std::string RedactLogLabel(std::string label) {
    const size_t queryPos = label.find('?');
    if (queryPos != std::string::npos) {
        label.resize(queryPos);
    }
    for (size_t i = 0; i + 36 <= label.size();) {
        if (IsUuidAt(label, i)) {
            label.replace(i, 36, "<id>");
            i += 4;
        } else {
            ++i;
        }
    }
    if (label.size() > 160) {
        label.resize(160);
        label += "...";
    }
    return label;
}

std::string RequestLabelLocked(void* request) {
    auto found = g_httpRequests.find(request);
    if (found == g_httpRequests.end()) {
        return std::string("?");
    }
    std::string label = WideToUtf8(found->second.host) + ":" +
                        std::to_string(found->second.port) +
                        WideToUtf8(found->second.path);
    return RedactLogLabel(std::move(label));
}

bool PathEqualsNoQuery(const std::wstring& path, const wchar_t* expected) {
    const size_t queryPos = path.find(L'?');
    const size_t length = queryPos == std::wstring::npos ? path.size() : queryPos;
    const size_t expectedLength = wcslen(expected);
    return length == expectedLength && _wcsnicmp(path.c_str(), expected, length) == 0;
}

HINTERNET WINAPI HookWinHttpOpen(LPCWSTR agent, DWORD accessType, LPCWSTR proxy,
                                 LPCWSTR proxyBypass, DWORD flags) {
    HINTERNET handle =
        g_origWinHttpOpen ? g_origWinHttpOpen(agent, accessType, proxy, proxyBypass, flags)
                          : nullptr;
    const DWORD error = handle ? 0 : GetLastError();
    LogLine("NET WinHttpOpen access=%lu flags=0x%lx -> %p err=%lu\n", accessType, flags, handle,
            error);
    if (handle) {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        g_asyncHandles[handle] = (flags & WINHTTP_FLAG_ASYNC) != 0;
    }
    return handle;
}

HINTERNET WINAPI HookWinHttpConnect(HINTERNET session, LPCWSTR serverName,
                                    INTERNET_PORT serverPort, DWORD reserved) {
    HINTERNET handle = g_origWinHttpConnect
                           ? g_origWinHttpConnect(session, serverName, serverPort, reserved)
                           : nullptr;
    const DWORD error = handle ? 0 : GetLastError();
    LogLine("NET WinHttpConnect host='%s' port=%u -> %p err=%lu\n",
            WideToUtf8(serverName ? serverName : L"").c_str(),
            static_cast<unsigned>(serverPort), handle, error);
    if (handle) {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        g_httpConnections[handle] = std::make_pair(serverName ? serverName : L"",
                                                   static_cast<uint16_t>(serverPort));
        g_handleParents[handle] = session;
        g_asyncHandles[handle] = IsAsyncHandleLocked(session);
    }
    return handle;
}

HINTERNET WINAPI HookWinHttpOpenRequest(HINTERNET connectHandle, LPCWSTR verb,
                                        LPCWSTR objectName, LPCWSTR version, LPCWSTR referrer,
                                        LPCWSTR* acceptTypes, DWORD flags) {
    HINTERNET handle = g_origWinHttpOpenRequest
                           ? g_origWinHttpOpenRequest(connectHandle, verb, objectName, version,
                                                      referrer, acceptTypes, flags)
                           : nullptr;
    const DWORD error = handle ? 0 : GetLastError();
    std::wstring host;
    uint16_t port = 0;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpConnections.find(connectHandle);
        if (found != g_httpConnections.end()) {
            host = found->second.first;
            port = found->second.second;
        }
    }
    const std::string safePath =
        RedactLogLabel(WideToUtf8(objectName ? objectName : L"/"));
    LogLine("NET WinHttpOpenRequest %s %s:%u%s flags=0x%lx -> %p err=%lu\n",
            WideToUtf8(verb ? verb : L"GET").c_str(), WideToUtf8(host).c_str(),
            static_cast<unsigned>(port), safePath.c_str(), flags, handle, error);
    if (handle) {
        HttpRequestTrace trace;
        trace.host = host;
        trace.port = port;
        trace.method = verb ? verb : L"GET";
        trace.path = objectName ? objectName : L"/";
        std::lock_guard<std::mutex> lock(g_httpMutex);
        g_httpRequests[handle] = std::move(trace);
        g_handleParents[handle] = connectHandle;
        g_httpRequests[handle].asyncSession = IsAsyncHandleLocked(connectHandle);
        g_asyncHandles[handle] = g_httpRequests[handle].asyncSession;
        g_httpRequests[handle].contextValue = LookupHandleContextLocked(handle);
        RefreshTraceCallbackLocked(handle, g_httpRequests[handle]);
    }
    return handle;
}

BOOL WINAPI HookWinHttpSendRequest(HINTERNET request, LPCWSTR headers, DWORD headersLength,
                                   LPVOID optional, DWORD optionalLength, DWORD totalLength,
                                   DWORD_PTR context) {
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpRequests.find(request);
        if (found != g_httpRequests.end()) {
            HttpRequestTrace& trace = found->second;
            if (PathEqualsNoQuery(trace.path, L"/ws") && headers) {
                const int length = headersLength == static_cast<DWORD>(-1)
                                       ? -1
                                       : static_cast<int>(headersLength);
                const std::string headersText = NarrowBestEffort(headers, length);
                if (!headersText.empty()) {
                    if (!trace.requestHeaders.empty() && trace.requestHeaders.back() != '\n') {
                        trace.requestHeaders += "\r\n";
                    }
                    trace.requestHeaders += headersText;
                    if (trace.requestHeaders.size() > 8192) {
                        trace.requestHeaders.resize(8192);
                    }
                }
            }
            trace.requestBody.clear();
            if (context != 0) {
                trace.contextValue = static_cast<DWORD_PTR>(context);
                g_handleContexts[request] = static_cast<DWORD_PTR>(context);
            }
            if (PathEqualsNoQuery(trace.path, L"/hunter/sync") && optional &&
                optionalLength > 0 && optionalLength <= 65536) {
                const auto* begin = static_cast<const uint8_t*>(optional);
                trace.requestBody.assign(begin, begin + optionalLength);
            }
        }
    }
    std::string localReason;
    if (TryPrepareLocalResponse(request, localReason)) {
        std::string label;
        WINHTTP_STATUS_CALLBACK callback = nullptr;
        DWORD_PTR callbackContext = 0;
        DWORD callbackFlags = 0;
        {
            std::lock_guard<std::mutex> lock(g_httpMutex);
            label = RequestLabelLocked(request);
            auto found = g_httpRequests.find(request);
            if (found != g_httpRequests.end()) {
                callback = found->second.statusCallback;
                callbackContext = found->second.contextValue;
                callbackFlags = found->second.statusFlags;
            }
        }
        LogLine("NET SendRequest %s bodyLen=%lu totalLen=%lu -> ok=1 (%s)\n", label.c_str(),
                static_cast<unsigned long>(optionalLength),
                static_cast<unsigned long>(totalLength), localReason.c_str());
        QueueHttpCallback(request, callback, callbackContext, callbackFlags,
                          WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, nullptr, 0);
        return TRUE;
    }
    BOOL ok = g_origWinHttpSendRequest
                  ? g_origWinHttpSendRequest(request, headers, headersLength, optional,
                                             optionalLength, totalLength, context)
                  : FALSE;
    const DWORD error = ok ? 0 : GetLastError();
    std::string label;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        label = RequestLabelLocked(request);
    }
    LogLine("NET SendRequest %s -> ok=%d err=%lu\n", label.c_str(), ok ? 1 : 0, error);
    return ok;
}

BOOL WINAPI HookWinHttpReceiveResponse(HINTERNET request, LPVOID reserved) {
    {
        bool isLocal = false;
        std::string label;
        DWORD statusCode = 0;
        WINHTTP_STATUS_CALLBACK callback = nullptr;
        DWORD_PTR callbackContext = 0;
        DWORD callbackFlags = 0;
        {
            std::lock_guard<std::mutex> lock(g_httpMutex);
            auto found = g_httpRequests.find(request);
            if (found != g_httpRequests.end() && found->second.localResponse) {
                isLocal = true;
                label = RequestLabelLocked(request);
                statusCode = found->second.statusCode;
                callback = found->second.statusCallback;
                callbackContext = found->second.contextValue;
                callbackFlags = found->second.statusFlags;
            }
        }
        if (isLocal) {
            LogLine("NET ReceiveResponse %s -> ok=1 status=%lu (local)\n", label.c_str(),
                    static_cast<unsigned long>(statusCode));
            QueueHttpCallback(request, callback, callbackContext, callbackFlags,
                              WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, nullptr, 0);
            return TRUE;
        }
    }
    BOOL ok = g_origWinHttpReceiveResponse ? g_origWinHttpReceiveResponse(request, reserved)
                                            : FALSE;
    const DWORD error = ok ? 0 : GetLastError();
    DWORD statusCode = 0;
    if (ok && g_origWinHttpQueryHeaders) {
        DWORD size = sizeof(statusCode);
        g_origWinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &size,
                                  WINHTTP_NO_HEADER_INDEX);
    }
    std::string label;
    bool isSystemJson = false;
    bool alreadyPrepared = false;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        label = RequestLabelLocked(request);
        auto found = g_httpRequests.find(request);
        if (found != g_httpRequests.end()) {
            found->second.statusCode = statusCode;
            std::string lowerPath = WideToUtf8(found->second.path);
            std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const std::string suffix = "system.json";
            isSystemJson =
                lowerPath.size() >= suffix.size() &&
                lowerPath.compare(lowerPath.size() - suffix.size(), suffix.size(), suffix) == 0;
            alreadyPrepared = found->second.useDeliveredBody;
        }
    }
    LogLine("NET ReceiveResponse %s -> ok=%d status=%lu err=%lu\n", label.c_str(), ok ? 1 : 0,
            static_cast<unsigned long>(statusCode), error);
    if (ok && statusCode == 200 && isSystemJson && !alreadyPrepared &&
        g_origWinHttpQueryDataAvailable && g_origWinHttpReadData) {
        std::vector<uint8_t> body;
        bool readOk = true;
        for (;;) {
            DWORD available = 0;
            if (!g_origWinHttpQueryDataAvailable(request, &available)) {
                readOk = false;
                break;
            }
            if (available == 0) {
                break;
            }
            std::vector<uint8_t> chunk(available);
            DWORD got = 0;
            if (!g_origWinHttpReadData(request, chunk.data(), available, &got)) {
                readOk = false;
                break;
            }
            if (got == 0) {
                break;
            }
            body.insert(body.end(), chunk.begin(), chunk.begin() + got);
        }
        if (readOk && !body.empty()) {
            std::vector<uint8_t> deliveryCopy = body;
            const bool patched = PatchSystemJsonBody(deliveryCopy);
            if (!patched) {
                LogLine("NET system.json patch skipped; serving original body\n");
                deliveryCopy = body;
            }
            {
                std::lock_guard<std::mutex> lock(g_httpMutex);
                auto found = g_httpRequests.find(request);
                if (found != g_httpRequests.end()) {
                    found->second.deliveredBody = std::move(deliveryCopy);
                    found->second.deliveredOffset = 0;
                    found->second.useDeliveredBody = true;
                }
            }
            LogLine("NET buffered system.json len=%zu patched=%d\n", body.size(), patched ? 1 : 0);
        } else {
            LogLine("NET failed to buffer system.json body readOk=%d size=%zu\n", readOk ? 1 : 0,
                    body.size());
        }
    }
    return ok;
}

BOOL WINAPI HookWinHttpQueryDataAvailable(HINTERNET request, LPDWORD bytesAvailable) {
    {
        bool isLocal = false;
        size_t remaining = 0;
        std::string label;
        bool shouldLog = false;
        WINHTTP_STATUS_CALLBACK callback = nullptr;
        DWORD_PTR callbackContext = 0;
        DWORD callbackFlags = 0;
        {
            std::lock_guard<std::mutex> lock(g_httpMutex);
            auto found = g_httpRequests.find(request);
            if (found != g_httpRequests.end() && found->second.useDeliveredBody) {
                isLocal = true;
                remaining = found->second.deliveredBody.size() - found->second.deliveredOffset;
                if (bytesAvailable) {
                    *bytesAvailable = static_cast<DWORD>(remaining);
                }
                label = RequestLabelLocked(request);
                shouldLog = ++found->second.queryDataCalls <= 12;
                callback = found->second.statusCallback;
                callbackContext = found->second.contextValue;
                callbackFlags = found->second.statusFlags;
            }
        }
        if (isLocal) {
            if (shouldLog) {
                LogLine("NET QueryDataAvailable %s avail=%zu -> ok=1 (local)\n", label.c_str(),
                        remaining);
            }
            const DWORD available = static_cast<DWORD>(remaining);
            QueueHttpCallback(request, callback, callbackContext, callbackFlags,
                              WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, &available,
                              static_cast<DWORD>(sizeof(available)));
            return TRUE;
        }
    }
    BOOL ok = g_origWinHttpQueryDataAvailable
                  ? g_origWinHttpQueryDataAvailable(request, bytesAvailable)
                  : FALSE;
    const DWORD error = ok ? 0 : GetLastError();
    const DWORD available = (ok && bytesAvailable) ? *bytesAvailable : 0;
    std::string label;
    bool shouldLog = true;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        label = RequestLabelLocked(request);
        auto found = g_httpRequests.find(request);
        if (found != g_httpRequests.end()) {
            ++found->second.queryDataCalls;
            shouldLog = found->second.queryDataCalls <= 12;
        }
    }
    if (shouldLog) {
        LogLine("NET QueryDataAvailable %s avail=%lu -> ok=%d err=%lu\n", label.c_str(),
                static_cast<unsigned long>(available), ok ? 1 : 0, error);
    }
    return ok;
}

BOOL WINAPI HookWinHttpReadData(HINTERNET request, LPVOID buffer, DWORD bytesToRead,
                                LPDWORD bytesRead) {
    bool servedLocal = false;
    DWORD copySize = 0;
    std::string localLabel;
    WINHTTP_STATUS_CALLBACK callback = nullptr;
    DWORD_PTR callbackContext = 0;
    DWORD callbackFlags = 0;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpRequests.find(request);
        if (found != g_httpRequests.end() && found->second.useDeliveredBody) {
            HttpRequestTrace& trace = found->second;
            servedLocal = true;
            const size_t remaining = trace.deliveredBody.size() - trace.deliveredOffset;
            copySize =
                static_cast<DWORD>(std::min<size_t>(remaining, static_cast<size_t>(bytesToRead)));
            if (copySize > 0 && buffer) {
                std::memcpy(buffer, trace.deliveredBody.data() + trace.deliveredOffset, copySize);
                trace.deliveredOffset += copySize;
            } else {
                copySize = 0;
            }
            if (bytesRead) {
                *bytesRead = copySize;
            }
            localLabel = RequestLabelLocked(request);
            if (++trace.readCalls <= 16) {
                LogLine("NET ReadData %s status=%lu got=%lu (local)\n", localLabel.c_str(),
                        static_cast<unsigned long>(trace.statusCode),
                        static_cast<unsigned long>(copySize));
            }
            callback = trace.statusCallback;
            callbackContext = trace.contextValue;
            callbackFlags = trace.statusFlags;
        }
    }
    if (servedLocal) {
        if (copySize > 0 && buffer) {
            QueueHttpCallback(request, callback, callbackContext, callbackFlags,
                              WINHTTP_CALLBACK_STATUS_READ_COMPLETE, buffer, copySize);
        } else {
            QueueHttpCallback(request, callback, callbackContext, callbackFlags,
                              WINHTTP_CALLBACK_STATUS_READ_COMPLETE, nullptr, 0);
        }
        return TRUE;
    }
    BOOL ok =
        g_origWinHttpReadData ? g_origWinHttpReadData(request, buffer, bytesToRead, bytesRead)
                              : FALSE;
    const DWORD error = ok ? 0 : GetLastError();
    const DWORD got = (ok && bytesRead) ? *bytesRead : 0;
    std::string label;
    DWORD statusCode = 0;
    bool shouldLog = true;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        label = RequestLabelLocked(request);
        auto found = g_httpRequests.find(request);
        if (found != g_httpRequests.end()) {
            HttpRequestTrace& trace = found->second;
            shouldLog = ++trace.readCalls <= 16;
            statusCode = trace.statusCode;
        }
    }
    if (shouldLog && (got > 0 || !ok)) {
        LogLine("NET ReadData %s status=%lu got=%lu err=%lu\n",
                label.c_str(), static_cast<unsigned long>(statusCode),
                static_cast<unsigned long>(got), error);
    }
    return ok;
}

BOOL WINAPI HookWinHttpQueryHeaders(HINTERNET request, DWORD infoLevel, LPCWSTR name,
                                    LPVOID buffer, LPDWORD bufferLength, LPDWORD index) {
    auto makeHttpDate = []() -> std::wstring {
        static const wchar_t* kWeekdays[] = {L"Sun", L"Mon", L"Tue", L"Wed",
                                             L"Thu", L"Fri", L"Sat"};
        static const wchar_t* kMonths[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                           L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
        SYSTEMTIME st{};
        GetSystemTime(&st);
        const int weekday =
            (st.wDayOfWeek >= 0 && st.wDayOfWeek < 7) ? st.wDayOfWeek : 0;
        const int month = (st.wMonth >= 1 && st.wMonth <= 12) ? st.wMonth - 1 : 0;
        wchar_t text[64]{};
        swprintf_s(text, L"%s, %02u %s %04u %02u:%02u:%02u GMT", kWeekdays[weekday],
                   static_cast<unsigned>(st.wDay), kMonths[month],
                   static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wHour),
                   static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond));
        return text;
    };
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpRequests.find(request);
        if (found != g_httpRequests.end() && found->second.localResponse) {
            HttpRequestTrace& trace = found->second;
            ++trace.headerQueryLogs;
            const bool logQuery = trace.headerQueryLogs <= 4;
            if (logQuery) {
                LogLine("NET QueryHeaders %s level=0x%lx name='%s' idx=%p idxVal=%ld\n",
                        RequestLabelLocked(request).c_str(), static_cast<unsigned long>(infoLevel),
                        name ? WideToUtf8(name).c_str() : "", index,
                        index ? static_cast<long>(*index) : -1L);
            }
            const DWORD query = infoLevel & 0xFFFFu;
            const bool asNumber = (infoLevel & WINHTTP_QUERY_FLAG_NUMBER) != 0;
            const std::wstring wsAccept =
                trace.webSocketAccept.empty() ? L"s3pPLMBiTxaQ9kYGzzhZRbK+xOo="
                                              : trace.webSocketAccept;
            if (asNumber) {
                DWORD value = 0;
                if (query == WINHTTP_QUERY_STATUS_CODE) {
                    value = trace.statusCode;
                } else if (query == WINHTTP_QUERY_CONTENT_LENGTH) {
                    value = static_cast<DWORD>(trace.deliveredBody.size());
                } else {
                    SetLastError(ERROR_WINHTTP_HEADER_NOT_FOUND);
                    return FALSE;
                }
                if (bufferLength) {
                    const DWORD capacity = *bufferLength;
                    *bufferLength = sizeof(DWORD);
                    if (!buffer || capacity < sizeof(DWORD)) {
                        SetLastError(ERROR_INSUFFICIENT_BUFFER);
                        return FALSE;
                    }
                    std::memcpy(buffer, &value, sizeof(DWORD));
                    return TRUE;
                }
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            std::wstring text;
            if (query == WINHTTP_QUERY_STATUS_CODE) {
                text = std::to_wstring(trace.statusCode);
            } else if (query == WINHTTP_QUERY_STATUS_TEXT) {
                text = trace.statusCode == 101 ? L"Switching Protocols" : L"OK";
            } else if (query == WINHTTP_QUERY_VERSION) {
                text = L"HTTP/1.1";
            } else if (query == WINHTTP_QUERY_CONTENT_LENGTH) {
                text = std::to_wstring(trace.deliveredBody.size());
            } else if (query == WINHTTP_QUERY_CONTENT_TYPE) {
                text = trace.contentType;
            } else if (query == WINHTTP_QUERY_DATE) {
                text = makeHttpDate();
            } else if (query == WINHTTP_QUERY_UPGRADE && trace.localWebSocket) {
                text = L"websocket";
            } else if (query == WINHTTP_QUERY_CONNECTION && trace.localWebSocket) {
                text = L"Upgrade";
            } else if (query == WINHTTP_QUERY_SET_COOKIE) {
                SetLastError(ERROR_WINHTTP_HEADER_NOT_FOUND);
                return FALSE;
            } else if (query == WINHTTP_QUERY_CUSTOM && name) {
                if (_wcsicmp(name, L"x-session-nonce") == 0) {
                    text = trace.nonce;
                } else if (_wcsicmp(name, L"content-type") == 0) {
                    text = trace.contentType;
                } else if (_wcsicmp(name, L"content-length") == 0) {
                    text = std::to_wstring(trace.deliveredBody.size());
                } else if (_wcsicmp(name, L"date") == 0) {
                    text = makeHttpDate();
                } else if (_wcsicmp(name, L"upgrade") == 0 && trace.localWebSocket) {
                    text = L"websocket";
                } else if (_wcsicmp(name, L"connection") == 0 && trace.localWebSocket) {
                    text = L"Upgrade";
                } else if (_wcsicmp(name, L"sec-websocket-accept") == 0 &&
                           trace.localWebSocket) {
                    text = wsAccept;
                } else if (_wcsicmp(name, L"sec-websocket-protocol") == 0 &&
                           trace.localWebSocket && !trace.webSocketProtocol.empty()) {
                    text = trace.webSocketProtocol;
                } else if (_wcsicmp(name, L"sec-websocket-extensions") == 0 &&
                           trace.localWebSocket && !trace.webSocketExtensions.empty()) {
                    text = trace.webSocketExtensions;
                } else {
                    SetLastError(ERROR_WINHTTP_HEADER_NOT_FOUND);
                    return FALSE;
                }
            } else if (query == WINHTTP_QUERY_RAW_HEADERS_CRLF) {
                if (trace.localWebSocket) {
                    text = L"HTTP/1.1 101 Switching Protocols\r\nDate: " + makeHttpDate() +
                           L"\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           L"Sec-WebSocket-Accept: " + wsAccept + L"\r\n";
                    if (!trace.webSocketProtocol.empty()) {
                        text += L"Sec-WebSocket-Protocol: " + trace.webSocketProtocol +
                                L"\r\n";
                    }
                    if (!trace.webSocketExtensions.empty()) {
                        text += L"Sec-WebSocket-Extensions: " +
                                trace.webSocketExtensions + L"\r\n";
                    }
                    text += L"\r\n";
                } else {
                    const wchar_t* statusText =
                        trace.statusCode == 101 ? L"Switching Protocols" : L"OK";
                    text = L"HTTP/1.1 " + std::to_wstring(trace.statusCode) + L" " +
                           statusText + L"\r\nDate: " + makeHttpDate() +
                           L"\r\nContent-Type: " + trace.contentType +
                           L"\r\nContent-Length: " + std::to_wstring(trace.deliveredBody.size()) +
                           L"\r\n";
                    if (!trace.nonce.empty()) {
                        text += L"x-session-nonce: " + trace.nonce + L"\r\n";
                    }
                    text += L"\r\n";
                }
            } else {
                SetLastError(ERROR_WINHTTP_HEADER_NOT_FOUND);
                return FALSE;
            }
            const DWORD required = static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t));
            if (bufferLength) {
                const DWORD capacity = *bufferLength;
                *bufferLength = required;
                if (!buffer || capacity < required) {
                    SetLastError(ERROR_INSUFFICIENT_BUFFER);
                    return FALSE;
                }
                std::memcpy(buffer, text.c_str(), required);
                return TRUE;
            }
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
    }
    return g_origWinHttpQueryHeaders
               ? g_origWinHttpQueryHeaders(request, infoLevel, name, buffer, bufferLength, index)
               : FALSE;
}

BOOL WINAPI HookWinHttpSetOption(HINTERNET handle, DWORD option, LPVOID buffer, DWORD length) {
    bool localHandle = false;
    bool fakeWebSocket = false;
    bool retiredFakeWebSocket = false;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto request = g_httpRequests.find(handle);
        localHandle = request != g_httpRequests.end() && request->second.localResponse;
        fakeWebSocket = g_fakeWebSockets.find(handle) != g_fakeWebSockets.end();
        retiredFakeWebSocket = g_retiredFakeWebSockets.find(handle) != g_retiredFakeWebSockets.end();
    }
    BOOL ok = FALSE;
    DWORD error = 0;
    if (retiredFakeWebSocket) {
        error = ERROR_INVALID_HANDLE;
        SetLastError(error);
    } else if (fakeWebSocket) {
        ok = TRUE;
    } else {
        ok = g_origWinHttpSetOption ? g_origWinHttpSetOption(handle, option, buffer, length)
                                    : FALSE;
        if (localHandle && option == WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET && !ok) {
            ok = TRUE;
        }
        error = ok ? 0 : GetLastError();
    }
    if (ok && option == WINHTTP_OPTION_CONTEXT_VALUE && buffer &&
        length >= sizeof(DWORD_PTR)) {
        DWORD_PTR contextValue = 0;
        std::memcpy(&contextValue, buffer, sizeof(contextValue));
        std::lock_guard<std::mutex> lock(g_httpMutex);
        g_handleContexts[handle] = contextValue;
        auto found = g_httpRequests.find(handle);
        if (found != g_httpRequests.end()) {
            found->second.contextValue = contextValue;
        }
        auto fake = g_fakeWebSockets.find(handle);
        if (fake != g_fakeWebSockets.end() && fake->second) {
            fake->second->contextValue = contextValue;
        }
        for (auto& entry : g_httpRequests) {
            auto ownContext = g_handleContexts.find(entry.first);
            if (ownContext != g_handleContexts.end()) {
                entry.second.contextValue = ownContext->second;
            } else {
                const DWORD_PTR inherited = LookupHandleContextLocked(entry.first);
                if (inherited != 0) {
                    entry.second.contextValue = inherited;
                }
            }
        }
    }
    if (g_httpMiscLogs < 2000) {
        ++g_httpMiscLogs;
        LogLine("NET SetOption h=%p option=%lu len=%lu fakeWs=%d local=%d -> ok=%d err=%lu\n",
                handle, static_cast<unsigned long>(option), static_cast<unsigned long>(length),
                fakeWebSocket ? 1 : 0, localHandle ? 1 : 0, ok ? 1 : 0, error);
    }
    return ok;
}

BOOL WINAPI HookWinHttpAddRequestHeaders(HINTERNET handle, LPCWSTR headers, DWORD length,
                                         DWORD modifiers) {
    bool websocketRequest = false;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpRequests.find(handle);
        if (found != g_httpRequests.end()) {
            websocketRequest = PathEqualsNoQuery(found->second.path, L"/ws");
        }
    }
    if (websocketRequest && headers && length != 0) {
        const int textLength = length == static_cast<DWORD>(-1)
                                   ? -1
                                   : static_cast<int>(std::min<DWORD>(length, 8192));
        const std::string fullHeaders = NarrowBestEffort(headers, textLength);
        if (!fullHeaders.empty()) {
            std::lock_guard<std::mutex> lock(g_httpMutex);
            auto found = g_httpRequests.find(handle);
            if (found != g_httpRequests.end()) {
                std::string& stored = found->second.requestHeaders;
                if (!stored.empty() && stored.back() != '\n') {
                    stored += "\r\n";
                }
                stored += fullHeaders;
                if (stored.size() > 8192) {
                    stored.resize(8192);
                }
            }
        }
    }
    if (g_httpMiscLogs < 2000) {
        ++g_httpMiscLogs;
        LogLine("NET AddRequestHeaders h=%p len=%lu modifiers=0x%lx\n", handle,
                static_cast<unsigned long>(length), static_cast<unsigned long>(modifiers));
    }
    return g_origWinHttpAddRequestHeaders
               ? g_origWinHttpAddRequestHeaders(handle, headers, length, modifiers)
               : FALSE;
}

WINHTTP_STATUS_CALLBACK WINAPI HookWinHttpSetStatusCallback(
    HINTERNET handle, WINHTTP_STATUS_CALLBACK callback, DWORD flags, DWORD_PTR reserved) {
    bool fakeWebSocket = false;
    bool retiredFakeWebSocket = false;
    bool asyncHandle = false;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        fakeWebSocket = g_fakeWebSockets.find(handle) != g_fakeWebSockets.end();
        retiredFakeWebSocket = g_retiredFakeWebSockets.find(handle) != g_retiredFakeWebSockets.end();
        asyncHandle = fakeWebSocket || IsAsyncHandleLocked(handle);
    }
    if (retiredFakeWebSocket) {
        LogLine("NET SetStatusCallback h=%p fakeWs=retired -> ignored\n", handle);
        SetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    WINHTTP_STATUS_CALLBACK previous = nullptr;
    if (fakeWebSocket) {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto old = g_handleCallbacks.find(handle);
        if (old != g_handleCallbacks.end()) {
            previous = old->second.callback;
        }
        ApplyHandleCallbackLocked(handle, callback, flags);
        auto fake = g_fakeWebSockets.find(handle);
        if (fake != g_fakeWebSockets.end() && fake->second) {
            const bool valid = IsUsableStatusCallback(callback);
            fake->second->statusCallback = valid ? callback : nullptr;
            fake->second->statusFlags = valid ? flags : 0;
        }
    } else {
        previous =
            g_origWinHttpSetStatusCallback
                ? g_origWinHttpSetStatusCallback(handle, callback, flags, reserved)
                : nullptr;
        if (asyncHandle) {
            std::lock_guard<std::mutex> lock(g_httpMutex);
            ApplyHandleCallbackLocked(handle, callback, flags);
        }
    }
    if (g_httpMiscLogs < 2000) {
        ++g_httpMiscLogs;
        LogLine("NET SetStatusCallback h=%p fakeWs=%d async=%d cb=%p flags=0x%lx -> prev=%p\n",
                handle, fakeWebSocket ? 1 : 0, asyncHandle ? 1 : 0,
                reinterpret_cast<void*>(callback),
                static_cast<unsigned long>(flags), reinterpret_cast<void*>(previous));
    }
    return previous;
}

BOOL WINAPI HookWinHttpSetTimeouts(HINTERNET handle, int resolveTimeout, int connectTimeout,
                                   int sendTimeout, int receiveTimeout) {
    bool fakeWebSocket = false;
    bool retiredFakeWebSocket = false;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        fakeWebSocket = g_fakeWebSockets.find(handle) != g_fakeWebSockets.end();
        retiredFakeWebSocket = g_retiredFakeWebSockets.find(handle) != g_retiredFakeWebSockets.end();
    }
    BOOL ok = retiredFakeWebSocket
                  ? (SetLastError(ERROR_INVALID_HANDLE), FALSE)
                  : fakeWebSocket
                  ? TRUE
                  : (g_origWinHttpSetTimeouts
                         ? g_origWinHttpSetTimeouts(handle, resolveTimeout, connectTimeout,
                                                    sendTimeout, receiveTimeout)
                         : FALSE);
    if (g_httpMiscLogs < 2000) {
        ++g_httpMiscLogs;
        LogLine("NET SetTimeouts h=%p fakeWs=%d resolve=%d connect=%d send=%d recv=%d -> ok=%d\n",
                handle, fakeWebSocket ? 1 : 0, resolveTimeout, connectTimeout, sendTimeout,
                receiveTimeout, ok ? 1 : 0);
    }
    return ok;
}

BOOL WINAPI HookWinHttpCrackUrl(LPCWSTR url, DWORD urlLength, DWORD flags,
                                LPURL_COMPONENTS components) {
    return g_origWinHttpCrackUrl ? g_origWinHttpCrackUrl(url, urlLength, flags, components)
                                 : FALSE;
}

BOOL WINAPI HookWinHttpCloseHandle(HINTERNET handle) {
    PurgeHttpCallbacksForHandle(handle);
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto retired = g_retiredFakeWebSockets.find(handle);
        if (retired != g_retiredFakeWebSockets.end()) {
            LogLine("NET CloseFakeWebSocket ws=%p already closed caller=%p\n", handle,
                    _ReturnAddress());
            return TRUE;
        }
        auto fake = g_fakeWebSockets.find(handle);
        if (fake != g_fakeWebSockets.end()) {
            FakeWebSocketState* state = fake->second;
            if (state) {
                state->handleClosed = true;
            }
            LogLine("NET CloseFakeWebSocket ws=%p %s caller=%p tid=%lu\n", handle,
                    state ? WideToUtf8(state->label).c_str() : "?", _ReturnAddress(),
                    static_cast<unsigned long>(GetCurrentThreadId()));
            if (state && state->closeEvent) {
                SetEvent(state->closeEvent);
            }
            g_retiredFakeWebSockets[handle] =
                state ? state->label : Utf8ToWide("closed fake websocket");
            g_fakeWebSockets.erase(fake);
            g_webSockets.erase(handle);
            g_handleCallbacks.erase(handle);
            g_handleParents.erase(handle);
            g_asyncHandles.erase(handle);
            g_handleContexts.erase(handle);
            return TRUE;
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_httpRequests.find(handle);
        if (found != g_httpRequests.end()) {
            const HttpRequestTrace& trace = found->second;
            const std::string label = RequestLabelLocked(handle);
            LogLine("NET CloseRequest %s status=%lu bodyLen=%zu\n", label.c_str(),
                    static_cast<unsigned long>(trace.statusCode), trace.deliveredBody.size());
            g_httpRequests.erase(found);
        }
        g_httpConnections.erase(handle);
        auto webSocket = g_webSockets.find(handle);
        if (webSocket != g_webSockets.end()) {
            LogLine("NET CloseWebSocket %s\n", WideToUtf8(webSocket->second).c_str());
            g_webSockets.erase(webSocket);
        }
        g_handleCallbacks.erase(handle);
        g_handleParents.erase(handle);
        g_asyncHandles.erase(handle);
        g_handleContexts.erase(handle);
    }
    return g_origWinHttpCloseHandle ? g_origWinHttpCloseHandle(handle) : FALSE;
}

HINTERNET WINAPI HookWinHttpWebSocketCompleteUpgrade(HINTERNET request, DWORD_PTR context) {
    std::string label;
    bool localUpgrade = false;
    DWORD_PTR contextValue = context;
    WINHTTP_STATUS_CALLBACK statusCallback = nullptr;
    DWORD statusFlags = 0;
    bool asyncSession = false;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        label = RequestLabelLocked(request);
        auto found = g_httpRequests.find(request);
        if (found != g_httpRequests.end() && found->second.localWebSocket) {
            localUpgrade = true;
            if (contextValue == 0) {
                contextValue = found->second.contextValue;
            }
            statusCallback = found->second.statusCallback;
            statusFlags = found->second.statusFlags;
            asyncSession = found->second.asyncSession;
        }
    }
    if (localUpgrade) {
        auto* state = new FakeWebSocketState();
        state->closeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        state->label = Utf8ToWide(label.c_str());
        state->contextValue = contextValue;
        state->statusCallback = statusCallback;
        state->statusFlags = statusFlags;
        state->asyncSession = asyncSession;
        HINTERNET webSocket = reinterpret_cast<HINTERNET>(state);
        {
            std::lock_guard<std::mutex> lock(g_httpMutex);
            g_webSockets[webSocket] = state->label;
            g_fakeWebSockets[webSocket] = state;
            HttpHandleCallbackState callbackState;
            callbackState.callback =
                IsUsableStatusCallback(state->statusCallback) ? state->statusCallback : nullptr;
            callbackState.flags = callbackState.callback ? state->statusFlags : 0;
            g_handleCallbacks[webSocket] = callbackState;
            g_asyncHandles[webSocket] = state->asyncSession;
            g_handleContexts[webSocket] = state->contextValue;
        }
        LogLine("NET WebSocketCompleteUpgrade %s -> fake=%p async=%d ctx=%p cb=%p flags=0x%lx\n",
                label.c_str(), webSocket, state->asyncSession ? 1 : 0,
                reinterpret_cast<void*>(state->contextValue),
                reinterpret_cast<void*>(state->statusCallback),
                static_cast<unsigned long>(state->statusFlags));
        return webSocket;
    }
    HINTERNET webSocket = g_origWinHttpWebSocketCompleteUpgrade
                              ? g_origWinHttpWebSocketCompleteUpgrade(request, context)
                              : nullptr;
    LogLine("NET WebSocketCompleteUpgrade %s -> %p err=%lu\n", label.c_str(), webSocket,
            webSocket ? 0 : GetLastError());
    if (webSocket && webSocket != INVALID_HANDLE_VALUE) {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        g_webSockets[webSocket] = Utf8ToWide(label.c_str());
    }
    return webSocket;
}

DWORD WINAPI HookWinHttpWebSocketSend(HINTERNET webSocket,
                                      WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType, PVOID buffer,
                                      DWORD bufferLength) {
    std::string label;
    bool fakeWebSocket = false;
    bool retiredFakeWebSocket = false;
    WINHTTP_STATUS_CALLBACK fakeCallback = nullptr;
    DWORD_PTR fakeContext = 0;
    DWORD fakeFlags = 0;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_webSockets.find(webSocket);
        if (found != g_webSockets.end()) {
            label = WideToUtf8(found->second);
        }
        auto fake = g_fakeWebSockets.find(webSocket);
        if (fake != g_fakeWebSockets.end()) {
            fakeWebSocket = true;
            if (fake->second) {
                fakeCallback = fake->second->statusCallback;
                fakeContext = fake->second->contextValue;
                fakeFlags = fake->second->statusFlags;
            }
        }
        retiredFakeWebSocket = g_retiredFakeWebSockets.find(webSocket) != g_retiredFakeWebSockets.end();
    }
    DWORD result = retiredFakeWebSocket
                       ? ERROR_INVALID_HANDLE
                       : fakeWebSocket
                       ? ERROR_SUCCESS
                       : (g_origWinHttpWebSocketSend
                              ? g_origWinHttpWebSocketSend(webSocket, bufferType, buffer,
                                                           bufferLength)
                              : ERROR_INVALID_HANDLE);
    if (fakeWebSocket) {
        WINHTTP_WEB_SOCKET_STATUS statusInfo{};
        statusInfo.dwBytesTransferred = bufferLength;
        statusInfo.eBufferType = bufferType;
        QueueHttpCallback(webSocket, fakeCallback, fakeContext, fakeFlags,
                          WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE, &statusInfo,
                          static_cast<DWORD>(sizeof(statusInfo)));
    }
    if (g_wsLogs < 2000) {
        ++g_wsLogs;
        LogLine("NET WebSocketSend %s ws=%p fake=%d type=%d len=%lu -> rc=%lu\n",
                label.c_str(), webSocket, fakeWebSocket ? 1 : 0, static_cast<int>(bufferType),
                static_cast<unsigned long>(bufferLength), static_cast<unsigned long>(result));
    }
    return result;
}

DWORD WINAPI HookWinHttpWebSocketReceive(HINTERNET webSocket, PVOID buffer, DWORD bufferLength,
                                         DWORD* bytesRead,
                                         WINHTTP_WEB_SOCKET_BUFFER_TYPE* bufferType) {
    std::string label;
    FakeWebSocketState* fakeState = nullptr;
    bool retiredFakeWebSocket = false;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto found = g_webSockets.find(webSocket);
        if (found != g_webSockets.end()) {
            label = WideToUtf8(found->second);
        }
        auto fake = g_fakeWebSockets.find(webSocket);
        if (fake != g_fakeWebSockets.end()) {
            fakeState = fake->second;
        }
        retiredFakeWebSocket = g_retiredFakeWebSockets.find(webSocket) != g_retiredFakeWebSockets.end();
    }
    if (fakeState) {
        bool handleClosed = false;
        bool deliverClose = false;
        {
            std::lock_guard<std::mutex> lock(g_httpMutex);
            handleClosed = fakeState->handleClosed;
            if (!handleClosed && fakeState->closeFrameRequested &&
                !fakeState->closeFrameDelivered) {
                fakeState->closeFrameDelivered = true;
                deliverClose = true;
            }
        }
        if (handleClosed) {
            if (bytesRead) {
                *bytesRead = 0;
            }
            if (bufferType) {
                *bufferType = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
            }
            if (g_wsLogs < 2000) {
                ++g_wsLogs;
                LogLine("NET WebSocketReceive %s ws=%p fake handle closed -> cancelled\n",
                        label.c_str(), webSocket);
            }
            return ERROR_WINHTTP_OPERATION_CANCELLED;
        }
        if (deliverClose) {
            if (bytesRead) {
                *bytesRead = 0;
            }
            if (bufferType) {
                *bufferType = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
            }
            if (g_wsLogs < 2000) {
                ++g_wsLogs;
                LogLine("NET WebSocketReceive %s ws=%p -> close frame\n", label.c_str(),
                        webSocket);
            }
            return ERROR_SUCCESS;
        }
        if (bytesRead) {
            *bytesRead = 0;
        }
        if (bufferType) {
            *bufferType = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
        }
        if (g_wsLogs < 2000) {
            ++g_wsLogs;
            LogLine("NET WebSocketReceive %s ws=%p fake=%d -> rc=0 bytes=0 type=%d\n",
                    label.c_str(), webSocket, fakeState->asyncSession ? 1 : 0,
                    bufferType ? static_cast<int>(*bufferType) : -1);
        }
        return ERROR_SUCCESS;
    }
    if (retiredFakeWebSocket) {
        if (bytesRead) {
            *bytesRead = 0;
        }
        if (bufferType) {
            *bufferType = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
        }
        SetLastError(ERROR_INVALID_HANDLE);
        LogLine("NET WebSocketReceive ws=%p fake retired -> ERROR_INVALID_HANDLE\n", webSocket);
        return ERROR_INVALID_HANDLE;
    }
    DWORD result = g_origWinHttpWebSocketReceive
                       ? g_origWinHttpWebSocketReceive(webSocket, buffer, bufferLength, bytesRead,
                                                       bufferType)
                       : ERROR_INVALID_HANDLE;
    const DWORD got = bytesRead ? *bytesRead : 0;
    if (got > 0 || (result != 0 && result != ERROR_IO_PENDING)) {
        LogLine("NET WebSocketReceive %s type=%d len=%lu -> rc=%lu\n", label.c_str(),
                bufferType ? static_cast<int>(*bufferType) : -1,
                static_cast<unsigned long>(got), static_cast<unsigned long>(result));
    }
    return result;
}

DWORD WINAPI HookWinHttpWebSocketClose(HINTERNET webSocket, USHORT status, PVOID reason,
                                       DWORD reasonLength) {
    FakeWebSocketState* fakeState = nullptr;
    bool retiredFakeWebSocket = false;
    WINHTTP_STATUS_CALLBACK fakeCallback = nullptr;
    DWORD_PTR fakeContext = 0;
    DWORD fakeFlags = 0;
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        auto fake = g_fakeWebSockets.find(webSocket);
        if (fake != g_fakeWebSockets.end()) {
            fakeState = fake->second;
            if (fakeState) {
                fakeCallback = fakeState->statusCallback;
                fakeContext = fakeState->contextValue;
                fakeFlags = fakeState->statusFlags;
            }
        }
        retiredFakeWebSocket = g_retiredFakeWebSockets.find(webSocket) != g_retiredFakeWebSockets.end();
    }
    DWORD result = retiredFakeWebSocket ? ERROR_INVALID_HANDLE : ERROR_SUCCESS;
    if (fakeState && !retiredFakeWebSocket) {
        {
            std::lock_guard<std::mutex> lock(g_httpMutex);
            fakeState->closeFrameRequested = true;
        }
        if (fakeState->closeEvent) {
            SetEvent(fakeState->closeEvent);
        }
        QueueHttpCallback(webSocket, fakeCallback, fakeContext, fakeFlags,
                          WINHTTP_CALLBACK_STATUS_CLOSE_COMPLETE, nullptr, 0);
    } else if (!retiredFakeWebSocket) {
        result = g_origWinHttpWebSocketClose
                     ? g_origWinHttpWebSocketClose(webSocket, status, reason, reasonLength)
                     : ERROR_INVALID_HANDLE;
    }
    LogLine("NET WebSocketClose ws=%p status=%u len=%lu -> rc=%lu\n", webSocket,
            static_cast<unsigned>(status), static_cast<unsigned long>(reasonLength),
            static_cast<unsigned long>(result));
    return result;
}

DWORD WINAPI HookWinHttpWebSocketQueryCloseStatus(HINTERNET webSocket, USHORT* status,
                                                  PVOID reason, DWORD reasonLength,
                                                  DWORD* reasonLengthConsumed) {
    {
        std::lock_guard<std::mutex> lock(g_httpMutex);
        if (g_retiredFakeWebSockets.find(webSocket) != g_retiredFakeWebSockets.end()) {
            SetLastError(ERROR_INVALID_HANDLE);
            return ERROR_INVALID_HANDLE;
        }
        if (g_fakeWebSockets.find(webSocket) != g_fakeWebSockets.end()) {
            if (status) {
                *status = 1000;
            }
            if (reasonLengthConsumed) {
                *reasonLengthConsumed = 0;
            }
            if (reason && reasonLength > 0) {
                static_cast<char*>(reason)[0] = '\0';
            }
            return ERROR_SUCCESS;
        }
    }
    return g_origWinHttpWebSocketQueryCloseStatus
               ? g_origWinHttpWebSocketQueryCloseStatus(webSocket, status, reason, reasonLength,
                                                        reasonLengthConsumed)
               : ERROR_INVALID_HANDLE;
}

int __stdcall HookGetAddrInfo(const char* nodeName, const char* serviceName, const void* hints,
                              void** result) {
    const int rc = g_origGetAddrInfo ? g_origGetAddrInfo(nodeName, serviceName, hints, result)
                                     : -1;
    LogLine("NET getaddrinfo nodeLen=%zu service='%s' -> rc=%d\n",
            nodeName ? std::strlen(nodeName) : 0, serviceName ? serviceName : "(null)", rc);
    return rc;
}

struct NetHookDef {
    const char* dllName;
    const char* importName;
    void* replacement;
    void** originalStorage;
};

const NetHookDef kNetHooks[] = {
    {"WINHTTP.dll", "WinHttpOpen", reinterpret_cast<void*>(&HookWinHttpOpen),
     reinterpret_cast<void**>(&g_origWinHttpOpen)},
    {"WINHTTP.dll", "WinHttpConnect", reinterpret_cast<void*>(&HookWinHttpConnect),
     reinterpret_cast<void**>(&g_origWinHttpConnect)},
    {"WINHTTP.dll", "WinHttpOpenRequest", reinterpret_cast<void*>(&HookWinHttpOpenRequest),
     reinterpret_cast<void**>(&g_origWinHttpOpenRequest)},
    {"WINHTTP.dll", "WinHttpSendRequest", reinterpret_cast<void*>(&HookWinHttpSendRequest),
     reinterpret_cast<void**>(&g_origWinHttpSendRequest)},
    {"WINHTTP.dll", "WinHttpReceiveResponse", reinterpret_cast<void*>(&HookWinHttpReceiveResponse),
     reinterpret_cast<void**>(&g_origWinHttpReceiveResponse)},
    {"WINHTTP.dll", "WinHttpQueryDataAvailable",
     reinterpret_cast<void*>(&HookWinHttpQueryDataAvailable),
     reinterpret_cast<void**>(&g_origWinHttpQueryDataAvailable)},
    {"WINHTTP.dll", "WinHttpReadData", reinterpret_cast<void*>(&HookWinHttpReadData),
     reinterpret_cast<void**>(&g_origWinHttpReadData)},
    {"WINHTTP.dll", "WinHttpQueryHeaders", reinterpret_cast<void*>(&HookWinHttpQueryHeaders),
     reinterpret_cast<void**>(&g_origWinHttpQueryHeaders)},
    {"WINHTTP.dll", "WinHttpSetOption", reinterpret_cast<void*>(&HookWinHttpSetOption),
     reinterpret_cast<void**>(&g_origWinHttpSetOption)},
    {"WINHTTP.dll", "WinHttpAddRequestHeaders",
     reinterpret_cast<void*>(&HookWinHttpAddRequestHeaders),
     reinterpret_cast<void**>(&g_origWinHttpAddRequestHeaders)},
    {"WINHTTP.dll", "WinHttpSetStatusCallback",
     reinterpret_cast<void*>(&HookWinHttpSetStatusCallback),
     reinterpret_cast<void**>(&g_origWinHttpSetStatusCallback)},
    {"WINHTTP.dll", "WinHttpSetTimeouts", reinterpret_cast<void*>(&HookWinHttpSetTimeouts),
     reinterpret_cast<void**>(&g_origWinHttpSetTimeouts)},
    {"WINHTTP.dll", "WinHttpCloseHandle", reinterpret_cast<void*>(&HookWinHttpCloseHandle),
     reinterpret_cast<void**>(&g_origWinHttpCloseHandle)},
    {"WINHTTP.dll", "WinHttpCrackUrl", reinterpret_cast<void*>(&HookWinHttpCrackUrl),
     reinterpret_cast<void**>(&g_origWinHttpCrackUrl)},
    {"WINHTTP.dll", "WinHttpWebSocketCompleteUpgrade",
     reinterpret_cast<void*>(&HookWinHttpWebSocketCompleteUpgrade),
     reinterpret_cast<void**>(&g_origWinHttpWebSocketCompleteUpgrade)},
    {"WINHTTP.dll", "WinHttpWebSocketSend", reinterpret_cast<void*>(&HookWinHttpWebSocketSend),
     reinterpret_cast<void**>(&g_origWinHttpWebSocketSend)},
    {"WINHTTP.dll", "WinHttpWebSocketReceive",
     reinterpret_cast<void*>(&HookWinHttpWebSocketReceive),
     reinterpret_cast<void**>(&g_origWinHttpWebSocketReceive)},
    {"WINHTTP.dll", "WinHttpWebSocketClose", reinterpret_cast<void*>(&HookWinHttpWebSocketClose),
     reinterpret_cast<void**>(&g_origWinHttpWebSocketClose)},
    {"WINHTTP.dll", "WinHttpWebSocketQueryCloseStatus",
     reinterpret_cast<void*>(&HookWinHttpWebSocketQueryCloseStatus),
     reinterpret_cast<void**>(&g_origWinHttpWebSocketQueryCloseStatus)},
    {"WS2_32.dll", "getaddrinfo", reinterpret_cast<void*>(&HookGetAddrInfo),
     reinterpret_cast<void**>(&g_origGetAddrInfo)},
};

void PatchNetworkImportsInModule(HMODULE module, const char* label) {
    if (!module) {
        return;
    }
    auto* base = reinterpret_cast<BYTE*>(module);
    auto* dosHeader = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    auto* ntHeaders = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE) {
        return;
    }
    const auto& importDir =
        ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (importDir.VirtualAddress == 0 || importDir.Size == 0) {
        return;
    }
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importDir.VirtualAddress);
    int installed = 0;
    for (; descriptor->Name != 0; ++descriptor) {
        const char* dllName = reinterpret_cast<const char*>(base + descriptor->Name);
        if (_stricmp(dllName, "WINHTTP.dll") != 0 && _stricmp(dllName, "WS2_32.dll") != 0) {
            continue;
        }
        const DWORD nameThunkRva =
            descriptor->OriginalFirstThunk ? descriptor->OriginalFirstThunk : descriptor->FirstThunk;
        auto* nameThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + nameThunkRva);
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
        for (; nameThunk->u1.Function != 0; ++nameThunk, ++iatThunk) {
            if ((nameThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) != 0) {
                continue;
            }
            auto* importByName =
                reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + nameThunk->u1.AddressOfData);
            const char* importName = reinterpret_cast<const char*>(importByName->Name);
            for (const auto& hook : kNetHooks) {
                if (_stricmp(hook.dllName, dllName) != 0 ||
                    std::strcmp(hook.importName, importName) != 0) {
                    continue;
                }
                void* original = reinterpret_cast<void*>(iatThunk->u1.Function);
                if (original == hook.replacement) {
                    continue;
                }
                DWORD oldProtect = 0;
                if (!VirtualProtect(&iatThunk->u1.Function, sizeof(void*), PAGE_READWRITE,
                                    &oldProtect)) {
                    continue;
                }
                *hook.originalStorage = original;
                iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(hook.replacement);
                DWORD restoredProtect = 0;
                VirtualProtect(&iatThunk->u1.Function, sizeof(void*), oldProtect,
                               &restoredProtect);
                ++installed;
                LogLine("NET hook installed %s!%s in %s slot=%p old=%p new=%p\n", dllName,
                        importName, label, &iatThunk->u1.Function, original, hook.replacement);
            }
        }
    }
    if (installed > 0) {
        LogLine("NET module hooks %s total=%d\n", label, installed);
    }
}

void PatchNetworkImports() {
    HMODULE mainModule = GetModuleHandleW(nullptr);
    PatchNetworkImportsInModule(mainModule, "MonsterHunterWilds.exe");
    if (mainModule) {
        std::lock_guard<std::mutex> lock(g_modulePatchMutex);
        if (std::find(g_scannedModules.begin(), g_scannedModules.end(), mainModule) ==
            g_scannedModules.end()) {
            g_scannedModules.push_back(mainModule);
        }
    }
}

void PatchNetworkImportsAllModules() {
    HMODULE modules[512]{};
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) {
        return;
    }
    const DWORD count = std::min<DWORD>(needed / sizeof(HMODULE), 512);
    std::lock_guard<std::mutex> lock(g_modulePatchMutex);
    for (DWORD i = 0; i < count; ++i) {
        const HMODULE module = modules[i];
        if (!module) {
            continue;
        }
        if (std::find(g_scannedModules.begin(), g_scannedModules.end(), module) !=
            g_scannedModules.end()) {
            continue;
        }
        g_scannedModules.push_back(module);
        wchar_t path[MAX_PATH]{};
        const DWORD pathLength =
            GetModuleFileNameW(module, path, static_cast<DWORD>(MAX_PATH));
        if (pathLength == 0 || pathLength >= MAX_PATH) {
            continue;
        }
        if (_wcsnicmp(path, L"C:\\Windows\\", 11) == 0 ||
            wcsstr(path, L"mhws_steam_shim.dll") != nullptr) {
            continue;
        }
        const wchar_t* name = wcsrchr(path, L'\\');
        std::string label = WideToUtf8(name ? name + 1 : path);
        PatchNetworkImportsInModule(module, label.c_str());
    }
}

bool PatchObtPeriodGate(BYTE* base) {
    if (!base) {
        return false;
    }
    struct PatchSite {
        SIZE_T rva;
        BYTE opcode0;
        BYTE opcode1;
    };
    static const PatchSite kSites[] = {
        {0xB3F8C77, 0x0F, 0x8C},
        {0xB3F8C8B, 0x0F, 0x84},
    };
    const uintptr_t errorTarget = reinterpret_cast<uintptr_t>(base) + 0xB3F912F;
    int patched = 0;
    for (const auto& site : kSites) {
        BYTE* at = base + site.rva;
        int32_t rel = 0;
        std::memcpy(&rel, at + 2, sizeof(rel));
        const uintptr_t target = reinterpret_cast<uintptr_t>(at + 6) + rel;
        if (at[0] != site.opcode0 || at[1] != site.opcode1 || target != errorTarget) {
            LogLine("OBT gate mismatch site=%p bytes=%02X %02X %02X %02X %02X %02X "
                    "target=%p expected=%p\n",
                    at, at[0], at[1], at[2], at[3], at[4], at[5],
                    reinterpret_cast<void*>(target), reinterpret_cast<void*>(errorTarget));
            continue;
        }
        DWORD oldProtect = 0;
        if (!VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &oldProtect)) {
            LogLine("OBT gate VirtualProtect failed site=%p err=%lu\n", at, GetLastError());
            continue;
        }
        const BYTE nops[6] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
        std::memcpy(at, nops, sizeof(nops));
        FlushInstructionCache(GetCurrentProcess(), at, sizeof(nops));
        DWORD restoredProtect = 0;
        VirtualProtect(at, 6, oldProtect, &restoredProtect);
        ++patched;
        LogLine("OBT gate bypassed site=%p rva=0x%llx target=%p\n", at,
                static_cast<unsigned long long>(site.rva), reinterpret_cast<void*>(errorTarget));
    }
    LogLine("OBT gate patch complete patched=%d/2\n", patched);
    return patched == 2;
}

void* AllocateExecutableNear(void* anchor, size_t size) {
    HMODULE mainModule = GetModuleHandleW(nullptr);
    if (mainModule) {
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(mainModule);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(
                reinterpret_cast<BYTE*>(mainModule) + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                uintptr_t after =
                    (reinterpret_cast<uintptr_t>(mainModule) +
                     nt->OptionalHeader.SizeOfImage + 0xFFFF) &
                    ~static_cast<uintptr_t>(0xFFFF);
                void* candidate = VirtualAlloc(reinterpret_cast<void*>(after), size,
                                               MEM_COMMIT | MEM_RESERVE,
                                               PAGE_EXECUTE_READWRITE);
                if (candidate) {
                    return candidate;
                }
            }
        }
    }
    const uintptr_t anchorAddr = reinterpret_cast<uintptr_t>(anchor);
    const uintptr_t start = anchorAddr > 0x60000000ULL ? anchorAddr - 0x60000000ULL : 0x10000ULL;
    const uintptr_t limit = anchorAddr + 0x60000000ULL;
    uintptr_t address = start;
    while (address < limit) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) == 0) {
            break;
        }
        const uintptr_t regionStart = reinterpret_cast<uintptr_t>(info.BaseAddress);
        const uintptr_t regionEnd = regionStart + info.RegionSize;
        if (info.State == MEM_FREE) {
            const uintptr_t candidate = (regionStart + 0xFFFF) & ~static_cast<uintptr_t>(0xFFFF);
            if (candidate >= regionStart && candidate + size <= regionEnd &&
                candidate + size >= candidate) {
                void* allocated = VirtualAlloc(reinterpret_cast<void*>(candidate), size,
                                               MEM_COMMIT | MEM_RESERVE,
                                               PAGE_EXECUTE_READWRITE);
                if (allocated) {
                    return allocated;
                }
            }
        }
        if (regionEnd <= address) {
            break;
        }
        address = regionEnd;
    }
    return nullptr;
}

bool PatchCircleListNullSafe(BYTE* base) {
    if (!base) {
        return false;
    }
    const SIZE_T kSiteRva = 0x6AECF2E;
    const SIZE_T kBackRva = 0x6AECF37;
    BYTE* site = base + kSiteRva;
    const BYTE expected[9] = {0x41, 0x8B, 0x45, 0x18, 0x48,
                              0x89, 0x44, 0x24, 0x50};
    if (std::memcmp(site, expected, sizeof(expected)) != 0) {
        LogLine("CIRCLE null-safe patch mismatch site=%p bytes=%02X %02X %02X %02X %02X %02X "
                "%02X %02X %02X\n",
                site, site[0], site[1], site[2], site[3], site[4], site[5], site[6], site[7],
                site[8]);
        return false;
    }
    BYTE* stub =
        static_cast<BYTE*>(AllocateExecutableNear(site, 0x100));
    if (!stub) {
        LogLine("CIRCLE null-safe patch failed to allocate near stub err=%lu\n", GetLastError());
        return false;
    }
    BYTE code[31] = {
        0x4D, 0x85, 0xED,                    // test r13,r13
        0x74, 0x0E,                          // je null_path (offset 19)
        0x41, 0x8B, 0x45, 0x18,              // mov eax,[r13+18h]
        0x48, 0x89, 0x44, 0x24, 0x50,        // mov [rsp+50h],rax
        0xE9, 0x07, 0x00, 0x00, 0x00,        // jmp done (offset 26)
        0x31, 0xC0,                          // xor eax,eax
        0x48, 0x89, 0x44, 0x24, 0x50,        // mov [rsp+50h],rax
        0xE9, 0x00, 0x00, 0x00, 0x00,        // jmp back
    };
    const int32_t backRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(base + kBackRva) -
        (reinterpret_cast<uintptr_t>(stub) + sizeof(code)));
    std::memcpy(code + 27, &backRel, sizeof(backRel));
    std::memcpy(stub, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));

    BYTE patch[9] = {0xE9, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90, 0x90};
    const int32_t stubRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(stub) - (reinterpret_cast<uintptr_t>(site) + 5));
    std::memcpy(patch + 1, &stubRel, sizeof(stubRel));
    DWORD oldProtect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        LogLine("CIRCLE null-safe patch VirtualProtect failed err=%lu\n", GetLastError());
        return false;
    }
    std::memcpy(site, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    DWORD restoredProtect = 0;
    VirtualProtect(site, sizeof(patch), oldProtect, &restoredProtect);
    LogLine("CIRCLE null-safe patch installed site=%p stub=%p back=%p\n", site, stub,
            base + kBackRva);
    return true;
}

bool PatchTeardownVirtualGuardSite(BYTE* base, SIZE_T siteRva, SIZE_T backRva,
                                   const char* label) {
    if (!base) {
        return false;
    }
    BYTE* site = base + siteRva;
    const BYTE expected[6] = {0x48, 0x8B, 0x01, 0xFF, 0x50, 0x10};
    if (std::memcmp(site, expected, sizeof(expected)) != 0) {
        LogLine("TEARDOWN guard mismatch %s site=%p bytes=%02X %02X %02X %02X %02X %02X\n",
                label, site, site[0], site[1], site[2], site[3], site[4], site[5]);
        return false;
    }
    HMODULE mainModule = GetModuleHandleW(nullptr);
    if (!mainModule) {
        return false;
    }
    auto* dosHeader = reinterpret_cast<IMAGE_DOS_HEADER*>(mainModule);
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    auto* ntHeaders = reinterpret_cast<IMAGE_NT_HEADERS*>(
        reinterpret_cast<BYTE*>(mainModule) + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const uintptr_t imageBegin = reinterpret_cast<uintptr_t>(mainModule);
    const uintptr_t imageEnd = imageBegin + ntHeaders->OptionalHeader.SizeOfImage;
    BYTE* stub = static_cast<BYTE*>(AllocateExecutableNear(site, 0x100));
    if (!stub) {
        LogLine("TEARDOWN guard failed to allocate near stub %s err=%lu\n", label,
                GetLastError());
        return false;
    }
    const uintptr_t back = reinterpret_cast<uintptr_t>(base + backRva);
    const int64_t normalRel =
        static_cast<int64_t>(back) - static_cast<int64_t>(reinterpret_cast<uintptr_t>(stub) + 41);
    const int64_t skipRel =
        static_cast<int64_t>(back) - static_cast<int64_t>(reinterpret_cast<uintptr_t>(stub) + 46);
    if (normalRel < INT32_MIN || normalRel > INT32_MAX || skipRel < INT32_MIN ||
        skipRel > INT32_MAX) {
        LogLine("TEARDOWN guard stub out of rel32 range %s stub=%p back=%p\n", label, stub,
                reinterpret_cast<void*>(back));
        return false;
    }
    BYTE code[46] = {
        0x48, 0x8B, 0x01,                    // mov rax,[rcx]
        0x49, 0xBA, 0, 0, 0, 0, 0, 0, 0, 0,  // mov r10,imageBegin
        0x49, 0x3B, 0xC2,                    // cmp rax,r10
        0x72, 0x17,                          // jb skip
        0x49, 0xBB, 0, 0, 0, 0, 0, 0, 0, 0,  // mov r11,imageEnd
        0x49, 0x3B, 0xC3,                    // cmp rax,r11
        0x73, 0x08,                          // jae skip
        0xFF, 0x50, 0x10,                    // call qword ptr [rax+10h]
        0xE9, 0, 0, 0, 0,                    // jmp back
        0xE9, 0, 0, 0, 0,                    // skip: jmp back
    };
    const int32_t normalRel32 = static_cast<int32_t>(normalRel);
    const int32_t skipRel32 = static_cast<int32_t>(skipRel);
    std::memcpy(code + 5, &imageBegin, sizeof(imageBegin));
    std::memcpy(code + 20, &imageEnd, sizeof(imageEnd));
    std::memcpy(code + 37, &normalRel32, sizeof(normalRel32));
    std::memcpy(code + 42, &skipRel32, sizeof(skipRel32));
    std::memcpy(stub, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));

    BYTE patch[6] = {0xE9, 0, 0, 0, 0, 0x90};
    const int32_t stubRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(stub) - (reinterpret_cast<uintptr_t>(site) + 5));
    std::memcpy(patch + 1, &stubRel, sizeof(stubRel));
    DWORD oldProtect = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        LogLine("TEARDOWN guard VirtualProtect failed %s err=%lu\n", label, GetLastError());
        return false;
    }
    std::memcpy(site, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    DWORD restoredProtect = 0;
    VirtualProtect(site, sizeof(patch), oldProtect, &restoredProtect);
    LogLine("TEARDOWN guard installed %s site=%p stub=%p back=%p\n", label, site, stub,
            reinterpret_cast<void*>(back));
    return true;
}

void PatchTeardownVirtualGuards(BYTE* base) {
    PatchTeardownVirtualGuardSite(base, 0xE6B2AC6, 0xE6B2ACC, "erase-all");
    PatchTeardownVirtualGuardSite(base, 0xE6B2CED, 0xE6B2CF3, "erase-node");
}

uint32_t EnsureStubArea() {
    if (g_stubArea) {
        return 0;
    }
    g_stubArea = static_cast<BYTE*>(VirtualAlloc(nullptr, kStubAreaSize,
                                                 MEM_COMMIT | MEM_RESERVE,
                                                 PAGE_EXECUTE_READWRITE));
    return g_stubArea ? 0 : GetLastError();
}

void* MakeStub(uint32_t interfaceId, uint32_t methodIndex) {
    if (EnsureStubArea() != 0) {
        return nullptr;
    }
    if (g_stubUsed + kStubSize > kStubAreaSize) {
        return nullptr;
    }
    BYTE* stub = g_stubArea + g_stubUsed;
    g_stubUsed += kStubSize;
    const uint32_t combined = (interfaceId << 16) | (methodIndex & 0xFFFFu);
    const uint64_t trampoline = reinterpret_cast<uint64_t>(&steam_shim_dispatch_trampoline);
    BYTE code[] = {
        0x41, 0xBA, 0x00, 0x00, 0x00, 0x00,                    // mov r10d, imm32
        0x49, 0xBB, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // mov r11, imm64
        0x41, 0xFF, 0xE3,                                      // jmp r11
    };
    std::memcpy(code + 2, &combined, sizeof(combined));
    std::memcpy(code + 8, &trampoline, sizeof(trampoline));
    std::memcpy(stub, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));
    return stub;
}

FakeObject* GetOrCreateInterface(const char* version) {
    if (!version || !*version) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::string name(version);
    auto found = g_interfaces.find(name);
    if (found != g_interfaces.end()) {
        return found->second;
    }
    if (g_nextInterface >= kMaxInterfaces) {
        return nullptr;
    }

    const uint32_t interfaceId = g_nextInterface++;
    auto** vtable = static_cast<void**>(
        VirtualAlloc(nullptr, kMethodsPerInterface * sizeof(void*),
                     MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!vtable) {
        return nullptr;
    }
    for (uint32_t method = 0; method < kMethodsPerInterface; ++method) {
        vtable[method] = MakeStub(interfaceId, method);
        if (!vtable[method]) {
            VirtualFree(vtable, 0, MEM_RELEASE);
            return nullptr;
        }
    }
    auto* object = static_cast<FakeObject*>(
        VirtualAlloc(nullptr, sizeof(FakeObject), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!object) {
        VirtualFree(vtable, 0, MEM_RELEASE);
        return nullptr;
    }
    object->vtable = vtable;
    object->interfaceId = interfaceId;
    object->reserved = 0;
    g_interfaceKinds[interfaceId] = ClassifyInterface(name);
    g_interfaceNames.push_back(name);
    g_interfaces.emplace(name, object);
    LogLine("INTERFACE id=%u name=%s object=%p vtable=%p\n", interfaceId, name.c_str(),
            static_cast<void*>(object), static_cast<void*>(vtable));
    return object;
}

using RealSteamInitFn = bool (__cdecl *)();
using RealSteamVoidFn = void (__cdecl *)();
using RealSteamSteamInputV006Fn = void* (__cdecl *)();
using RealOutputDebugStringAFn = void (WINAPI *)(LPCSTR);
using RealOutputDebugStringWFn = void (WINAPI *)(LPCWSTR);
using SteamCreateInterfaceFn = void* (__cdecl *)(const char*, int*);
using SteamCreatePipeFn = uint32_t (__fastcall *)(void*);
using SteamConnectGlobalUserFn = uint32_t (__fastcall *)(void*, uint32_t);
using SteamGetInterfaceFn = void* (__fastcall *)(void*, uint32_t, uint32_t, const char*);
using SteamReleaseUserFn = void (__fastcall *)(void*, uint32_t, uint32_t);
using SteamReleasePipeFn = void (__fastcall *)(void*, uint32_t);
using SteamInputRunFrameFn = void (__fastcall *)(void*);

RealOutputDebugStringAFn g_origRealOutputDebugStringA = nullptr;
RealOutputDebugStringWFn g_origRealOutputDebugStringW = nullptr;

void WINAPI HookRealOutputDebugStringA(LPCSTR text) {
    if (text) {
        std::string message(text);
        while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) {
            message.pop_back();
        }
        if (!message.empty()) {
            LogLine("REAL STEAM DBG: %s\n", message.c_str());
        }
    }
    if (g_origRealOutputDebugStringA &&
        g_origRealOutputDebugStringA != &HookRealOutputDebugStringA) {
        g_origRealOutputDebugStringA(text);
    }
}

void WINAPI HookRealOutputDebugStringW(LPCWSTR text) {
    if (text) {
        const std::string message = WideToUtf8(text);
        if (!message.empty()) {
            LogLine("REAL STEAM DBG(W): %s\n", message.c_str());
        }
    }
    if (g_origRealOutputDebugStringW &&
        g_origRealOutputDebugStringW != &HookRealOutputDebugStringW) {
        g_origRealOutputDebugStringW(text);
    }
}

void PatchRealDebugOutputImports(HMODULE module) {
    if (!module) {
        return;
    }
    auto* base = reinterpret_cast<BYTE*>(module);
    auto* dosHeader = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    auto* ntHeaders = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE) {
        return;
    }
    const auto& importDir =
        ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (importDir.VirtualAddress == 0 || importDir.Size == 0) {
        return;
    }
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importDir.VirtualAddress);
    int installed = 0;
    for (; descriptor->Name != 0; ++descriptor) {
        const char* dllName = reinterpret_cast<const char*>(base + descriptor->Name);
        if (_stricmp(dllName, "KERNEL32.dll") != 0 &&
            _stricmp(dllName, "KERNELBASE.dll") != 0) {
            continue;
        }
        const DWORD nameThunkRva =
            descriptor->OriginalFirstThunk ? descriptor->OriginalFirstThunk : descriptor->FirstThunk;
        auto* nameThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + nameThunkRva);
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
        for (; nameThunk->u1.Function != 0; ++nameThunk, ++iatThunk) {
            if ((nameThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) != 0) {
                continue;
            }
            auto* importByName =
                reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + nameThunk->u1.AddressOfData);
            const char* importName = reinterpret_cast<const char*>(importByName->Name);
            void* replacement = nullptr;
            RealOutputDebugStringAFn* aStorage = nullptr;
            RealOutputDebugStringWFn* wStorage = nullptr;
            if (std::strcmp(importName, "OutputDebugStringA") == 0) {
                replacement = reinterpret_cast<void*>(&HookRealOutputDebugStringA);
                aStorage = &g_origRealOutputDebugStringA;
            } else if (std::strcmp(importName, "OutputDebugStringW") == 0) {
                replacement = reinterpret_cast<void*>(&HookRealOutputDebugStringW);
                wStorage = &g_origRealOutputDebugStringW;
            } else {
                continue;
            }
            void* original = reinterpret_cast<void*>(iatThunk->u1.Function);
            if (original == replacement) {
                continue;
            }
            DWORD oldProtect = 0;
            if (!VirtualProtect(&iatThunk->u1.Function, sizeof(void*), PAGE_READWRITE,
                                &oldProtect)) {
                continue;
            }
            if (aStorage) {
                *aStorage = reinterpret_cast<RealOutputDebugStringAFn>(original);
            }
            if (wStorage) {
                *wStorage = reinterpret_cast<RealOutputDebugStringWFn>(original);
            }
            iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
            DWORD restoredProtect = 0;
            VirtualProtect(&iatThunk->u1.Function, sizeof(void*), oldProtect,
                           &restoredProtect);
            ++installed;
            LogLine("REAL STEAM debug hook installed %s in steam_api64 slot=%p old=%p new=%p\n",
                    importName, &iatThunk->u1.Function, original, replacement);
        }
    }
    if (installed > 0) {
        LogLine("REAL STEAM debug hooks total=%d\n", installed);
    }
}

std::wstring ReadSteamRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* value) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return L"";
    }
    wchar_t buffer[1024]{};
    DWORD type = 0;
    DWORD size = sizeof(buffer);
    const LONG rc = RegQueryValueExW(key, value, nullptr, &type,
                                     reinterpret_cast<LPBYTE>(buffer), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return L"";
    }
    return std::wstring(buffer);
}

struct RealSteamBridge {
    HMODULE module = nullptr;
    RealSteamInitFn init = nullptr;
    RealSteamVoidFn runCallbacks = nullptr;
    RealSteamVoidFn shutdown = nullptr;
    RealSteamSteamInputV006Fn steamInputV006 = nullptr;
    bool probed = false;
    bool tried = false;
    bool ready = false;
    int attempts = 0;
    ULONGLONG lastAttemptTick = 0;
    bool directAttempted = false;
    bool directReady = false;
    ULONGLONG directLastAttemptTick = 0;
    HMODULE directModule = nullptr;
    void* directClient = nullptr;
    uint32_t directPipe = 0;
    uint32_t directUser = 0;
    void* directInput = nullptr;
};

std::mutex g_realSteamMutex;
RealSteamBridge g_realSteam;
size_t g_realSteamNextRetry = 0;

void ProbeRealSteamLocked() {
    if (g_realSteam.probed) {
        return;
    }
    g_realSteam.probed = true;
    HMODULE module = GetModuleHandleW(L"steam_api64.dll");
    if (!module) {
        module = LoadLibraryW(L"steam_api64.dll");
    }
    if (!module) {
        LogLine("REAL STEAM original module unavailable err=%lu\n", GetLastError());
        return;
    }
    g_realSteam.module = module;
    wchar_t modulePath[MAX_PATH]{};
    const DWORD modulePathLen = GetModuleFileNameW(module, modulePath, MAX_PATH);
    if (modulePathLen > 0) {
        LogLine("REAL STEAM module path=%s\n", WideToUtf8(modulePath).c_str());
    }
    wchar_t envValue[512]{};
    for (const wchar_t* name : {L"SteamAppId", L"SteamGameId", L"SteamOverlayGameId"}) {
        const DWORD len = GetEnvironmentVariableW(name, envValue, 512);
        LogLine("REAL STEAM env %s=%s\n", WideToUtf8(name).c_str(),
                len > 0 && len < 512 ? WideToUtf8(envValue).c_str() : "(unset)");
    }
    PatchRealDebugOutputImports(module);
    g_realSteam.init = reinterpret_cast<RealSteamInitFn>(
        GetProcAddress(module, "SteamAPI_Init"));
    g_realSteam.runCallbacks = reinterpret_cast<RealSteamVoidFn>(
        GetProcAddress(module, "SteamAPI_RunCallbacks"));
    g_realSteam.shutdown = reinterpret_cast<RealSteamVoidFn>(
        GetProcAddress(module, "SteamAPI_Shutdown"));
    g_realSteam.steamInputV006 = reinterpret_cast<RealSteamSteamInputV006Fn>(
        GetProcAddress(module, "SteamAPI_SteamInput_v006"));
    LogLine("REAL STEAM module=%p init=%p run=%p shutdown=%p input=%p\n",
            static_cast<void*>(module), reinterpret_cast<void*>(g_realSteam.init),
            reinterpret_cast<void*>(g_realSteam.runCallbacks),
            reinterpret_cast<void*>(g_realSteam.shutdown),
            reinterpret_cast<void*>(g_realSteam.steamInputV006));
}

HMODULE FindSteamClientModuleLocked() {
    HMODULE module = GetModuleHandleW(L"steamclient64.dll");
    if (module) {
        return module;
    }
    std::wstring path = ReadSteamRegistryString(
        HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", L"SteamClientDll64");
    if (path.empty()) {
        path = ReadSteamRegistryString(
            HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", L"SteamClientDll");
    }
    if (!path.empty()) {
        module = LoadLibraryW(path.c_str());
        if (module) {
            LogLine("REAL STEAM direct loaded steamclient from registry path\n");
            return module;
        }
        LogLine("REAL STEAM direct registry steamclient load failed err=%lu\n", GetLastError());
    }
    const std::wstring steamPath =
        ReadSteamRegistryString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    if (!steamPath.empty()) {
        const std::wstring candidate = steamPath + L"\\steamclient64.dll";
        module = LoadLibraryW(candidate.c_str());
        if (module) {
            LogLine("REAL STEAM direct loaded steamclient from SteamPath\n");
            return module;
        }
    }
    module = LoadLibraryW(L"steamclient64.dll");
    if (module) {
        LogLine("REAL STEAM direct loaded steamclient from default search path\n");
    }
    return module;
}

bool TryDirectSteamInputLocked(bool force) {
    if (g_nativeInputOnly) {
        return false;
    }
    if (g_realSteam.directReady && g_realSteam.directInput) {
        return true;
    }
    const ULONGLONG now = GetTickCount64();
    if (!force && g_realSteam.directAttempted &&
        now - g_realSteam.directLastAttemptTick < 1000) {
        return false;
    }
    g_realSteam.directAttempted = true;
    g_realSteam.directLastAttemptTick = now;
    HMODULE module = g_realSteam.directModule;
    if (!module) {
        module = FindSteamClientModuleLocked();
        g_realSteam.directModule = module;
    }
    if (!module) {
        LogLine("REAL STEAM direct bridge: steamclient64.dll unavailable err=%lu\n",
                GetLastError());
        return false;
    }
    auto createInterface = reinterpret_cast<SteamCreateInterfaceFn>(
        GetProcAddress(module, "CreateInterface"));
    if (!createInterface) {
        LogLine("REAL STEAM direct bridge: CreateInterface missing err=%lu\n", GetLastError());
        return false;
    }
    void* client = createInterface("SteamClient020", nullptr);
    LogLine("REAL STEAM direct bridge CreateInterface(SteamClient020)=%p\n", client);
    if (!client) {
        return false;
    }
    auto** vtable = *reinterpret_cast<void***>(client);
    if (!vtable || !vtable[0] || !vtable[2]) {
        LogLine("REAL STEAM direct bridge: invalid ISteamClient vtable=%p\n",
                static_cast<void*>(vtable));
        return false;
    }
    const auto createPipe = reinterpret_cast<SteamCreatePipeFn>(vtable[0]);
    const auto connectGlobal = reinterpret_cast<SteamConnectGlobalUserFn>(vtable[2]);
    const uint32_t pipe = createPipe(client);
    LogLine("REAL STEAM direct bridge CreateSteamPipe=%u\n", pipe);
    if (pipe == 0) {
        return false;
    }
    const uint32_t user = connectGlobal(client, pipe);
    LogLine("REAL STEAM direct bridge ConnectToGlobalUser=%u\n", user);
    if (user == 0) {
        if (vtable[1]) {
            reinterpret_cast<SteamReleasePipeFn>(vtable[1])(client, pipe);
        }
        return false;
    }
    void* input = nullptr;
    if (vtable[38]) {
        const auto getInput = reinterpret_cast<SteamGetInterfaceFn>(vtable[38]);
        input = getInput(client, user, pipe, "SteamInput006");
        LogLine("REAL STEAM direct bridge GetISteamInput(SteamInput006)=%p\n", input);
    }
    if (!input && vtable[12]) {
        const auto getGeneric = reinterpret_cast<SteamGetInterfaceFn>(vtable[12]);
        input = getGeneric(client, user, pipe, "SteamInput006");
        LogLine("REAL STEAM direct bridge GetISteamGenericInterface(SteamInput006)=%p\n", input);
    }
    if (!input) {
        if (vtable[4]) {
            reinterpret_cast<SteamReleaseUserFn>(vtable[4])(client, pipe, user);
        }
        if (vtable[1]) {
            reinterpret_cast<SteamReleasePipeFn>(vtable[1])(client, pipe);
        }
        return false;
    }
    g_realSteam.directClient = client;
    g_realSteam.directPipe = pipe;
    g_realSteam.directUser = user;
    g_realSteam.directInput = input;
    g_realSteam.directReady = true;
    LogLine("REAL STEAM direct bridge ready input=%p pipe=%u user=%u\n", input, pipe, user);
    return true;
}

bool EnsureRealSteamInitializedLocked(bool allowRetry) {
    if (g_nativeInputOnly) {
        return false;
    }
    if (g_realSteam.ready) {
        return true;
    }
    const ULONGLONG now = GetTickCount64();
    if (g_realSteam.tried) {
        if (!allowRetry || now - g_realSteam.lastAttemptTick < 500) {
            return false;
        }
    }
    g_realSteam.tried = true;
    g_realSteam.lastAttemptTick = now;
    ++g_realSteam.attempts;
    ProbeRealSteamLocked();
    if (!g_realSteam.init || !g_realSteam.steamInputV006) {
        if (g_realSteam.attempts <= 24) {
            LogLine("REAL STEAM required exports missing; SteamInput uses offline stub\n");
        }
        return false;
    }
    const bool ok = g_realSteam.init();
    g_realSteam.ready = ok;
    if (ok || g_realSteam.attempts <= 24) {
        LogLine("REAL STEAM SteamAPI_Init attempt=%d -> %d\n", g_realSteam.attempts,
                ok ? 1 : 0);
    }
    if (!ok && g_realSteam.attempts <= 24) {
        LogLine("REAL STEAM init failed attempt=%d steamclient=%p\n", g_realSteam.attempts,
                static_cast<void*>(FindSteamClientModuleLocked()));
    }
    return ok;
}

bool EnsureRealSteamInitialized(bool allowRetry = true) {
    std::lock_guard<std::mutex> lock(g_realSteamMutex);
    return EnsureRealSteamInitializedLocked(allowRetry);
}

void MaybeRetryRealSteamScheduled() {
    if (g_nativeInputOnly) {
        return;
    }
    static const ULONGLONG kRetryMs[] = {
        3000, 8000, 15000, 25000, 35000, 42000, 50000, 65000, 90000, 120000,
    };
    std::lock_guard<std::mutex> lock(g_realSteamMutex);
    if (g_realSteam.ready) {
        return;
    }
    const size_t count = sizeof(kRetryMs) / sizeof(kRetryMs[0]);
    if (g_realSteamNextRetry >= count) {
        return;
    }
    const ULONGLONG elapsed = g_startTick ? (GetTickCount64() - g_startTick) : 0;
    while (g_realSteamNextRetry < count && elapsed >= kRetryMs[g_realSteamNextRetry]) {
        const size_t index = g_realSteamNextRetry++;
        const bool ok = EnsureRealSteamInitializedLocked(true);
        LogLine("REAL STEAM scheduled retry index=%zu elapsed=%llums -> %d\n", index, elapsed,
                ok ? 1 : 0);
    }
}

void* GetRealSteamInput006() {
    std::lock_guard<std::mutex> lock(g_realSteamMutex);
    if (g_realSteam.ready && g_realSteam.steamInputV006) {
        return g_realSteam.steamInputV006();
    }
    if (g_realSteam.directReady && g_realSteam.directInput) {
        return g_realSteam.directInput;
    }
    return nullptr;
}

void* AcquireRealSteamInput006() {
    if (g_nativeInputOnly) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_realSteamMutex);
    if (!g_realSteam.ready) {
        EnsureRealSteamInitializedLocked(true);
    }
    if (g_realSteam.ready && g_realSteam.steamInputV006) {
        return g_realSteam.steamInputV006();
    }
    if (!g_realSteam.directReady) {
        TryDirectSteamInputLocked(false);
    }
    if (g_realSteam.directReady && g_realSteam.directInput) {
        return g_realSteam.directInput;
    }
    return nullptr;
}

void CallRealSteamRunCallbacks() {
    if (g_nativeInputOnly) {
        return;
    }
    RealSteamVoidFn callback = nullptr;
    bool realReady = false;
    void* directInput = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_realSteamMutex);
        realReady = g_realSteam.ready;
        callback = realReady ? g_realSteam.runCallbacks : nullptr;
        directInput = g_realSteam.directReady ? g_realSteam.directInput : nullptr;
    }
    if (realReady && callback) {
        callback();
        return;
    }
    if (directInput) {
        void** vtable = *reinterpret_cast<void***>(directInput);
        if (vtable && vtable[2]) {
            reinterpret_cast<SteamInputRunFrameFn>(vtable[2])(directInput);
        }
    }
}

void ShutdownRealSteam() {
    if (g_nativeInputOnly) {
        return;
    }
    RealSteamVoidFn shutdown = nullptr;
    bool realReady = false;
    void* directClient = nullptr;
    uint32_t directPipe = 0;
    uint32_t directUser = 0;
    {
        std::lock_guard<std::mutex> lock(g_realSteamMutex);
        realReady = g_realSteam.ready;
        if (realReady) {
            shutdown = g_realSteam.shutdown;
            g_realSteam.ready = false;
        }
        if (g_realSteam.directReady) {
            directClient = g_realSteam.directClient;
            directPipe = g_realSteam.directPipe;
            directUser = g_realSteam.directUser;
            g_realSteam.directReady = false;
        }
    }
    if (realReady && shutdown) {
        shutdown();
    }
    if (directClient && directPipe) {
        auto** vtable = *reinterpret_cast<void***>(directClient);
        if (vtable) {
            if (directUser && vtable[4]) {
                reinterpret_cast<SteamReleaseUserFn>(vtable[4])(directClient, directPipe,
                                                               directUser);
            }
            if (vtable[1]) {
                reinterpret_cast<SteamReleasePipeFn>(vtable[1])(directClient, directPipe);
            }
        }
    }
    LogLine("REAL STEAM Shutdown complete\n");
}

}  // namespace

extern "C" uint64_t __cdecl steam_shim_dispatch(uint64_t self, uint64_t a1, uint64_t a2,
                                                uint64_t a3, uint32_t combinedId) {
    const uint32_t interfaceId = combinedId >> 16;
    const uint32_t method = combinedId & 0xFFFFu;
    if (interfaceId < kMaxInterfaces && method < kMethodsPerInterface) {
        const uint32_t count = ++g_callCounts[interfaceId][method];
        if (count <= 8 || count == 64 || count == 1024) {
            std::lock_guard<std::mutex> lock(g_mutex);
            const char* name = interfaceId < g_interfaceNames.size()
                                   ? g_interfaceNames[interfaceId].c_str()
                                   : "?";
            LogLine("CALL %s[%u].%u #%u self=%llx a1=%llx a2=%llx a3=%llx\n",
                    name, interfaceId, method, count,
                    static_cast<unsigned long long>(self),
                    static_cast<unsigned long long>(a1),
                    static_cast<unsigned long long>(a2),
                    static_cast<unsigned long long>(a3));
        }
    }

    if (interfaceId < kMaxInterfaces) {
        switch (g_interfaceKinds[interfaceId]) {
            case IK_APPS:
                return DispatchApps(method, a1, a2, a3);
            case IK_UTILS:
                return DispatchUtils(method, a1, a2, a3);
            case IK_USER:
                return DispatchUser(method, a1, a2, a3);
            case IK_FRIENDS:
                return DispatchFriends(method, a1, a2, a3);
            case IK_INPUT:
                return DispatchInput(method, a1, a2, a3);
            case IK_MATCHMAKING:
                return DispatchMatchmaking(method, a1, a2, a3);
            case IK_NETWORKING_MESSAGES:
                return DispatchNetworkingMessages(method, a1, a2, a3);
            case IK_NETWORKING_SOCKETS:
                return DispatchNetworkingSockets(method, a1, a2, a3);
            case IK_USERSTATS:
                return DispatchUserStats(method, a1, a2, a3);
            case IK_INVENTORY:
                return DispatchInventory(method, a1, a2, a3);
            case IK_REMOTE_STORAGE:
                return DispatchRemoteStorage(method, a1, a2, a3);
            default:
                break;
        }
    }
    return 0;
}

extern "C" __declspec(dllexport) int SteamAPI_GetHSteamUser() {
    return 1;
}

extern "C" __declspec(dllexport) int SteamAPI_GetHSteamPipe() {
    return 1;
}

extern "C" __declspec(dllexport) bool SteamAPI_Init() {
    LogLine("EXPORT SteamAPI_Init\n");
    EnsureRealSteamInitialized();
    return true;
}

extern "C" __declspec(dllexport) bool SteamAPI_InitSafe() {
    LogLine("EXPORT SteamAPI_InitSafe\n");
    EnsureRealSteamInitialized();
    return true;
}

extern "C" __declspec(dllexport) bool SteamAPI_IsSteamRunning() {
    return true;
}

extern "C" __declspec(dllexport) bool SteamAPI_RestartAppIfNecessary(uint32_t appId) {
    LogLine("EXPORT SteamAPI_RestartAppIfNecessary app=%u\n", appId);
    return false;
}

extern "C" __declspec(dllexport) void SteamAPI_RegisterCallResult(void* callback,
                                                                  uint64_t callHandle) {
    const int callbackId =
        callback ? *reinterpret_cast<int*>(static_cast<BYTE*>(callback) + 0xC) : -1;
    if (g_registerLogs < 64) {
        ++g_registerLogs;
        LogLine("EXPORT RegisterCallResult cb=%p handle=%llx iCallback=%d\n", callback,
                static_cast<unsigned long long>(callHandle), callbackId);
    }
    if (!callback || callHandle == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_callResults[callHandle] = callback;
}

extern "C" __declspec(dllexport) void SteamAPI_UnregisterCallResult(void* callback,
                                                                    uint64_t callHandle) {
    if (g_registerLogs < 64) {
        ++g_registerLogs;
        LogLine("EXPORT UnregisterCallResult cb=%p handle=%llx\n", callback,
                static_cast<unsigned long long>(callHandle));
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    auto found = g_callResults.find(callHandle);
    if (found != g_callResults.end() && found->second == callback) {
        g_callResults.erase(found);
    }
}

extern "C" __declspec(dllexport) void SteamAPI_RegisterCallback(void* callback,
                                                                int callbackId) {
    const int objectCallbackId =
        callback ? *reinterpret_cast<int*>(static_cast<BYTE*>(callback) + 0xC) : -1;
    if (g_registerLogs < 64) {
        ++g_registerLogs;
        LogLine("EXPORT RegisterCallback cb=%p id=%d objectId=%d\n", callback, callbackId,
                objectCallbackId);
    }
    if (!callback) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& entry : g_registeredCallbacks) {
        if (entry.callback == callback) {
            entry.callbackId = callbackId;
            return;
        }
    }
    g_registeredCallbacks.push_back(RegisteredCallback{callback, callbackId});
}

extern "C" __declspec(dllexport) void SteamAPI_UnregisterCallback(void* callback) {
    if (g_registerLogs < 64) {
        ++g_registerLogs;
        LogLine("EXPORT UnregisterCallback cb=%p\n", callback);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto it = g_registeredCallbacks.begin(); it != g_registeredCallbacks.end(); ++it) {
        if (it->callback == callback) {
            g_registeredCallbacks.erase(it);
            break;
        }
    }
}

extern "C" __declspec(dllexport) void SteamAPI_RunCallbacks() {
    const ULONGLONG nowTick = GetTickCount64();
    if (nowTick - g_lastModulePatchTick >= 1000) {
        g_lastModulePatchTick = nowTick;
        PatchNetworkImportsAllModules();
    }
    std::vector<PendingCallResult> pending;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        pending.swap(g_pendingCallResults);
    }
    std::vector<PendingCallResult> requeue;
    for (auto& call : pending) {
        void* callback = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto found = g_callResults.find(call.handle);
            if (found != g_callResults.end()) {
                callback = found->second;
                g_callResults.erase(found);
            }
        }
        if (!callback) {
            ++call.retryCount;
            if (call.retryCount <= 600) {
                requeue.push_back(std::move(call));
            } else if (g_noCallbackLogs < 16) {
                ++g_noCallbackLogs;
                LogLine("RunCallbacks handle=%llx dropped after retries\n",
                        static_cast<unsigned long long>(call.handle));
            }
            continue;
        }
        void** vtable = *reinterpret_cast<void***>(callback);
        if (!vtable || !vtable[0]) {
            LogLine("RunCallbacks cb=%p null vtable\n", callback);
            continue;
        }
        const int callbackId = *reinterpret_cast<int*>(static_cast<BYTE*>(callback) + 0xC);
        using RunResultFn = void (*)(void*, void*, bool, uint64_t);
        auto run = reinterpret_cast<RunResultFn>(vtable[0]);
        if (g_dispatchLogs < 64) {
            ++g_dispatchLogs;
            LogLine("RunCallbacks dispatch handle=%llx cb=%p iCallback=%d size=%zu vt0=%p\n",
                    static_cast<unsigned long long>(call.handle), callback, callbackId,
                    call.payload.size(), reinterpret_cast<void*>(vtable[0]));
        }
        run(callback, call.payload.empty() ? nullptr : call.payload.data(), call.ioFailure,
            call.handle);
    }
    if (!requeue.empty()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto& call : requeue) {
            g_pendingCallResults.push_back(std::move(call));
        }
    }

    std::vector<PendingBroadcast> broadcasts;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        broadcasts.swap(g_pendingBroadcasts);
    }
    for (auto& event : broadcasts) {
        std::vector<void*> targets;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (const auto& entry : g_registeredCallbacks) {
                if (entry.callbackId == event.callbackId) {
                    targets.push_back(entry.callback);
                }
            }
        }
        for (void* callback : targets) {
            void** vtable = *reinterpret_cast<void***>(callback);
            if (!vtable || !vtable[0]) {
                continue;
            }
            using RunCallbackFn = void (*)(void*, void*, bool, uint64_t);
            auto run = reinterpret_cast<RunCallbackFn>(vtable[0]);
            LogLine("RunCallbacks broadcast id=%d cb=%p size=%zu\n", event.callbackId,
                    callback, event.payload.size());
            run(callback, event.payload.empty() ? nullptr : event.payload.data(), false, 0);
        }
    }
    MaybeRetryRealSteamScheduled();
    CallRealSteamRunCallbacks();
}

// After SteamAPI_Shutdown the game still takes a while to exit. This thread
// only writes a heartbeat line every 5 s (with the process thread count) so the
// log shows how long the process lingers and whether anything else ran.
DWORD CountProcessThreads() {
    const DWORD pid = GetCurrentProcessId();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD count = 0;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID == pid) {
                ++count;
            }
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return count;
}

DWORD WINAPI ShutdownHeartbeatThread(LPVOID) {
    for (int elapsed = 5; elapsed <= 180; elapsed += 5) {
        Sleep(5000);
        LogLine("TRACE post-shutdown alive +%ds threads=%lu\n", elapsed, CountProcessThreads());
    }
    return 0;
}

void StartShutdownHeartbeat() {
    static LONG started = 0;
    if (InterlockedExchange(&started, 1) != 0) {
        return;
    }
    HANDLE thread = CreateThread(nullptr, 0, ShutdownHeartbeatThread, nullptr, 0, nullptr);
    if (thread) {
        CloseHandle(thread);
    }
}

extern "C" __declspec(dllexport) void SteamAPI_Shutdown() {
    LogLine("EXPORT SteamAPI_Shutdown threads=%lu\n", CountProcessThreads());
    InterlockedExchange(&g_callbackStopRequested, 1);
    HANDLE eventHandle = g_callbackEvent;
    if (eventHandle) {
        SetEvent(eventHandle);
    }
    HANDLE thread = g_callbackThread;
    g_callbackThread = nullptr;
    if (thread) {
        if (GetCurrentThreadId() != g_callbackThreadId) {
            WaitForSingleObject(thread, 2000);
        }
        CloseHandle(thread);
    }
    {
        std::lock_guard<std::mutex> lock(g_callbackMutex);
        g_callbackQueue.clear();
    }
    ShutdownRealSteam();
    LogLine("EXPORT SteamAPI_Shutdown complete\n");
    StartShutdownHeartbeat();
}

extern "C" __declspec(dllexport) void* SteamInternal_ContextInit(void* contextInitData) {
    if (!contextInitData) {
        return nullptr;
    }
    auto** slot = reinterpret_cast<void**>(static_cast<BYTE*>(contextInitData) + 0x10);
    if (*slot == nullptr) {
        using InitCallback = void (*)(void*);
        auto callback = *reinterpret_cast<InitCallback*>(contextInitData);
        if (callback) {
            callback(slot);
        }
    }
    return slot;
}

extern "C" __declspec(dllexport) void* SteamInternal_FindOrCreateUserInterface(
    int hSteamUser, const char* version) {
    if (version && std::strcmp(version, "SteamInput006") == 0) {
        if (void* realInput = AcquireRealSteamInput006()) {
            LogLine("EXPORT FindOrCreateUserInterface user=%d version=%s -> %p (real SteamInput)\n",
                    hSteamUser, version, realInput);
            return realInput;
        }
    }
    (void)hSteamUser;
    FakeObject* object = GetOrCreateInterface(version);
    LogLine("EXPORT FindOrCreateUserInterface version=%s -> %p\n",
            version ? version : "(null)", static_cast<void*>(object));
    return object;
}

extern "C" __declspec(dllexport) void MHWS_ProxyLog(const char* text) {
    if (text && *text) {
        LogLine("PROXY %s\n", text);
    }
}

extern "C" __declspec(dllexport) int MHWS_PatchSteamImports() {
    HMODULE mainModule = GetModuleHandleW(nullptr);
    HMODULE selfModule = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&MHWS_PatchSteamImports), &selfModule)) {
        LogLine("PROXY steam IAT patch failed: cannot resolve shim module err=%lu\n",
                GetLastError());
        return 0;
    }
    if (!mainModule) {
        return 0;
    }
    auto* base = reinterpret_cast<BYTE*>(mainModule);
    auto* dosHeader = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE) {
        return 0;
    }
    auto* ntHeaders = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE) {
        return 0;
    }
    const auto& importDir =
        ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (importDir.VirtualAddress == 0 || importDir.Size == 0) {
        return 0;
    }
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importDir.VirtualAddress);
    int patched = 0;
    int missing = 0;
    for (; descriptor->Name != 0; ++descriptor) {
        const char* dllName = reinterpret_cast<const char*>(base + descriptor->Name);
        if (_stricmp(dllName, "steam_api64.dll") != 0) {
            continue;
        }
        const DWORD nameThunkRva =
            descriptor->OriginalFirstThunk ? descriptor->OriginalFirstThunk : descriptor->FirstThunk;
        auto* nameThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + nameThunkRva);
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
        for (; nameThunk->u1.Function != 0; ++nameThunk, ++iatThunk) {
            if ((nameThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) != 0) {
                continue;
            }
            auto* importByName =
                reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + nameThunk->u1.AddressOfData);
            const char* importName = reinterpret_cast<const char*>(importByName->Name);
            void* replacement = reinterpret_cast<void*>(GetProcAddress(selfModule, importName));
            if (!replacement) {
                ++missing;
                LogLine("PROXY steam IAT missing export %s\n", importName);
                continue;
            }
            void* original = reinterpret_cast<void*>(iatThunk->u1.Function);
            if (original == replacement) {
                continue;
            }
            DWORD oldProtect = 0;
            if (!VirtualProtect(&iatThunk->u1.Function, sizeof(void*), PAGE_READWRITE,
                                &oldProtect)) {
                continue;
            }
            iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
            DWORD restoredProtect = 0;
            VirtualProtect(&iatThunk->u1.Function, sizeof(void*), oldProtect, &restoredProtect);
            ++patched;
        }
    }
    LogLine("PROXY steam IAT patched=%d missing=%d\n", patched, missing);
    return patched;
}

// ---------------------------------------------------------------------------
// One-shot game patches: OBT period gate bypass, null-safe circle list, teardown guard.
// ---------------------------------------------------------------------------

static DWORD WINAPI ApplyGamePatchesThread(LPVOID) {
    Sleep(100);
    wchar_t modulePath[MAX_PATH]{};
    const DWORD modulePathLength =
        GetModuleFileNameW(nullptr, modulePath, static_cast<DWORD>(MAX_PATH));
    const wchar_t* moduleName = modulePathLength > 0 ? wcsrchr(modulePath, L'\\') : nullptr;
    if (!moduleName || _wcsicmp(moduleName + 1, L"MonsterHunterWilds.exe") != 0) {
        return 0;
    }
    HMODULE mainModule = GetModuleHandleW(nullptr);
    if (!mainModule) {
        return 0;
    }
    BYTE* base = reinterpret_cast<BYTE*>(mainModule);
    PatchObtPeriodGate(base);
    PatchCircleListNullSafe(base);
    PatchTeardownVirtualGuards(base);
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_startTick = GetTickCount64();
        g_nativeInputOnly = CommandLineRequestsNativeInput();
        EnsureInstallDir();
        LogLine("=== steam shim attached pid=%lu ===\n", GetCurrentProcessId());
        if (g_nativeInputOnly) {
            LogLine("NATIVE INPUT mode active; real SteamInput bridge disabled\n");
        }
        PatchNetworkImports();
        HANDLE patchThread = CreateThread(nullptr, 0, ApplyGamePatchesThread, nullptr, 0, nullptr);
        if (patchThread) {
            CloseHandle(patchThread);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        InterlockedExchange(&g_callbackStopRequested, 1);
        HANDLE eventHandle = g_callbackEvent;
        if (eventHandle) {
            SetEvent(eventHandle);
        }
    }
    return TRUE;
}
