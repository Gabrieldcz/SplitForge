#include "core/patcher/backup_journal.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <nlohmann/json.hpp>
#include <windows.h>

#include <fstream>

namespace sf {

namespace fs = std::filesystem;

namespace {

std::string hex_encode(const std::vector<uint8_t>& bytes) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

std::vector<uint8_t> hex_decode(const std::string& s) {
    auto nyb = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> out;
    if (s.size() % 2 != 0) return out;
    out.reserve(s.size() / 2);
    for (size_t i = 0; i < s.size(); i += 2) {
        const int hi = nyb(s[i]);
        const int lo = nyb(s[i + 1]);
        if (hi < 0 || lo < 0) return {};
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

}  // namespace

BackupJournal::BackupJournal(const fs::path& journalRootDir)
    : rootDir_(journalRootDir.empty() ? (Logger::default_app_data_root() / L"backups") : journalRootDir) {}

bool BackupJournal::is_safe_hkcu_subkey(const std::string& subkey) {
    std::string k = to_lower_ascii(subkey);
    for (char& c : k) {
        if (c == '/') c = '\\';
    }
    while (!k.empty() && k.front() == '\\') k.erase(k.begin());

    // Precisa ficar em Software\<Vendor>\<App> e NUNCA mexer em chaves do SO, Steam, Run ou Policies
    if (k.rfind("software\\", 0) != 0) return false;
    static const char* kBlockedPrefixes[] = {
        "software\\microsoft\\",
        "software\\policies\\",
        "software\\classes\\",
        "software\\valve\\steam",
        "software\\windows\\",
    };
    for (const char* bp : kBlockedPrefixes) {
        if (k.rfind(bp, 0) == 0) return false;
    }
    // Exige pelo menos a profundidade Software\Vendor\App
    const size_t slash1 = k.find('\\');
    const size_t slash2 = (slash1 != std::string::npos) ? k.find('\\', slash1 + 1) : std::string::npos;
    return slash2 != std::string::npos && slash2 + 1 < k.size();
}

void BackupJournal::init_session_locked(const std::string& sessionId) {
    fileEntries_.clear();
    regEntries_.clear();
    nextCopyIdx_ = 0;
    sessionDir_  = rootDir_ / utf8_to_wide("journal_" + sessionId);
    journalFile_ = sessionDir_ / L"journal.json";
    std::error_code ec;
    fs::create_directories(sessionDir_, ec);
}

void BackupJournal::init_session(const std::string& sessionId) {
    std::lock_guard<std::mutex> lock(mu_);
    init_session_locked(sessionId);
}

bool BackupJournal::record_file(const fs::path& targetFile, std::string* outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (journalFile_.empty()) init_session_locked(Logger::now_timestamp_compact());

    const std::string targetKey = to_lower_ascii(wide_to_utf8(targetFile.lexically_normal().wstring()));
    for (const auto& existing : fileEntries_) {
        if (to_lower_ascii(wide_to_utf8(existing.originalPath.lexically_normal().wstring())) == targetKey) {
            return true;  // Já tem backup feito antes da primeira alteração nesta sessão
        }
    }

    FileBackupEntry entry;
    entry.originalPath = targetFile;
    std::error_code ec;
    entry.existedBefore = fs::exists(targetFile, ec);
    if (entry.existedBefore) {
        fs::create_directories(sessionDir_, ec);
        entry.backupCopyPath = sessionDir_ / utf8_to_wide("file_" + std::to_string(nextCopyIdx_++) + ".bak");
        fs::copy_file(targetFile, entry.backupCopyPath, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            if (outErr) *outErr = "Failed to copy backup file: " + ec.message();
            return false;
        }
    }
    fileEntries_.push_back(std::move(entry));
    return persist_locked(outErr);
}

bool BackupJournal::record_hkcu_value(const std::string& subkey, const std::string& valueName, std::string* outErr) {
    if (!is_safe_hkcu_subkey(subkey)) {
        if (outErr) *outErr = "Blocked unsafe HKCU registry path: " + subkey;
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (journalFile_.empty()) init_session_locked(Logger::now_timestamp_compact());

    const std::string skLower = to_lower_ascii(subkey);
    const std::string vnLower = to_lower_ascii(valueName);
    for (const auto& existing : regEntries_) {
        if (to_lower_ascii(existing.subkey) == skLower && to_lower_ascii(existing.valueName) == vnLower) {
            return true;
        }
    }

    RegBackupEntry entry;
    entry.subkey    = subkey;
    entry.valueName = valueName;

    HKEY hKey = nullptr;
    const std::wstring wSub = utf8_to_wide(subkey);
    const std::wstring wVal = utf8_to_wide(valueName);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, wSub.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD size = 0;
        if (RegQueryValueExW(hKey, wVal.c_str(), nullptr, &type, nullptr, &size) == ERROR_SUCCESS) {
            entry.existedBefore = true;
            entry.valueType     = type;
            entry.rawBytes.resize(size);
            if (size > 0) {
                RegQueryValueExW(hKey, wVal.c_str(), nullptr, &type, entry.rawBytes.data(), &size);
            }
        }
        RegCloseKey(hKey);
    }

    regEntries_.push_back(std::move(entry));
    return persist_locked(outErr);
}

bool BackupJournal::persist_locked(std::string* outErr) {
    std::error_code ec;
    fs::create_directories(sessionDir_, ec);

    nlohmann::json j;
    j["files"] = nlohmann::json::array();
    for (const auto& f : fileEntries_) {
        j["files"].push_back({
            {"original_path", wide_to_utf8(f.originalPath.wstring())},
            {"backup_path",   wide_to_utf8(f.backupCopyPath.wstring())},
            {"existed",       f.existedBefore},
        });
    }
    j["registry_hkcu"] = nlohmann::json::array();
    for (const auto& r : regEntries_) {
        j["registry_hkcu"].push_back({
            {"subkey",     r.subkey},
            {"value_name", r.valueName},
            {"existed",    r.existedBefore},
            {"type",       r.valueType},
            {"hex_bytes",  hex_encode(r.rawBytes)},
        });
    }

    const fs::path tmpPath = sessionDir_ / L"journal.json.tmp";
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (outErr) *outErr = "Failed to write backup journal";
            return false;
        }
        ofs << j.dump(2);
    }
    MoveFileExW(tmpPath.c_str(), journalFile_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    return true;
}

bool BackupJournal::restore_from_file(const fs::path& journalFile, std::string* outErr) {
    std::ifstream ifs(journalFile, std::ios::binary);
    if (!ifs) return true;

    nlohmann::json j;
    try {
        j = nlohmann::json::parse(ifs);
    } catch (const std::exception& e) {
        if (outErr) *outErr = std::string("Corrupt backup journal: ") + e.what();
        return false;
    }

    bool allOk = true;
    std::error_code ec;

    if (j.contains("files") && j["files"].is_array()) {
        const auto& arr = j["files"];
        for (auto it = arr.rbegin(); it != arr.rend(); ++it) {
            const fs::path orig = utf8_to_wide(it->value("original_path", ""));
            const fs::path bak  = utf8_to_wide(it->value("backup_path", ""));
            const bool existed  = it->value("existed", false);
            if (orig.empty()) continue;

            if (existed) {
                if (!bak.empty() && fs::exists(bak, ec)) {
                    fs::create_directories(orig.parent_path(), ec);
                    fs::copy_file(bak, orig, fs::copy_options::overwrite_existing, ec);
                    if (ec) {
                        Logger::instance().error("Backup", "Failed restoring file " + wide_to_utf8(orig.wstring()) + ": " + ec.message());
                        allOk = false;
                    }
                }
            } else {
                fs::remove(orig, ec);
            }
        }
    }

    if (j.contains("registry_hkcu") && j["registry_hkcu"].is_array()) {
        const auto& arr = j["registry_hkcu"];
        for (auto it = arr.rbegin(); it != arr.rend(); ++it) {
            const std::string subkey = it->value("subkey", "");
            const std::string valName = it->value("value_name", "");
            const bool existed = it->value("existed", false);
            if (!is_safe_hkcu_subkey(subkey)) continue;

            HKEY hKey = nullptr;
            const std::wstring wSub = utf8_to_wide(subkey);
            const std::wstring wVal = utf8_to_wide(valName);
            if (existed) {
                DWORD disp = 0;
                if (RegCreateKeyExW(HKEY_CURRENT_USER, wSub.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, &disp) == ERROR_SUCCESS) {
                    const uint32_t type = it->value("type", 0u);
                    const auto bytes = hex_decode(it->value("hex_bytes", ""));
                    const LONG rc = RegSetValueExW(
                        hKey, wVal.c_str(), 0, type,
                        bytes.empty() ? nullptr : bytes.data(),
                        static_cast<DWORD>(bytes.size()));
                    RegCloseKey(hKey);
                    if (rc != ERROR_SUCCESS) {
                        Logger::instance().error("Backup", "Failed restoring HKCU\\" + subkey + "\\" + valName);
                        allOk = false;
                    }
                } else {
                    allOk = false;
                }
            } else {
                if (RegOpenKeyExW(HKEY_CURRENT_USER, wSub.c_str(), 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS) {
                    RegDeleteValueW(hKey, wVal.c_str());
                    RegCloseKey(hKey);
                }
            }
        }
    }

    if (allOk) {
        fs::remove_all(journalFile.parent_path(), ec);
    } else if (outErr) {
        *outErr = "One or more backup items failed to restore; journal kept on disk.";
    }
    return allOk;
}

bool BackupJournal::restore_all(std::string* outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (journalFile_.empty()) return true;
    std::error_code ec;
    if (!fs::exists(journalFile_, ec)) {
        fs::remove_all(sessionDir_, ec);
        fileEntries_.clear();
        regEntries_.clear();
        return true;
    }
    const bool ok = restore_from_file(journalFile_, outErr);
    if (ok) {
        fileEntries_.clear();
        regEntries_.clear();
        journalFile_.clear();
    }
    return ok;
}

int BackupJournal::recover_pending_journals(const fs::path& journalRootDir) {
    const fs::path root = journalRootDir.empty() ? (Logger::default_app_data_root() / L"backups") : journalRootDir;
    std::error_code ec;
    if (!fs::exists(root, ec)) return 0;

    int recovered = 0;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (!entry.is_directory(ec)) continue;
        const fs::path jf = entry.path() / L"journal.json";
        if (!fs::exists(jf, ec)) continue;

        Logger::instance().warn("Backup", "Found pending crash-recovery journal: " + wide_to_utf8(jf.wstring()));
        std::string err;
        if (restore_from_file(jf, &err)) {
            Logger::instance().info("Backup", "Successfully restored pending backup journal.");
            ++recovered;
        } else {
            Logger::instance().error("Backup", "Failed restoring pending journal: " + err);
        }
    }
    return recovered;
}

}  // namespace sf
