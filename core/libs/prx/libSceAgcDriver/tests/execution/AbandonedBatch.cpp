#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "DepthFastClearHarness.hpp"
#include "VulkanTestDevice.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using AgcDriver::Graphics::Recorder;
using DepthFastClearHarness::Covered;
using DepthFastClearHarness::HtileBytes;
using DepthFastClearHarness::Require;
using DepthFastClearHarness::Surface;

constexpr std::size_t PlaneBytes = 65536;

class GuestPlane {
public:
    GuestPlane() {
#ifdef _WIN32
        plane = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, PlaneBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
        plane = static_cast<std::uint8_t*>(std::aligned_alloc(PlaneBytes, PlaneBytes));
#endif
        Require(plane != nullptr, "abandoned batch: cannot allocate a guest plane");
        std::memset(plane, 0, PlaneBytes);
        GuestAllocations::Mutation().Add(plane, PlaneBytes, true, true, true);
    }

    GuestPlane(const GuestPlane&) = delete;
    GuestPlane& operator=(const GuestPlane&) = delete;

    std::uint64_t Address() const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(plane)); }

private:
    std::uint8_t* plane = nullptr;
};

GuestPlane& NewPlane() {
    static auto* planes = new std::deque<GuestPlane>();
    return planes->emplace_back();
}

std::vector<std::string> failures;

Surface NewSurface(bool htile) {
    return {NewPlane().Address(), 0, htile ? NewPlane().Address() : 0, false, VK_FORMAT_D32_SFLOAT};
}

AgcDriver::Graphics::DepthTarget TargetOf(const Surface& surface) {
    AgcDriver::Graphics::DepthTarget target{surface.depth, surface.stencil, {DepthFastClearHarness::Width, DepthFastClearHarness::Height}, surface.format, 1.0f, surface.clearStencil, surface.htile, surface.htileStencil};
    target.firstSlice = surface.slice;
    target.depthSwizzle = surface.swizzle;
    return target;
}

bool InjectedFailure(const std::string& message) {
    return message.find("vkQueueSubmit recorder: injected failure") != std::string::npos;
}

void RequireCount(std::uint32_t covered, std::uint32_t expected, const std::string& what) {
    if (covered != expected) failures.push_back(what + ": " + std::to_string(covered) + " pixels passed, expected " + std::to_string(expected));
}

void AbandonBatch(AgcDriver::VulkanDevice& device, const std::function<void(const AgcDriver::Graphics::Context&)>& record, const std::string& what) {
    device.WaitIdle();
    std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
    const auto context = device.graphicsContext();
    auto* recorder = Recorder::Active();
    Require(recorder != nullptr && recorder->Device() == context.device, what + ": the device's recorder is not active");
    const auto submitted = recorder->NewestSubmitted();
    Require(!recorder->Recording(), what + ": a batch was open before the abandoned work");
    record(context);
    Require(recorder->Recording(), what + ": the work left no open batch to abandon");
    Recorder::FailNextSubmitsForTest(1u);
    std::string message;
    try {
        recorder->Submit();
    } catch (const std::exception& error) {
        message = error.what();
    }
    Recorder::FailNextSubmitsForTest(0u);
    Require(InjectedFailure(message), what + ": the batch was not abandoned at its submit ('" + message + "')");
    Require(recorder->NewestSubmitted() == submitted, what + ": a batch was submitted between the work and its abandoned submit");
}

void RequireRefused(const std::function<std::string()>& step, const std::string& what) {
    std::string outcome;
    try {
        outcome = step();
    } catch (const std::exception& error) {
        if (!InjectedFailure(error.what())) failures.push_back(what + ": threw '" + std::string(error.what()) + "' instead of the abandoned batch's failure");
        return;
    }
    failures.push_back(what + ": ran (" + outcome + ") instead of being refused with the abandoned batch's failure");
}

std::string WaitIdleBehindQueue(AgcDriver::VulkanDevice& device) {
    const auto context = device.graphicsContext();
    std::mutex* queue = context.settleQueue != VK_NULL_HANDLE ? context.settleQueueMutex : context.sparseQueue != VK_NULL_HANDLE ? context.sparseQueueMutex : nullptr;
    if (queue == nullptr) {
        device.WaitIdle();
        return "the wait returned";
    }
    std::unique_lock held(*queue);
    std::atomic<bool> done{false};
    std::exception_ptr thrown;
    std::thread waiter([&] {
        try {
            device.WaitIdle();
        } catch (...) {
            thrown = std::current_exception();
        }
        done.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const bool waitedForDevice = !done.load(std::memory_order_acquire);
    held.unlock();
    waiter.join();
    if (!waitedForDevice) failures.push_back("a wait for the device whose batch was abandoned returned without waiting for the device");
    if (thrown != nullptr) std::rethrow_exception(thrown);
    return "the wait returned";
}

std::string Coverage(std::uint32_t covered) {
    return std::to_string(covered) + " of " + std::to_string(Covered) + " pixels passed";
}

bool RefusesAfterAbandonedCreation() {
    const auto device = OpenVulkanTestDevice();
    if (!device) return false;
    const auto shaders = DepthFastClearHarness::Compile(*device);
    RequireCount(DepthFastClearHarness::Draw(*device, shaders, NewSurface(false), {}), Covered, "control: a draw at depth 0.5 testing LESS on a new depth surface cleared to 1.0");
    const auto created = NewSurface(false);
    AbandonBatch(*device, [&](const AgcDriver::Graphics::Context& context) { AgcDriver::Graphics::DepthSurfaceView(context, TargetOf(created)); }, "a new depth surface created into a batch whose submit fails");
    RequireRefused([&] { return Coverage(DepthFastClearHarness::Draw(*device, shaders, created, {})); }, "a draw on a depth surface whose creation batch was abandoned");
    RequireRefused([&] {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        AgcDriver::Graphics::CommandBatch batch(device->graphicsContext());
        batch.SubmitAndWait();
        return std::string("a standalone batch was submitted");
    }, "a standalone command batch on the device whose batch was abandoned");
    RequireRefused([&] { return WaitIdleBehindQueue(*device); }, "a wait for the work of the device whose batch was abandoned");
    return true;
}

void RefusesAfterAbandonedFastClear() {
    const auto device = OpenVulkanTestDevice();
    if (!device) return;
    const auto shaders = DepthFastClearHarness::Compile(*device);
    constexpr DepthFastClearHarness::DrawOptions writeQuarter{.depthTest = true, .depthWrite = true, .depthCompare = VK_COMPARE_OP_ALWAYS, .minDepth = 0.25f, .maxDepth = 0.25f};
    const auto control = NewSurface(true);
    RequireCount(DepthFastClearHarness::Draw(*device, shaders, control, writeQuarter), Covered, "control: a draw writing depth 0.25");
    RequireCount(DepthFastClearHarness::Draw(*device, shaders, control, {}), 0, "control: a draw at depth 0.5 testing LESS against the written 0.25");
    AgcDriver::Graphics::NoteHtileDepthClear(control.htile, HtileBytes);
    RequireCount(DepthFastClearHarness::Draw(*device, shaders, control, {}), Covered, "control: a draw at depth 0.5 testing LESS after a fast clear to 1.0");
    const auto cleared = NewSurface(true);
    RequireCount(DepthFastClearHarness::Draw(*device, shaders, cleared, writeQuarter), Covered, "a draw writing depth 0.25 before the abandoned fast clear");
    RequireCount(DepthFastClearHarness::Draw(*device, shaders, cleared, {}), 0, "a draw at depth 0.5 testing LESS against the written 0.25 before the abandoned fast clear");
    AgcDriver::Graphics::NoteHtileDepthClear(cleared.htile, HtileBytes);
    AbandonBatch(*device, [&](const AgcDriver::Graphics::Context& context) { AgcDriver::Graphics::DepthSurfaceView(context, TargetOf(cleared)); }, "a fast clear applied into a batch whose submit fails");
    RequireRefused([&] { return Coverage(DepthFastClearHarness::Draw(*device, shaders, cleared, {})); }, "a draw at depth 0.5 testing LESS on a depth surface whose fast clear to 1.0 was abandoned");
}

}

int main() {
    try {
        if (!RefusesAfterAbandonedCreation()) return VulkanTestSkipped;
        RefusesAfterAbandonedFastClear();
        if (!failures.empty()) {
            for (const auto& failure : failures) std::cerr << failure << '\n';
            return 1;
        }
        std::puts("abandoned batch tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
