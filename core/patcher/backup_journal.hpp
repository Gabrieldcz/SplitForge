#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace sf {

struct FileBackupEntry {
    std::filesystem::path originalPath;
    std::filesystem::path backupCopyPath;  // Empty if file did not exist before session
    bool                  existedBefore = false;
};

struct RegBackupEntry {
    std::string          subkey;          // Under HKEY_CURRENT_USER only
    std::string          valueName;
    bool                 existedBefore = false;
    uint32_t             valueType     = 0;
    std::vector<uint8_t> rawBytes;
};

class BackupJournal {
public:
    explicit BackupJournal(const std::filesystem::path& journalRootDir = {});

    void init_session(const std::string& sessionId);

    // Snapshots a file before modification (idempotent per path within the same session)
    bool record_file(const std::filesystem::path& targetFile, std::string* outErr = nullptr);

    // Snapshots an HKCU registry value before modification (rejects protected Windows/Steam keys)
    bool record_hkcu_value(const std::string& subkey, const std::string& valueName, std::string* outErr = nullptr);

    // Restores all recorded files & registry values in reverse order and removes the journal on full success
    bool restore_all(std::string* outErr = nullptr);

    // Scans journalRootDir for any unfinished journals left by a previous crash and restores them cleanly
    static int recover_pending_journals(const std::filesystem::path& journalRootDir);

    static bool is_safe_hkcu_subkey(const std::string& subkey);

private:
    void init_session_locked(const std::string& sessionId);
    bool persist_locked(std::string* outErr);
    static bool restore_from_file(const std::filesystem::path& journalFile, std::string* outErr);

    mutable std::mutex           mu_;
    std::filesystem::path        rootDir_;
    std::filesystem::path        sessionDir_;
    std::filesystem::path        journalFile_;
    std::vector<FileBackupEntry> fileEntries_;
    std::vector<RegBackupEntry>  regEntries_;
    int                          nextCopyIdx_ = 0;
};

}  // namespace sf
