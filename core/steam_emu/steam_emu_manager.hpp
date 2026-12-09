#pragma once

#include "core/library/game_library.hpp"
#include "core/profile/game_profile.hpp"
#include "core/workspace/workspace_builder.hpp"

#include <filesystem>
#include <string>

namespace sf {

struct SteamEmuValidation {
    bool                  ok                 = false;
    bool                  exportMismatchWarn = false;
    bool                  isColdClient       = false;
    std::filesystem::path resolvedDll64;
    std::filesystem::path resolvedDll32;
    std::string           message;
};

struct SteamEmuDeployResult {
    bool                  ok               = false;
    bool                  usedColdClient   = false;
    uint32_t              effectiveAppId   = 0;
    std::filesystem::path deployedClient64;
    std::filesystem::path deployedClient32;
    std::string           error;
};

class SteamEmuManager {
public:
    static bool pe_exports_symbol(const std::filesystem::path& dllPath, const char* symbolName);

    // Valida o ColdClient do gbe_fork (steamclient64.dll) — mantém o steam_api64.dll original intacto!
    static SteamEmuValidation validate_coldclient_files(const std::filesystem::path& coldClientDir,
                                                        const std::filesystem::path& goldbergDir);

    // Versão para a interface (desenhada a cada quadro): devolve o último resultado enquanto os caminhos forem os mesmos
    // e não passar ttlMs. scan_count() conta as varreduras de verdade no disco (usado nos testes).
    static SteamEmuValidation validate_coldclient_files_cached(const std::filesystem::path& coldClientDir,
                                                               const std::filesystem::path& goldbergDir,
                                                               uint64_t nowMs, uint64_t ttlMs = 2000);
    static uint64_t coldclient_scan_count();

    // Valida o Goldberg clássico em replace_api (steam_api64.dll), incluindo a checagem de exports do Steamworks SDK 1.58+
    static SteamEmuValidation validate_emulator_files(const std::filesystem::path& goldbergDir,
                                                      const std::filesystem::path& originalSteamApiDll);

    // Implanta o ColdClient (padrão, recomendado) ou o replace_api SOMENTE dentro do workspace isolado do jogador
    static SteamEmuDeployResult deploy_for_instance(const AppSettings& settings,
                                                    const GameProfile& profile,
                                                    const InstanceWorkspace& ws,
                                                    uint32_t effectiveAppId,
                                                    int playerIndex,
                                                    const std::string& playerName,
                                                    uint64_t steamId);
};

}  // namespace sf
