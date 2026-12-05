#pragma once

#include "core/patcher/backup_journal.hpp"
#include "core/profile/game_profile.hpp"

#include <filesystem>
#include <string>

namespace sf {

struct PatchScopeDirs {
    std::filesystem::path instanceDir;
    std::filesystem::path redirectAppData;
    std::filesystem::path redirectLocalAppData;
    std::filesystem::path redirectLocalAppDataLow;
    std::filesystem::path redirectDocuments;
    // Verdadeiro no modo in-place: instanceDir é a instalação REAL do jogo (patches instance_file vão para o journal)
    bool                  instanceIsRealInstall = false;
};

class ConfigPatcher {
public:
    // Aplica operações JSON estruturadas (upsert por dot-path e upsert por correspondência em array de objetos)
    static bool patch_json_file(const std::filesystem::path& filePath,
                                const std::vector<PatchOperation>& ops,
                                const TemplateVars& vars,
                                std::string* outErr = nullptr);

    // Aplica upsert de seção/chave em INI preservando comentários e formatação
    static bool patch_ini_file(const std::filesystem::path& filePath,
                               const std::vector<PatchOperation>& ops,
                               const TemplateVars& vars,
                               std::string* outErr = nullptr);

    // Aplica upsert protegido no registro HKCU (sempre grava o backup no journal antes)
    static bool patch_hkcu_registry(const std::string& subkey,
                                    const std::vector<PatchOperation>& ops,
                                    const TemplateVars& vars,
                                    BackupJournal& journal,
                                    std::string* outErr = nullptr);

    // Popula os arquivos de perfil isolados de cada jogador a partir das pastas conhecidas do host (cópia somente leitura, só se não existirem)
    static void seed_isolated_files(const GameProfile& profile, const PatchScopeDirs& dirs);

    // Aplica todas as regras declarativas de patch de um GameProfile para a instância de um jogador
    static bool apply_profile_patches(const GameProfile& profile,
                                      const PatchScopeDirs& dirs,
                                      const TemplateVars& vars,
                                      BackupJournal& journal,
                                      std::string* outErr = nullptr);
};

}  // namespace sf
