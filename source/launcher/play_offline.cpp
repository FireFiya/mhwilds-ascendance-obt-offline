#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cwchar>
#include <string>

namespace {

std::wstring DirectoryOf(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : path.substr(0, pos);
}

bool FileExistsW(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring QuoteArg(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes != 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes != 0) {
        out.append(backslashes * 2, L'\\');
    }
    out.push_back(L'"');
    return out;
}

DWORD FindProcessId(const wchar_t* processName) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD found = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, processName) == 0) {
                found = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

void ShowError(const std::wstring& message) {
    MessageBoxW(nullptr, message.c_str(), L"Monster Hunter Wilds: Ascendance Offline",
                MB_OK | MB_ICONERROR);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR commandLine, int) {
    const bool checkOnly = commandLine && std::wcsstr(commandLine, L"--check") != nullptr;

    wchar_t selfPath[32768]{};
    const DWORD selfLength =
        GetModuleFileNameW(nullptr, selfPath, static_cast<DWORD>(std::size(selfPath)));
    if (selfLength == 0 || selfLength >= std::size(selfPath)) {
        if (!checkOnly) {
            ShowError(L"Failed to resolve the launcher path.");
        }
        return 2;
    }

    const std::wstring root = DirectoryOf(std::wstring(selfPath, selfLength));
    const std::wstring gameExe = root + L"\\MonsterHunterWilds.exe";
    const std::wstring modDir = root + L"\\mhws_offline";
    const std::wstring injectLauncher = modDir + L"\\inject_launcher.exe";
    const std::wstring shim = modDir + L"\\mhws_steam_shim.dll";
    const std::wstring assetsMarker = modDir + L"\\assets\\countries.json";
    const std::wstring logPath = modDir + L"\\steam_shim_calls.log";

    const bool filesOk = FileExistsW(gameExe) && FileExistsW(injectLauncher) &&
                         FileExistsW(shim) && FileExistsW(assetsMarker);
    if (checkOnly) {
        return filesOk ? 0 : 2;
    }
    if (!filesOk) {
        ShowError(
            L"Required offline mod files were not found.\n\n"
            L"Keep Play_Offline.exe in the demo root folder next to "
            L"MonsterHunterWilds.exe, together with the mhws_offline folder.\n\n"
            L"Missing layout:\n"
            L"  MonsterHunterWilds.exe\n"
            L"  Play_Offline.exe\n"
            L"  mhws_offline\\");
        return 2;
    }

    if (FindProcessId(L"MonsterHunterWilds.exe") != 0) {
        ShowError(
            L"MonsterHunterWilds.exe is already running.\n\n"
            L"Exit the game completely before launching the offline mod.");
        return 1;
    }

    DeleteFileW(logPath.c_str());

    std::wstring command = QuoteArg(injectLauncher) + L" " + QuoteArg(gameExe) + L" " +
                           QuoteArg(shim) + L" " + QuoteArg(logPath);

    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    HANDLE nulIn = CreateFileW(L"NUL", GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE nulOut = CreateFileW(L"NUL", GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nulIn;
    startup.hStdOutput = nulOut;
    startup.hStdError = nulOut;

    PROCESS_INFORMATION process{};
    const BOOL created =
        CreateProcessW(injectLauncher.c_str(), command.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW, nullptr, root.c_str(), &startup, &process);
    const DWORD createError = created ? 0 : GetLastError();
    if (nulIn != INVALID_HANDLE_VALUE && nulIn != nullptr) {
        CloseHandle(nulIn);
    }
    if (nulOut != INVALID_HANDLE_VALUE && nulOut != nullptr) {
        CloseHandle(nulOut);
    }
    if (!created) {
        wchar_t message[512]{};
        std::swprintf(message, std::size(message),
                      L"Failed to start the offline loader.\n\nError code: %lu\nLog: %s",
                      static_cast<unsigned long>(createError), logPath.c_str());
        ShowError(message);
        return 1;
    }

    const DWORD waitResult = WaitForSingleObject(process.hProcess, 120000);
    DWORD loaderExitCode = 1;
    if (waitResult == WAIT_OBJECT_0) {
        GetExitCodeProcess(process.hProcess, &loaderExitCode);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    if (waitResult != WAIT_OBJECT_0) {
        ShowError(L"Timed out while waiting for the offline loader to finish.");
        return 1;
    }
    if (loaderExitCode != 0) {
        wchar_t message[512]{};
        std::swprintf(message, std::size(message),
                      L"Failed to launch the game.\n\nLoader exit code: %lu\nLog: %s",
                      static_cast<unsigned long>(loaderExitCode), logPath.c_str());
        ShowError(message);
        return 1;
    }

    const DWORD gamePid = FindProcessId(L"MonsterHunterWilds.exe");
    if (gamePid != 0) {
        HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, gamePid);
        if (game) {
            WaitForSingleObject(game, INFINITE);
            CloseHandle(game);
        } else {
            while (FindProcessId(L"MonsterHunterWilds.exe") != 0) {
                Sleep(500);
            }
        }
    }
    return 0;
}
