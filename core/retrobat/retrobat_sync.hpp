#pragma once

#include "core/library/game_library.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace sf {

struct RetroBatGameEntry {
    int                   schemaVersion = 1;
    std::string           action        = "launch_game";  // "launch_game", "sync", "open_gui"
    std::string           gameId;
    std::string           name;
    std::filesystem::path executablePath;
    std::filesystem::path installDir;
    uint32_t              steamAppId    = 0;
    std::string           engine        = "generic";
    std::string           arch          = "x64";
    std::string           networkMode;
    bool                  hasPhoton     = false;
    bool                  hasEos        = false;
    bool                  hasGalaxy     = false;
    bool                  hasSteamStub  = false;
    std::string           pcName;
    std::filesystem::path retrobatRoot;
};

struct RetroBatSyncReport {
    bool                  ok            = false;
    bool                  changed       = false;
    int                   gamesSynced   = 0;
    int                   staleRemoved  = 0;
    int                   artCopied     = 0;
    int                   skipped32Bit  = 0;
    bool                  esNotified    = false;
    std::string           pcName;
    std::filesystem::path romsDir;
    std::filesystem::path gamelistPath;
    std::string           error;
};

struct RetroBatInstallReport {
    bool                  ok                  = false;
    bool                  copiedRuntime       = false;
    bool                  wroteSystemCfg      = false;
    bool                  wroteStartupScripts = false;
    bool                  installedCarbonArt  = false;
    bool                  installedArtflixArt = false;
    RetroBatSyncReport    syncReport;
    std::filesystem::path retrobatRoot;
    std::string           error;
};

class RetroBatSync {
public:
    // Detecta automaticamente qualquer drive ou pasta raiz do RetroBat conectado (ex.: E:\, F:\, C:\RetroBat, D:\RetroBat)
    static std::vector<std::filesystem::path> find_connected_retrobat_roots();

    // Verifica se uma pasta parece uma raiz válida do RetroBat (RetroBat.exe ou emulationstation\emulationstation.exe)
    static bool is_valid_retrobat_root(const std::filesystem::path& rootDir);

    // Lê um arquivo descritor JSON .splitforge iniciado pelo EmulationStation / RetroBat
    static bool load_entry_file(const std::filesystem::path& entryPath,
                                RetroBatGameEntry& outEntry,
                                std::string* outErr = nullptr);

    // Varre o PC Windows conectado e sincroniza os jogos de 64 bits suportados em <retrobatRoot>/roms/splitforge
    // com arte, gamelist.xml (preservando playcount/gametime/favoritos) e limpeza de entradas obsoletas de outros PCs.
    static RetroBatSyncReport sync_drive(const std::filesystem::path& retrobatRoot,
                                         const AppSettings& settings,
                                         bool notifyEmulationStation = false,
                                         const std::filesystem::path& libraryCachePath = {});

    // Auxiliar puro para testes unitários: sincroniza uma lista explícita de jogos encontrados sem varrer os drives do host
    static RetroBatSyncReport sync_games_to_drive(const std::filesystem::path& retrobatRoot,
                                                  const std::vector<GameEntry>& games,
                                                  const std::vector<std::filesystem::path>& steamCacheDirs,
                                                  bool notifyEmulationStation = false);

    // Instala o SplitForge como console nativo independente dentro do RetroBat (emulators\splitforge\ portátil,
    // es_systems_splitforge.cfg avulso, scripts de sincronização na inicialização/update-gamelist e arte dos temas Carbon + ARTFLIX).
    static RetroBatInstallReport install_integration(const std::filesystem::path& retrobatRoot,
                                                     const std::filesystem::path& splitForgeBinDir,
                                                     const AppSettings& settings,
                                                     bool notifyEmulationStation = false);

    // Envia um HTTP GET rápido e não bloqueante para http://127.0.0.1:1234/reloadgames para atualizar o EmulationStation ao vivo
    static bool notify_emulationstation_reload();

    static std::string xml_escape(const std::string& raw);
    static std::string sanitize_rom_stem(const std::string& name);
};

}  // namespace sf
