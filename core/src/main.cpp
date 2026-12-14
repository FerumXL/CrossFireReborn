#include "cfr/assist/DualAssistEngine.h"
#include "cfr/common/Logger.h"
#include "cfr/diagnostics/DiagnosticsRunner.h"
#include "cfr/hardware/HardwareManager.h"
#include "cfr/ipc/NamedPipeServer.h"
#include "cfr/monitor/GpuMonitor.h"
#include "cfr/render/TestRenderer.h"
#include "cfr/scheduler/AdaptiveMultiGpuScheduler.h"
#include "cfr/streaming/StreamingEngine.h"
#include "cfr/transfer/TransferBenchmark.h"
#include "cfr/transfer/TransferEngine.h"
#include "cfr/vram/BasicVramManager.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

namespace {

std::atomic<bool> gStopSignal{false};

BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        gStopSignal.store(true);
        return TRUE;
    }
    return FALSE;
}

std::wstring defaultLogPathW() {
    wchar_t envBuf[32768]{};
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", envBuf, 32768);
    if (len > 0 && len < 32768) {
        std::filesystem::path p(std::wstring(envBuf, len));
        p /= L"CrossFireReborn";
        p /= L"logs";
        p /= L"crossfire_core.log";
        return p.wstring();
    }
    return L"logs\\crossfire_core.log";
}

std::wstring argToWide(const char* s) {
    if (!s || !*s) return {};
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    UINT cp = CP_UTF8;
    if (len <= 0) {
        cp = CP_ACP;
        len = MultiByteToWideChar(cp, 0, s, -1, nullptr, 0);
    }
    if (len <= 1) return {};
    std::wstring w(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(cp, 0, s, -1, w.data(), len);
    return w;
}

} // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);

    std::set_terminate([]() {
        std::cerr << "[CrossFireCore] Fatal unhandled exception (std::terminate)\n";
        if (auto ep = std::current_exception()) {
            try {
                std::rethrow_exception(ep);
            } catch (const std::exception& ex) {
                std::cerr << "[CrossFireCore] what(): " << ex.what() << "\n";
            } catch (...) {
                std::cerr << "[CrossFireCore] Unknown exception type\n";
            }
        }
        std::cerr.flush();
        std::_Exit(2);
    });

    try {
        bool probeMode = false;
        std::wstring logFile = defaultLogPathW();
        std::string logLevel = "info";
        uint32_t pollMs = 1000;
        std::string pipeName = R"(\\.\pipe\CrossFireRebornCore)";

        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--probe") {
                probeMode = true;
            } else if (arg == "--log-file" && i + 1 < argc) {
                logFile = argToWide(argv[++i]);
            } else if (arg == "--log-level" && i + 1 < argc) {
                logLevel = argv[++i];
            } else if (arg == "--poll-ms" && i + 1 < argc) {
                pollMs = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
            } else if (arg == "--pipe" && i + 1 < argc) {
                pipeName = argv[++i];
            }
        }

        cfr::Logger::instance().initialize(logFile, logLevel);
        cfr::Logger::info("Main", "CrossFire Reborn Core v0.6.0 (Phase 6 - Rendering & FSR 1) starting...");

        cfr::HardwareManager hw;
        if (!hw.refresh()) {
            cfr::Logger::error("Main", "Hardware discovery failed!");
            return 1;
        }

        cfr::BasicVramManager vram;
        vram.syncHardwareTopology(hw.getGpus());

        cfr::TransferEngine transferEngine;
        transferEngine.initialize(hw.getGpus());
        cfr::TransferBenchmark transferBenchmark(transferEngine);

        cfr::StreamingEngine streamingEngine;
        cfr::DualAssistEngine dualAssistEngine;

        cfr::TestRenderer testRenderer;
        testRenderer.initialize(transferEngine.vulkanContext());

        cfr::GpuMonitor monitor(hw);
        auto initialSnap = monitor.sampleOnce();
        vram.updateFromTelemetry(initialSnap);
        streamingEngine.tick(vram, &transferEngine, vram.currentFrame());
        dualAssistEngine.evaluateAndTick(initialSnap, vram, &transferEngine, &streamingEngine);

        cfr::DiagnosticsRunner diagnosticsRunner(hw, monitor, vram, transferEngine, streamingEngine, dualAssistEngine, testRenderer);
        cfr::AdaptiveMultiGpuScheduler adaptiveScheduler;
        adaptiveScheduler.updateTopologyInfo(hw.getGpus());
        cfr::GameFpsMonitor gameFpsMonitor;

        cfr::NamedPipeServer ipc(hw, monitor, vram, pipeName, &transferEngine, &transferBenchmark, &streamingEngine, &dualAssistEngine, &testRenderer, &diagnosticsRunner, &adaptiveScheduler, &gameFpsMonitor);

        if (probeMode) {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            auto snap = monitor.sampleOnce();
            vram.updateFromTelemetry(snap);

            std::cout << ipc.handleRequestJson(R"({"cmd":"get_hardware"})") << "\n";
            std::cout << ipc.handleRequestJson(R"({"cmd":"get_telemetry"})") << "\n";
            return 0;
        }

        monitor.start(pollMs);
        ipc.start();

        cfr::Logger::info("Main", "CrossFireCore runtime is active and ready on {}", pipeName);

        while (!gStopSignal.load() && ipc.isRunning()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        ipc.stop();
        monitor.stop();
        cfr::Logger::info("Main", "CrossFireCore exited cleanly");
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[CrossFireCore] Unhandled exception in main: " << ex.what() << "\n";
        cfr::Logger::error("Main", "Unhandled exception: {}", ex.what());
        return 1;
    } catch (...) {
        std::cerr << "[CrossFireCore] Unknown fatal exception in main\n";
        return 1;
    }
}
