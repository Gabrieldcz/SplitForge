#pragma once

#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace sf {

enum class LogLevel {
    Debug = 0,
    Info  = 1,
    Warn  = 2,
    Error = 3,
};

struct LogEntry {
    LogLevel    level = LogLevel::Info;
    std::string timestamp;
    std::string category;
    std::string message;
};

class Logger {
public:
    static Logger& instance();

    void init(const std::filesystem::path& logsRootDir);
    std::filesystem::path logs_root() const;
    std::filesystem::path current_log_file() const;
    std::filesystem::path create_session_log_dir();

    void log(LogLevel level, const std::string& category, const std::string& message);
    void debug(const std::string& cat, const std::string& msg) { log(LogLevel::Debug, cat, msg); }
    void info(const std::string& cat, const std::string& msg)  { log(LogLevel::Info, cat, msg); }
    void warn(const std::string& cat, const std::string& msg)  { log(LogLevel::Warn, cat, msg); }
    void error(const std::string& cat, const std::string& msg) { log(LogLevel::Error, cat, msg); }

    std::vector<LogEntry> snapshot() const;
    // Para a tela de Logs: só copia quando chegou algo desde "revision" (que é atualizado). Devolve se copiou.
    bool snapshot_if_changed(uint64_t& revision, std::vector<LogEntry>& out) const;
    uint64_t revision() const;  // Muda a cada log novo ou limpeza
    void clear_memory();

    static std::filesystem::path default_app_data_root();
    static std::string now_timestamp_compact();
    static std::string now_timestamp_human();

private:
    Logger() = default;

    mutable std::mutex    mu_;
    std::filesystem::path logsRoot_;
    std::filesystem::path logFile_;
    std::ofstream         stream_;
    std::deque<LogEntry>  entries_;
    uint64_t              revision_ = 1;
    static constexpr size_t kMaxInMemory = 2000;
};

}  // namespace sf
