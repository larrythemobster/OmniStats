#include "app/ProcessSetup.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "network/api/AccountClient.hpp"
#include "ui/window/TrayIcon.hpp"
#include "ui/window/WindowUtils.hpp"
#include "utils/LogRotation.hpp"
#include "utils/ShutdownJoin.hpp"
#include "utils/Storage.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <curl/curl.h>
#include <dbghelp.h>
#include <exception>
#include <io.h>
#include <memory>
#include <string>

#pragma comment(lib, "dbghelp.lib")

namespace AppShell {

    namespace {
        struct ScopedHandleDeleter {
            using pointer = HANDLE;
            void operator()(HANDLE h) const noexcept {
                if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                    CloseHandle(h);
                }
            }
        };
        using ScopedWinHandle = std::unique_ptr<HANDLE, ScopedHandleDeleter>;

        void EnablePerMonitorDpiAwareness() {
            HMODULE user32 = GetModuleHandleW(L"user32.dll");
            if (!user32) return;

            using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(HANDLE);
            const auto setContext = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
                GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
            if (setContext) {
                const HANDLE perMonitorV2 = reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4));
                if (setContext(perMonitorV2)) return;
                if (GetLastError() == ERROR_ACCESS_DENIED) return;
            }

            using SetProcessDPIAwareFn = BOOL(WINAPI*)();
            const auto setLegacyAware = reinterpret_cast<SetProcessDPIAwareFn>(
                GetProcAddress(user32, "SetProcessDPIAware"));
            if (setLegacyAware) setLegacyAware();
        }

        wchar_t g_crashDumpPath[MAX_PATH] = {0};
        HANDLE g_fatalLogHandle = INVALID_HANDLE_VALUE;
        HANDLE g_singleInstanceMutex = NULL;
        ScopedWinHandle g_windowReady;

        void ActivateExistingInstance(HANDLE ready) {
            if (ready && WaitForSingleObject(ready, 5000) != WAIT_OBJECT_0) return;
            const HWND window = FindWindowW(kOverlayWindowClass, nullptr);
            if (!window) return;

            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            ScopedWinHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
            if (!process) return;
            // A window class alone is not proof of identity for a foreground grant.
            constexpr DWORD capacity = 32768;
            auto existing = std::make_unique_for_overwrite<wchar_t[]>(capacity);
            auto current = std::make_unique_for_overwrite<wchar_t[]>(capacity);
            DWORD existingLength = capacity, currentLength = capacity;
            if (!QueryFullProcessImageNameW(process.get(), 0, existing.get(), &existingLength) ||
                !QueryFullProcessImageNameW(GetCurrentProcess(), 0, current.get(), &currentLength) ||
                _wcsicmp(current.get(), existing.get()) != 0) return;
            AllowSetForegroundWindow(pid);
            PostMessageW(window, WM_OPEN_SETTINGS, 0, 0);
        }

        LONG WINAPI GlobalUnhandledExceptionFilter(struct _EXCEPTION_POINTERS* exceptionInfo) {
            if (g_crashDumpPath[0] == L'\0') return EXCEPTION_EXECUTE_HANDLER;
            const HANDLE rawFile = CreateFileW(g_crashDumpPath, GENERIC_WRITE, 0, NULL,
                                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (rawFile != INVALID_HANDLE_VALUE) {
                ScopedWinHandle hFile(rawFile);
                MINIDUMP_EXCEPTION_INFORMATION mdei;
                mdei.ThreadId = GetCurrentThreadId();
                mdei.ExceptionPointers = exceptionInfo;
                mdei.ClientPointers = FALSE;
                MINIDUMP_TYPE dumpType = MiniDumpNormal;
#ifndef NDEBUG
                dumpType = static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
#endif
                MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile.get(),
                                  dumpType, &mdei, NULL, NULL);
            }
            return EXCEPTION_EXECUTE_HANDLER;
        }

        [[noreturn]] void RecordFatalTermination(const char* reason) {
            static volatile LONG handling = 0;
            if (InterlockedExchange(&handling, 1) == 0) {
                if (g_fatalLogHandle != INVALID_HANDLE_VALUE && g_fatalLogHandle != nullptr) {
                    DWORD written = 0;
                    WriteFile(g_fatalLogHandle, "[Fatal] ", 8, &written, nullptr);
                    WriteFile(g_fatalLogHandle, reason, static_cast<DWORD>(std::strlen(reason)), &written, nullptr);
                    WriteFile(g_fatalLogHandle, "\n", 1, &written, nullptr);
                }
                CONTEXT context{};
                RtlCaptureContext(&context);
                EXCEPTION_RECORD record{};
                record.ExceptionCode = 0x40000015;
                record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
                EXCEPTION_POINTERS pointers{&record, &context};
                GlobalUnhandledExceptionFilter(&pointers);
            }
            TerminateProcess(GetCurrentProcess(), EXIT_FAILURE);
            std::_Exit(EXIT_FAILURE);
        }
    } // namespace

    void ProcessSetup::InitializeEarly() {
        EnablePerMonitorDpiAwareness();
        SetUnhandledExceptionFilter(GlobalUnhandledExceptionFilter);
    }

    bool ProcessSetup::HandleCommandLine(int argc, char* argv[]) {
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--wait-for-exit" && i + 1 < argc) {
                const ScopedWinHandle previous(OpenProcess(SYNCHRONIZE, FALSE, std::strtoul(argv[++i], nullptr, 10)));
                if (previous) WaitForSingleObject(previous.get(), 60'000);
                continue;
            }
            if (arg == "--apply-update") {
                MessageBoxA(NULL,
                            "OmniStats is updating to a new major version, which requires re-running the installer.\n\n"
                            "Please download and run the latest installer from the official website: https://omnistats.org",
                            "OmniStats Update Required",
                            MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
                return false;
            }
        }
        return true;
    }
    bool ProcessSetup::EnsureSingleInstance(bool activateExisting) {
        if (g_singleInstanceMutex) return true;
        // Create the readiness event before the mutex so a rapid second launch can wait for the HWND.
        ScopedWinHandle ready(CreateEventW(nullptr, TRUE, FALSE, L"Local\\OmniStats_WindowReady"));
        HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\OmniStats_SingleInstance_Mutex");
        const DWORD error = GetLastError();
        if (!mutex) return false;
        if (error == ERROR_ALREADY_EXISTS) {
            CloseHandle(mutex);
            if (activateExisting) ActivateExistingInstance(ready.get());
            return false;
        }
        g_windowReady = std::move(ready);
        g_singleInstanceMutex = mutex;
        return true;
    }

    void ProcessSetup::NotifyWindowReady() {
        if (g_windowReady) SetEvent(g_windowReady.get());
    }

    ProcessSetup::ProcessSetup() {

        // Initialize Curl globally for static linking
        curl_global_init(CURL_GLOBAL_ALL);
        AccountClient::EnsureSodiumInitialized();
        Storage::InitializeEnvironment();

        std::string crashFile = Storage::GetDataDirectory() + "crash_pending.dmp";
        if (MultiByteToWideChar(CP_UTF8, 0, crashFile.c_str(), -1, g_crashDumpPath, MAX_PATH) == 0) {
            g_crashDumpPath[0] = L'\0';
        }

        LogRotation::RotateLogs(Storage::GetDataDirectory(), Storage::APP_NAME + std::string("_log.txt"), 5);

        // Redirect stdout to a log file in APPDATA
        std::string logPath = Storage::GetDataDirectory() + Storage::APP_NAME + "_log.txt";
#pragma warning(suppress : 4996)
        FILE* outStream = std::freopen(logPath.c_str(), "w", stdout);
        if (outStream) {
            setvbuf(outStream, NULL, _IONBF, 0);
            g_fatalLogHandle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdout)));
        } else {
#pragma warning(suppress : 4996)
            (void)std::freopen("NUL", "w", stdout);
        }

        FILE* errStream = nullptr;
        freopen_s(&errStream, "NUL", "w", stderr);
        if (errStream) {
            if (outStream) _dup2(_fileno(stdout), _fileno(stderr));
            setvbuf(errStream, nullptr, _IONBF, 0);
        }

        std::set_terminate([] { RecordFatalTermination("Unhandled C++ termination"); });
        _set_purecall_handler([] { RecordFatalTermination("Pure virtual function call"); });
        _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
            RecordFatalTermination("Invalid CRT parameter");
        });

        m_initialized = true;
    }

    void ProcessSetup::ReleaseSingleInstance() {
        if (g_singleInstanceMutex) {
            g_windowReady.reset();
            CloseHandle(g_singleInstanceMutex);
            g_singleInstanceMutex = NULL;
        }
    }

    ProcessSetup::~ProcessSetup() {
        ReleaseSingleInstance();
        // A detached HTTP worker may still be using libcurl.
        if (m_initialized && !ShutdownJoin::AnyDetached()) {
            curl_global_cleanup();
        }
    }

} // namespace AppShell
