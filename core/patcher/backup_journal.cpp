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

BackupJournal::~BackupJournal() {
    std::lock_guard<std::mutex> lock(mu_);
    release_lock_locked();
}

void BackupJournal::acquire_lock_locked() {
    release_lock_locked();
    const fs::path lockPath = sessionDir_ / L"active.lock";
    HANDLE h = CreateFileW(lockPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    lockHandle_ = (h == INVALID_HANDLE_VALUE) ? nullptr : h;
}

void BackupJournal::release_lock_locked() {
    if (lockHandle_) {
        CloseHandle(static_cast<HANDLE>(lockHandle_));
        lockHandle_ = nullptr;
    }
}

bool BackupJournal::is_journal_in_use(const fs::path& sessionDir) {
    const fs::path lockPath = sessionDir / L"active.lock";
    HANDLE h = CreateFileW(lockPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);  // Sobra de um crash antigo (ninguém segura): o journal está livre
        return false;
    }
    return GetLastError() == ERROR_SHARING_VIOLATION;
}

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
    acquire_lock_locked();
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
            if (outErr) *outErr = "Nao foi possivel fazer backup de " + wide_to_utf8(targetFile.wstring()) + ": " + ec.message();
            return false;
        }
    }
    fileEntries_.push_back(std::move(entry));
    return persist_locked(outErr);
}

std::string BackupJournal::first_missing_hkcu_key(const std::string& subkey) {
    std::string k = subkey;
    for (char& c : k) {
        if (c == '/') c = '\\';
    }
    while (!k.empty() && k.front() == '\\') k.erase(k.begin());
    while (!k.empty() && k.back() == '\\') k.pop_back();
    // Começa em Software\X (nunca considera a própria Software) e desce até a chave pedida
    size_t pos = k.find('\\');
    if (pos == std::string::npos) return {};
    pos = k.find('\\', pos + 1);
    while (true) {
        const std::string prefix = (pos == std::string::npos) ? k : k.substr(0, pos);
        HKEY h = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, utf8_to_wide(prefix).c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) return prefix;
        RegCloseKey(h);
        if (pos == std::string::npos) return {};
        pos = k.find('\\', pos + 1);
    }
}

bool BackupJournal::record_hkcu_value(const std::string& subkey, const std::string& valueName, std::string* outErr,
                                      const std::string& createdKeyRoot) {
    if (!is_safe_hkcu_subkey(subkey)) {
        if (outErr) *outErr = "Chave de registro recusada por seguranca (HKCU\\" + subkey + ").";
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
    // Só a primeira entrada da chave leva a raiz criada (as outras viram depois e a chave já existe)
    if (!createdKeyRoot.empty() && is_safe_hkcu_subkey(createdKeyRoot + "\\x")) {
        bool jaTem = false;
        for (const auto& existing : regEntries_) {
            if (to_lower_ascii(existing.createdKeyRoot) == to_lower_ascii(createdKeyRoot)) jaTem = true;
        }
        if (!jaTem) entry.createdKeyRoot = createdKeyRoot;
    }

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
    return write_journal_file(sessionDir_, journalFile_, fileEntries_, regEntries_, outErr);
}

bool BackupJournal::write_journal_file(const fs::path& sessionDir_,
                                       const fs::path& journalFile_,
                                       const std::vector<FileBackupEntry>& fileEntries_,
                                       const std::vector<RegBackupEntry>& regEntries_,
                                       std::string* outErr) {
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
            {"created_root", r.createdKeyRoot},
        });
    }

    const fs::path tmpPath = sessionDir_ / L"journal.json.tmp";
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (outErr) *outErr = "Nao foi possivel gravar o registro de backup (journal) em " + wide_to_utf8(sessionDir_.wstring());
            return false;
        }
        ofs << j.dump(2);
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmpPath, ec);
            if (outErr) *outErr = "Falha ao gravar o registro de backup (disco cheio?) em " + wide_to_utf8(sessionDir_.wstring());
            return false;
        }
    }
    // Sem o journal gravado em disco, um crash no meio da sessão deixaria arquivos alterados sem como desfazer: aborta o patch
    if (!MoveFileExW(tmpPath.c_str(), journalFile_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        fs::remove(tmpPath, ec);
        if (outErr) *outErr = "Falha ao salvar o registro de backup (journal): " + format_win32_error(err);
        return false;
    }
    return true;
}

bool BackupJournal::parse_journal_file(const fs::path& journalFile,
                                       std::vector<FileBackupEntry>& outFiles,
                                       std::vector<RegBackupEntry>& outRegs,
                                       std::string* outErr) {
    outFiles.clear();
    outRegs.clear();
    std::ifstream ifs(journalFile, std::ios::binary);
    if (!ifs) {
        if (outErr) *outErr = "Journal file missing";
        return false;
    }
    try {
        const nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.contains("files") && j["files"].is_array()) {
            for (const auto& it : j["files"]) {
                FileBackupEntry e;
                e.originalPath   = utf8_to_wide(it.value("original_path", ""));
                e.backupCopyPath = utf8_to_wide(it.value("backup_path", ""));
                e.existedBefore  = it.value("existed", false);
                outFiles.push_back(std::move(e));
            }
        }
        if (j.contains("registry_hkcu") && j["registry_hkcu"].is_array()) {
            for (const auto& it : j["registry_hkcu"]) {
                RegBackupEntry r;
                r.subkey        = it.value("subkey", "");
                r.valueName     = it.value("value_name", "");
                r.existedBefore = it.value("existed", false);
                r.valueType     = it.value("type", 0u);
                r.rawBytes      = hex_decode(it.value("hex_bytes", ""));
                r.createdKeyRoot = it.value("created_root", "");
                outRegs.push_back(std::move(r));
            }
        }
    } catch (const std::exception& e) {
        if (outErr) *outErr = std::string("Corrupt backup journal: ") + e.what();
        return false;
    }
    return true;
}

bool BackupJournal::restore_entries(const std::vector<FileBackupEntry>& files,
                                    const std::vector<RegBackupEntry>& regs,
                                    std::string* outErr,
                                    std::vector<FileBackupEntry>* failedFiles,
                                    std::vector<RegBackupEntry>*  failedRegs) {
    bool allOk = true;
    std::vector<FileBackupEntry> fFail;
    std::vector<RegBackupEntry>  rFail;
    std::error_code ec;

    for (auto it = files.rbegin(); it != files.rend(); ++it) {
        const fs::path& orig = it->originalPath;
        const fs::path& bak  = it->backupCopyPath;
        if (orig.empty()) continue;

        if (it->existedBefore) {
            if (bak.empty() || !fs::exists(bak, ec)) {
                // Sem a cópia de backup não há como restaurar: mantém o journal para investigação
                Logger::instance().error("Backup", "Backup copy missing for " + wide_to_utf8(orig.wstring()));
                allOk = false;
                fFail.insert(fFail.begin(), *it);
                continue;
            }
            fs::create_directories(orig.parent_path(), ec);
            fs::copy_file(bak, orig, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                Logger::instance().error("Backup", "Failed restoring file " + wide_to_utf8(orig.wstring()) + ": " + ec.message());
                allOk = false;
                fFail.insert(fFail.begin(), *it);
            }
        } else {
            fs::remove(orig, ec);
        }
    }

    for (auto it = regs.rbegin(); it != regs.rend(); ++it) {
        if (!is_safe_hkcu_subkey(it->subkey)) continue;
        HKEY hKey = nullptr;
        const std::wstring wSub = utf8_to_wide(it->subkey);
        const std::wstring wVal = utf8_to_wide(it->valueName);
        if (it->existedBefore) {
            DWORD disp = 0;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, wSub.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hKey, &disp) == ERROR_SUCCESS) {
                const LONG rc = RegSetValueExW(
                    hKey, wVal.c_str(), 0, it->valueType,
                    it->rawBytes.empty() ? nullptr : it->rawBytes.data(),
                    static_cast<DWORD>(it->rawBytes.size()));
                RegCloseKey(hKey);
                if (rc != ERROR_SUCCESS) {
                    Logger::instance().error("Backup", "Failed restoring HKCU\\" + it->subkey + "\\" + it->valueName);
                    allOk = false;
                    rFail.insert(rFail.begin(), *it);
                }
            } else {
                allOk = false;
                rFail.insert(rFail.begin(), *it);
            }
        } else {
            if (RegOpenKeyExW(HKEY_CURRENT_USER, wSub.c_str(), 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS) {
                RegDeleteValueW(hKey, wVal.c_str());
                RegCloseKey(hKey);
            }
        }
        // Chaves que o SplitForge criou: apaga da mais funda até a raiz criada, só as que ficaram vazias
        // (se o jogo gravou algo nelas durante a sessão, ficam)
        if (!it->createdKeyRoot.empty() && is_safe_hkcu_subkey(it->createdKeyRoot + "\\x")) {
            std::string k = it->subkey;
            for (char& c : k) {
                if (c == '/') c = '\\';
            }
            const std::string rootLower = to_lower_ascii(it->createdKeyRoot);
            while (to_lower_ascii(k).rfind(rootLower, 0) == 0 && k.size() >= it->createdKeyRoot.size()) {
                HKEY hk = nullptr;
                const std::wstring wk = utf8_to_wide(k);
                bool vazia = false;
                if (RegOpenKeyExW(HKEY_CURRENT_USER, wk.c_str(), 0, KEY_READ, &hk) == ERROR_SUCCESS) {
                    DWORD nSub = 0, nVal = 0;
                    vazia = RegQueryInfoKeyW(hk, nullptr, nullptr, nullptr, &nSub, nullptr, nullptr, &nVal, nullptr,
                                             nullptr, nullptr, nullptr) == ERROR_SUCCESS &&
                            nSub == 0 && nVal == 0;
                    RegCloseKey(hk);
                }
                if (!vazia || RegDeleteKeyW(HKEY_CURRENT_USER, wk.c_str()) != ERROR_SUCCESS) break;
                if (k.size() == it->createdKeyRoot.size()) break;
                const size_t cut = k.rfind('\\');
                if (cut == std::string::npos) break;
                k.resize(cut);
            }
        }
    }

    if (!allOk && outErr) {
        *outErr = "Um ou mais itens de backup nao puderam ser restaurados; o journal foi mantido em disco.";
    }
    if (failedFiles) *failedFiles = std::move(fFail);
    if (failedRegs) *failedRegs = std::move(rFail);
    return allOk;
}

bool BackupJournal::restore_from_file(const fs::path& journalFile, std::string* outErr) {
    std::error_code ec;
    if (!fs::exists(journalFile, ec)) return true;
    std::vector<FileBackupEntry> files;
    std::vector<RegBackupEntry> regs;
    if (!parse_journal_file(journalFile, files, regs, outErr)) {
        return false;  // Corrompido: NUNCA apaga os .bak sem conseguir restaurar
    }
    std::vector<FileBackupEntry> failedFiles;
    std::vector<RegBackupEntry>  failedRegs;
    const bool ok = restore_entries(files, regs, outErr, &failedFiles, &failedRegs);
    if (ok) {
        fs::remove_all(journalFile.parent_path(), ec);
    } else {
        // Guarda só o que ainda falta: sem isso, os itens já restaurados seriam reaplicados em toda
        // abertura do app (apagando arquivos que o jogo recriou depois e voltando .bak antigos por cima).
        write_journal_file(journalFile.parent_path(), journalFile, failedFiles, failedRegs, nullptr);
    }
    return ok;
}

bool BackupJournal::restore_all(std::string* outErr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (journalFile_.empty()) return true;
    std::error_code ec;

    // A sessão atual tem as entradas em memória: elas valem mesmo se o journal.json sumiu ou corrompeu
    std::vector<FileBackupEntry> files = fileEntries_;
    std::vector<RegBackupEntry>  regs  = regEntries_;
    if (files.empty() && regs.empty() && fs::exists(journalFile_, ec)) {
        std::string parseErr;
        if (!parse_journal_file(journalFile_, files, regs, &parseErr)) {
            if (outErr) *outErr = parseErr + " (backups mantidos em " + wide_to_utf8(sessionDir_.wstring()) + ")";
            return false;
        }
    }

    if (files.empty() && regs.empty()) {
        // Nada para restaurar: só apaga a pasta se ela não tiver nenhuma cópia de backup órfã
        bool hasBak = false;
        for (const auto& e : fs::directory_iterator(sessionDir_, ec)) {
            std::error_code fec;
            if (e.is_regular_file(fec) && e.path().extension() == L".bak") {
                hasBak = true;
                break;
            }
        }
        if (!hasBak) {
            release_lock_locked();
            fs::remove_all(sessionDir_, ec);
        } else if (outErr) {
            *outErr = "Ha copias de backup sem registro em " + wide_to_utf8(sessionDir_.wstring()) + "; elas foram mantidas.";
        }
        journalFile_.clear();
        return !hasBak;
    }

    std::vector<FileBackupEntry> failedFiles;
    std::vector<RegBackupEntry>  failedRegs;
    const bool ok = restore_entries(files, regs, outErr, &failedFiles, &failedRegs);
    if (ok) {
        release_lock_locked();
        fs::remove_all(sessionDir_, ec);
        fileEntries_.clear();
        regEntries_.clear();
        journalFile_.clear();
    } else {
        fileEntries_ = std::move(failedFiles);
        regEntries_  = std::move(failedRegs);
        persist_locked(nullptr);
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
        if (is_journal_in_use(entry.path())) continue;  // Sessão em andamento (neste ou em outro SplitForge)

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
