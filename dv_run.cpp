#include <windows.h>
#include <tlhelp32.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

static std::wstring getSelfDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring s(buf);
    size_t pos = s.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : s.substr(0, pos);
}

static std::wstring toLowerW(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return s;
}

// Compute RVA of exported DvHookInit by loading dv_hook.dll locally as data/image
static uintptr_t getExportRva(const std::wstring& dllPath, const char* exportName) {
    HMODULE local = LoadLibraryExW(dllPath.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!local) {
        std::wcerr << L"[ERROR] Failed to inspect " << dllPath << L" (err=" << GetLastError() << L")\n";
        return 0;
    }
    FARPROC fn = GetProcAddress(local, exportName);
    uintptr_t rva = fn ? (reinterpret_cast<uintptr_t>(fn) - reinterpret_cast<uintptr_t>(local)) : 0;
    FreeLibrary(local);
    return rva;
}

static HMODULE findRemoteModuleBase(DWORD pid, const std::wstring& dllNameLower) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    HMODULE found = nullptr;
    if (Module32FirstW(snap, &me)) {
        do {
            if (toLowerW(me.szModule) == dllNameLower) {
                found = me.hModule;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

static bool injectAndInit(HANDLE hProc, DWORD pid, const std::wstring& dllPath) {
    uintptr_t initRva = getExportRva(dllPath, "DvHookInit");
    if (initRva == 0) {
        std::cerr << "[ERROR] Could not resolve DvHookInit export RVA.\n";
        return false;
    }

    const size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remoteMem = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
        std::cerr << "[ERROR] VirtualAllocEx failed: " << GetLastError() << "\n";
        return false;
    }

    if (!WriteProcessMemory(hProc, remoteMem, dllPath.c_str(), bytes, nullptr)) {
        std::cerr << "[ERROR] WriteProcessMemory failed: " << GetLastError() << "\n";
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        return false;
    }

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    auto pLoadLibraryW = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(hKernel32, "LoadLibraryW"));
    if (!pLoadLibraryW) {
        std::cerr << "[ERROR] Failed to resolve LoadLibraryW.\n";
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        return false;
    }

    HANDLE hLoadThread = CreateRemoteThread(hProc, nullptr, 0, pLoadLibraryW, remoteMem, 0, nullptr);
    if (!hLoadThread) {
        std::cerr << "[ERROR] CreateRemoteThread(LoadLibraryW) failed: " << GetLastError() << "\n";
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        return false;
    }

    DWORD loadWait = WaitForSingleObject(hLoadThread, 15000);
    DWORD loadExit = 0;
    BOOL gotLoadExit = (loadWait == WAIT_OBJECT_0) ? GetExitCodeThread(hLoadThread, &loadExit) : FALSE;
    CloseHandle(hLoadThread);

    if (loadWait != WAIT_OBJECT_0) {
        // Intentionally do NOT free remoteMem while remote LoadLibraryW may still read the path string.
        std::cerr << "[ERROR] LoadLibraryW remote thread did not finish in time (wait=" << loadWait
                  << ", err=" << GetLastError() << ").\n";
        return false;
    }
    VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);

    // Find remote base of dv_hook.dll (64-bit safe verification) and invoke DvHookInit synchronously
    HMODULE remoteBase = findRemoteModuleBase(pid, L"dv_hook.dll");
    if (!remoteBase) {
        std::cerr << "[ERROR] dv_hook.dll failed to load in target process (pid=" << pid
                  << ", gotExit=" << (gotLoadExit ? 1 : 0) << ", exitCode=0x" << std::hex << loadExit << std::dec << ").\n";
        return false;
    }

    auto remoteInit = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<uintptr_t>(remoteBase) + initRva);
    HANDLE hInitThread = CreateRemoteThread(hProc, nullptr, 0, remoteInit, nullptr, 0, nullptr);
    if (!hInitThread) {
        std::cerr << "[ERROR] CreateRemoteThread(DvHookInit) failed: " << GetLastError() << "\n";
        return false;
    }

    DWORD initWait = WaitForSingleObject(hInitThread, 15000);
    DWORD initExit = 1;
    BOOL gotInitExit = (initWait == WAIT_OBJECT_0) ? GetExitCodeThread(hInitThread, &initExit) : FALSE;
    CloseHandle(hInitThread);

    if (initWait != WAIT_OBJECT_0 || !gotInitExit || initExit != 0) {
        std::cerr << "[ERROR] DvHookInit did not complete cleanly (wait=" << initWait
                  << ", gotExit=" << (gotInitExit ? 1 : 0) << ", exitCode=" << initExit << ").\n";
        return false;
    }

    std::cout << "[OK] Injected dv_hook.dll into PID " << pid
              << " and completed DvHookInit() (log: %TEMP%\\dv_hook_" << pid << ".log)\n";
    return true;
}

static bool attachToPid(DWORD pid, const std::wstring& dllPath) {
    HANDLE hProc = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (!hProc) {
        std::cerr << "[ERROR] OpenProcess(pid=" << pid << ") failed: " << GetLastError() << "\n";
        return false;
    }
    bool ok = injectAndInit(hProc, pid, dllPath);
    CloseHandle(hProc);
    return ok;
}

static std::vector<DWORD> findPidsByName(const std::wstring& exeNameLower) {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (toLowerW(pe.szExeFile) == exeNameLower) {
                pids.push_back(pe.th32ProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

static void printUsage() {
    std::cout
        << "dv_run - Early-Injection Launcher & Watcher for dv_hook.dll\n\n"
        << "Usage:\n"
        << "  dv_run.exe <exe_path> [args...]\n"
        << "      Launch process suspended, inject & initialize dv_hook.dll before entry, then resume.\n\n"
        << "  dv_run.exe --pid <pid>\n"
        << "      Attach dv_hook.dll to an already running process ID.\n\n"
        << "  dv_run.exe --attach <process.exe>\n"
        << "      Attach dv_hook.dll to running process(es) matching exe name.\n\n"
        << "  dv_run.exe --watch <process.exe> [process2.exe ...]\n"
        << "      Continuously watch for matching processes and inject dv_hook.dll automatically (Ctrl+C to stop).\n";
}

int wmain(int argc, wchar_t* argv[]) {
    SetConsoleOutputCP(CP_UTF8);

    if (argc < 2) {
        printUsage();
        return 1;
    }

    std::wstring dllPath = getSelfDir() + L"\\dv_hook.dll";
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wcerr << L"[ERROR] dv_hook.dll not found at: " << dllPath << L"\n";
        return 1;
    }

    std::wstring arg1 = argv[1];
    if (arg1 == L"-h" || arg1 == L"--help") {
        printUsage();
        return 0;
    }

    if (arg1 == L"--pid" && argc >= 3) {
        DWORD pid = static_cast<DWORD>(_wtoi(argv[2]));
        return attachToPid(pid, dllPath) ? 0 : 1;
    }

    if (arg1 == L"--attach" && argc >= 3) {
        auto pids = findPidsByName(toLowerW(argv[2]));
        if (pids.empty()) {
            std::wcerr << L"[ERROR] No running process named " << argv[2] << L"\n";
            return 1;
        }
        bool any = false;
        for (DWORD pid : pids) {
            any |= attachToPid(pid, dllPath);
        }
        return any ? 0 : 1;
    }

    if (arg1 == L"--watch" && argc >= 3) {
        std::vector<std::wstring> targets;
        for (int i = 2; i < argc; ++i) {
            targets.push_back(toLowerW(argv[i]));
        }
        std::cout << "Watching for: ";
        for (const auto& t : targets) {
            std::wcout << t << L" ";
        }
        std::cout << "(Ctrl+C to stop)\n";

        std::set<DWORD> injected;
        for (;;) {
            for (const auto& t : targets) {
                for (DWORD pid : findPidsByName(t)) {
                    if (injected.insert(pid).second) {
                        std::wcout << L"[WATCH] Detected " << t << L" (PID " << pid << L"), injecting...\n";
                        attachToPid(pid, dllPath);
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
    }

    // Default: launch suspended -> inject + init -> resume
    // Properly quote Windows CommandLineToArgvW arguments (handles spaces, tabs, quotes, trailing backslashes)
    auto quoteWindowsArg = [](const std::wstring& arg) -> std::wstring {
        if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
            return arg;
        }
        std::wstring out = L"\"";
        size_t backslashes = 0;
        for (wchar_t c : arg) {
            if (c == L'\\') {
                ++backslashes;
            } else if (c == L'"') {
                out.append(backslashes * 2 + 1, L'\\');
                out.push_back(L'"');
                backslashes = 0;
            } else {
                if (backslashes > 0) {
                    out.append(backslashes, L'\\');
                    backslashes = 0;
                }
                out.push_back(c);
            }
        }
        if (backslashes > 0) {
            out.append(backslashes * 2, L'\\');
        }
        out.push_back(L'"');
        return out;
    };

    std::wstring cmdLine;
    for (int i = 1; i < argc; ++i) {
        if (i > 1) cmdLine += L" ";
        cmdLine += quoteWindowsArg(argv[i]);
    }

    // Set working directory to target exe directory if it contains a path
    std::wstring exePath = argv[1];
    std::wstring workDir;
    size_t slash = exePath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        workDir = exePath.substr(0, slash);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');

    BOOL ok = CreateProcessW(
        nullptr,
        cmdBuf.data(),
        nullptr, nullptr,
        TRUE,
        CREATE_SUSPENDED,
        nullptr,
        workDir.empty() ? nullptr : workDir.c_str(),
        &si, &pi);
    if (!ok) {
        std::cerr << "[ERROR] CreateProcessW failed: " << GetLastError() << "\n";
        return 1;
    }

    std::cout << "[LAUNCH] Started suspended PID " << pi.dwProcessId << ", injecting dv_hook.dll...\n";
    if (!injectAndInit(pi.hProcess, pi.dwProcessId, dllPath)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 1;
    }

    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exitCode);
}
