#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <spdlog/spdlog.h>

namespace cfr {

struct LogRecord {
    uint64_t sequence = 0;
    std::string timestamp;
    std::string level;
    std::string source;
    std::string message;
};

class Logger {
public:
    static Logger& instance();

    void initialize(const std::wstring& logFilePath, const std::string& level = "info");
    void initialize(const std::string& logFilePath, const std::string& level = "info");
    void setLevel(const std::string& level);
    std::string getLevel() const;

    void log(spdlog::level::level_enum lvl, const std::string& source, const std::string& msg);

    std::vector<LogRecord> getRecentLogs(uint64_t afterSequence = 0, size_t maxCount = 200) const;

    template <typename... Args>
    static void info(const std::string& source, fmt::format_string<Args...> fmtStr, Args&&... args) {
        instance().log(spdlog::level::info, source, fmt::format(fmtStr, std::forward<Args>(args)...));
    }

    template <typename... Args>
    static void warn(const std::string& source, fmt::format_string<Args...> fmtStr, Args&&... args) {
        instance().log(spdlog::level::warn, source, fmt::format(fmtStr, std::forward<Args>(args)...));
    }

    template <typename... Args>
    static void error(const std::string& source, fmt::format_string<Args...> fmtStr, Args&&... args) {
        instance().log(spdlog::level::err, source, fmt::format(fmtStr, std::forward<Args>(args)...));
    }

    template <typename... Args>
    static void debug(const std::string& source, fmt::format_string<Args...> fmtStr, Args&&... args) {
        instance().log(spdlog::level::debug, source, fmt::format(fmtStr, std::forward<Args>(args)...));
    }

private:
    Logger() = default;

    mutable std::mutex mutex_;
    std::shared_ptr<spdlog::logger> logger_;
    std::deque<LogRecord> ringBuffer_;
    uint64_t nextSequence_ = 1;
    std::string currentLevel_ = "info";
    static constexpr size_t kMaxRingSize = 1000;
};

} // namespace cfr
