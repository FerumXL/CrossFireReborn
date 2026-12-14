#include "cfr/diagnostics/DualGpuMeasure.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <vector>

#include <nlohmann/json.hpp>

#include "cfr/common/Logger.h"
#include "cfr/render/AfrPipeline.h"
#include "cfr/render/SplitRender.h"
#include "cfr/render/ComputePipelineHelper.h"

namespace cfr {

namespace {

using Clock = std::chrono::steady_clock;
using json = nlohmann::json;

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

std::string fmt(double v, int digits = 1) {
    char b[48];
    std::snprintf(b, sizeof(b), "%.*f", digits, v);
    return b;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::filesystem::path reportsDir() {
    wchar_t buf[32768];
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
    std::filesystem::path p = (len > 0 && len < 32768) ? std::filesystem::path(std::wstring(buf, len)) : std::filesystem::path(L".");
    p /= L"CrossFireReborn";
    p /= L"reports";
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p;
}

// Host <-> device bandwidth through a 64 MB staging buffer, GB/s (median of runs after a warm-up).
bool measureBandwidth(VulkanComputeRunner& r, double& h2d, double& d2h) {
    const uint64_t bytes = 64ull * 1024 * 1024;
    VulkanBufferAllocation dev, up, down;
    if (!r.allocateDeviceBuffer(bytes, dev) || !r.allocateStagingBuffer(bytes, false, up) || !r.allocateStagingBuffer(bytes, true, down)) {
        r.freeBuffer(dev); r.freeBuffer(up); r.freeBuffer(down);
        return false;
    }
    std::memset(up.mappedPtr, 0x5A, static_cast<size_t>(bytes));
    std::vector<double> a, b;
    for (int i = 0; i < 6; ++i) {
        double ms = 0;
        auto t0 = Clock::now();
        if (!r.copyBufferSync(up.buffer, 0, dev.buffer, 0, bytes, ms)) break;
        double wall1 = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        t0 = Clock::now();
        if (!r.copyBufferSync(dev.buffer, 0, down.buffer, 0, bytes, ms)) break;
        double wall2 = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (i == 0) continue;   // warm-up
        a.push_back(static_cast<double>(bytes) / (wall1 / 1000.0) / 1e9);
        b.push_back(static_cast<double>(bytes) / (wall2 / 1000.0) / 1e9);
    }
    r.freeBuffer(dev); r.freeBuffer(up); r.freeBuffer(down);
    h2d = median(a);
    d2h = median(b);
    return !a.empty() && !b.empty();
}

double avgSceneMs(VulkanComputeRunner& r, uint32_t w, uint32_t h, uint32_t iterations, int runs) {
    const uint64_t bytes = static_cast<uint64_t>(w) * h * 4;
    VulkanBufferAllocation buf;
    if (!r.allocateDeviceBuffer(bytes, buf)) return 0;
    ComputePushConstants pc{};
    pc.dstWidth = w; pc.dstHeight = h; pc.iterations = iterations;
    std::vector<double> v;
    for (int i = 0; i < runs + 1; ++i) {
        pc.frameIndex = static_cast<uint32_t>(i);
        double ms = 0;
        if (!r.dispatchScene(buf.buffer, bytes, pc, h, ms)) break;
        if (i > 0) v.push_back(ms);
    }
    r.freeBuffer(buf);
    return median(v);
}

double throughputFps(AfrPipeline& p, uint32_t frames) {
    uint32_t next = 0, done = 0, idx = 0;
    auto t0 = Clock::now();
    while (done < frames) {
        while (next < frames && p.submit(next)) ++next;
        if (!p.collectNext(idx, nullptr)) return 0;
        ++done;
    }
    double sec = std::chrono::duration<double>(Clock::now() - t0).count();
    return sec > 0 ? frames / sec : 0;
}

} // namespace

DualGpuMeasure::~DualGpuMeasure() {
    if (worker_.valid()) worker_.wait();
}

std::string DualGpuMeasure::buildJson(const DualGpuMeasureResult& r) {
    json j = {
        {"gpu0", r.gpu0Name}, {"gpu1", r.gpu1Name}, {"hasGpu1", r.hasGpu1},
        {"bandwidthGBs", {
            {"gpu0HostToDevice", r.gpu0HostToDeviceGBs}, {"gpu0DeviceToHost", r.gpu0DeviceToHostGBs},
            {"gpu1HostToDevice", r.gpu1HostToDeviceGBs}, {"gpu1DeviceToHost", r.gpu1DeviceToHostGBs}}},
        {"frameTransfer", {{"megabytes", r.frameBytesMB}, {"milliseconds", r.frameTransferMs}}},
        {"afrTestScene", {
            {"width", r.width}, {"height", r.height}, {"frames", r.frames},
            {"gpu0FrameMs", r.gpu0FrameMs}, {"gpu1FrameMs", r.gpu1FrameMs},
            {"singleFps", r.singleFps}, {"afrFps", r.afrFps},
            {"scalingPct", r.scalingPct}, {"theoreticalMaxPct", r.theoreticalMaxPct},
            {"efficiencyPct", r.efficiencyPct}, {"goalPct", r.goalPct}, {"goalReached", r.goalReached}}},
        {"splitRender", {
            {"ran", r.splitRan}, {"error", r.splitError},
            {"texGpu0MB", r.splitTexGpu0MB}, {"texGpu1MB", r.splitTexGpu1MB}, {"texSingleMB", r.splitTexSingleMB},
            {"frameMs", r.splitFrameMs}, {"singleMs", r.splitSingleMs}, {"transferMs", r.splitTransferMs},
            {"mergeMs", r.splitMergeMs}, {"gainPct", r.splitGainPct}, {"differingPixels", r.splitDiffPixels}}},
        {"verdict", r.verdict}
    };
    return j.dump(2);
}

std::string DualGpuMeasure::buildMarkdown(const DualGpuMeasureResult& r) {
    std::string m;
    m += "# Замер для двух карт\n\n";
    m += "- Основная карта: **" + r.gpu0Name + "**\n";
    m += "- Вторая карта: **" + (r.hasGpu1 ? r.gpu1Name : std::string("не найдена")) + "**\n\n";
    m += "## Пропускная способность до видеопамяти (блок 64 МБ, медиана)\n\n";
    m += "| Карта | В видеопамять, ГБ/с | Из видеопамяти, ГБ/с |\n|---|---|---|\n";
    m += "| GPU 0 | " + fmt(r.gpu0HostToDeviceGBs, 2) + " | " + fmt(r.gpu0DeviceToHostGBs, 2) + " |\n";
    if (r.hasGpu1) m += "| GPU 1 | " + fmt(r.gpu1HostToDeviceGBs, 2) + " | " + fmt(r.gpu1DeviceToHostGBs, 2) + " |\n";
    m += "\n> Если вторая карта стоит в слоте `x4` через чипсет, её числа будут заметно ниже, чем у GPU 0 в `x16`.\n\n";
    if (r.hasGpu1) {
        m += "## Пересылка одного кадра 1080p (GPU 1 → ОЗУ → GPU 0)\n\n";
        m += "- Размер кадра: " + fmt(r.frameBytesMB, 2) + " МБ\n";
        m += "- Время пересылки: **" + fmt(r.frameTransferMs, 2) + " мс** на каждый второй кадр\n\n";
        m += "## Масштабирование AFR в тестовой сцене (" + std::to_string(r.width) + "x" + std::to_string(r.height) + ", " +
             std::to_string(r.frames) + " кадров)\n\n";
        m += "| Показатель | Значение |\n|---|---|\n";
        m += "| Кадр на GPU 0 | " + fmt(r.gpu0FrameMs, 2) + " мс |\n";
        m += "| Кадр на GPU 1 | " + fmt(r.gpu1FrameMs, 2) + " мс |\n";
        m += "| Single GPU | " + fmt(r.singleFps, 1) + " FPS |\n";
        m += "| AFR (обе карты) | " + fmt(r.afrFps, 1) + " FPS |\n";
        m += "| Прирост измеренный | **" + fmt(r.scalingPct, 1) + "%** |\n";
        m += "| Предел при бесплатной пересылке | " + fmt(r.theoreticalMaxPct, 1) + "% |\n";
        m += "| Эффективность (измерено / предел) | " + fmt(r.efficiencyPct, 1) + "% |\n";
        m += "| Цель проекта | не менее " + fmt(r.goalPct, 0) + "% |\n\n";
    }
    if (r.splitRan) {
        m += "## Раздельный рендер: у каждой карты свои текстуры и свои объекты\n\n";
        m += "Каждая карта хранит только текстуры своих объектов и рисует их; цвет и глубину GPU 1 пересылаются на GPU 0 и сливаются по глубине.\n\n";
        m += "| Показатель | Значение |\n|---|---|\n";
        m += "| Текстуры на GPU 0 | " + fmt(r.splitTexGpu0MB, 0) + " МБ |\n";
        m += "| Текстуры на GPU 1 | " + fmt(r.splitTexGpu1MB, 0) + " МБ |\n";
        m += "| Все текстуры на одной карте | " + fmt(r.splitTexSingleMB, 0) + " МБ |\n";
        m += "| Кадр целиком на GPU 0 (Single) | " + fmt(r.splitSingleMs, 2) + " мс |\n";
        m += "| Кадр в раздельном режиме | " + fmt(r.splitFrameMs, 2) + " мс |\n";
        m += "| из них пересылка цвета и глубины | " + fmt(r.splitTransferMs, 2) + " мс |\n";
        m += "| слияние по глубине | " + fmt(r.splitMergeMs, 2) + " мс |\n";
        m += "| Прирост | **" + fmt(r.splitGainPct, 1) + "%** |\n";
        m += "| Отличающихся пикселей от эталона | " + std::to_string(r.splitDiffPixels) + " |\n\n";
    } else if (!r.splitError.empty()) {
        m += "## Раздельный рендер\n\nНе выполнен: " + r.splitError + "\n\n";
    }
    m += "## Вывод\n\n" + r.verdict + "\n\n";
    m += "_Замер сделан на тестовой сцене (вычислительный шейдер), а не в реальной игре. Прирост в играх зависит от игры, драйвера и того, как слой Vulkan зеркалирует ресурсы; здесь измеряется только то, что даёт само железо и шина._\n";
    return m;
}

DualGpuMeasureResult DualGpuMeasure::runSync(const VulkanContext& ctx, uint32_t frames,
                                             const std::function<void(const std::string&)>& progress) {
    DualGpuMeasureResult r;
    r.started = true;
    r.frames = std::clamp<uint32_t>(frames, 20u, 600u);
    auto say = [&](const std::string& s) { r.progress = s; if (progress) progress(s); };

    VulkanComputeRunner g0, g1;
    if (!ctx.isInitialized() || !g0.initialize(ctx, 0)) {
        r.error = "Vulkan или основная видеокарта недоступны";
        r.finished = true;
        r.verdict = r.error;
        return r;
    }
    r.gpu0Name = g0.deviceName();
    r.hasGpu1 = ctx.hasSecondary() && g1.initialize(ctx, 1);
    if (r.hasGpu1) r.gpu1Name = g1.deviceName();

    say("Пропускная способность GPU 0...");
    measureBandwidth(g0, r.gpu0HostToDeviceGBs, r.gpu0DeviceToHostGBs);

    if (!r.hasGpu1) {
        r.ok = true;
        r.finished = true;
        r.verdict = "Вторая видеокарта не найдена: замер масштабирования невозможен. Поставьте вторую карту и повторите сценарий.";
    } else {
        say("Пропускная способность GPU 1...");
        measureBandwidth(g1, r.gpu1HostToDeviceGBs, r.gpu1DeviceToHostGBs);

        const uint32_t iterations = 220;   // heavy enough that a frame takes a realistic time
        say("Время кадра на каждой карте...");
        r.gpu0FrameMs = avgSceneMs(g0, r.width, r.height, iterations, 8);
        r.gpu1FrameMs = avgSceneMs(g1, r.width, r.height, iterations, 8);

        AfrPipelineOptions opt;
        opt.width = r.width;
        opt.height = r.height;
        opt.shaderIterations = iterations;
        opt.slots = 4;
        opt.watchdogMs = 3000;

        say("Single GPU (" + std::to_string(r.frames) + " кадров)...");
        {
            AfrPipeline single;
            if (single.initialize(g0, nullptr, opt)) r.singleFps = throughputFps(single, r.frames);
        }
        say("AFR на двух картах (" + std::to_string(r.frames) + " кадров)...");
        AfrPipelineStats st;
        {
            AfrPipeline afr;
            if (afr.initialize(g0, &g1, opt)) {
                r.afrFps = throughputFps(afr, r.frames);
                st = afr.stats();
            }
        }
        r.frameBytesMB = static_cast<double>(r.width) * r.height * 4.0 / (1024.0 * 1024.0);
        r.frameTransferMs = st.avgGpu1TransferMs;
        if (r.singleFps > 0) r.scalingPct = (r.afrFps / r.singleFps - 1.0) * 100.0;
        if (r.gpu1FrameMs > 0) r.theoreticalMaxPct = r.gpu0FrameMs / r.gpu1FrameMs * 100.0;
        if (r.theoreticalMaxPct > 0) r.efficiencyPct = std::max(0.0, r.scalingPct) / r.theoreticalMaxPct * 100.0;
        r.goalReached = r.scalingPct >= r.goalPct;
        r.ok = r.singleFps > 0 && r.afrFps > 0;

        if (!r.ok) {
            r.verdict = "Замер не удался: одна из проб не вернула кадры.";
        } else if (st.gpu1Disabled) {
            r.verdict = "AFR был отключён защитой во время замера (" + st.disableReason + "): результат не показателен.";
        } else if (r.goalReached) {
            r.verdict = "Цель достигнута в тестовой сцене: прирост " + fmt(r.scalingPct, 1) + "% (цель не менее " + fmt(r.goalPct, 0) +
                        "%). Это не гарантия для игр: проверьте слой Vulkan на реальных играх.";
        } else if (r.scalingPct <= 0) {
            r.verdict = "AFR на этой паре медленнее одной карты (" + fmt(r.scalingPct, 1) + "%). Причины: вторая карта медленнее (кадр " +
                        fmt(r.gpu1FrameMs, 1) + " мс против " + fmt(r.gpu0FrameMs, 1) + " мс) и/или пересылка кадра " +
                        fmt(r.frameTransferMs, 1) + " мс. Для такой пары лучше оставаться на Single GPU.";
        } else {
            r.verdict = "Цель не достигнута: прирост " + fmt(r.scalingPct, 1) + "% при цели не менее " + fmt(r.goalPct, 0) +
                        "%. Предел для этой пары при бесплатной пересылке — " + fmt(r.theoreticalMaxPct, 1) + "%, фактически получено " +
                        fmt(r.efficiencyPct, 0) + "% от предела; пересылка кадра стоит " + fmt(r.frameTransferMs, 1) + " мс.";
        }
        r.finished = true;

        // Split rendering (memory adds up, color+depth travels over the link)
        say("Раздельный рендер: у каждой карты свои текстуры...");
        {
            SplitRenderOptions so;
            so.width = r.width; so.height = r.height;
            so.objects = 200;
            so.regionWords = 786432;   // 3 MB per object, about 600 MB of textures in total
            SplitRender sr;
            if (!sr.initialize(g0, g1, so)) {
                r.splitError = sr.lastError();
            } else {
                SplitRenderStats st, sum;
                std::vector<double> fm, sm, tm, mm;
                bool good = true;
                for (uint32_t f = 0; f < 12 && good; ++f) {
                    good = sr.renderFrame(f, true, st);
                    if (!good) break;
                    if (f == 0) continue;   // warm-up
                    fm.push_back(st.frameMs); sm.push_back(st.singleFrameMs); tm.push_back(st.transferMs); mm.push_back(st.mergeMs);
                    r.splitDiffPixels = std::max(r.splitDiffPixels, st.differingPixels);
                }
                if (!good) { r.splitError = sr.lastError(); }
                else {
                    r.splitRan = true;
                    r.splitTexGpu0MB = st.texBytesGpu0 / 1048576.0;
                    r.splitTexGpu1MB = st.texBytesGpu1 / 1048576.0;
                    r.splitTexSingleMB = st.texBytesSingle / 1048576.0;
                    r.splitFrameMs = median(fm); r.splitSingleMs = median(sm);
                    r.splitTransferMs = median(tm); r.splitMergeMs = median(mm);
                    if (r.splitFrameMs > 0) r.splitGainPct = (r.splitSingleMs / r.splitFrameMs - 1.0) * 100.0;
                    r.verdict += std::string(" Раздельный рендер: ") + (r.splitGainPct >= r.goalPct ? "цель по скорости достигнута" : "прирост " + fmt(r.splitGainPct, 1) + "%") +
                                 " (кадр " + fmt(r.splitFrameMs, 1) + " мс против " + fmt(r.splitSingleMs, 1) + " мс на одной карте, пересылка " +
                                 fmt(r.splitTransferMs, 1) + " мс); текстуры делятся: " + fmt(r.splitTexGpu0MB, 0) + " + " + fmt(r.splitTexGpu1MB, 0) +
                                 " МБ вместо " + fmt(r.splitTexSingleMB, 0) + " МБ на одной карте.";
                }
            }
        }
    }

    // Reports
    try {
        std::time_t now = std::time(nullptr);
        std::tm tmv{};
        localtime_s(&tmv, &now);
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
        const auto dir = reportsDir();
        const auto jsonPath = dir / (std::wstring(L"dual_gpu_measure_") + std::wstring(stamp, stamp + std::strlen(stamp)) + L".json");
        const auto mdPath = dir / (std::wstring(L"dual_gpu_measure_") + std::wstring(stamp, stamp + std::strlen(stamp)) + L".md");
        r.reportJsonPath = wideToUtf8(jsonPath.wstring());
        r.reportMarkdownPath = wideToUtf8(mdPath.wstring());
        { std::ofstream f(jsonPath, std::ios::binary); f << buildJson(r); }
        { std::ofstream f(mdPath, std::ios::binary); f << buildMarkdown(r); }
    } catch (const std::exception& e) {
        Logger::warn("DualGpuMeasure", "Failed to write reports: {}", e.what());
    }
    r.progress = "Готово";
    return r;
}

bool DualGpuMeasure::startAsync(const VulkanContext& ctx, uint32_t frames) {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) return false;
    if (worker_.valid()) worker_.wait();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        result_ = {};
        result_.started = true;
        result_.running = true;
        result_.progress = "Запуск...";
    }
    const VulkanContext* c = &ctx;
    worker_ = std::async(std::launch::async, [this, c, frames]() {
        auto res = runSync(*c, frames, [this](const std::string& s) {
            std::lock_guard<std::mutex> lk(mutex_);
            result_.progress = s;
        });
        std::lock_guard<std::mutex> lk(mutex_);
        res.running = false;
        result_ = res;
        running_.store(false);
    });
    return true;
}

DualGpuMeasureResult DualGpuMeasure::getResult() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return result_;
}

} // namespace cfr
