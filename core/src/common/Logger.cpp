#include "cfr/common/Logger.h"
#include "cfr/common/Types.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>

#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

namespace cfr {

std::string AdapterLuid::toHexString() const {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "0x%08X_0x%08X", static_cast<uint32_t>(highPart), lowPart);
    return std::string(buf);
}

namespace {

std::string currentIsoTimestamp() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = system_clock::to_time_t(now);
    std::tm tmBuf{};
    localtime_s(&tmBuf, &tt);

    std::ostringstream oss;
    oss << std::put_time(&tmBuf, "%Y-%m-%d %H:%M:%S")
        << '.' << std::setfill('0') << std::setw(3) << ms.count();
    return oss.str();
}

spdlog::level::level_enum parseLevel(const std::string& lvl) {
    if (lvl == "trace") return spdlog::level::trace;
    if (lvl == "debug") return spdlog::level::debug;
    if (lvl == "warn" || lvl == "warning") return spdlog::level::warn;
    if (lvl == "error" || lvl == "err") return spdlog::level::err;
    if (lvl == "critical") return spdlog::level::critical;
    return spdlog::level::info;
}

const char* levelToString(spdlog::level::level_enum lvl) {
    switch (lvl) {
        case spdlog::level::trace: return "TRACE";
        case spdlog::level::debug: return "DEBUG";
        case spdlog::level::info: return "INFO";
        case spdlog::level::warn: return "WARN";
        case spdlog::level::err: return "ERROR";
        case spdlog::level::critical: return "CRITICAL";
        default: return "INFO";
    }
}

} // namespace

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::initialize(const std::string& logFilePath, const std::string& level) {
    std::wstring widePath;
    if (!logFilePath.empty()) {
        int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, logFilePath.c_str(),
                                         static_cast<int>(logFilePath.size()), nullptr, 0);
        UINT cp = CP_UTF8;
        if (needed <= 0) {
            cp = CP_ACP;
            needed = MultiByteToWideChar(cp, 0, logFilePath.c_str(),
                                         static_cast<int>(logFilePath.size()), nullptr, 0);
        }
        if (needed > 0) {
            widePath.resize(static_cast<size_t>(needed));
            MultiByteToWideChar(cp, 0, logFilePath.c_str(),
                                static_cast<int>(logFilePath.size()), widePath.data(), needed);
        }
    }
    initialize(widePath, level);
}

void Logger::initialize(const std::wstring& logFilePath, const std::string& level) {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        std::vector<spdlog::sink_ptr> sinks;
        auto consoleSink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        sinks.push_back(consoleSink);

        if (!logFilePath.empty()) {
            try {
                std::filesystem::path p(logFilePath);
                std::error_code ec;
                if (p.has_parent_path()) {
                    std::filesystem::create_directories(p.parent_path(), ec);
                }
                auto fileSink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                    logFilePath, 5 * 1024 * 1024, 3);
                sinks.push_back(fileSink);
            } catch (const std::exception& ex) {
                std::cerr << "[Logger] File sink fallback to console-only: " << ex.what() << "\n";
            }
        }

        logger_ = std::make_shared<spdlog::logger>("CrossFireCore", sinks.begin(), sinks.end());
        logger_->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");
        auto parsed = parseLevel(level);
        logger_->set_level(parsed);
        logger_->flush_on(spdlog::level::warn);
        currentLevel_ = level;
    } catch (const std::exception& ex) {
        std::cerr << "[Logger] Initialization error: " << ex.what() << "\n";
        auto consoleSink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        logger_ = std::make_shared<spdlog::logger>("CrossFireCore", consoleSink);
        logger_->set_level(spdlog::level::info);
        currentLevel_ = "info";
    }
}

void Logger::setLevel(const std::string& level) {
    std::lock_guard<std::mutex> lock(mutex_);
    currentLevel_ = level;
    if (logger_) {
        logger_->set_level(parseLevel(level));
    }
}

std::string Logger::getLevel() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return currentLevel_;
}

void Logger::log(spdlog::level::level_enum lvl, const std::string& source, const std::string& msg) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (logger_) {
        logger_->log(lvl, "[{}] {}", source, msg);
    }

    LogRecord rec;
    rec.sequence = nextSequence_++;
    rec.timestamp = currentIsoTimestamp();
    rec.level = levelToString(lvl);
    rec.source = source;
    rec.message = msg;

    ringBuffer_.push_back(std::move(rec));
    while (ringBuffer_.size() > kMaxRingSize) {
        ringBuffer_.pop_front();
    }
}

std::vector<LogRecord> Logger::getRecentLogs(uint64_t afterSequence, size_t maxCount) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<LogRecord> out;
    out.reserve(std::min(maxCount, ringBuffer_.size()));

    for (const auto& rec : ringBuffer_) {
        if (rec.sequence > afterSequence) {
            out.push_back(rec);
            if (out.size() >= maxCount) {
                break;
            }
        }
    }
    return out;
}

} // namespace cfr
