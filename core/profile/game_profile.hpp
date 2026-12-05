#pragma once

#include "core/library/game_library.hpp"
#include "shared/ipc_protocol.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace sf {

struct PatchOperation {
    // Para upsert JSON por dot-path
    std::string    path;
    nlohmann::json value;

    // Para match e upsert em array de objetos JSON (ex.: SonsGameSettings.cfg _settings[Name=...])
    std::string    arrayPath;
    std::string    matchKey;
    std::string    matchValue;
    nlohmann::json setFields;  // Objeto JSON com os campos a definir/criar no item encontrado

    // Para INI
    std::string    section;
    std::string    key;
    std::string    iniValue;

    // Para o registro HKCU
    std::string    regValueName;
    std::string    regValueType;  // "dword" ou "sz"
    std::string    regValue;
};

struct ConfigPatchRule {
    std::string                 type;   // "json", "ini", "registry"
    std::string                 scope;  // "instance_file", "redirect_local_low", "redirect_app_data",
                                        // "redirect_local_app_data", "redirect_documents", "host_file", "hkcu"
    std::string                 target; // Caminho relativo ou subchave HKCU
    std::vector<PatchOperation> operations;
};

struct SeedFileRule {
    std::string scope;        // "redirect_local_low", "redirect_app_data", "redirect_local_app_data", "redirect_documents"
    std::string relativePath; // ex.: "Endnight/SonsOfTheForest/SonsGameSettings.cfg"
};

struct ProfileHooks {
    bool enableXInputIsolation       = true;
    bool enableRawInputFilter        = false;
    bool blockKbmForGamepadSlots     = true;
    bool enableFakeFocus             = true;
    bool enableWindowClamp           = true;
    bool enableCursorClipClamp       = true;
    bool enablePathRedirect          = true;
    bool enableAudioRoute            = true;
    bool enableCrashHandler          = true;
    bool enableMutexIsolate          = true;
    bool enableGameRegIsolate        = true;
    bool enableDxgiNoFullscreen      = true;
    bool enableLanSocketBridge       = true;
    bool enableVirtualLoopbackIp     = false;  // ForceBindIP nativo: 127.0.0.1..4 único por jogador
    bool enableIdentityIsolate       = true;   // GetUserName / GetComputerName / gethostname únicos por jogador
    bool stripBorders                = true;
    bool windowGuardian              = true;
};

struct ProfileSteamEmu {
    bool                     enabled                 = false;
    std::string              mode                    = "coldclient";  // "coldclient" ou "replace_api"
    bool                     allowExternalInternet   = true;          // disable_lan_only=1 (evita bloquear Photon/EOS/Tailscale/Radmin/WAN!)
    bool                     enableLocalPhotonServer = false;         // Servidor Photon UDP 5058/5055/5056 embutido + redirecionamento de DNS dentro do processo (resolve o erro 32755!)
    bool                     requireSteamClosed      = false;
    std::string              steamApiRelPath;   // ex.: "SonsOfTheForest_Data/Plugins/x86_64/steam_api64.dll"
    uint64_t                 baseSteamId           = 76561197960287930ULL;
    uint16_t                 listenPortBase        = 47584;  // Porta UDP de descoberta LAN compartilhada entre todas as instâncias locais e remotas
    std::vector<std::string> customBroadcasts      = {"127.0.0.1"};
    bool                     offline               = false;
};

struct ProfileWorkspace {
    std::vector<std::string> copyFiles;
    std::vector<std::string> copyDirs;
    std::vector<std::string> excludeNames;
    bool                     excludeOnlineFix = false;
    bool                     launchInPlace    = false;  // Roda a partir da pasta real de instalação (evita o SteamStub 3:0000065432 e ainda isola saves e hooks)
    // Pastas com nome típico de save/config (Saves, Saved, Config, Profiles...) em qualquer nível viram diretórios reais
    // com arquivos COPIADOS por jogador (nunca junção/hardlink para a instalação real). Desligue só se o jogo não precisar.
    bool                     autoIsolateSaveDirs = true;
};

struct GameProfile {
    int                          schemaVersion = 1;
    std::string                  id;
    std::string                  name;
    uint32_t                     steamAppId = 0;
    std::string                  executableName;   // Casamento por nome de arquivo (ex.: "SonsOfTheForest.exe")
    std::string                  engine = "generic";
    std::vector<std::string>     launchArgs;
    int                          launchDelayMs = 0;  // 0 = lançamento simultâneo em todas as instâncias de tela dividida
    bool                         checkFirewall = true;
    // Permite iniciar com 2+ jogadores mesmo sem o hook ativo (jogo x86 ou injeção falhou). Sem o hook os saves em
    // AppData/Documents NÃO ficam isolados, por isso o padrão é recusar a sessão.
    bool                         allowWithoutHook = false;
    // Tempo (ms) que o encerramento espera os jogos fecharem sozinhos (após WM_CLOSE) antes de forçar o término.
    int                          closeGraceMs = 15000;

    ProfileHooks                 hooks;
    ProfileWorkspace             workspace;
    ProfileSteamEmu              steamEmu;
    std::vector<SeedFileRule>    seedFiles;
    std::vector<ConfigPatchRule> configPatches;

    std::filesystem::path        sourcePath;  // De onde este JSON de perfil foi carregado
};

struct TemplateVars {
    int32_t     width       = 1280;
    int32_t     height      = 720;
    int32_t     x           = 0;
    int32_t     y           = 0;
    int32_t     playerIndex = 0;  // começa em 0
    std::string playerName  = "Player1";
    uint64_t    steamId     = 76561197960287930ULL;
    std::string instanceDir;
    std::string saveDir;
};

std::string    expand_template_string(const std::string& input, const TemplateVars& vars);
nlohmann::json expand_template_json(const nlohmann::json& val, const TemplateVars& vars);

class ProfileManager {
public:
    std::vector<GameProfile> load_all_profiles(const std::vector<std::filesystem::path>& dirs);
    static bool load_profile_file(const std::filesystem::path& path, GameProfile& outProfile, std::string* outErr = nullptr);
    static bool save_profile_file(const std::filesystem::path& path, const GameProfile& profile, std::string* outErr = nullptr);

    static GameProfile make_default_profile_for_game(const GameEntry& game);
    static const GameProfile* match_profile(const std::vector<GameProfile>& profiles, const GameEntry& game);
};

}  // namespace sf
