#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace sf {

struct FileBackupEntry {
    std::filesystem::path originalPath;
    std::filesystem::path backupCopyPath;  // Vazio se o arquivo não existia antes da sessão
    bool                  existedBefore = false;
};

struct RegBackupEntry {
    std::string          subkey;          // Só em HKEY_CURRENT_USER
    std::string          valueName;
    bool                 existedBefore = false;
    uint32_t             valueType     = 0;
    std::vector<uint8_t> rawBytes;
    std::string          createdKeyRoot;  // Chave mais alta criada pelo SplitForge (vazio = já existia): sai na restauração se ficar vazia
};

class BackupJournal {
public:
    explicit BackupJournal(const std::filesystem::path& journalRootDir = {});
    ~BackupJournal();
    BackupJournal(const BackupJournal&)            = delete;
    BackupJournal& operator=(const BackupJournal&) = delete;

    void init_session(const std::string& sessionId);

    // Tira um snapshot do arquivo antes de modificá-lo (idempotente por caminho na mesma sessão)
    bool record_file(const std::filesystem::path& targetFile, std::string* outErr = nullptr);

    // Tira um snapshot de um valor de registro HKCU antes de modificá-lo (recusa chaves protegidas do Windows/Steam)
    bool record_hkcu_value(const std::string& subkey, const std::string& valueName, std::string* outErr = nullptr,
                           const std::string& createdKeyRoot = {});

    // Primeira chave do caminho (a partir de Software\X) que ainda não existe em HKCU; vazio se a chave já existe
    static std::string first_missing_hkcu_key(const std::string& subkey);

    // Restaura todos os arquivos e valores de registro gravados em ordem inversa e remove o journal se tudo der certo
    bool restore_all(std::string* outErr = nullptr);

    // Varre journalRootDir atrás de journals inacabados deixados por um crash anterior e os restaura de forma limpa
    static int recover_pending_journals(const std::filesystem::path& journalRootDir);

    static bool is_safe_hkcu_subkey(const std::string& subkey);

private:
    void init_session_locked(const std::string& sessionId);
    bool persist_locked(std::string* outErr);
    static bool restore_from_file(const std::filesystem::path& journalFile, std::string* outErr);
    // Restaura a partir de entradas já carregadas (do journal.json ou da memória da sessão atual)
    // Itens que falharam voltam em failedFiles/failedRegs para o journal guardar só o que ainda falta.
    static bool restore_entries(const std::vector<FileBackupEntry>& files,
                                const std::vector<RegBackupEntry>& regs,
                                std::string* outErr,
                                std::vector<FileBackupEntry>* failedFiles = nullptr,
                                std::vector<RegBackupEntry>*  failedRegs  = nullptr);
    static bool write_journal_file(const std::filesystem::path& sessionDir,
                                   const std::filesystem::path& journalFile,
                                   const std::vector<FileBackupEntry>& files,
                                   const std::vector<RegBackupEntry>& regs,
                                   std::string* outErr);
    // Arquivo active.lock aberto sem compartilhamento enquanto a sessão está viva: a recuperação de
    // journals pendentes (no início do app ou pelo botão) pula o journal da sessão em andamento.
    void acquire_lock_locked();
    void release_lock_locked();
    static bool is_journal_in_use(const std::filesystem::path& sessionDir);
    static bool parse_journal_file(const std::filesystem::path& journalFile,
                                   std::vector<FileBackupEntry>& outFiles,
                                   std::vector<RegBackupEntry>& outRegs,
                                   std::string* outErr);

    mutable std::mutex           mu_;
    std::filesystem::path        rootDir_;
    std::filesystem::path        sessionDir_;
    std::filesystem::path        journalFile_;
    std::vector<FileBackupEntry> fileEntries_;
    std::vector<RegBackupEntry>  regEntries_;
    int                          nextCopyIdx_ = 0;
    void*                        lockHandle_  = nullptr;
};

}  // namespace sf
