#pragma once

#include <memory>
#include <windows.h>

namespace UpdateHandoff {
    // Only the app owns the writer. Closing it without approval cancels the install, even on a crash.
    inline bool OpenPipe(HANDLE& reader, HANDLE& writer) {
        HANDLE readEnd = nullptr;
        HANDLE writeEnd = nullptr;
        if (!CreatePipe(&readEnd, &writeEnd, nullptr, 0)) return false;
        if (!SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
            CloseHandle(readEnd);
            CloseHandle(writeEnd);
            return false;
        }
        reader = readEnd;
        writer = writeEnd;
        return true;
    }

    inline bool StartPreparation(const char* executable, char* command, const char* directory, HANDLE reader,
                                 PROCESS_INFORMATION& process) {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) return false;
        const auto storage = std::make_unique_for_overwrite<BYTE[]>(bytes);
        STARTUPINFOEXA startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) return false;
        const bool started = UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                       &reader, sizeof(reader), nullptr, nullptr) &&
                             CreateProcessA(executable, command, nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                                            nullptr, directory, &startup.StartupInfo, &process);
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        return started;
    }

    inline bool Approve(HANDLE writer) {
        const char approval = 1;
        DWORD written = 0;
        return WriteFile(writer, &approval, sizeof(approval), &written, nullptr) && written == sizeof(approval);
    }

    inline bool WaitForApproval(HANDLE reader) {
        char approval = 0;
        DWORD received = 0;
        return ReadFile(reader, &approval, sizeof(approval), &received, nullptr) && received == sizeof(approval) && approval == 1;
    }
}
