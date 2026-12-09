#pragma once

#include "vulkan_flat_data.hpp"
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <future>

namespace iosmaps {
// Purpose: publish one bounded immutable mapped fill without blocking the render owner.
// Invocation: diagnostic path initialization after destination reservation; later draw/close
// polls completion. Contract: one <=8MiB job per owner, explicit asynchronous launch, no
// deferred execution on the polling thread. Worker exclusively owns unpublished allocations;
// future completion publishes bytes/cache flushes and metadata. Cancellation prevents adoption,
// not execution already in progress. Caller retains destinations until cancel() acknowledges.
// No worker touches command pools/queues. No destructor may run before acknowledged retirement.
// Verification: promise-controlled real-payload publication/cancellation and real GPU readback.
class VulkanMappedPreparation {
public:
    using Work = std::function<VkResult(const std::atomic<bool>&)>;
    VkResult start(size_t bytes, Work work) {
        if (started || !bytes || bytes > VulkanFlatGeometry::maxBytes || !work)
            return VK_ERROR_INITIALIZATION_FAILED;
        started = true;
        try {
            completion = std::async(std::launch::async, [this, work = std::move(work)] {
                // Work observes cancellation while still releasing its captured source data.
                return work(cancelled);
            });
        } catch (const std::bad_alloc&) {
            error = std::current_exception(); result = VK_ERROR_OUT_OF_HOST_MEMORY;
        } catch (...) {
            error = std::current_exception(); result = VK_ERROR_INITIALIZATION_FAILED;
        }
        return result;
    }
    // Purpose: distinguish host publication from merely accepted work.
    // Invocation: render-owner draw with zero timeout; host verifier may request a finite wait.
    // Contract: exceptions become explicit failed preparation with retained exception identity;
    // cancellation never publishes usable data. Verification: held jobs cannot report readiness.
    VkResult poll(uint64_t waitNs = 0) {
        if (!started) return VK_NOT_READY;
        if (!finish(waitNs)) return VK_NOT_READY;
        return cancelled.load() ? VK_ERROR_INITIALIZATION_FAILED : result;
    }
    // Purpose: central mapped-writer retirement gate, independent of GPU fence retirement.
    // Invocation: every native shutdown before buffer/device destruction. Contract: nonblocking
    // request plus acknowledgement; false retains every mapped allocation and native owner.
    // Verification: cancellation while a real-payload worker is held cannot acknowledge early.
    bool cancel() { if (!started) return true; cancelled.store(true); return finish(0); }
    bool published() const { return started && !completion.valid() && !cancelled.load() && result == VK_SUCCESS; }
    std::exception_ptr exception() const { return error; }
private:
    std::atomic<bool> cancelled{false};
    std::future<VkResult> completion;
    bool started = false;
    VkResult result = VK_SUCCESS;
    std::exception_ptr error;
    bool finish(uint64_t waitNs) {
        if (!completion.valid()) return true;
        if (completion.wait_for(std::chrono::nanoseconds(waitNs)) != std::future_status::ready) return false;
        try { result = completion.get(); }
        catch (const std::bad_alloc&) { error = std::current_exception(); result = VK_ERROR_OUT_OF_HOST_MEMORY; }
        catch (...) { error = std::current_exception(); result = VK_ERROR_INITIALIZATION_FAILED; }
        return true;
    }
};
}
