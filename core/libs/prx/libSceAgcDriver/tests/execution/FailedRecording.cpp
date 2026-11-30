#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Presentation.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "VulkanTestDevice.hpp"
#ifdef APS5_AGC_ALLOCATION_COUNT
#include "prx/libSceAgcDriver/tests/AllocationCounter.hpp"
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace AgcDriver {

struct VulkanDeviceTestAccess {
    static Graphics::Context ContextOf(const VulkanDevice& device) { return device.graphicsContext(); }
};

}

namespace AgcDriver::Graphics {

struct RecorderTestAccess {
    static std::exception_ptr UnwoundFailure(const Recorder& recorder) { return recorder.unwoundFailure; }
};

}

namespace AgcDriver::DriverDetail {

struct DriverTestAccess {
    static void UseDevice(std::shared_ptr<VulkanDevice> device) { Driver::Get().device = std::move(device); }
};

}

namespace {

using AgcDriver::DriverDetail::DriverTestAccess;
using AgcDriver::Graphics::Context;
using AgcDriver::Graphics::Recorder;

constexpr VkDeviceSize BufferBytes = 256;
constexpr std::uint32_t Pattern = 0x5a5a5a5au;
constexpr std::size_t BlockBytes = 65536;
constexpr std::size_t FillBytes = 4096;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("failed recording: " + message);
}

AgcDriver::GuestMemory::GpuMutexType& Gpu() { return AgcDriver::GuestMemory::GpuMutex(); }

void RecordFillBuffer(const Context& context, VkCommandBuffer commands, VkBuffer buffer) {
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(commands, buffer, 0, BufferBytes, Pattern);
}

class HostBuffer {
public:
    explicit HostBuffer(const Context& context) : context(context) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = BufferBytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        Require(context.Function<PFN_vkCreateBuffer>("vkCreateBuffer")(context.device, &info, nullptr, &buffer) == VK_SUCCESS, "vkCreateBuffer");
        VkMemoryRequirements requirements{};
        context.Function<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(context.device, buffer, &requirements);
        constexpr VkMemoryPropertyFlags hostVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        std::uint32_t type = context.memory.memoryTypeCount;
        for (std::uint32_t candidate = 0; candidate < context.memory.memoryTypeCount; ++candidate) {
            if ((requirements.memoryTypeBits & (1u << candidate)) != 0u && (context.memory.memoryTypes[candidate].propertyFlags & hostVisible) == hostVisible) {
                type = candidate;
                break;
            }
        }
        Require(type != context.memory.memoryTypeCount, "no host-visible coherent memory type");
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        Require(context.Function<PFN_vkAllocateMemory>("vkAllocateMemory")(context.device, &allocation, nullptr, &memory) == VK_SUCCESS, "vkAllocateMemory");
        Require(context.Function<PFN_vkBindBufferMemory>("vkBindBufferMemory")(context.device, buffer, memory, 0) == VK_SUCCESS, "vkBindBufferMemory");
        Require(context.Function<PFN_vkMapMemory>("vkMapMemory")(context.device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS, "vkMapMemory");
        *static_cast<std::uint32_t*>(mapped) = 0;
    }

    ~HostBuffer() {
        context.Function<PFN_vkDestroyBuffer>("vkDestroyBuffer")(context.device, buffer, nullptr);
        context.Function<PFN_vkFreeMemory>("vkFreeMemory")(context.device, memory, nullptr);
    }

    HostBuffer(const HostBuffer&) = delete;
    HostBuffer& operator=(const HostBuffer&) = delete;

    VkBuffer Handle() const { return buffer; }
    void RecordFill(VkCommandBuffer commands) const { RecordFillBuffer(context, commands, buffer); }

    std::uint32_t First() const { return *static_cast<const std::uint32_t*>(mapped); }

private:
    Context context;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
};

class GuestBlock {
public:
    GuestBlock() {
#ifdef _WIN32
        block = static_cast<std::uint32_t*>(VirtualAlloc(nullptr, BlockBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
        block = static_cast<std::uint32_t*>(std::aligned_alloc(BlockBytes, BlockBytes));
#endif
        Require(block != nullptr, "cannot allocate a guest block");
        std::memset(block, 0, BlockBytes);
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }

    ~GuestBlock() {
        GuestAllocations::Mutation().Remove(block);
#ifdef _WIN32
        VirtualFree(block, 0, MEM_RELEASE);
#else
        std::free(block);
#endif
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    std::uint64_t Address() const { return reinterpret_cast<std::uintptr_t>(block); }
    std::uint32_t First() const { return Word(0); }
    std::uint32_t Word(std::size_t index) const { return static_cast<const volatile std::uint32_t*>(block)[index]; }

private:
    std::uint32_t* block = nullptr;
};

std::array<std::uint32_t, 4> Uniform(std::uint32_t value) { return {value, value, value, value}; }

struct InjectedCompletionFailure {};

void SyncLocked(Recorder& recorder) {
    std::lock_guard gpu(Gpu());
    recorder.Sync();
}

bool Fill(AgcDriver::VulkanDevice& device, const GuestBlock& block, const std::array<std::uint32_t, 4>& pattern) {
    return device.FillBuffer(block.Address(), FillBytes, pattern);
}

bool Imported(AgcDriver::VulkanDevice& device, Recorder& recorder, const GuestBlock& block) {
    bool imported = false;
    {
        std::lock_guard gpu(Gpu());
        imported = Fill(device, block, Uniform(0));
        recorder.Sync();
    }
    device.WaitIdle();
    return imported && block.First() == 0;
}

std::string Escape(const std::function<void()>& work) {
    try {
        work();
    } catch (const std::exception& error) {
        return error.what();
    }
    return {};
}

constexpr std::string_view UnwoundFailure = "recorder: a recording that failed part-way abandoned its batch";

void RequireRefused(const std::function<void()>& work, std::string_view expected, const std::string& what) {
    const auto reason = Escape(work);
    Require(reason == expected, what + " threw '" + reason + "' instead of the abandoned batch's failure '" + std::string(expected) + "'");
}

void EscapeDiscardsHold(AgcDriver::VulkanDevice& device, Recorder& recorder, const GuestBlock& earlier, const GuestBlock& later) {
    SyncLocked(recorder);
    {
        std::lock_guard gpu(Gpu());
        Require(Fill(device, earlier, Uniform(Pattern + 1u)), "the earlier fill was not recorded");
    }
    Require(recorder.Recording(), "the earlier fill left no open batch");
    const auto submitted = recorder.Submissions();
    const auto reason = Escape([&] {
        std::lock_guard gpu(Gpu());
        Require(Fill(device, later, Uniform(Pattern + 2u)), "the later fill was not recorded");
        {
            std::lock_guard nested(Gpu());
            static_cast<void>(recorder.Commands());
        }
        throw std::runtime_error("injected escape");
    });
    Require(reason == "injected escape", "the escape threw '" + reason + "'");
    Require(!recorder.Recording(), "an exception that left the GPU mutex after its holder recorded kept the batch open");
    RequireRefused([&] { SyncLocked(recorder); }, UnwoundFailure, "a sync after the batch an exception left the GPU mutex through");
    RequireRefused([&] { device.WaitIdle(); }, UnwoundFailure, "a device wait after the batch an exception left the GPU mutex through");
    Require(recorder.Submissions() == submitted, "the batch an exception left the GPU mutex through was submitted");
    Require(later.First() == 0, "the abandoned fill ran");
    std::puts("an exception that leaves the GPU mutex after its holder recorded, from a nested hold too, abandons the batch before the mutex is released and fails the recorder");
}

void RefusalKeepsBatch(AgcDriver::VulkanDevice& device, Recorder& recorder, const GuestBlock& block) {
    SyncLocked(recorder);
    {
        std::lock_guard gpu(Gpu());
        Require(Fill(device, block, Uniform(Pattern + 3u)), "the fill was not recorded");
    }
    const auto submitted = recorder.Submissions();
    const auto reason = Escape([] {
        std::lock_guard gpu(Gpu());
        throw std::runtime_error("injected refusal");
    });
    Require(reason == "injected refusal", "the refusal threw '" + reason + "'");
    Require(recorder.Recording(), "an exception from a hold that recorded nothing discarded the batch an earlier hold recorded");
    SyncLocked(recorder);
    device.WaitIdle();
    Require(recorder.Submissions() == submitted + 1 && block.First() == Pattern + 3u, "the batch kept through a refusal did not run");
    std::puts("an exception from a hold that recorded nothing keeps the batch an earlier hold left open");
}

[[noreturn]] void RefuseStage(const char* what) {
    try {
        throw std::runtime_error(what);
    } catch (const std::exception& error) {
        AgcDriver::DriverDetail::RefuseDraw(0, error);
    }
}

void RecordedBeforeRecoverableRefusal(AgcDriver::VulkanDevice& device, Recorder& recorder, const GuestBlock& filled, const GuestBlock& labelled) {
    const auto refuse = [&](const std::function<void()>& raise, std::uint32_t value, const std::string& what) {
        SyncLocked(recorder);
        const auto submitted = recorder.Submissions();
        const std::array<std::uint32_t, 1> label{value};
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            Require(Fill(device, filled, Uniform(value)), what + ": the fill was not recorded");
            Require(device.WriteLabelOnGpu(labelled.Address(), std::as_bytes(std::span(label)), value, 0, false) == 0, what + ": the label was not recorded on the GPU");
            raise();
        });
        Require(reason == "injected " + what, what + ": the refusal threw '" + reason + "'");
        Require(recorder.Recording() && recorder.Failure() == nullptr, what + ": a recoverable refusal discarded the fill and the label recorded before it in the same hold");
        SyncLocked(recorder);
        device.WaitIdle();
        Require(recorder.Submissions() == submitted + 1 && filled.First() == value && labelled.First() == value, what + ": the batch kept through the refusal did not run the fill and the label");
    };
    refuse([] { AgcDriver::DriverDetail::RefuseCompilePending("injected compile pending"); }, Pattern + 7u, "compile pending");
    refuse([] {
        Recorder::SettleHold();
        RefuseStage("injected refused draw");
    }, Pattern + 8u, "refused draw");
    SyncLocked(recorder);
    const auto submitted = recorder.Submissions();
    bool skipped = false;
    const auto reason = Escape([&] {
        std::lock_guard gpu(Gpu());
        Require(Fill(device, filled, Uniform(Pattern + 9u)), "the fill before the settled stage was not recorded");
        Recorder::SettleHold();
        Require(Fill(device, labelled, Uniform(Pattern + 9u)), "the fill inside the refused stage was not recorded");
        try {
            RefuseStage("injected refused draw");
        } catch (const AgcDriver::DriverDetail::RefusedDraw&) {
            skipped = true;
            throw;
        }
    });
    Require(reason == "injected refused draw" && !skipped, "the refused stage threw '" + reason + "'" + (skipped ? " as a skipped draw" : ""));
    Require(!recorder.Recording(), "a draw refused after its stage recorded kept the batch");
    RequireRefused([&] { SyncLocked(recorder); }, "injected refused draw", "a sync after a draw refused after its stage recorded");
    RequireRefused([&] { device.WaitIdle(); }, "injected refused draw", "a device wait after a draw refused after its stage recorded");
    Require(recorder.Submissions() == submitted && filled.First() != Pattern + 9u && labelled.First() != Pattern + 9u, "the batch of a draw refused after its stage recorded was submitted");
    const bool unconverted = [] {
        try {
            RefuseStage("injected stage failure on a failed recorder");
        } catch (const AgcDriver::DriverDetail::RefusedDraw&) {
            return false;
        } catch (const std::runtime_error& error) {
            return std::string_view(error.what()) == "injected stage failure on a failed recorder";
        }
    }();
    Require(unconverted, "a stage failure on a recorder that failed for good became a skipped draw");
    std::puts("a draw refused before it recorded keeps a fill and a label recorded outside any operation earlier in the same hold, a draw refused after its stage recorded abandons the batch, and a stage failure on a failed recorder stays unconverted");
}

void FailedCopyNote(AgcDriver::VulkanDevice& device, Recorder& recorder, const GuestBlock& source, const GuestBlock& destination) {
    {
        std::lock_guard gpu(Gpu());
        Require(Fill(device, source, Uniform(Pattern + 4u)), "the copy source fill was not recorded");
        Require(Fill(device, destination, Uniform(0)), "the copy destination fill was not recorded");
        recorder.Sync();
    }
    device.WaitIdle();
    const auto submitted = recorder.Submissions();
    AgcDriver::VulkanDevice::CopyOutcome outcome{};
    const auto reason = Escape([&] {
        std::lock_guard gpu(Gpu());
        outcome = device.CopyBuffer(destination.Address(), source.Address(), FillBytes, 0, std::numeric_limits<std::size_t>::max(), 0, 0, 0, [](std::span<const std::byte>, std::uint64_t) { throw std::runtime_error("injected writer note failure"); });
    });
    Require(reason == "injected writer note failure", "the copy whose writer note failed threw '" + reason + "' (path " + std::to_string(outcome.path) + ")");
    Require(!recorder.Recording(), "a copy whose bookkeeping failed after it recorded kept the batch open");
    const auto refusal = Escape([&] { SyncLocked(recorder); });
    Require(refusal == "injected writer note failure" || refusal == UnwoundFailure, "a sync after the copy whose bookkeeping failed threw '" + refusal + "' instead of the abandoned batch's failure");
    Require(recorder.Submissions() == submitted, "the batch of a copy whose bookkeeping failed was submitted");
    Require(destination.First() == 0, "the abandoned copy ran");
    std::puts("a copy whose bookkeeping fails after it recorded abandons its batch");
}

void FailedRunCallback(AgcDriver::VulkanDevice& device, Recorder& recorder, const GuestBlock& block) {
    SyncLocked(recorder);
    const auto submitted = recorder.Submissions();
    const int owner = 0;
    const void* const owners[] = {&owner};
    const auto reason = Escape([&] {
        std::lock_guard gpu(Gpu());
        Require(Fill(device, block, Uniform(Pattern + 5u)), "the fill was not recorded");
        recorder.DeferDispatchBarrier(1, owners, {});
        recorder.AfterRun([](Recorder&) { throw std::runtime_error("injected after-run failure"); });
        try {
            recorder.Submit();
        } catch (...) {
            Require(!recorder.Recording(), "a submit whose run callback failed kept the batch open while the GPU mutex was held");
            throw;
        }
    });
    Require(reason == "injected after-run failure", "the submit whose run callback failed threw '" + reason + "'");
    RequireRefused([&] { SyncLocked(recorder); }, "injected after-run failure", "a sync after the batch whose run callback failed");
    Require(recorder.Submissions() == submitted, "the batch whose run callback failed was submitted");
    Require(block.First() == 0, "the abandoned fill ran");
    std::puts("a run callback that fails at submit abandons its batch");
}

void AbandonedPatternFill(AgcDriver::VulkanDevice& device, Recorder& recorder, const GuestBlock& block) {
    SyncLocked(recorder);
    const std::array<std::uint32_t, 4> pattern{Pattern + 11u, Pattern + 12u, Pattern + 13u, Pattern + 14u};
    const auto reason = Escape([&] {
        std::lock_guard gpu(Gpu());
        Require(Fill(device, block, pattern), "the discarded pattern fill was not recorded");
        throw std::runtime_error("injected pattern fill escape");
    });
    Require(reason == "injected pattern fill escape", "the pattern fill escape threw '" + reason + "'");
    Require(!recorder.Recording(), "an exception after a pattern fill kept its batch open");
    RequireRefused([&] {
        std::lock_guard gpu(Gpu());
        static_cast<void>(Fill(device, block, pattern));
    }, UnwoundFailure, "the pattern filled again after the batch of its first fill was abandoned");
    Require(block.First() == 0, "the abandoned pattern fill ran");
    std::puts("a pattern fill after the batch of an earlier one was abandoned is refused");
}

#ifdef APS5_AGC_ALLOCATION_COUNT
void FillFailures(const std::function<std::shared_ptr<AgcDriver::VulkanDevice>()>& open) {
    const auto start = std::chrono::steady_clock::now();
    std::size_t escapes = 0;
    std::size_t devices = 1;
    GuestBlock block;
    auto device = open();
    Require(Imported(*device, *Recorder::Active(), block), "the fill block was not imported");
    for (std::uint32_t allocation = 0;; ++allocation) {
        Require(allocation < 4096u, "the fill never ran out of allocations to fail");
        auto& recorder = *Recorder::Active();
        SyncLocked(recorder);
        const auto submitted = recorder.Submissions();
        const std::array<std::uint32_t, 4> pattern{0x10000000u + allocation, 0x20000000u + allocation, 0x30000000u + allocation, 0x40000000u + allocation};
        bool escaped = false;
        try {
            std::lock_guard gpu(Gpu());
            FailAllocationsAfter_nid_no_patch(allocation);
            Require(Fill(*device, block, pattern), "the pattern fill was not recorded");
        } catch (const std::bad_alloc&) {
            escaped = true;
        }
        const bool fired = !AllocationFailurePending_nid_no_patch();
        StopAllocationFailures_nid_no_patch();
        if (!fired) break;
        if (!escaped) continue;
        ++escapes;
        Require(!recorder.Recording(), "a pattern fill whose allocation " + std::to_string(allocation) + " failed left a batch open");
        if (recorder.Failure() == nullptr) {
            SyncLocked(recorder);
            Require(recorder.Submissions() == submitted, "a pattern fill whose allocation " + std::to_string(allocation) + " failed submitted a batch");
            continue;
        }
        Require(!Escape([&] { SyncLocked(recorder); }).empty(), "a sync after a pattern fill whose allocation " + std::to_string(allocation) + " failed was not refused");
        Require(recorder.Submissions() == submitted, "a pattern fill whose allocation " + std::to_string(allocation) + " failed submitted a batch");
        DriverTestAccess::UseDevice(nullptr);
        device.reset();
        device = open();
        ++devices;
        Require(Imported(*device, *Recorder::Active(), block), "the fill block was not imported on a new device");
    }
    SyncLocked(*Recorder::Active());
    device->WaitIdle();
    Require(escapes != 0, "no failed allocation reached the caller of a pattern fill");
    const auto spent = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("a pattern fill whose allocation fails leaves no batch open: %zu injected failures reached the caller, %zu devices (%.2f s)\n", escapes, devices, spent);
}
#endif

void FailedCompletionAtTeardown(const Context& context, Recorder& recorder) {
    std::lock_guard gpu(Gpu());
    auto buffer = std::make_shared<HostBuffer>(context);
    buffer->RecordFill(recorder.Commands());
    recorder.Keep(buffer);
    recorder.OnComplete([] { throw InjectedCompletionFailure{}; });
    recorder.Submit();
    std::puts("a batch whose completion fails is left in flight for the device's teardown");
}

void WaitIdle(const Context& context) {
    static_cast<void>(context.Function<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(context.device));
}

void ExpectAbandoned(const Context& context, Recorder& recorder, std::uint64_t submitted, const HostBuffer& buffer, const std::string& reason, const std::string& expected, const std::string& what) {
    Require(reason == expected, what + ": the escape threw '" + reason + "'");
    Require(!recorder.Recording(), what + ": the batch stayed open after the exception left the GPU mutex");
    RequireRefused([&] { SyncLocked(recorder); }, UnwoundFailure, what + ": a sync after the abandoned batch");
    WaitIdle(context);
    Require(recorder.Submissions() == submitted, what + ": the batch was submitted");
    Require(buffer.First() == 0, what + ": the discarded batch ran");
}

void JoinedRunEscape(const Context& context) {
    const int earlierOwner = 0;
    const int laterOwner = 0;
    const void* const earlier[] = {&earlierOwner};
    const void* const later[] = {&laterOwner};
    const auto openRun = [&](Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
        std::lock_guard gpu(Gpu());
        buffer->RecordFill(recorder.Commands());
        recorder.Keep(buffer);
        recorder.DeferDispatchBarrier(1, earlier, {});
        return recorder.Submissions();
    };
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        const auto submitted = openRun(recorder, buffer);
        bool inRun = false;
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            buffer->RecordFill(recorder.RunCommands(1, &laterOwner, {}, inRun, nullptr));
            throw std::runtime_error("injected joined run escape");
        });
        Require(inRun, "the later recording did not join the open dispatch run");
        ExpectAbandoned(context, recorder, submitted, *buffer, reason, "injected joined run escape", "a recording that joined the open dispatch run");
    }
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        const auto submitted = openRun(recorder, buffer);
        bool overlapped = false;
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            buffer->RecordFill(recorder.OverlapCommands(1, later, {}, nullptr, overlapped));
            throw std::runtime_error("injected overlapped run escape");
        });
        Require(overlapped, "the later recording did not overlap the open dispatch run");
        ExpectAbandoned(context, recorder, submitted, *buffer, reason, "injected overlapped run escape", "a recording that overlapped the open dispatch run");
    }
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        const auto submitted = openRun(recorder, buffer);
        bool ran = false;
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            recorder.AfterRun([&ran](Recorder&) { ran = true; });
            throw std::runtime_error("injected after-run escape");
        });
        ExpectAbandoned(context, recorder, submitted, *buffer, reason, "injected after-run escape", "work queued after the open dispatch run");
        Require(!ran, "the work queued after the run of a discarded batch ran");
    }
    std::puts("an exception after a hold joined, overlapped or queued work after the open dispatch run abandons the batch");
}

void StoreRunEscape(const Context& context) {
    Recorder recorder(context, true);
    auto buffer = std::make_shared<HostBuffer>(context);
    const std::uint32_t value = Pattern + 8u;
    std::uint64_t submitted = 0;
    {
        std::lock_guard gpu(Gpu());
        recorder.RecordStore(buffer->Handle(), 0, std::as_bytes(std::span(&value, 1)), 0);
        recorder.Keep(buffer);
        submitted = recorder.Submissions();
    }
    if (!recorder.HasQueuedStores()) {
        SyncLocked(recorder);
        std::puts("skipped: a store run closed by a later hold needs stores queued per batch");
        return;
    }
    const auto reason = Escape([&] {
        std::lock_guard gpu(Gpu());
        recorder.FlushStores();
        throw std::runtime_error("injected store run escape");
    });
    ExpectAbandoned(context, recorder, submitted, *buffer, reason, "injected store run escape", "a hold that only closed the store run an earlier hold queued");
    std::puts("an exception after a hold closed the store run an earlier hold queued abandons the batch");
}

void RenderPassEscape(const Context& context) {
    const auto openPass = [&](Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
        std::lock_guard gpu(Gpu());
        buffer->RecordFill(recorder.Commands());
        recorder.Keep(buffer);
        const auto start = recorder.StartDrawPass(1, false, false, {});
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea.extent = {16, 16};
        rendering.layerCount = 1;
        context.Function<PFN_vkCmdBeginRenderingKHR>("vkCmdBeginRenderingKHR")(start.commands, &rendering);
        recorder.LeaveRenderPassOpen(1, Recorder::NoTiming, false, {});
        return recorder.Submissions();
    };
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        const auto submitted = openPass(recorder, buffer);
        bool ran = false;
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            recorder.AfterRenderPass([&ran](Recorder&) { ran = true; });
            throw std::runtime_error("injected after-pass escape");
        });
        ExpectAbandoned(context, recorder, submitted, *buffer, reason, "injected after-pass escape", "work queued after the open render pass");
        Require(!ran, "the work queued after the render pass of a discarded batch ran");
    }
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        const auto submitted = openPass(recorder, buffer);
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            recorder.LeaveRenderPassOpen(2, Recorder::NoTiming, true, {});
            throw std::runtime_error("injected pass extension escape");
        });
        ExpectAbandoned(context, recorder, submitted, *buffer, reason, "injected pass extension escape", "a hold that extended the open render pass");
    }
    std::puts("an exception after a hold queued work after or extended the open render pass abandons the batch");
}

void ExpectKept(const Context& context, Recorder& recorder, std::uint64_t submitted, const HostBuffer& buffer, const std::string& reason, const std::string& expected, const std::string& what) {
    Require(reason == expected, what + ": the escape threw '" + reason + "'");
    Require(recorder.Recording() && recorder.Failure() == nullptr, what + ": the batch of whole operations was abandoned");
    SyncLocked(recorder);
    WaitIdle(context);
    Require(recorder.Submissions() == submitted, what + ": the kept batch was not submitted");
    Require(buffer.First() == Pattern, what + ": the kept batch did not run");
}

void RecordOperation(Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
    Recorder::Operation operation(&recorder);
    buffer->RecordFill(recorder.Commands());
    recorder.Keep(buffer);
    operation.Finished();
}

void RecordOutside(Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
    buffer->RecordFill(recorder.Commands());
    recorder.Keep(buffer);
}

void SettledOperations(const Context& context) {
    const auto escape = [&](const std::function<void(Recorder&, const std::shared_ptr<HostBuffer>&)>& hold, std::string_view what, std::uint64_t kept) {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        SyncLocked(recorder);
        const auto submitted = recorder.Submissions();
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            hold(recorder, buffer);
            throw std::runtime_error("injected refusal");
        });
        if (kept != 0) ExpectKept(context, recorder, submitted + kept, *buffer, reason, "injected refusal", std::string(what));
        else ExpectAbandoned(context, recorder, submitted, *buffer, reason, "injected refusal", std::string(what));
    };
    escape([](Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) { RecordOperation(recorder, buffer); }, "a refusal after a finished operation in the same hold", 1);
    escape([](Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
        RecordOperation(recorder, buffer);
        Recorder::Operation refused(&recorder);
        try {
            throw std::runtime_error("injected refusal");
        } catch (...) {
            Require(!refused.Failed(), "an operation that recorded nothing abandoned its batch");
            throw;
        }
    }, "an operation refused before it recorded, after a finished one in the same hold", 1);
    escape([](Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
        RecordOperation(recorder, buffer);
        recorder.Sync();
        RecordOperation(recorder, buffer);
    }, "a refusal after operations on both sides of a sync in the same hold", 2);
    escape([](Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
        RecordOutside(recorder, buffer);
        recorder.Sync();
        RecordOperation(recorder, buffer);
    }, "a refusal after an operation that followed a sync of a recording outside any operation", 2);
    escape([](Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
        RecordOperation(recorder, buffer);
        RecordOutside(recorder, buffer);
    }, "a refusal after a recording outside any operation", 0);
    escape([](Recorder& recorder, const std::shared_ptr<HostBuffer>& buffer) {
        RecordOutside(recorder, buffer);
        RecordOperation(recorder, buffer);
    }, "a refusal after an operation that followed a recording outside any operation", 0);
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        std::uint64_t submitted = 0;
        {
            std::lock_guard gpu(Gpu());
            RecordOutside(recorder, buffer);
            submitted = recorder.Submissions();
        }
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            RecordOperation(recorder, buffer);
            throw std::runtime_error("injected refusal");
        });
        ExpectKept(context, recorder, submitted + 1, *buffer, reason, "injected refusal", "a refusal after a finished operation, in a later hold than a recording outside any operation");
    }
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        SyncLocked(recorder);
        const auto submitted = recorder.Submissions();
        std::string reason;
        {
            std::lock_guard gpu(Gpu());
            RecordOperation(recorder, buffer);
            reason = Escape([&] {
                Recorder::Operation failed(&recorder);
                try {
                    RecordOutside(recorder, buffer);
                    throw std::runtime_error("injected operation failure");
                } catch (...) {
                    Require(failed.Failed(), "an operation that recorded before it failed kept its batch");
                    throw;
                }
            });
            Require(!recorder.Recording(), "an operation that failed after it recorded kept the batch open inside the hold");
        }
        Require(reason == "injected operation failure", "the failed operation threw '" + reason + "'");
        RequireRefused([&] { SyncLocked(recorder); }, "injected operation failure", "a sync after an operation that failed after it recorded");
        WaitIdle(context);
        Require(recorder.Submissions() == submitted && buffer->First() == 0, "the batch of an operation that failed after it recorded was submitted");
    }
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        SyncLocked(recorder);
        const auto submitted = recorder.Submissions();
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            Recorder::Operation outer(&recorder);
            try {
                RecordOperation(recorder, buffer);
                throw std::runtime_error("injected outer failure");
            } catch (...) {
                Require(outer.Failed(), "an operation that failed after a nested one finished kept its batch");
                throw;
            }
        });
        Require(reason == "injected outer failure", "the outer operation threw '" + reason + "'");
        RequireRefused([&] { SyncLocked(recorder); }, "injected outer failure", "a sync after an operation that failed after a nested one finished");
        WaitIdle(context);
        Require(recorder.Submissions() == submitted && buffer->First() == 0, "the batch of an operation that failed after a nested one finished was submitted");
    }
    {
        Recorder settled(context, true);
        Recorder unsettled(context, true);
        auto kept = std::make_shared<HostBuffer>(context);
        auto abandoned = std::make_shared<HostBuffer>(context);
        SyncLocked(settled);
        SyncLocked(unsettled);
        const auto settledSubmitted = settled.Submissions();
        const auto unsettledSubmitted = unsettled.Submissions();
        const auto reason = Escape([&] {
            std::lock_guard gpu(Gpu());
            RecordOperation(settled, kept);
            RecordOutside(unsettled, abandoned);
            throw std::runtime_error("injected refusal");
        });
        ExpectAbandoned(context, unsettled, unsettledSubmitted, *abandoned, reason, "injected refusal", "the recorder with a recording outside any operation, beside one with a finished operation in the same hold");
        ExpectKept(context, settled, settledSubmitted + 1, *kept, reason, "injected refusal", "the recorder with a finished operation, beside one with a recording outside any operation in the same hold");
    }
    std::puts("an exception that leaves the GPU mutex keeps a batch of finished operations and abandons one with any other recording, and an operation that fails after it recorded abandons its batch at once, per recorder and through nested operations");
}

void LaterCallbacksAfterFailure(const Context& context) {
    const int owner = 0;
    const void* const owners[] = {&owner};
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        bool later = false;
        std::uint64_t submitted = 0;
        {
            std::lock_guard gpu(Gpu());
            buffer->RecordFill(recorder.Commands());
            recorder.Keep(buffer);
            submitted = recorder.Submissions();
            recorder.DeferDispatchBarrier(1, owners, {});
            recorder.AfterRun([](Recorder&) { throw std::runtime_error("injected first after-run failure"); });
            recorder.AfterRun([&later](Recorder&) { later = true; });
            const auto reason = Escape([&] { static_cast<void>(recorder.Commands()); });
            Require(reason == "injected first after-run failure", "the recording whose first run callback failed threw '" + reason + "'");
            Require(!later, "a run callback ran after an earlier one failed");
            Require(!recorder.Recording(), "the batch whose first run callback failed was still open before the GPU mutex was released");
        }
        RequireRefused([&] { SyncLocked(recorder); }, "injected first after-run failure", "a sync after the batch whose first run callback failed");
        WaitIdle(context);
        Require(recorder.Submissions() == submitted && buffer->First() == 0, "the batch whose first run callback failed was submitted");
    }
    if (!context.graphicsPipelineLibrary) {
        std::puts("a run callback that fails stops the later ones and abandons its batch first; the render pass case needs dynamic rendering");
        return;
    }
    {
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        bool later = false;
        std::uint64_t submitted = 0;
        {
            std::lock_guard gpu(Gpu());
            buffer->RecordFill(recorder.Commands());
            recorder.Keep(buffer);
            submitted = recorder.Submissions();
            const auto start = recorder.StartDrawPass(1, false, false, {});
            VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
            rendering.renderArea.extent = {16, 16};
            rendering.layerCount = 1;
            context.Function<PFN_vkCmdBeginRenderingKHR>("vkCmdBeginRenderingKHR")(start.commands, &rendering);
            recorder.LeaveRenderPassOpen(1, Recorder::NoTiming, false, {});
            recorder.AfterRenderPass([](Recorder&) { throw std::runtime_error("injected first after-pass failure"); });
            recorder.AfterRenderPass([&later](Recorder&) { later = true; });
            const auto reason = Escape([&] { static_cast<void>(recorder.Commands()); });
            Require(reason == "injected first after-pass failure", "the recording whose first pass callback failed threw '" + reason + "'");
            Require(!later, "a render pass callback ran after an earlier one failed");
            Require(!recorder.Recording(), "the batch whose first pass callback failed was still open before the GPU mutex was released");
        }
        RequireRefused([&] { SyncLocked(recorder); }, "injected first after-pass failure", "a sync after the batch whose first pass callback failed");
        WaitIdle(context);
        Require(recorder.Submissions() == submitted && buffer->First() == 0, "the batch whose first pass callback failed was submitted");
    }
    std::puts("a run or render pass callback that fails stops the later ones and abandons its batch first");
}

#ifdef APS5_AGC_ALLOCATION_COUNT
void UnwoundWithoutAllocation(const Context& context) {
    Recorder recorder(context, true);
    auto buffer = std::make_shared<HostBuffer>(context);
    SyncLocked(recorder);
    const auto submitted = recorder.Submissions();
    struct FailNextAllocation {
        ~FailNextAllocation() { FailAllocationsAfter_nid_no_patch(0); }
    };
    const auto reason = Escape([&] {
        std::lock_guard gpu(Gpu());
        RecordOutside(recorder, buffer);
        const FailNextAllocation failing;
        throw std::runtime_error("injected escape");
    });
    const bool reached = !AllocationFailurePending_nid_no_patch();
    StopAllocationFailures_nid_no_patch();
    Require(!reached, "abandoning the batch an exception left the GPU mutex through allocated");
    Require(recorder.Failure() == AgcDriver::Graphics::RecorderTestAccess::UnwoundFailure(recorder), "the batch an exception left the GPU mutex through was abandoned with a failure built while it unwound");
    ExpectAbandoned(context, recorder, submitted, *buffer, reason, "injected escape", "a batch abandoned while every allocation fails");
    std::puts("an exception that leaves the GPU mutex abandons its batch without allocating");
}
#endif

class GpuHold {
public:
    explicit GpuHold(const Context& context) : context(context) {
        try {
            signal = context.Function<PFN_vkSignalSemaphore>("vkSignalSemaphore");
        } catch (const std::runtime_error&) {
            signal = context.Function<PFN_vkSignalSemaphoreKHR>("vkSignalSemaphoreKHR");
        }
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        const VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        Require(context.Function<PFN_vkCreateSemaphore>("vkCreateSemaphore")(context.device, &info, nullptr, &semaphore) == VK_SUCCESS, "the device has no timeline semaphore to hold a batch on the GPU");
    }

    ~GpuHold() {
        Release();
        static_cast<void>(context.Function<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(context.device));
        context.Function<PFN_vkDestroySemaphore>("vkDestroySemaphore")(context.device, semaphore, nullptr);
    }

    GpuHold(const GpuHold&) = delete;
    GpuHold& operator=(const GpuHold&) = delete;

    VkSemaphore Semaphore() const { return semaphore; }
    bool Released() const { return released.load(std::memory_order_acquire); }

    void Release() {
        if (released.exchange(true, std::memory_order_acq_rel)) return;
        VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        info.semaphore = semaphore;
        info.value = 1;
        static_cast<void>(signal(context.device, &info));
    }

private:
    Context context;
    PFN_vkSignalSemaphore signal = nullptr;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    std::atomic<bool> released{false};
};

void ShutdownAtTeardown(const Context& context) {
    std::weak_ptr<HostBuffer> kept;
    {
        std::lock_guard gpu(Gpu());
        Recorder recorder(context, true);
        auto buffer = std::make_shared<HostBuffer>(context);
        buffer->RecordFill(recorder.Commands());
        recorder.Keep(buffer);
        kept = buffer;
        const int owner = 0;
        const void* const owners[] = {&owner};
        recorder.DeferDispatchBarrier(1, owners, {});
        recorder.AfterRun([](Recorder&) { throw ProcessShutdown{}; });
    }
    Require(kept.expired(), "the batch whose run callback stopped the process outlived its recorder");
    std::puts("a recorder whose teardown submit is stopped by a process shutdown finishes its teardown");
}

void TeardownWithBatchesOutstanding(const Context& context) {
    GpuHold hold(context);
    std::atomic<bool> destroyed{false};
    std::atomic<bool> tearingDown{false};
    bool destroyedWhileHeld = false;
    const auto startTeardown = [&tearingDown] {
        tearingDown.store(true, std::memory_order_release);
        tearingDown.notify_one();
    };
    {
        std::lock_guard gpu(Gpu());
        std::jthread releaser([&] {
            tearingDown.wait(false, std::memory_order_acquire);
            hold.Release();
        });
        struct StartOnExit {
            const decltype(startTeardown)& start;
            ~StartOnExit() { start(); }
        } startOnExit{startTeardown};
        Recorder recorder(context, true);
        auto first = std::make_shared<HostBuffer>(context);
        first->RecordFill(recorder.Commands());
        recorder.Keep(first);
        recorder.OnComplete([] { throw InjectedCompletionFailure{}; });
        recorder.Submit();
        recorder.HoldNextSubmit(hold.Semaphore(), 1);
        auto held = std::make_shared<HostBuffer>(context);
        held->RecordFill(recorder.Commands());
        recorder.Keep(held);
        recorder.Keep(std::shared_ptr<int>(new int(0), [&](int* sentinel) {
            delete sentinel;
            destroyedWhileHeld = !hold.Released();
            hold.Release();
            destroyed.store(true, std::memory_order_release);
        }));
        recorder.Submit();
        auto last = std::make_shared<HostBuffer>(context);
        last->RecordFill(recorder.Commands());
        recorder.Keep(last);
        recorder.OnDiscard(startTeardown);
        recorder.FailNextSubmitsForTest(1);
    }
    Require(destroyed.load(std::memory_order_acquire), "the held batch's kept object outlived its recorder");
    Require(!destroyedWhileHeld, "the recorder's teardown released a batch still held on the GPU after an older batch's completion and the last submit failed");
    std::puts("a recorder torn down with a failing completion, a batch held on the GPU and a failing submit waits for the GPU before releasing");
}

void FailedPassCallback(const Context& context, Recorder& recorder) {
    std::lock_guard gpu(Gpu());
    auto older = std::make_shared<HostBuffer>(context);
    older->RecordFill(recorder.Commands());
    recorder.Keep(older);
    recorder.Submit();
    Require(recorder.InFlightBatches() != 0, "the older batch is not in flight");
    const auto submitted = recorder.Submissions();
    auto owned = std::make_unique<HostBuffer>(context);
    const auto start = recorder.StartDrawPass(1, false, false, {});
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea.extent = {16, 16};
    rendering.layerCount = 1;
    context.Function<PFN_vkCmdBeginRenderingKHR>("vkCmdBeginRenderingKHR")(start.commands, &rendering);
    recorder.LeaveRenderPassOpen(1, Recorder::NoTiming, false, {}, [context, named = owned->Handle()](AgcDriver::Graphics::CommandState& pass) {
        RecordFillBuffer(context, pass.Commands(), named);
        throw std::bad_alloc();
    });
    bool thrown = false;
    try {
        recorder.Sync();
    } catch (const std::bad_alloc&) {
        thrown = true;
    }
    Require(thrown, "the pass callback's failure did not reach the syncing caller");
    Require(recorder.InFlightBatches() == 0, "the sync that failed in a pass callback left the older batch unfinished");
    owned.reset();
    bool refused = false;
    try {
        recorder.Sync();
    } catch (const std::bad_alloc&) {
        refused = true;
    }
    Require(refused, "a sync after the batch whose pass callback failed was not refused with that failure");
    Require(recorder.Submissions() == submitted, "the batch whose pass callback failed was submitted after the object it named was destroyed");
    std::puts("a pass callback that fails before keeping what it recorded abandons its batch, after the older batch finished");
}

std::exception_ptr InjectedDriverFailure() { return std::make_exception_ptr(std::runtime_error("injected driver failure")); }

void DriverFailure(const AgcDriver::VulkanDevice& device, Recorder& recorder) {
    const auto context = AgcDriver::VulkanDeviceTestAccess::ContextOf(device);
    auto unfinished = std::make_shared<HostBuffer>(context);
    std::uint64_t submitted = 0;
    bool discarded = false;
    {
        std::lock_guard gpu(Gpu());
        auto older = std::make_shared<HostBuffer>(context);
        older->RecordFill(recorder.Commands());
        recorder.Keep(older);
        recorder.Submit();
        Require(recorder.InFlightBatches() != 0, "the older batch is not in flight");
        submitted = recorder.Submissions();
        unfinished->RecordFill(recorder.Commands());
        recorder.Keep(unfinished);
        recorder.OnDiscard([&discarded] { discarded = true; });
    }
    AgcDriverReportFailure_nid_postfix(InjectedDriverFailure());
    const auto kept = Escape([&] {
        std::lock_guard gpu(Gpu());
        recorder.ReserveKept(1);
        recorder.Keep(std::make_shared<int>(0));
    });
    Require(kept.empty(), "a keep reserved in the batch open when the driver failed threw '" + kept + "'");
    const auto recordedAfter = Escape([&] {
        std::lock_guard gpu(Gpu());
        unfinished->RecordFill(recorder.Commands());
    });
    Require(recordedAfter == "injected driver failure", "recording into the batch open when the driver failed threw '" + recordedAfter + "' instead of the failure");
    Require(discarded && !recorder.Recording(), "recording into the batch open when the driver failed did not discard it");
    const auto synced = Escape([&] { SyncLocked(recorder); });
    Require(synced == "injected driver failure", "a sync after the driver failed, with no batch open, threw '" + synced + "' instead of the failure");
    Require(recorder.Submissions() == submitted, "a batch was submitted after the driver failed");
    Require(recorder.InFlightBatches() == 0, "the sync after the driver failed left the older batch unfinished");
    Require(unfinished->First() == 0, "the discarded batch ran");
    const auto opened = Escape([&] {
        std::lock_guard gpu(Gpu());
        static_cast<void>(recorder.Commands());
    });
    Require(opened == "injected driver failure", "opening a batch after the driver failed threw '" + opened + "' instead of the failure");
    std::puts("after a driver failure the open batch is discarded at its next recording, the older batch finishes and no batch opens");
}

void ReplacementAfterFailure(std::shared_ptr<AgcDriver::VulkanDevice> device) {
    const auto failed = Recorder::Active()->Id();
    DriverTestAccess::UseDevice(nullptr);
    device.reset();
    std::shared_ptr<AgcDriver::VulkanDevice> replacement = OpenVulkanTestDevice();
    Require(replacement != nullptr, "the replacement device did not open");
    DriverTestAccess::UseDevice(replacement);
    auto* later = Recorder::Active();
    Require(later != nullptr && later->Id() != failed && !Recorder::Alive(failed), "the replacement device has no recorder of its own");
    const auto replaced = Escape([&] {
        std::lock_guard gpu(Gpu());
        static_cast<void>(later->Commands());
    });
    Require(replaced == "injected driver failure", "a recorder created after the driver failed threw '" + replaced + "' instead of the failure");
    std::puts("a device installed after the driver failed refuses to record");
}

void SubmitRace(const std::shared_ptr<AgcDriver::VulkanDevice>& device) {
    const auto context = AgcDriver::VulkanDeviceTestAccess::ContextOf(*device);
    auto& recorder = *Recorder::Active();
    auto unfinished = std::make_shared<HostBuffer>(context);
    const int owner = 0;
    const void* const owners[] = {&owner};
    std::uint64_t submitted = 0;
    const auto reason = Escape([&] {
        std::lock_guard gpu(Gpu());
        submitted = recorder.Submissions();
        unfinished->RecordFill(recorder.Commands());
        recorder.Keep(unfinished);
        recorder.DeferDispatchBarrier(1, owners, {});
        recorder.AfterRun([](Recorder&) { AgcDriverReportFailure_nid_postfix(InjectedDriverFailure()); });
        recorder.Submit();
    });
    Require(reason == "injected driver failure", "a submit during which the driver failed threw '" + reason + "' instead of the failure");
    Require(recorder.Submissions() == submitted, "a batch was submitted after the driver failed during its submit");
    Require(!recorder.Recording(), "the batch whose submit the driver failure interrupted stayed open");
    const auto waited = Escape([&] { device->WaitIdle(); });
    Require(waited == "injected driver failure", "a device wait after the driver failed during a submit threw '" + waited + "' instead of the failure");
    Require(unfinished->First() == 0, "the batch whose submit the driver failure interrupted ran");
    std::puts("a driver failure reported while a batch is being submitted stops that submit");
}

int Run(std::string_view mode) {
    bool failures = false;
    const auto check = [&failures](const char* name, const std::function<void()>& test) {
        try {
            test();
        } catch (const std::exception& error) {
            std::cerr << name << ": " << error.what() << '\n';
            failures = true;
        }
    };
    std::shared_ptr<AgcDriver::VulkanDevice> device = OpenVulkanTestDevice();
    if (!device) return VulkanTestSkipped;
    DriverTestAccess::UseDevice(device);
    auto* recorder = Recorder::Active();
    Require(recorder != nullptr, "the device has no active recorder");
    if (mode == "--driver-failure") {
        DriverFailure(*device, *recorder);
        ReplacementAfterFailure(std::move(device));
    } else if (mode == "--submit-race") {
        SubmitRace(device);
    } else if (mode == "--shutdown-at-teardown") {
        ShutdownAtTeardown(AgcDriver::VulkanDeviceTestAccess::ContextOf(*device));
    } else {
        const bool imports = !SkipWithoutSharedMemoryStores() && [&] {
            GuestBlock probe;
            return Imported(*device, *recorder, probe);
        }();
        {
            const auto context = AgcDriver::VulkanDeviceTestAccess::ContextOf(*device);
            check("teardown with batches outstanding", [&] { TeardownWithBatchesOutstanding(context); });
            check("joined run", [&] { JoinedRunEscape(context); });
            check("store run", [&] { StoreRunEscape(context); });
            if (context.graphicsPipelineLibrary) check("render pass", [&] { RenderPassEscape(context); });
            check("settled operations", [&] { SettledOperations(context); });
            check("later callbacks", [&] { LaterCallbacksAfterFailure(context); });
#ifdef APS5_AGC_ALLOCATION_COUNT
            check("unwound without allocation", [&] { UnwoundWithoutAllocation(context); });
#endif
            device->WaitIdle();
        }
        DriverTestAccess::UseDevice(nullptr);
        device.reset();
        const auto open = [] {
            std::shared_ptr<AgcDriver::VulkanDevice> opened = OpenVulkanTestDevice();
            Require(opened != nullptr, "a new device did not open");
            DriverTestAccess::UseDevice(opened);
            return opened;
        };
        const auto onNewDevice = [&](const char* name, const std::function<void(AgcDriver::VulkanDevice&, Recorder&)>& test) {
            check(name, [&] {
                auto opened = open();
                struct Unuse {
                    ~Unuse() { DriverTestAccess::UseDevice(nullptr); }
                } unuse;
                test(*opened, *Recorder::Active());
            });
        };
        if (!imports) {
            std::puts("skipped: the hold, copy, run and fill cases need host imports of guest memory");
        } else {
            const auto imported = [](AgcDriver::VulkanDevice& on, Recorder& with, const GuestBlock& block) { Require(Imported(on, with, block), "a guest block was not imported"); };
            onNewDevice("escape", [&](AgcDriver::VulkanDevice& on, Recorder& with) {
                GuestBlock first, second;
                imported(on, with, first);
                imported(on, with, second);
                EscapeDiscardsHold(on, with, first, second);
            });
            onNewDevice("refusal", [&](AgcDriver::VulkanDevice& on, Recorder& with) {
                GuestBlock first;
                imported(on, with, first);
                RefusalKeepsBatch(on, with, first);
                on.WaitIdle();
            });
            onNewDevice("recorded before refusal", [&](AgcDriver::VulkanDevice& on, Recorder& with) {
                GuestBlock first, second;
                imported(on, with, first);
                imported(on, with, second);
                RecordedBeforeRecoverableRefusal(on, with, first, second);
            });
            onNewDevice("copy", [&](AgcDriver::VulkanDevice& on, Recorder& with) {
                GuestBlock first, second;
                imported(on, with, first);
                imported(on, with, second);
                FailedCopyNote(on, with, first, second);
            });
            onNewDevice("run callback", [&](AgcDriver::VulkanDevice& on, Recorder& with) {
                GuestBlock second;
                imported(on, with, second);
                FailedRunCallback(on, with, second);
            });
            onNewDevice("pattern fill", [&](AgcDriver::VulkanDevice& on, Recorder& with) {
                GuestBlock first;
                imported(on, with, first);
                AbandonedPatternFill(on, with, first);
            });
#ifdef APS5_AGC_ALLOCATION_COUNT
            check("fill", [&] {
                FillFailures(open);
                DriverTestAccess::UseDevice(nullptr);
            });
#else
            std::puts("skipped: the fill allocation failures need a build that can fail allocations inside the driver");
#endif
        }
        onNewDevice("pass callback", [&](AgcDriver::VulkanDevice& on, Recorder& with) {
            const auto context = AgcDriver::VulkanDeviceTestAccess::ContextOf(on);
            if (!context.graphicsPipelineLibrary) {
                std::puts("skipped: a failing pass callback is not checked, the device records render passes, not dynamic rendering");
                return;
            }
            FailedPassCallback(context, with);
        });
        onNewDevice("teardown", [&](AgcDriver::VulkanDevice& on, Recorder& with) { FailedCompletionAtTeardown(AgcDriver::VulkanDeviceTestAccess::ContextOf(on), with); });
    }
    DriverTestAccess::UseDevice(nullptr);
    return failures ? 1 : 0;
}

}

int main(int argc, char** argv) {
    int result = 1;
    try {
        result = Run(argc > 1 ? std::string_view(argv[1]) : std::string_view());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }
    try {
        AgcDriverShutdown_nid_postfix();
    } catch (...) {
    }
    return result;
}
