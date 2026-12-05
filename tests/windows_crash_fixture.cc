// Faults only the exact fixture process. No service, driver or user profile.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <cstddef>
#include <cstdio>
#include <cwchar>
#include <string>

static int handled_exception() {
    __try {
        RaiseException(0xE0424242, 0, 0, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 100;
}

static int handled_breakpoint() {
    __try {
        RaiseException(EXCEPTION_BREAKPOINT, 0, 0, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 103;
}

static DWORD WINAPI churn_thread(void*) {
    Sleep(2);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc != 3) return 90;
    if (std::wcscmp(argv[1], L"abi") == 0) {
        std::printf("{\"DebugEvent\":%zu,\"DebugUnion\":%zu,\"ExceptionRecord\":%zu,"
                    "\"DumpInfo\":%zu,\"DumpPointers\":%zu,\"Context\":%zu,"
                    "\"ContextAlignment\":%zu,\"ContextFlags\":%zu}\n",
                    sizeof(DEBUG_EVENT), offsetof(DEBUG_EVENT, u), sizeof(EXCEPTION_RECORD),
                    sizeof(MINIDUMP_EXCEPTION_INFORMATION), offsetof(MINIDUMP_EXCEPTION_INFORMATION, ExceptionPointers),
                    sizeof(CONTEXT), alignof(CONTEXT), offsetof(CONTEXT, ContextFlags));
        return 0;
    }
    HANDLE gate = OpenEventW(SYNCHRONIZE, FALSE, argv[2]);
    if (!gate) return 91;
    DWORD waited = WaitForSingleObject(gate, 30000);
    CloseHandle(gate);
    if (waited != WAIT_OBJECT_0) return 92;
    if (std::wcscmp(argv[1], L"normal") == 0) return 0;
    if (std::wcscmp(argv[1], L"exit-code") == 0) return 37;
    if (std::wcscmp(argv[1], L"child") == 0) return IsDebuggerPresent() ? 77 : 0;
    if (std::wcscmp(argv[1], L"spawn-child") == 0) {
        wchar_t image[32768];
        DWORD size = GetModuleFileNameW(nullptr, image, 32768);
        if (!size || size >= 32768) return 96;
        std::wstring command = L"\"" + std::wstring(image) + L"\" child \"" + argv[2] + L"\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(image, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &startup, &child)) return 97;
        DWORD waited = WaitForSingleObject(child.hProcess, 10000);
        DWORD code = 98;
        if (waited == WAIT_OBJECT_0) GetExitCodeProcess(child.hProcess, &code);
        else TerminateProcess(child.hProcess, 99);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        return static_cast<int>(code);
    }
    if (std::wcscmp(argv[1], L"handled") == 0) {
        return handled_exception();
    }
    if (std::wcscmp(argv[1], L"breakpoint") == 0) return handled_breakpoint();
    if (std::wcscmp(argv[1], L"storm") == 0) {
        for (int i = 0; i < 200; ++i) handled_exception();
        return 0;
    }
    if (std::wcscmp(argv[1], L"thread-churn") == 0) {
        for (int i = 0; i < 128; ++i) {
            HANDLE thread = CreateThread(nullptr, 0, churn_thread, nullptr, 0, nullptr);
            if (!thread) return 101;
            DWORD waited = WaitForSingleObject(thread, 10000);
            CloseHandle(thread);
            if (waited != WAIT_OBJECT_0) return 102;
        }
        return 0;
    }
    if (std::wcscmp(argv[1], L"access-violation") == 0) {
        *reinterpret_cast<volatile int*>(1) = 1;
        return 93;
    }
    if (std::wcscmp(argv[1], L"fail-fast") == 0) {
        RaiseFailFastException(nullptr, nullptr, 0);
        return 94;
    }
    if (std::wcscmp(argv[1], L"wait") == 0) {
        Sleep(30000);
        return 0;
    }
    return 95;
}
