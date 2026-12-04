#pragma once

#include "core/profile/game_profile.hpp"

#include <filesystem>
#include <string>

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

    size_t junctionsCreated = 0;
    size_t hardlinksCreated = 0;
    size_t filesCopied      = 0;
    bool   inPlace          = false;  // Verdadeiro quando roda direto do gameInstallDir real (NUNCA apagar gameLinkDir!)
};

class WorkspaceBuilder {
public:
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
