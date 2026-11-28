#include "AllocationCounter.hpp"
#include <cstdint>
#include <new>
#if defined(__linux__)
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <execinfo.h>
#endif

#ifdef _WIN32
#define APS5_WRAPPED_NEW(prefix) prefix##_Znwy
#else
#define APS5_WRAPPED_NEW(prefix) prefix##_Znwm
#endif

extern "C" void* APS5_WRAPPED_NEW(__real_)(std::size_t bytes);

namespace {

struct AllocationHooks {
    bool armed = false;
    bool counting = false;
    std::size_t counted = 0;
    std::size_t beforeFailure = SIZE_MAX;
    bool persistent = false;
};

thread_local AllocationHooks hooks;

void rearm(AllocationHooks& state) noexcept {
    state.armed = state.counting || state.beforeFailure != SIZE_MAX;
}

[[gnu::noinline]] void observe(AllocationHooks& state) {
    if (state.beforeFailure == 0) {
#if defined(__linux__)
        static thread_local int traced = 0;
        if (std::getenv("APS5_DIAG_ALLOC_TRACE") != nullptr && traced < 6) {
            ++traced;
            state.armed = false;
            std::fprintf(stderr, "[diag19alloc] injected failure %d\n", traced);
            void* frames[40];
            const int count = backtrace(frames, 40);
            for (int i = 1; i < count; ++i) {
                Dl_info info{};
                if (dladdr(frames[i], &info) == 0 || info.dli_fname == nullptr) continue;
                const auto offset = reinterpret_cast<std::uintptr_t>(frames[i]) - reinterpret_cast<std::uintptr_t>(info.dli_fbase) - 1;
                char command[1024];
                std::snprintf(command, sizeof(command), "addr2line -f -C -e '%s' 0x%llx | head -1 | cut -c1-200", info.dli_fname, static_cast<unsigned long long>(offset));
                char name[512] = "?\n";
                if (FILE* pipe = popen(command, "r")) {
                    if (std::fgets(name, sizeof(name), pipe) == nullptr) std::snprintf(name, sizeof(name), "?\n");
                    pclose(pipe);
                }
                std::fprintf(stderr, "[diag19alloc]   #%d %s", i, name);
            }
            std::fflush(stderr);
            rearm(state);
        }
#endif
        if (!state.persistent) {
            state.beforeFailure = SIZE_MAX;
            rearm(state);
        }
        throw std::bad_alloc();
    }
    if (state.beforeFailure != SIZE_MAX) --state.beforeFailure;
    if (state.counting) ++state.counted;
}

}

extern "C" void BeginAllocationCount_nid_no_patch() noexcept {
    hooks.counted = 0;
    hooks.counting = true;
    rearm(hooks);
}

extern "C" std::size_t EndAllocationCount_nid_no_patch() noexcept {
    hooks.counting = false;
    rearm(hooks);
    return hooks.counted;
}

extern "C" void AllocateForCount_nid_no_patch(std::size_t bytes) {
    void* (*volatile allocate)(std::size_t) = &::operator new;
    void* allocation = allocate(bytes);
    ::operator delete(allocation);
}

extern "C" void FailAllocationsAfter_nid_no_patch(std::size_t allocations) noexcept {
    hooks.beforeFailure = allocations;
    hooks.persistent = false;
    rearm(hooks);
}

extern "C" void FailEveryAllocationAfter_nid_no_patch(std::size_t allocations) noexcept {
    hooks.beforeFailure = allocations;
    hooks.persistent = true;
    rearm(hooks);
}

extern "C" void StopAllocationFailures_nid_no_patch() noexcept {
    hooks.beforeFailure = SIZE_MAX;
    hooks.persistent = false;
    rearm(hooks);
}

extern "C" bool AllocationFailurePending_nid_no_patch() noexcept {
    return hooks.beforeFailure != SIZE_MAX;
}

extern "C" void* APS5_WRAPPED_NEW(__wrap_)(std::size_t bytes) {
    auto& state = hooks;
    if (state.armed) [[unlikely]] observe(state);
    return APS5_WRAPPED_NEW(__real_)(bytes);
}
