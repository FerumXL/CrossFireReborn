// CrossFireLayerRun.exe <layer.dll> <program.exe> [program arguments...]
// Starts our OWN test program suspended and queues LoadLibraryW of the layer as an APC on its main thread (early-bird
// injection): the layer is loaded before the program's first instruction runs. Meant for our own programs; it is not
// used for games.
#include <windows.h>
#include <cstdio>
#include <string>

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::fwprintf(stderr, L"usage: CrossFireLayerRun <layer.dll> <program.exe> [args...]\n");
        return 2;
    }
    wchar_t full[MAX_PATH]{};
    if (!GetFullPathNameW(argv[1], MAX_PATH, full, nullptr) || GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) {
        std::fwprintf(stderr, L"layer dll not found: %ls\n", argv[1]);
        return 2;
    }
    std::wstring cmd = L"\"" + std::wstring(argv[2]) + L"\"";
    for (int i = 3; i < argc; ++i) cmd += L" \"" + std::wstring(argv[i]) + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring workDir = argv[2];
    const size_t slash = workDir.find_last_of(L"\\/");
    workDir = slash == std::wstring::npos ? L"" : workDir.substr(0, slash);   // games expect their own folder as the working directory
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
        std::fwprintf(stderr, L"CreateProcess failed: %lu\n", GetLastError());
        return 3;
    }
    SIZE_T bytes = (wcslen(full) + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(pi.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    bool ok = remote && WriteProcessMemory(pi.hProcess, remote, full, bytes, nullptr);
    FARPROC load = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    ok = ok && load && QueueUserAPC(reinterpret_cast<PAPCFUNC>(load), pi.hThread, reinterpret_cast<ULONG_PTR>(remote));
    if (!ok) {
        std::fwprintf(stderr, L"injection setup failed: %lu\n", GetLastError());
        TerminateProcess(pi.hProcess, 1);   // our own freshly started child
        return 4;
    }
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}
