#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace sf {

enum class PeArch {
    Unknown = 0,
    X86     = 1,
    X64     = 2,
};

inline const char* pe_arch_name(PeArch a) {
    switch (a) {
        case PeArch::X64: return "x64";
        case PeArch::X86: return "x86";
        default:          return "unknown";
    }
}

enum class GameSource {
    Steam  = 0,
    Manual = 1,
    Folder = 2,
};

struct GameEntry {
    std::string           id;             // Identificador estável (steam_<appid> ou custom_<slug>)
    std::string           name;
    uint32_t              steamAppId = 0; // 0 para jogos fora da Steam
    GameSource            source     = GameSource::Manual;
    std::filesystem::path installDir;
    std::filesystem::path executablePath;
    std::string           steamApiRelPath;  // Caminho relativo detectado de steam_api64.dll / steam_api.dll, se houver
    std::string           engineHint;       // "unity", "unreal", "generic"
    PeArch                arch = PeArch::Unknown;
    bool                  hasOnlineFix     = false;
    bool                  hasCloudNetSdk   = false;  // Photon / EOS detectado
    bool                  hasEosSdk        = false;  // Epic Online Services (EOSSDK-Win64-Shipping.dll / RedpointEOS) detectado
    bool                  hasGalaxySdk     = false;  // GOG Galaxy SDK (Galaxy64.dll / Galaxy.dll) detectado
    bool                  hasPhotonSdk     = false;  // Photon3Unity3D / PhotonRealtime / PUN detectado (Mono ou IL2CPP)
    bool                  hasDirectLanSdk  = false;  // Mirror / FishNet / Unity Netcode / LiteNetLib / ENet / Unreal LAN
    bool                  hasSteamStubDrm  = false;  // EntryPoint do PE dentro da seção .bind do Valve SteamStub (erro 3:0000065432 sob o ColdClient)
    std::string           matchedProfileId;
};

struct AppSettings {
    std::filesystem::path              coldClientDir;       // Pasta do ColdClient gbe_fork que contém o steamclient64.dll
    std::filesystem::path              goldbergDir;         // Pasta do Goldberg clássico que contém o steam_api64.dll
    std::filesystem::path              customInstanceRoot;  // Vazio = mesma unidade do jogo (<Drive>:\SplitForgeInstances)
    bool                               keepPlayerSaves = true;
    std::vector<std::filesystem::path> extraSteamLibraries;
    std::vector<std::filesystem::path> customScanFolders;
    std::vector<std::filesystem::path> manualExecutables;
    std::vector<std::string>           hiddenGameIds;
    bool                               autoScanExternalGames     = true;  // Descobre automaticamente Epic, GOG, Xbox, Games/Jogos e downloads avulsos

    // Configurações de Amigos Remotos e LAN/VPN entre vários PCs (4 em tela dividida local + PCs de amigos remotos em outros estados!)
    std::vector<std::string>           remotePeerIps;
    int                                steamAccountOffset        = 0;     // 0 = Host (P1..P4), 4/8/12 = PCs Convidados remotos
    bool                               autoBroadcastLocalSubnets = true;  // Inclui broadcasts das sub-redes Ethernet/Wi-Fi/VPN
    int                                aspectFitMode             = 0;     // 0=16:9 Sem Cortes (padrão), 1=16:10, 2=21:9, 3=4:3, 4=FillSlot
    bool                               simultaneousLaunch        = true;  // True = prepara em paralelo e abre todas as instâncias de uma vez
    bool                               lowPowerMode              = true;  // True = 0% de GPU por eventos quando ocioso/minimizado + corte de VRAM/RAM para PCs fracos
    int                                uiScalePercent            = 0;     // 0 = escala automática por DPI/monitor, ou 100/115/125/140/150 explícito

    // Atalhos globais válidos durante a sessão (Modificadores: MOD_CONTROL=2, MOD_ALT=1, MOD_SHIFT=4)
    uint32_t repositionMod = 0x0002;  // MOD_CONTROL
    uint32_t repositionVk  = 'R';
    uint32_t stopAllMod    = 0x0002;  // MOD_CONTROL
    uint32_t stopAllVk     = 'Q';
};

PeArch detect_pe_arch(const std::filesystem::path& filePath);
// DLLs importadas pelo executável (tabela de importação normal e atrasada), em minúsculas: "ddraw.dll", "d3d9.dll"...
std::vector<std::string> pe_imported_dlls(const std::filesystem::path& filePath);
bool detect_steamstub_drm(const std::filesystem::path& filePath);
std::string detect_engine_hint(const std::filesystem::path& installDir, const std::filesystem::path& exePath);
// Nome legível da engine para a tela e o RetroBat ("idtech3" -> "id Tech 3")
std::string engine_display_name(const std::string& hint);
std::string find_steam_api_relative(const std::filesystem::path& installDir);
std::filesystem::path pick_main_executable(const std::filesystem::path& gameDir);
uint32_t detect_steam_appid_from_folder(const std::filesystem::path& installDir,
                                        const std::filesystem::path& exePath = {});
bool has_real_game_fingerprint(const std::filesystem::path& gameDir,
                               const std::filesystem::path& exePath,
                               bool strict = true);

class GameLibrary {
public:
    bool load_settings(const std::filesystem::path& settingsPath, AppSettings& outSettings);
    bool save_settings(const std::filesystem::path& settingsPath, const AppSettings& settings);

    // Descobre as bibliotecas da Steam com segurança (valida o SteamPath do HKCU e recorre aos caminhos padrão)
    std::vector<std::filesystem::path> discover_steam_library_roots(const AppSettings& settings);

    // Monta a lista combinada de jogos da Steam + pastas personalizadas varridas + adicionados manualmente (em cache no disco para abrir na hora)
    std::vector<GameEntry> scan_all_games(const AppSettings& settings,
                                          const std::filesystem::path& cachePath = {},
                                          bool forceRescan = false);

    // Monta um único GameEntry a partir de qualquer caminho de executável (Steam ou não)
    static GameEntry build_entry_from_exe(const std::filesystem::path& exePath, GameSource src = GameSource::Manual);

    // Lê um único arquivo libraryfolders.vdf e extrai os caminhos das raízes de biblioteca (exposto para testes unitários)
    static std::vector<std::filesystem::path> parse_library_folders_vdf(const std::filesystem::path& vdfPath);

    // Lê um arquivo appmanifest_*.acf e gera um GameEntry (exposto para testes unitários)
    static bool parse_app_manifest_acf(const std::filesystem::path& acfPath,
                                       const std::filesystem::path& libraryRoot,
                                       GameEntry& outEntry);

    // Procura em locais comuns as DLLs do Goldberg/gbe_fork (só uma dica, somente leitura)
    static std::filesystem::path autodetect_goldberg_dir();
    static std::filesystem::path autodetect_coldclient_dir();
    // Quantas vezes a busca abriu uma pasta para procurar o .exe e a assinatura de jogo (o caro da varredura)
    static uint64_t folder_probe_count();

private:
    // Lembrado em load_settings/save_settings: a varredura usa a pasta do settings.json para a migração única dos
    // IDs antigos (pastas de instância, jogos ocultos e perfis do usuário). Vazio = a varredura não migra nada.
    std::filesystem::path settingsPath_;
};

}  // namespace sf
