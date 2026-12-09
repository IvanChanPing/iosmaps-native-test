#include "vulkan_mapped_preparation.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>

namespace {
void require(bool ok, const char* text) { if (!ok) throw std::runtime_error(text); }
}
// Purpose: prove actual bounded preparation publication and retirement with real payloads.
// Invocation: host verifier with captured TilePath vertex bytes. Contract: promise-controlled
// worker holds replace timing guesses/sleeps; every copy and guard is checked. No GPU completion
// is inferred here; the separate Vulkan verifier performs real copied-buffer/image readbacks.
// Verification: pending/late cancellation, cancelled idle restart, source bounds, one-job
// admission, exact failed VkResult and retained standard/bad-allocation exception identities.
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        using namespace iosmaps;
        std::ifstream input(argv[1],std::ios::binary);
        require(bool(input),"real fixture missing");
        std::vector<uint8_t> source((std::istreambuf_iterator<char>(input)),{});
        require(!source.empty() && source.size() <= VulkanFlatGeometry::maxBytes,"real payload bounds");
        for (bool cancel : {false,true}) for (int repetition = 0; repetition < 16; ++repetition) {
            VulkanMappedPreparation preparation;
            std::vector<uint8_t> mapped(source.size()+32,0xa5);
            std::promise<void> entered, released;
            auto entry = entered.get_future(); auto release = released.get_future();
            std::thread::id worker; auto owner = std::this_thread::get_id();
            require(preparation.start(source.size(),[&](const std::atomic<bool>&) {
                worker = std::this_thread::get_id(); entered.set_value();
                require(release.wait_for(std::chrono::seconds(5)) == std::future_status::ready,"held worker not released");
                std::memcpy(mapped.data()+16,source.data(),source.size());
                return VK_SUCCESS;
            }) == VK_SUCCESS,"job rejected");
            require(entry.wait_for(std::chrono::seconds(5)) == std::future_status::ready,"worker never entered");
            require(worker != owner,"work executed on polling owner");
            require(!preparation.published() && preparation.poll(1'000'000) == VK_NOT_READY,"pending job promoted");
            require(preparation.start(source.size(),[](const std::atomic<bool>&){return VK_SUCCESS;}) == VK_ERROR_INITIALIZATION_FAILED,"second in-flight job accepted");
            if (cancel) require(!preparation.cancel(),"held mapped writer retired early");
            released.set_value();
            require(preparation.poll(5'000'000'000) == (cancel ? VK_ERROR_INITIALIZATION_FAILED : VK_SUCCESS),"publication/cancellation result");
            require(preparation.published() != cancel,"cancelled generation adopted");
            require(std::memcmp(mapped.data()+16,source.data(),source.size()) == 0,"real payload changed");
            for (size_t i=0;i<16;++i) require(mapped[i] == 0xa5 && mapped[16+source.size()+i] == 0xa5,"boundary guard changed");
            require(preparation.cancel(),"completed job not retired");
        }
        VulkanMappedPreparation idle;
        require(idle.cancel() && !idle.published(),"idle retirement");
        require(idle.start(source.size(),[](const std::atomic<bool>& cancelled){
            require(!cancelled.load(),"idle close poisoned later initialization"); return VK_SUCCESS;
        }) == VK_SUCCESS && idle.poll(5'000'000'000) == VK_SUCCESS,"idle restart");
        require(idle.cancel(),"idle restart retirement");
        VulkanMappedPreparation bounds;
        auto good = [](const std::atomic<bool>&){return VK_SUCCESS;};
        require(bounds.start(0,good) == VK_ERROR_INITIALIZATION_FAILED,"zero-byte admission");
        require(bounds.start(VulkanFlatGeometry::maxBytes+1,good) == VK_ERROR_INITIALIZATION_FAILED,"oversize admission");
        require(bounds.start(source.size(),{}) == VK_ERROR_INITIALIZATION_FAILED,"missing work admission");
        require(bounds.cancel(),"invalid admission stranded worker");
        VulkanMappedPreparation failed;
        require(failed.start(source.size(),[](const std::atomic<bool>&){return VK_ERROR_OUT_OF_DEVICE_MEMORY;}) == VK_SUCCESS,"failed-result launch");
        require(failed.poll(5'000'000'000) == VK_ERROR_OUT_OF_DEVICE_MEMORY && !failed.published(),"failed VkResult changed/promoted");
        require(failed.cancel(),"failed result retirement");
        for (bool allocation : {false,true}) {
            VulkanMappedPreparation error;
            require(error.start(source.size(),[&](const std::atomic<bool>&) -> VkResult {
                if (allocation) throw std::bad_alloc();
                throw std::runtime_error("retained_worker_error");
            }) == VK_SUCCESS,"exception launch");
            require(error.poll(5'000'000'000) == (allocation ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_INITIALIZATION_FAILED),"exception classification");
            require(error.exception() && !error.published(),"exception lost/promoted");
            if (!allocation) {
                try { std::rethrow_exception(error.exception()); }
                catch (const std::runtime_error& original) { require(std::string(original.what()) == "retained_worker_error","exception identity changed"); }
            }
            require(error.cancel(),"exception retirement");
        }
        std::cout << "MAPPED_PREPARATION_PASS held_jobs=32 real_bytes=" << source.size()
            << " publication cancellation idle_restart bounds single_job exact_result exceptions guards=PASS\n";
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
