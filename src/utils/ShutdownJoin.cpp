#include "utils/ShutdownJoin.hpp"

#include <cstdio>
#include <windows.h>

namespace ShutdownJoin {
    namespace {
        std::atomic<bool> anyDetached{false};
    }

    bool WaitForThread(void* handle, Clock::time_point deadline) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        const DWORD waitMs = remaining.count() > 0 ? static_cast<DWORD>(remaining.count()) : 0;
        return WaitForSingleObject(handle, waitMs) == WAIT_OBJECT_0;
    }

    void ReportDetach(const char* name, const std::atomic<const char*>* detail) {
        anyDetached.store(true, std::memory_order_relaxed);
        if (detail) {
            std::fprintf(stdout, "[%s] Thread did not stop before the deadline (%s); detaching.\n",
                         name, detail->load(std::memory_order_relaxed));
        } else {
            std::fprintf(stdout, "[%s] Thread did not stop before the deadline; detaching.\n", name);
        }
    }

    bool AnyDetached() {
        return anyDetached.load(std::memory_order_relaxed);
    }
}
