#include "core/diagnostics/logger.hpp"

#include "shared/utf8_util.hpp"

#include <shlobj.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

namespace sf {

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

std::filesystem::path Logger::default_app_data_root() {
    PWSTR raw = nullptr;
    std::filesystem::path base;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw) {
        base = std::filesystem::path(raw) / L"SplitForge";
        CoTaskMemFree(raw);
    } else {
        base = std::filesystem::temp_directory_path() / L"SplitForge";
    }
    return base;
}

std::string Logger::now_timestamp_compact() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::string Logger::now_timestamp_human() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u.%03u",
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

// Mantém só os "keep" mais novos de cada tipo (splitforge_<data>.log e session_<data>): o nome tem a data em ordem
// ordenável. Antes nada era apagado e centenas de arquivos e pastas acumulavam no AppData.
static void prune_old_logs(const std::filesystem::path& root, size_t keep) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> logs, sessions;
    for (fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::wstring n = it->path().filename().wstring();
        std::error_code tec;
        if (n.rfind(L"splitforge_", 0) == 0 && it->path().extension() == L".log" && it->is_regular_file(tec)) {
            logs.push_back(it->path());
        } else if (n.rfind(L"session_", 0) == 0 && it->is_directory(tec)) {
            sessions.push_back(it->path());
        }
    }
    auto prune = [&](std::vector<fs::path>& v) {
        if (v.size() <= keep) return;
        std::sort(v.begin(), v.end());
        for (size_t i = 0; i + keep < v.size(); ++i) {
            std::error_code rec;
            fs::remove_all(v[i], rec);
        }
    };
    prune(logs);
    prune(sessions);
}

void Logger::init(const std::filesystem::path& logsRootDir) {
    std::lock_guard<std::mutex> lock(mu_);
    logsRoot_ = logsRootDir.empty() ? (default_app_data_root() / L"logs") : logsRootDir;
    std::error_code ec;
    std::filesystem::create_directories(logsRoot_, ec);
    prune_old_logs(logsRoot_, 20);

    logFile_ = logsRoot_ / utf8_to_wide("splitforge_" + now_timestamp_compact() + ".log");
    stream_.close();
    stream_.open(logFile_, std::ios::out | std::ios::app);
}

std::filesystem::path Logger::logs_root() const {
    std::lock_guard<std::mutex> lock(mu_);
    return logsRoot_;
}

std::filesystem::path Logger::current_log_file() const {
    std::lock_guard<std::mutex> lock(mu_);
    return logFile_;
}

std::filesystem::path Logger::create_session_log_dir() {
    std::lock_guard<std::mutex> lock(mu_);
    if (logsRoot_.empty()) {
        logsRoot_ = default_app_data_root() / L"logs";
    }
    auto dir = logsRoot_ / utf8_to_wide("session_" + now_timestamp_compact());
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

void Logger::log(LogLevel level, const std::string& category, const std::string& message) {
    static const char* kLevelTag[] = {"DBG", "INF", "WRN", "ERR"};
    const int idx = static_cast<int>(level);
    const char* tag = (idx >= 0 && idx <= 3) ? kLevelTag[idx] : "INF";
    const std::string ts = now_timestamp_human();

    std::lock_guard<std::mutex> lock(mu_);
    if (entries_.size() >= kMaxInMemory) {
        entries_.pop_front();
    }
    entries_.push_back(LogEntry{level, ts, category, message});
    ++revision_;

    if (stream_.is_open()) {
        stream_ << "[" << ts << "] [" << tag << "] [" << category << "] " << message << "\n";
        stream_.flush();
    }
}

std::vector<LogEntry> Logger::snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    return {entries_.begin(), entries_.end()};
}

bool Logger::snapshot_if_changed(uint64_t& revision, std::vector<LogEntry>& out) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (revision == revision_) return false;
    out.assign(entries_.begin(), entries_.end());
    revision = revision_;
    return true;
}

uint64_t Logger::revision() const {
    std::lock_guard<std::mutex> lock(mu_);
    return revision_;
}

void Logger::clear_memory() {
    std::lock_guard<std::mutex> lock(mu_);
    entries_.clear();
    ++revision_;
}

}  // namespace sf
