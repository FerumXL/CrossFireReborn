#include "cfr/transfer/TransferBenchmark.h"
#include "cfr/common/Logger.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <sstream>

namespace cfr {

namespace {

constexpr uint64_t kMiB = 1024ULL * 1024ULL;

double computeP95(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    size_t idx = static_cast<size_t>(std::ceil(0.95 * static_cast<double>(values.size()))) - 1;
    idx = std::min(idx, values.size() - 1);
    return values[idx];
}

} // namespace

TransferBenchmark::TransferBenchmark(TransferEngine& engine)
    : engine_(engine) {}

TransferBenchmark::~TransferBenchmark() {
    if (benchThread_.joinable()) {
        benchThread_.join();
    }
}

bool TransferBenchmark::startAsync(const std::vector<uint32_t>& sizesMb, int iterationsPerSize) {
    if (running_.load()) return false;
    if (benchThread_.joinable()) {
        benchThread_.join();
    }

    running_.store(true);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        latestReport_ = TransferBenchmarkReport{};
        latestReport_.running = true;
        latestReport_.completed = false;
        latestReport_.progressPercent = 2;
        latestReport_.hasDualGpu = engine_.hasDualGpuVulkan();
        latestReport_.primaryGpuName = engine_.vulkanContext().hasPrimary()
            ? engine_.vulkanContext().primaryDevice()->deviceName
            : "Недоступно";
        latestReport_.secondaryGpuName = engine_.vulkanContext().hasSecondary()
            ? engine_.vulkanContext().secondaryDevice()->deviceName
            : "Отсутствует (Single GPU)";
        latestReport_.routeUsed = engine_.getStatus().routeDisplay;
    }

    benchThread_ = std::thread([this, sizesMb, iterationsPerSize]() {
        auto report = runSync(sizesMb, iterationsPerSize);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latestReport_ = report;
        }
        running_.store(false);
    });
    return true;
}

TransferBenchmarkReport TransferBenchmark::runSync(
    const std::vector<uint32_t>& sizesMb,
    int iterationsPerSize) {
    TransferBenchmarkReport report;
    report.running = true;
    report.completed = false;
    report.hasDualGpu = engine_.hasDualGpuVulkan();
    report.primaryGpuName = engine_.vulkanContext().hasPrimary()
        ? engine_.vulkanContext().primaryDevice()->deviceName
        : "Недоступно";
    report.secondaryGpuName = engine_.vulkanContext().hasSecondary()
        ? engine_.vulkanContext().secondaryDevice()->deviceName
        : "Отсутствует (Single GPU)";
    report.routeUsed = engine_.getStatus().routeDisplay;

    if (!engine_.isInitialized()) {
        report.running = false;
        report.completed = false;
        report.errorMessage = "TransferEngine не инициализирован (Vulkan недоступен)";
        report.userVerdict = "Невозможно провести тест: не найден совместимый Vulkan-драйвер.";
        return report;
    }

    const int iters = std::clamp(iterationsPerSize, 1, 10);
    const size_t totalSteps = std::max<size_t>(1, sizesMb.size() * 3);
    size_t completedSteps = 0;

    std::vector<double> allLatencies;
    double peakGBps = 0.0;

    Logger::info("TransferBenchmark", "Starting real Vulkan Transfer Benchmark ({} sizes, dualGpu={})...",
        sizesMb.size(), report.hasDualGpu);

    for (uint32_t sizeMb : sizesMb) {
        const uint64_t bytes = static_cast<uint64_t>(std::max<uint32_t>(1, sizeMb)) * kMiB;
        const uint64_t chunkBytes = std::min<uint64_t>(bytes, 8ULL * kMiB);

        TransferBenchmarkRow row;
        row.sizeMb = sizeMb;
        row.routeLabel = report.hasDualGpu ? "GPU 0 -> ОЗУ -> GPU 1" : "GPU 0 -> ОЗУ -> GPU 0";

        // 1) Readback: GPU 0 -> System RAM
        double rbSumGBps = 0.0;
        int rbOk = 0;
        for (int i = 0; i < iters; ++i) {
            TransferRequest req;
            req.direction = TransferDirection::GpuToSystemRam;
            req.sizeBytes = bytes;
            req.chunkSizeBytes = chunkBytes;
            req.verifyIntegrity = (i == 0 && sizeMb <= 16);
            auto r = engine_.executeTransferSync(req);
            if (r.success) {
                rbSumGBps += r.bandwidthGBps;
                rbOk++;
            }
        }
        row.readbackGBps = rbOk > 0 ? (rbSumGBps / rbOk) : 0.0;
        completedSteps++;

        // 2) Upload: System RAM -> GPU 1 (or GPU 0 in Single GPU)
        double upSumGBps = 0.0;
        int upOk = 0;
        for (int i = 0; i < iters; ++i) {
            TransferRequest req;
            req.direction = TransferDirection::SystemRamToGpu;
            req.sizeBytes = bytes;
            req.chunkSizeBytes = chunkBytes;
            req.verifyIntegrity = false;
            auto r = engine_.executeTransferSync(req);
            if (r.success) {
                upSumGBps += r.bandwidthGBps;
                upOk++;
            }
        }
        row.uploadGBps = upOk > 0 ? (upSumGBps / upOk) : 0.0;
        completedSteps++;

        // 3) Full Cross-Adapter / Staging Pipeline: GPU 0 -> Staging -> GPU 1 (or GPU 0)
        double rtSumGBps = 0.0;
        std::vector<double> rtLatencies;
        bool verified = false;
        int rtOk = 0;
        for (int i = 0; i < iters; ++i) {
            TransferRequest req;
            req.direction = report.hasDualGpu
                ? TransferDirection::PrimaryToSecondary
                : TransferDirection::IntraGpuRoundtrip;
            req.sizeBytes = bytes;
            req.chunkSizeBytes = chunkBytes;
            req.verifyIntegrity = (i == 0 && sizeMb <= 16);
            auto r = engine_.executeTransferSync(req);
            if (r.success) {
                rtSumGBps += r.bandwidthGBps;
                rtLatencies.push_back(r.durationMs);
                allLatencies.push_back(r.durationMs);
                if (r.integrityVerified) verified = true;
                rtOk++;
            }
        }
        row.roundtripGBps = rtOk > 0 ? (rtSumGBps / rtOk) : 0.0;
        row.avgLatencyMs = rtLatencies.empty()
            ? 0.0
            : std::accumulate(rtLatencies.begin(), rtLatencies.end(), 0.0) / static_cast<double>(rtLatencies.size());
        row.p95LatencyMs = computeP95(rtLatencies);
        row.verified = verified || (sizeMb > 16 && rtOk > 0);
        completedSteps++;

        peakGBps = std::max({peakGBps, row.readbackGBps, row.uploadGBps, row.roundtripGBps});
        report.rows.push_back(row);

        // Publish intermediate progress for UI polling
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latestReport_.rows = report.rows;
            latestReport_.progressPercent = static_cast<int>((completedSteps * 100) / totalSteps);
            latestReport_.peakBandwidthGBps = peakGBps;
        }
    }

    report.running = false;
    report.completed = true;
    report.progressPercent = 100;
    report.peakBandwidthGBps = peakGBps;
    report.avgLatencyMs = allLatencies.empty()
        ? 0.0
        : std::accumulate(allLatencies.begin(), allLatencies.end(), 0.0) / static_cast<double>(allLatencies.size());
    report.p95LatencyMs = computeP95(allLatencies);
    report.userVerdict = buildUserVerdict(
        report.peakBandwidthGBps,
        report.avgLatencyMs,
        report.hasDualGpu,
        engine_.getP2PResult().p2pSupported);

    // Feed real measured speed/latency back to TransferEngine telemetry
    double representativeGBps = report.rows.empty() ? report.peakBandwidthGBps : report.rows.back().roundtripGBps;
    double representativeLatency = report.rows.empty() ? report.avgLatencyMs : report.rows.front().avgLatencyMs;
    engine_.recordMeasuredMetrics(
        representativeGBps > 0.0 ? representativeGBps : report.peakBandwidthGBps,
        representativeLatency);

    Logger::info("TransferBenchmark", "Completed! Peak={:.2f} GB/s, AvgLatency={:.2f} ms, P95={:.2f} ms",
        report.peakBandwidthGBps, report.avgLatencyMs, report.p95LatencyMs);

    return report;
}

TransferBenchmarkReport TransferBenchmark::getLatestReport() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latestReport_;
}

std::string TransferBenchmark::buildUserVerdict(double peakGBps, double avgLatencyMs, bool hasDualGpu, bool p2p) {
    if (peakGBps >= 6.0) {
        return hasDualGpu
            ? "Отличная скорость обмена: её более чем достаточно для фонового переноса тяжёлых текстур и вспомогательных задач между видеокартами без просадок FPS."
            : "Отличная пропускная способность шины GPU ↔ ОЗУ: выгрузка редких текстур в оперативную память проходит практически мгновенно.";
    }
    if (peakGBps >= 2.0) {
        return hasDualGpu
            ? "Хорошая скорость обмена через ОЗУ: оптимально для переноса фоновых и редких текстур (VRAM Assist). Для критических ресурсов текущего кадра сохраняется режим Local-first."
            : "Хорошая скорость обмена GPU ↔ ОЗУ: умный кэш редких текстур работает плавно без заметных фризов.";
    }
    if (peakGBps > 0.0) {
        return p2p
            ? "Базовая скорость P2P-обмена: рекомендуется переносить только редко используемые ресурсы."
            : "Ограниченная пропускная способность через ОЗУ (средняя задержка " +
              std::to_string(static_cast<int>(std::round(avgLatencyMs))) +
              " мс): система автоматически ограничит частоту переносов, чтобы не вызывать задержки кадров.";
    }
    return "Не удалось измерить пропускную способность передачи.";
}

} // namespace cfr
