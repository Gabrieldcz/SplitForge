#pragma once

#include "core/profile/game_profile.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace sf {

struct InstanceWorkspace {
    int                   playerIndex = 0;
    std::filesystem::path rootDir;          // ex.: D:\SplitForgeInstances\sons_of_the_forest\Player1
    std::filesystem::path gameLinkDir;      // rootDir\game
    std::filesystem::path executablePath;   // gameLinkDir\<rel exe>
    std::filesystem::path profileDir;       // rootDir\_profile (saves/configs persistentes!)
    std::filesystem::path appDataDir;
    std::filesystem::path localAppDataDir;
    std::filesystem::path localAppDataLowDir;
    std::filesystem::path documentsDir;

    std::filesystem::path sourceGameDir;    // Pasta real de instalação de onde o workspace foi espelhado
    std::vector<std::string> overlayExcludeNames;  // Nomes (minúsculos) que nunca vão para o _profile\game_overlay

    size_t junctionsCreated     = 0;
    size_t hardlinksCreated     = 0;
    size_t filesCopied          = 0;
    size_t saveDirsIsolated     = 0;  // Pastas de save/config copiadas como diretórios reais deste jogador
    size_t overlayFilesRestored = 0;  // Arquivos de _profile\game_overlay reaplicados nesta montagem
    bool   inPlace              = false;  // Verdadeiro quando roda direto do gameInstallDir real (NUNCA apagar gameLinkDir!)
};

// Estimativa (sem gravar nada) do que a montagem de um workspace vai custar em disco
struct WorkspacePlan {
    uint64_t     bytesToCopy      = 0;      // Bytes que serão COPIADOS por jogador (cópias de save/config, fallback entre volumes)
    size_t       filesToCopy      = 0;
    bool         sameVolume       = true;   // Instância no mesmo volume da instalação (hardlinks possíveis)
    bool         linksSupported   = true;   // Sistema de arquivos da pasta de instâncias aceita junção/hardlink (NTFS/ReFS)
    std::wstring fileSystemName;            // Ex.: L"NTFS", L"exFAT"
    uint64_t     freeBytes        = 0;      // Espaço livre no volume da pasta de instâncias
};

class WorkspaceBuilder {
public:
    // Nomes de pasta típicos de save/config (sem diferenciar maiúsculas): save, saves, saved, savegames, savedata,
    // userdata, config, configs, profiles, settings
    static bool is_save_like_dir_name(std::string_view nameLower);

    // Higieniza o ID do perfil para virar UM componente de caminho seguro (sem "..", ":", barras ou nomes reservados)
    static std::string sanitize_instance_id(const std::string& rawId);

    // Pasta onde ficam os arquivos que o jogo gravou dentro de game\ (saves na pasta do jogo), por jogador
    static std::filesystem::path game_overlay_dir(const InstanceWorkspace& ws);

    // Sistema de arquivos e espaço livre do volume que contém (ou conteria) o caminho
    static bool query_volume_info(const std::filesystem::path& anyPath,
                                  std::wstring& outFsName,
                                  uint64_t& outFreeBytes,
                                  uint32_t* outSerial = nullptr);

    // Calcula, sem gravar nada, quantos bytes a montagem vai copiar por jogador e se o volume aceita junções/hardlinks
    static bool estimate_workspace(const std::filesystem::path& gameInstallDir,
                                   const std::filesystem::path& gameExePath,
                                   const GameProfile& profile,
                                   const std::filesystem::path& instanceRootDir,
                                   WorkspacePlan& outPlan,
                                   std::string* outErr = nullptr);

    // Guarda em _profile\game_overlay os arquivos REAIS (não hardlink/junção) de game\ que são novos ou diferentes
    // da instalação original. Retorna quantos arquivos foram preservados.
    static size_t preserve_game_overlay(const InstanceWorkspace& ws, std::string* outErr = nullptr);

    // Calcula a raiz base padrão das instâncias no MESMO drive do gameInstallDir (para hardlinks sem precisar de admin)
    static std::filesystem::path resolve_instance_root(const std::filesystem::path& gameInstallDir,
                                                       const std::filesystem::path& customRootOverride,
                                                       const std::string& profileId,
                                                       int playerIndex);

    // Cria uma junction de diretório NTFS sem privilégios (IO_REPARSE_TAG_MOUNT_POINT)
    static bool create_directory_junction(const std::filesystem::path& linkPath,
                                          const std::filesystem::path& targetDir,
                                          std::string* outErr = nullptr);

    // Remove com segurança uma árvore de diretórios SEM NUNCA descer em junctions ou symlinks NTFS
    static bool safe_remove_tree(const std::filesystem::path& rootPath, std::string* outErr = nullptr);

    // Monta um workspace isolado por jogador usando junctions NTFS + hardlinks + cópias pontuais
    static bool build_instance_workspace(const std::filesystem::path& gameInstallDir,
                                         const std::filesystem::path& gameExePath,
                                         const GameProfile& profile,
                                         const std::filesystem::path& customRootOverride,
                                         int playerIndex,
                                         InstanceWorkspace& outWs,
                                         std::string* outErr = nullptr);

    // Limpa as junctions/hardlinks do jogo depois de uma sessão, opcionalmente mantendo os saves de _profile
    static bool cleanup_workspace(const InstanceWorkspace& ws,
                                  bool keepPlayerSaves,
                                  std::string* outErr = nullptr);
};

}  // namespace sf
