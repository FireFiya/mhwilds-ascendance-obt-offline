#include <windows.h>
#include <psapi.h>
#include <winternl.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct PeInfo {
    ULONG_PTR imageBase = 0;
    DWORD importRva = 0;
    DWORD importSize = 0;
    DWORD exportRva = 0;
    DWORD exportSize = 0;
};

bool ReadRemote(HANDLE process, ULONG_PTR address, void* buffer, SIZE_T size) {
    SIZE_T read = 0;
    return ReadProcessMemory(process, reinterpret_cast<LPCVOID>(address), buffer, size, &read) &&
           read == size;
}

bool WriteRemote(HANDLE process, ULONG_PTR address, const void* buffer, SIZE_T size) {
    SIZE_T written = 0;
    return WriteProcessMemory(process, reinterpret_cast<LPVOID>(address), buffer, size, &written) &&
           written == size;
}

bool ReadRemoteString(HANDLE process, ULONG_PTR address, std::string& out) {
    out.clear();
    for (int i = 0; i < 1024; ++i) {
        char c = 0;
        if (!ReadRemote(process, address + i, &c, 1)) {
            return false;
        }
        if (c == 0) {
            return true;
        }
        out.push_back(c);
    }
    return false;
}

bool ParseRemotePe(HANDLE process, ULONG_PTR base, PeInfo& info) {
    IMAGE_DOS_HEADER dos{};
    if (!ReadRemote(process, base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    IMAGE_NT_HEADERS64 nt{};
    const ULONG_PTR ntAddress = base + static_cast<ULONG_PTR>(dos.e_lfanew);
    if (!ReadRemote(process, ntAddress, &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    info.imageBase = base;
    info.importRva = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    info.importSize = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size;
    info.exportRva = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
    info.exportSize = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
    return true;
}

bool ReadRemoteExports(HANDLE process, ULONG_PTR moduleBase,
                       std::unordered_map<std::string, ULONG_PTR>& exports) {
    PeInfo pe;
    if (!ParseRemotePe(process, moduleBase, pe) || pe.exportRva == 0 || pe.exportSize == 0) {
        return false;
    }
    IMAGE_EXPORT_DIRECTORY exportDir{};
    if (!ReadRemote(process, moduleBase + pe.exportRva, &exportDir, sizeof(exportDir))) {
        return false;
    }
    const ULONG_PTR namesAddress = moduleBase + exportDir.AddressOfNames;
    const ULONG_PTR ordinalsAddress = moduleBase + exportDir.AddressOfNameOrdinals;
    const ULONG_PTR functionsAddress = moduleBase + exportDir.AddressOfFunctions;

    for (DWORD i = 0; i < exportDir.NumberOfNames; ++i) {
        DWORD nameRva = 0;
        WORD ordinal = 0;
        if (!ReadRemote(process, namesAddress + i * sizeof(DWORD), &nameRva, sizeof(nameRva)) ||
            !ReadRemote(process, ordinalsAddress + i * sizeof(WORD), &ordinal, sizeof(ordinal))) {
            return false;
        }
        std::string name;
        if (!ReadRemoteString(process, moduleBase + nameRva, name)) {
            continue;
        }
        DWORD functionRva = 0;
        if (!ReadRemote(process, functionsAddress + ordinal * sizeof(DWORD), &functionRva,
                        sizeof(functionRva))) {
            return false;
        }
        exports[name] = moduleBase + functionRva;
    }
    return !exports.empty();
}

std::wstring BaseNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring DirectoryOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : path.substr(0, slash);
}

bool FileExistsW(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool DirectoryExistsW(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring FullPathW(const std::wstring& path) {
    if (path.empty()) {
        return path;
    }
    std::vector<wchar_t> buffer(32768, L'\0');
    const DWORD length =
        GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (length == 0 || length >= buffer.size()) {
        return path;
    }
    return std::wstring(buffer.data(), length);
}

std::wstring ReadEnvValueW(const wchar_t* name) {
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

void AppendUtf8LineToFile(const std::wstring& path, const std::wstring& line) {
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, line.c_str(),
                                           static_cast<int>(line.size()), nullptr, 0, nullptr,
                                           nullptr);
    if (needed > 0) {
        std::string utf8(static_cast<size_t>(needed), '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()),
                            utf8.data(), needed, nullptr, nullptr);
        DWORD written = 0;
        WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
    CloseHandle(file);
}

bool FindRemoteModule(HANDLE process, const std::wstring& moduleName, ULONG_PTR& baseOut) {
    HMODULE modules[1024]{};
    DWORD needed = 0;
    if (!EnumProcessModulesEx(process, modules, sizeof(modules), &needed, LIST_MODULES_ALL)) {
        return false;
    }
    const DWORD count = needed / sizeof(HMODULE);
    for (DWORD i = 0; i < count; ++i) {
        wchar_t name[MAX_PATH]{};
        if (!GetModuleBaseNameW(process, modules[i], name, MAX_PATH)) {
            continue;
        }
        if (_wcsicmp(name, moduleName.c_str()) == 0) {
            baseOut = reinterpret_cast<ULONG_PTR>(modules[i]);
            return true;
        }
    }
    return false;
}

bool ResolveRemoteFunction(HANDLE process, const wchar_t* moduleName, const char* functionName,
                           ULONG_PTR& addressOut) {
    HMODULE localModule = GetModuleHandleW(moduleName);
    if (!localModule) {
        return false;
    }
    FARPROC localFunction = GetProcAddress(localModule, functionName);
    if (!localFunction) {
        return false;
    }
    HMODULE containingModule = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(localFunction), &containingModule)) {
        return false;
    }
    wchar_t localPath[MAX_PATH]{};
    if (!GetModuleFileNameW(containingModule, localPath, MAX_PATH)) {
        return false;
    }
    const std::wstring baseName = BaseNameOf(localPath);
    ULONG_PTR remoteBase = 0;
    if (!FindRemoteModule(process, baseName, remoteBase)) {
        return false;
    }
    const ULONG_PTR offset = reinterpret_cast<ULONG_PTR>(localFunction) -
                             reinterpret_cast<ULONG_PTR>(containingModule);
    addressOut = remoteBase + offset;
    return true;
}

bool PatchSteamIat(HANDLE process, ULONG_PTR gameBase, ULONG_PTR shimBase, int& patchedCount) {
    PeInfo gamePe;
    if (!ParseRemotePe(process, gameBase, gamePe) || gamePe.importRva == 0) {
        std::printf("patch: failed to parse game PE or import directory\n");
        return false;
    }

    std::unordered_map<std::string, ULONG_PTR> shimExports;
    if (!ReadRemoteExports(process, shimBase, shimExports)) {
        std::printf("patch: failed to read shim exports\n");
        return false;
    }
    std::printf("patch: shim exports=%zu\n", shimExports.size());

    const ULONG_PTR importAddress = gameBase + gamePe.importRva;
    const size_t maxDescriptors = gamePe.importSize / sizeof(IMAGE_IMPORT_DESCRIPTOR) + 1;
    for (size_t i = 0; i < maxDescriptors; ++i) {
        IMAGE_IMPORT_DESCRIPTOR descriptor{};
        if (!ReadRemote(process, importAddress + i * sizeof(descriptor), &descriptor,
                        sizeof(descriptor))) {
            std::printf("patch: failed to read import descriptor\n");
            return false;
        }
        if (descriptor.Name == 0) {
            break;
        }
        std::string dllName;
        if (!ReadRemoteString(process, gameBase + descriptor.Name, dllName)) {
            continue;
        }
        if (_stricmp(dllName.c_str(), "steam_api64.dll") != 0) {
            continue;
        }
        std::printf("patch: found steam import descriptor name=%s\n", dllName.c_str());
        const DWORD lookupRva = descriptor.OriginalFirstThunk != 0
                                    ? descriptor.OriginalFirstThunk
                                    : descriptor.FirstThunk;
        for (size_t index = 0;; ++index) {
            ULONG_PTR ordinalOrName = 0;
            const ULONG_PTR lookupAddress =
                gameBase + lookupRva + index * sizeof(ULONG_PTR);
            if (!ReadRemote(process, lookupAddress, &ordinalOrName, sizeof(ordinalOrName))) {
                std::printf("patch: failed reading lookup entry %zu\n", index);
                return false;
            }
            if (ordinalOrName == 0) {
                break;
            }
            if (IMAGE_SNAP_BY_ORDINAL(ordinalOrName)) {
                std::printf("patch: ordinal import at index %zu is unsupported\n", index);
                return false;
            }
            const ULONG_PTR nameAddress =
                gameBase + ordinalOrName + offsetof(IMAGE_IMPORT_BY_NAME, Name);
            std::string functionName;
            if (!ReadRemoteString(process, nameAddress, functionName)) {
                std::printf("patch: failed to read import name at index %zu\n", index);
                return false;
            }
            auto found = shimExports.find(functionName);
            if (found == shimExports.end()) {
                std::printf("patch: missing shim export '%s'\n", functionName.c_str());
                return false;
            }
            const ULONG_PTR iatSlot = gameBase + descriptor.FirstThunk +
                                      index * sizeof(ULONG_PTR);
            ULONG_PTR oldValue = 0;
            if (!ReadRemote(process, iatSlot, &oldValue, sizeof(oldValue))) {
                std::printf("patch: failed reading IAT slot %zu\n", index);
                return false;
            }
            DWORD oldProtect = 0;
            if (!VirtualProtectEx(process, reinterpret_cast<LPVOID>(iatSlot),
                                  sizeof(ULONG_PTR), PAGE_READWRITE, &oldProtect)) {
                std::printf("patch: VirtualProtectEx failed for %s err=%lu\n",
                            functionName.c_str(), GetLastError());
                return false;
            }
            const ULONG_PTR newValue = found->second;
            const bool written = WriteRemote(process, iatSlot, &newValue, sizeof(newValue));
            DWORD ignored = 0;
            VirtualProtectEx(process, reinterpret_cast<LPVOID>(iatSlot), sizeof(ULONG_PTR),
                             oldProtect, &ignored);
            if (!written) {
                std::printf("patch: WriteRemote failed for %s err=%lu\n", functionName.c_str(),
                            GetLastError());
                return false;
            }
            FlushInstructionCache(process, reinterpret_cast<LPCVOID>(iatSlot), sizeof(newValue));
            std::printf("patch: %s slot=%llx old=%llx new=%llx\n", functionName.c_str(),
                        static_cast<unsigned long long>(iatSlot),
                        static_cast<unsigned long long>(oldValue),
                        static_cast<unsigned long long>(newValue));
            ++patchedCount;
        }
        return patchedCount > 0;
    }
    std::printf("patch: steam_api64.dll import descriptor not found\n");
    return false;
}

bool ClearDebugFlags(HANDLE process) {
    using NtQueryInformationProcessFn = NTSTATUS(NTAPI*)(HANDLE, PROCESSINFOCLASS, PVOID, ULONG,
                                                         PULONG);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) {
        return false;
    }
    auto query = reinterpret_cast<NtQueryInformationProcessFn>(
        GetProcAddress(ntdll, "NtQueryInformationProcess"));
    if (!query) {
        return false;
    }
    PROCESS_BASIC_INFORMATION pbi{};
    ULONG returned = 0;
    if (query(process, ProcessBasicInformation, &pbi, sizeof(pbi), &returned) != 0 ||
        !pbi.PebBaseAddress) {
        return false;
    }
    BYTE zero = 0;
    WriteRemote(process, reinterpret_cast<ULONG_PTR>(pbi.PebBaseAddress) + 2, &zero, 1);
    ULONG globalFlag = 0;
    WriteRemote(process, reinterpret_cast<ULONG_PTR>(pbi.PebBaseAddress) + 0xBC, &globalFlag,
                sizeof(globalFlag));
    return true;
}

void AppendContext(const CONTEXT& ctx, const char* label) {
    std::printf("%s rip=%016llx rsp=%016llx rcx=%016llx rdx=%016llx\n", label,
                static_cast<unsigned long long>(ctx.Rip),
                static_cast<unsigned long long>(ctx.Rsp),
                static_cast<unsigned long long>(ctx.Rcx),
                static_cast<unsigned long long>(ctx.Rdx));
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    bool checkOnly = false;
    int argBase = 1;
    if (argc >= 2 && _wcsicmp(argv[1], L"--check") == 0) {
        checkOnly = true;
        argBase = 2;
    }

    std::wstring exePath;
    std::wstring shimPath;
    std::wstring shimLog;
    if (argc - argBase >= 2) {
        exePath = argv[argBase];
        shimPath = argv[argBase + 1];
        shimLog = argc - argBase >= 3
                      ? argv[argBase + 2]
                      : (DirectoryOf(shimPath) + L"\\steam_shim_calls.log");
    } else if (argc - argBase == 0) {
        wchar_t selfPath[32768]{};
        const DWORD selfLength =
            GetModuleFileNameW(nullptr, selfPath, static_cast<DWORD>(_countof(selfPath)));
        if (selfLength == 0 || selfLength >= _countof(selfPath)) {
            std::fwprintf(stderr, L"failed to resolve launcher path\n");
            return 2;
        }
        const std::wstring selfDir = DirectoryOf(std::wstring(selfPath, selfLength));
        const std::wstring parentDir = DirectoryOf(selfDir);
        const std::vector<std::wstring> gameCandidates = {
            selfDir + L"\\MonsterHunterWilds.exe",
            parentDir + L"\\MonsterHunterWilds.exe",
        };
        for (const auto& candidate : gameCandidates) {
            if (FileExistsW(candidate)) {
                exePath = candidate;
                break;
            }
        }
        const std::vector<std::wstring> shimCandidates = {
            selfDir + L"\\mhws_steam_shim.dll",
            selfDir + L"\\mhws_offline\\mhws_steam_shim.dll",
            parentDir + L"\\mhws_steam_shim.dll",
            parentDir + L"\\mhws_offline\\mhws_steam_shim.dll",
        };
        for (const auto& candidate : shimCandidates) {
            if (FileExistsW(candidate)) {
                shimPath = candidate;
                break;
            }
        }
        if (exePath.empty()) {
            std::fwprintf(stderr,
                          L"MonsterHunterWilds.exe not found. Put this launcher inside the Demo "
                          L"root or its mhws_offline folder.\n");
            for (const auto& candidate : gameCandidates) {
                std::fwprintf(stderr, L"checked: %ls\n", candidate.c_str());
            }
            return 2;
        }
        if (shimPath.empty()) {
            std::fwprintf(stderr, L"mhws_steam_shim.dll not found next to the launcher.\n");
            for (const auto& candidate : shimCandidates) {
                std::fwprintf(stderr, L"checked: %ls\n", candidate.c_str());
            }
            return 2;
        }
        shimLog = DirectoryOf(shimPath) + L"\\steam_shim_calls.log";
    } else {
        std::fwprintf(stderr,
                      L"usage: inject_launcher.exe [--check] [<game.exe> <shim.dll> [logfile]]\n");
        return 2;
    }

    exePath = FullPathW(exePath);
    shimPath = FullPathW(shimPath);
    shimLog = FullPathW(shimLog);
    const std::wstring assetDir = DirectoryOf(shimPath) + L"\\assets";
    const bool filesOk = FileExistsW(exePath) && FileExistsW(shimPath) &&
                         DirectoryExistsW(assetDir);
    if (checkOnly) {
        std::wprintf(L"game=%ls\nshim=%ls\nlog=%ls\nassets=%ls\ncheck=%ls\n",
                     exePath.c_str(), shimPath.c_str(), shimLog.c_str(), assetDir.c_str(),
                     filesOk ? L"OK" : L"FAILED");
        return filesOk ? 0 : 2;
    }
    if (!filesOk) {
        std::fwprintf(stderr, L"missing file: game=%ls shim=%ls assets=%ls\n", exePath.c_str(),
                      shimPath.c_str(), assetDir.c_str());
        return 2;
    }
    const std::wstring workDir = DirectoryOf(exePath);

    const std::wstring inheritedSteamAppId = ReadEnvValueW(L"SteamAppId");
    const std::wstring inheritedSteamGameId = ReadEnvValueW(L"SteamGameId");
    const std::wstring inheritedOverlayGameId = ReadEnvValueW(L"SteamOverlayGameId");
    AppendUtf8LineToFile(
        shimLog,
        L"INJECT inherited SteamAppId=" + (inheritedSteamAppId.empty() ? L"(unset)" : inheritedSteamAppId) +
            L" SteamGameId=" + (inheritedSteamGameId.empty() ? L"(unset)" : inheritedSteamGameId) +
            L" SteamOverlayGameId=" +
            (inheritedOverlayGameId.empty() ? L"(unset)" : inheritedOverlayGameId) + L"\r\n");

    SetEnvironmentVariableW(L"SteamAppId", L"3065170");
    SetEnvironmentVariableW(L"SteamGameId", L"3065170");
    SetEnvironmentVariableW(L"MHWS_SHIM_LOG", shimLog.c_str());

    const std::wstring gameArgs = L"/HID/UseISteamInput:False";
    AppendUtf8LineToFile(shimLog, L"INJECT game_args=" + gameArgs + L"\r\n");
    const std::wstring gameCommandLine = L"\"" + exePath + L"\" " + gameArgs;
    std::vector<wchar_t> commandLine(gameCommandLine.begin(), gameCommandLine.end());
    commandLine.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exePath.c_str(), commandLine.data(), nullptr, nullptr, FALSE,
                        DEBUG_ONLY_THIS_PROCESS, nullptr, workDir.c_str(), &startup, &process)) {
        std::printf("CreateProcessW failed: %lu\n", GetLastError());
        return 1;
    }
    std::printf("started pid=%lu\n", process.dwProcessId);

    const DWORD pid = process.dwProcessId;
    HANDLE debugThread = process.hThread;
    HANDLE debugProcess = process.hProcess;
    ULONG_PTR gameBase = 0;
    bool injected = false;
    bool contextRestored = false;
    bool awaitingShellcodeBreak = false;
    ULONG_PTR shellcodeAddress = 0;
    ULONG_PTR shellcodeInt3 = 0;
    ULONG_PTR resultAddress = 0;
    CONTEXT savedContext{};
    CONTEXT shellcodeContext{};
    bool haveSavedContext = false;
    int patchedCount = 0;
    std::wstring loadedShimPath;
    DWORD initialBreakThreadId = 0;

    DEBUG_EVENT event{};
    bool running = true;
    while (running && WaitForDebugEvent(&event, 30000)) {
        DWORD continueStatus = DBG_CONTINUE;

        if (event.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT) {
            gameBase = reinterpret_cast<ULONG_PTR>(event.u.CreateProcessInfo.lpBaseOfImage);
            if (event.u.CreateProcessInfo.hFile) {
                CloseHandle(event.u.CreateProcessInfo.hFile);
            }
            std::printf("EVENT CREATE_PROCESS base=%llx\n",
                        static_cast<unsigned long long>(gameBase));
        } else if (event.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT) {
            if (event.u.LoadDll.hFile) {
                wchar_t name[MAX_PATH]{};
                DWORD len = GetFinalPathNameByHandleW(event.u.LoadDll.hFile, name, MAX_PATH,
                                                      FILE_NAME_NORMALIZED);
                if (len > 0) {
                    const std::wstring path(name, len);
                    const std::wstring base = BaseNameOf(path);
                    if (_wcsicmp(base.c_str(), L"steam_api64.dll") == 0 ||
                        _wcsicmp(base.c_str(), L"mhws_steam_shim.dll") == 0) {
                        std::printf("EVENT LOAD_DLL %ls base=%p\n", base.c_str(),
                                    event.u.LoadDll.lpBaseOfDll);
                    }
                }
                CloseHandle(event.u.LoadDll.hFile);
            }
        } else if (event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT) {
            const EXCEPTION_DEBUG_INFO& ex = event.u.Exception;
            const DWORD code = ex.ExceptionRecord.ExceptionCode;
            const ULONG_PTR addr =
                reinterpret_cast<ULONG_PTR>(ex.ExceptionRecord.ExceptionAddress);
            if (code != EXCEPTION_BREAKPOINT) {
                continueStatus = DBG_EXCEPTION_NOT_HANDLED;
            }
            std::printf("EVENT EXCEPTION code=0x%lx addr=%llx first=%lu\n", code,
                        static_cast<unsigned long long>(addr),
                        static_cast<unsigned long>(ex.dwFirstChance));

            if (!haveSavedContext && code == EXCEPTION_BREAKPOINT) {
                HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, event.dwThreadId);
                if (!thread) {
                    std::printf("OpenThread failed: %lu\n", GetLastError());
                    running = false;
                    break;
                }
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;
                if (!GetThreadContext(thread, &ctx)) {
                    std::printf("GetThreadContext failed: %lu\n", GetLastError());
                    CloseHandle(thread);
                    running = false;
                    break;
                }
                AppendContext(ctx, "initial break context:");
                savedContext = ctx;
                haveSavedContext = true;
                initialBreakThreadId = event.dwThreadId;

                ULONG_PTR loadLibraryAddress = 0;
                if (!ResolveRemoteFunction(process.hProcess, L"kernel32.dll", "LoadLibraryW",
                                           loadLibraryAddress)) {
                    std::printf("ResolveRemoteFunction LoadLibraryW failed\n");
                    CloseHandle(thread);
                    running = false;
                    break;
                }
                std::printf("remote LoadLibraryW=%llx\n",
                            static_cast<unsigned long long>(loadLibraryAddress));

                const size_t pathBytes = (shimPath.size() + 1) * sizeof(wchar_t);
                const size_t shellcodeSize = 0x100;
                const size_t pathOffset = 0x100;
                const size_t resultOffset = 0x100 + ((pathBytes + 0xF) & ~SIZE_T(0xF));
                const size_t totalSize = resultOffset + 0x10;
                void* remoteMem = VirtualAllocEx(process.hProcess, nullptr, totalSize,
                                                 MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                if (!remoteMem) {
                    std::printf("VirtualAllocEx failed: %lu\n", GetLastError());
                    CloseHandle(thread);
                    running = false;
                    break;
                }
                shellcodeAddress = reinterpret_cast<ULONG_PTR>(remoteMem);
                resultAddress = shellcodeAddress + resultOffset;
                const ULONG_PTR remotePathAddress = shellcodeAddress + pathOffset;
                ULONG64 zeroValue = 0;
                if (!WriteRemote(process.hProcess, resultAddress, &zeroValue, sizeof(zeroValue)) ||
                    !WriteRemote(process.hProcess, remotePathAddress, shimPath.c_str(),
                                 pathBytes)) {
                    std::printf("WriteRemote path/result failed: %lu\n", GetLastError());
                    CloseHandle(thread);
                    running = false;
                    break;
                }

                std::vector<BYTE> code;
                auto emit = [&code](std::initializer_list<BYTE> bytes) {
                    code.insert(code.end(), bytes.begin(), bytes.end());
                };
                auto emit64 = [&code](ULONG_PTR value) {
                    for (int i = 0; i < 8; ++i) {
                        code.push_back(static_cast<BYTE>((value >> (i * 8)) & 0xFF));
                    }
                };
                emit({0x48, 0x83, 0xE4, 0xF0});              // and rsp, -16
                emit({0x48, 0x83, 0xEC, 0x20});              // sub rsp, 0x20
                emit({0x48, 0xB9}); emit64(remotePathAddress);  // mov rcx, path
                emit({0x48, 0xB8}); emit64(loadLibraryAddress); // mov rax, LoadLibraryW
                emit({0xFF, 0xD0});                          // call rax
                emit({0x48, 0xB9}); emit64(resultAddress);   // mov rcx, result
                emit({0x48, 0x89, 0x01});                    // mov [rcx], rax
                emit({0xCC});                                // int3
                shellcodeInt3 = shellcodeAddress + code.size() - 1;
                if (!WriteRemote(process.hProcess, shellcodeAddress, code.data(), code.size())) {
                    std::printf("WriteRemote shellcode failed: %lu\n", GetLastError());
                    CloseHandle(thread);
                    running = false;
                    break;
                }
                FlushInstructionCache(process.hProcess, reinterpret_cast<LPCVOID>(shellcodeAddress),
                                      code.size());

                CONTEXT redirect = ctx;
                redirect.Rip = shellcodeAddress;
                if (!SetThreadContext(thread, &redirect)) {
                    std::printf("SetThreadContext redirect failed: %lu\n", GetLastError());
                    CloseHandle(thread);
                    running = false;
                    break;
                }
                CloseHandle(thread);
                awaitingShellcodeBreak = true;
                std::printf("redirected main thread to shellcode=%llx\n",
                            static_cast<unsigned long long>(shellcodeAddress));
            } else if (awaitingShellcodeBreak && code == EXCEPTION_BREAKPOINT &&
                       addr == shellcodeInt3) {
                awaitingShellcodeBreak = false;
                ULONG_PTR shimBase = 0;
                if (!ReadRemote(process.hProcess, resultAddress, &shimBase, sizeof(shimBase))) {
                    std::printf("failed reading LoadLibrary result\n");
                    running = false;
                    break;
                }
                std::printf("shellcode break: shimBase=%llx\n",
                            static_cast<unsigned long long>(shimBase));
                if (shimBase == 0) {
                    std::printf("LoadLibraryW returned null\n");
                } else {
                    HMODULE modules[1024]{};
                    DWORD needed = 0;
                    if (EnumProcessModulesEx(process.hProcess, modules, sizeof(modules), &needed,
                                             LIST_MODULES_ALL)) {
                        const DWORD count = needed / sizeof(HMODULE);
                        for (DWORD i = 0; i < count; ++i) {
                            if (reinterpret_cast<ULONG_PTR>(modules[i]) == shimBase) {
                                wchar_t name[MAX_PATH]{};
                                if (GetModuleBaseNameW(process.hProcess, modules[i], name,
                                                       MAX_PATH)) {
                                    loadedShimPath = name;
                                }
                                break;
                            }
                        }
                    }
                    std::printf("loaded shim module=%ls\n", loadedShimPath.c_str());
                    if (PatchSteamIat(process.hProcess, gameBase, shimBase, patchedCount)) {
                        injected = true;
                    }
                }
                const bool cleared = ClearDebugFlags(process.hProcess);
                std::printf("debug flags cleared=%d patched=%d\n", cleared ? 1 : 0, patchedCount);
                if (injected) {
                    HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, initialBreakThreadId);
                    if (thread) {
                        if (!SetThreadContext(thread, &savedContext)) {
                            std::printf("restore context (pre-continue) failed: %lu\n",
                                        GetLastError());
                        } else {
                            contextRestored = true;
                            std::printf("restored main thread context before continue rip=%llx\n",
                                        static_cast<unsigned long long>(savedContext.Rip));
                        }
                        CloseHandle(thread);
                    }
                }
            }
        } else if (event.dwDebugEventCode == CREATE_THREAD_DEBUG_EVENT) {
            std::printf("EVENT CREATE_THREAD tid=%lu\n", event.dwThreadId);
        } else if (event.dwDebugEventCode == EXIT_THREAD_DEBUG_EVENT) {
            std::printf("EVENT EXIT_THREAD tid=%lu code=%lu\n", event.dwThreadId,
                        event.u.ExitThread.dwExitCode);
        } else if (event.dwDebugEventCode == OUTPUT_DEBUG_STRING_EVENT) {
            // Ignore debug strings.
        } else if (event.dwDebugEventCode == UNLOAD_DLL_DEBUG_EVENT) {
            // Ignore.
        } else if (event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
            std::printf("EVENT EXIT_PROCESS code=0x%lx\n", event.u.ExitProcess.dwExitCode);
            running = false;
        }

        ContinueDebugEvent(event.dwProcessId, event.dwThreadId, continueStatus);
        if (injected && event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT &&
            event.u.Exception.ExceptionRecord.ExceptionAddress ==
                reinterpret_cast<PVOID>(shellcodeInt3)) {
            break;
        }
    }

    if (injected && haveSavedContext && !contextRestored) {
        HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, initialBreakThreadId);
        if (thread) {
            if (!SetThreadContext(thread, &savedContext)) {
                std::printf("restore context failed: %lu\n", GetLastError());
            } else {
                std::printf("restored main thread context rip=%llx\n",
                            static_cast<unsigned long long>(savedContext.Rip));
            }
            CloseHandle(thread);
        }
    }

    if (injected) {
        // Detach after restoring the original context; the process is about to
        // resume at the loader breakpoint with a patched IAT.
        if (!DebugActiveProcessStop(pid)) {
            std::printf("DebugActiveProcessStop failed: %lu\n", GetLastError());
        } else {
            std::printf("detached pid=%lu\n", pid);
        }
        DWORD exitCode = STILL_ACTIVE;
        for (int i = 0; i < 40; ++i) {
            if (!GetExitCodeProcess(process.hProcess, &exitCode)) {
                break;
            }
            if (exitCode != STILL_ACTIVE) {
                break;
            }
            Sleep(250);
        }
        if (exitCode == STILL_ACTIVE) {
            std::printf("still_running_after_10s=1 pid=%lu\n", pid);
        } else {
            std::printf("exited_early code=0x%lx (%lu)\n", exitCode, exitCode);
        }
    } else {
        std::printf("injection failed; terminating pid=%lu\n", pid);
        TerminateProcess(process.hProcess, 0xC0000001);
    }

    if (debugThread) {
        CloseHandle(debugThread);
    }
    if (debugProcess) {
        CloseHandle(debugProcess);
    }
    return injected ? 0 : 1;
}
