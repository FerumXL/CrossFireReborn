#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "cfr/transfer/TransferEngine.h"
#include "cfr/transfer/TransferTypes.h"

namespace cfr {

// Real Vulkan bandwidth & latency benchmark suite across multiple buffer sizes (4, 16, 64, 128 MB).
// Measures Readback (GPU 0 -> RAM), Upload (RAM -> GPU 1/0), and full Staging Pipeline (GPU 0 -> RAM -> GPU 1/0).
class TransferBenchmark {
public:
    explicit TransferBenchmark(TransferEngine& engine);
    ~TransferBenchmark();

    TransferBenchmark(const TransferBenchmark&) = delete;
    TransferBenchmark& operator=(const TransferBenchmark&) = delete;

    // Runs benchmark synchronously for given sizes in MB (used by unit tests & CLI).
    TransferBenchmarkReport runSync(
        const std::vector<uint32_t>& sizesMb = {4, 16, 64, 128},
        int iterationsPerSize = 3);

    // Starts benchmark asynchronously on a background thread (used by UI / IPC).
    bool startAsync(
        const std::vector<uint32_t>& sizesMb = {4, 16, 64, 128},
        int iterationsPerSize = 3);

    TransferBenchmarkReport getLatestReport() const;
    bool isRunning() const { return running_.load(); }

private:
    static std::string buildUserVerdict(double peakGBps, double avgLatencyMs, bool hasDualGpu, bool p2p);

    TransferEngine& engine_;
    mutable std::mutex mutex_;
    TransferBenchmarkReport latestReport_;
    std::atomic<bool> running_{false};
    std::thread benchThread_;
};

} // namespace cfr
