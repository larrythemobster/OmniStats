#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>

namespace database {

    class RenderThreadGuard {
      public:
        RenderThreadGuard() noexcept {
            ++s_depth;
        }
        ~RenderThreadGuard() {
            --s_depth;
        }
        RenderThreadGuard(const RenderThreadGuard&) = delete;
        RenderThreadGuard& operator=(const RenderThreadGuard&) = delete;

        static void Check() noexcept {
            if (s_depth == 0) return;
            s_violations.fetch_add(1, std::memory_order_relaxed);
            assert(false && "Synchronous database access on the render thread");
        }

        static uint64_t ViolationCount() noexcept {
            return s_violations.load(std::memory_order_relaxed);
        }

      private:
        inline static thread_local unsigned s_depth = 0;
        inline static std::atomic<uint64_t> s_violations{0};
    };

} // namespace database
