#include "core/library/game_library.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/library/vdf_parser.hpp"
#include "core/workspace/workspace_builder.hpp"
#include "shared/utf8_util.hpp"

#include <ctime>
#include <atomic>
#include <nlohmann/json.hpp>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace sf {

namespace fs = std::filesystem;

namespace {

std::string read_text_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::string slugify(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        } else if (!out.empty() && out.back() != '_') {
            out.push_back('_');
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out.empty() ? "game" : out;
}

// Hash FNV-1a de 64 bits do caminho normalizado (minúsculo): estável entre execuções e máquinas
std::string stable_path_hash8(const fs::path& p) {
    std::error_code ec;
    fs::path norm = fs::weakly_canonical(p, ec);
    if (ec) norm = p.lexically_normal();
    const std::string key = to_lower_ascii(wide_to_utf8(norm.wstring()));
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[17]{};
    std::snprintf(buf, sizeof(buf), "%08x", static_cast<unsigned>((h >> 32) ^ (h & 0xFFFFFFFFULL)));
    return buf;
}

bool has_non_ascii(std::string_view s) {
    for (unsigned char c : s) {
        if (c >= 0x80) return true;
    }
    return false;
}

// ID estável para jogos sem AppID: mantém o ID antigo ("<prefixo>_<slug>") quando o nome é ASCII (compatibilidade
// com saves/ocultos existentes) e acrescenta o hash do caminho quando o slug perderia informação (nome não-ASCII/vazio)
std::string make_stable_id(const std::string& prefix, const std::string& name, const fs::path& identityPath) {
    const std::string slug = slugify(name);
    const bool lossy = has_non_ascii(name) || slug == "game";
    if (!lossy) return prefix + "_" + slug;
    return prefix + "_" + slug + "_" + stable_path_hash8(identityPath);
}

// Grava texto de forma atômica (tmp único + MoveFileExW), para um crash nunca deixar o arquivo truncado
bool write_text_atomic(const fs::path& path, const std::string& content) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
                         std::to_wstring(GetCurrentThreadId());
    {
        // WriteFile + FlushFileBuffers: os bytes chegam ao disco ANTES da troca de nome. Sem isso, uma queda de
        // energia logo depois podia deixar o arquivo novo cheio de zeros (e o app recomeçava sem configurações).
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        bool ok = true;
        size_t off = 0;
        while (ok && off < content.size()) {
            DWORD wrote = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(content.size() - off, 1u << 20));
            ok = WriteFile(h, content.data() + off, chunk, &wrote, nullptr) && wrote == chunk;
            off += wrote;
        }
        ok = ok && FlushFileBuffers(h);
        CloseHandle(h);
        if (!ok) {
            fs::remove(tmp, ec);
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Migração única dos IDs antigos. Até a v1 o ID era "<prefixo>_<slug>" e colisões ganhavam _2, _3... na ordem da
// varredura; hoje nomes não-ASCII e colisões ganham o hash do caminho. Como a pasta da instância (saves do jogador),
// a lista de ocultos e os perfis do usuário são guardados pelo ID, o ID antigo é recalculado e tudo é renomeado uma
// única vez. O registro fica em <pasta do settings>\id_migration.json (ID antigo -> novo), para nunca repetir com uma
// ordem de varredura diferente (que daria outro _2) e para tentar de novo só o que falhou.
// ---------------------------------------------------------------------------------------------------------------
struct IdMigrationRec {
    std::string newId;
    fs::path    installDir;
    bool        done = false;
};
using IdMigrationMap = std::map<std::string, IdMigrationRec>;  // chave = ID antigo

// Base do ID antigo (sem o _2): Steam = steam_<appid>; exe avulso = custom_<slug>; pasta = folder_<slug>
std::string legacy_base_id(const GameEntry& g) {
    if (g.id.rfind("steam_", 0) == 0 && g.steamAppId != 0) return "steam_" + std::to_string(g.steamAppId);
    const char* prefix = g.id.rfind("custom_", 0) == 0 ? "custom_" : "folder_";
    return prefix + slugify(g.name);
}

IdMigrationMap load_id_migration_map(const fs::path& p) {
    IdMigrationMap out;
    const std::string text = read_text_file(p);
    if (text.empty()) return out;
    try {
        const auto j = nlohmann::json::parse(text);
        if (!j.contains("entries") || !j["entries"].is_array()) return out;
        for (const auto& e : j["entries"]) {
            const std::string legacy = e.value("legacy_id", "");
            IdMigrationRec rec;
            rec.newId      = e.value("new_id", "");
            rec.installDir = utf8_to_wide(e.value("install_dir", ""));
            rec.done       = e.value("done", false);
            if (!legacy.empty() && !rec.newId.empty()) out[legacy] = std::move(rec);
        }
    } catch (const std::exception& ex) {
        Logger::instance().warn("Library", std::string("id_migration.json ilegivel, sera recriado: ") + ex.what());
    }
    return out;
}

bool save_id_migration_map(const fs::path& p, const IdMigrationMap& m) {
    nlohmann::json j;
    j["schema_version"] = 1;
    j["entries"]        = nlohmann::json::array();
    for (const auto& [legacy, rec] : m) {
        j["entries"].push_back({{"legacy_id", legacy},
                                {"new_id", rec.newId},
                                {"install_dir", wide_to_utf8(rec.installDir.wstring())},
                                {"done", rec.done}});
    }
    return write_text_atomic(p, j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
}

// Renomeia <raiz>\<id antigo> para <raiz>\<id novo> em toda raiz de instâncias que pode ter sido usada.
// Só no mesmo volume (MoveFileExW sem COPY_ALLOWED) e só se o novo ainda não existir. Devolve false se algo falhou.
bool migrate_instance_dirs(const std::string& legacyId, const std::string& newId, const fs::path& installDir,
                           const fs::path& customRoot) {
    std::vector<fs::path> roots;
    if (!customRoot.empty()) roots.push_back(customRoot);
    if (!installDir.root_path().empty()) roots.push_back(installDir.root_path() / L"SplitForgeInstances");
    roots.push_back(Logger::default_app_data_root() / L"instances");

    const std::string oldName = WorkspaceBuilder::sanitize_instance_id(legacyId);
    const std::string newName = WorkspaceBuilder::sanitize_instance_id(newId);
    if (oldName == newName) return true;

    bool ok = true;
    std::set<std::wstring> seenRoots;
    std::error_code ec;
    for (const auto& root : roots) {
        if (!seenRoots.insert(to_lower_wide(root.lexically_normal().wstring())).second) continue;
        const fs::path oldDir = root / utf8_to_wide(oldName);
        const fs::path newDir = root / utf8_to_wide(newName);
        if (!fs::is_directory(oldDir, ec)) continue;
        if (fs::exists(newDir, ec)) {
            Logger::instance().warn("Library", "Migracao de ID: " + wide_to_utf8(oldDir.wstring()) + " e " +
                                                   wide_to_utf8(newDir.wstring()) +
                                                   " existem; nada foi movido (confira os saves manualmente).");
            continue;
        }
        if (!MoveFileExW(oldDir.c_str(), newDir.c_str(), MOVEFILE_WRITE_THROUGH)) {
            const DWORD err = GetLastError();
            Logger::instance().warn("Library", "Migracao de ID: nao foi possivel renomear " +
                                                   wide_to_utf8(oldDir.wstring()) + " para " + newName +
                                                   " (erro " + std::to_string(err) + "); a pasta ficou como estava.");
            ok = false;
            continue;
        }
        // Marcador para quem ainda tem o ID antigo em memória (perfil carregado antes da varredura) achar a pasta nova
        write_text_atomic(root / utf8_to_wide(oldName + ".sf_migrado"), newName);
        Logger::instance().info("Library", "Migracao de ID: " + wide_to_utf8(oldDir.wstring()) + " -> " + newName);
    }
    return ok;
}

// Perfis do usuário salvos com o ID antigo (<appdata>\profiles\<id>.json): grava com o ID novo e apaga o antigo
bool migrate_profile_files(const fs::path& profilesDir, const std::string& legacyId, const std::string& newId) {
    std::error_code ec;
    if (!fs::is_directory(profilesDir, ec)) return true;
    bool ok = true;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(profilesDir, fs::directory_options::skip_permission_denied, ec)) {
        if (e.is_regular_file(ec) && to_lower_wide(e.path().extension().wstring()) == L".json") files.push_back(e.path());
    }
    for (const auto& src : files) {
        nlohmann::json j;
        try {
            j = nlohmann::json::parse(read_text_file(src));
        } catch (...) {
            continue;
        }
        if (!j.is_object()) continue;
        const std::string id = j.value("id", wide_to_utf8(src.stem().wstring()));
        if (id != legacyId) continue;
        const fs::path dst = profilesDir / utf8_to_wide(newId + ".json");
        if (fs::exists(dst, ec)) {
            Logger::instance().warn("Library", "Migracao de ID: perfil " + wide_to_utf8(dst.wstring()) +
                                                   " ja existe; o perfil antigo foi mantido.");
            continue;
        }
        j["id"] = newId;
        if (!write_text_atomic(dst, j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace))) {
            Logger::instance().warn("Library", "Migracao de ID: falha ao gravar " + wide_to_utf8(dst.wstring()));
            ok = false;
            continue;
        }
        fs::remove(src, ec);
        Logger::instance().info("Library", "Migracao de ID: perfil " + legacyId + " -> " + newId);
    }
    return ok;
}

// Troca, no settings.json, IDs antigos da lista de ocultos pelos novos (só mexe nessa chave)
void migrate_hidden_ids_file(const fs::path& settingsPath, const IdMigrationMap& m,
                             const std::set<std::string>& currentIds) {
    const std::string text = read_text_file(settingsPath);
    if (text.empty()) return;
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(text);
    } catch (...) {
        return;
    }
    if (!j.is_object() || !j.contains("hidden_game_ids") || !j["hidden_game_ids"].is_array()) return;
    std::vector<std::string> ids;
    for (const auto& s : j["hidden_game_ids"]) {
        if (s.is_string()) ids.push_back(s.get<std::string>());
    }
    std::vector<std::string> out;
    bool changed = false;
    auto push_unique = [&](const std::string& s) {
        if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    };
    for (const auto& s : ids) {
        auto it = m.find(s);
        if (it == m.end()) {
            push_unique(s);
            continue;
        }
        push_unique(it->second.newId);
        if (currentIds.count(s)) push_unique(s);  // o texto antigo agora é o ID de outro jogo: não some da lista
        changed = true;
    }
    if (!changed || out == ids) return;
    j["hidden_game_ids"] = out;
    if (!write_text_atomic(settingsPath, j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace))) {
        Logger::instance().warn("Library", "Migracao de ID: falha ao atualizar a lista de jogos ocultos.");
    }
}

void run_legacy_id_migration(const fs::path& settingsPath, const AppSettings& settings,
                             const IdMigrationMap& candidates, const std::set<std::string>& currentIds,
                             IdMigrationMap& migrations) {
    bool changed = false;
    for (const auto& [legacy, rec] : candidates) {
        if (migrations.count(legacy)) continue;  // já registrado: nunca recalcular com outra ordem de varredura
        if (currentIds.count(legacy)) {
            Logger::instance().warn("Library", "Migracao de ID: o ID antigo " + legacy +
                                                   " agora pertence a outro jogo; nada foi migrado para " + rec.newId);
            continue;
        }
        migrations[legacy] = rec;
        changed = true;
    }
    const fs::path profilesDir = settingsPath.parent_path() / L"profiles";
    for (auto& [legacy, rec] : migrations) {
        if (rec.done) continue;
        if (currentIds.count(legacy)) {
            rec.done = true;
            changed = true;
            continue;
        }
        const bool dirsOk     = migrate_instance_dirs(legacy, rec.newId, rec.installDir, settings.customInstanceRoot);
        const bool profilesOk = migrate_profile_files(profilesDir, legacy, rec.newId);
        if (dirsOk && profilesOk) {
            rec.done = true;
            changed  = true;
        }
    }
    bool hiddenHasLegacy = false;
    for (const auto& s : settings.hiddenGameIds) {
        if (migrations.count(s)) hiddenHasLegacy = true;
    }
    if (hiddenHasLegacy) migrate_hidden_ids_file(settingsPath, migrations, currentIds);
    if (changed && !save_id_migration_map(settingsPath.parent_path() / L"id_migration.json", migrations)) {
        Logger::instance().warn("Library", "Migracao de ID: falha ao gravar id_migration.json");
    }
}

bool is_helper_exe_name(const std::string& lowerName) {
    static const char* kSkip[] = {
        "unitycrashhandler", "crashreport", "crashpad", "crashhandler",
        "ue4prereq", "ue5prereq", "ueprereq",
        "unins", "uninstall", "setup", "installer", "install_", "_install",
        "redist", "vcredist", "dxsetup", "dxwebsetup", "oalinst", "dotnet", "directx",
        "easyanticheat", "battleye", "beclient", "beservice",
        "anticheat", "anti-cheat", "anti_cheat", "start_protected_game",
        "launcher_helper", "gamelaunchhelper", "gtavlauncher", "playgtav",
        "modengine", "tokeer", "_launcher", "cefprocess", "webhelper",
        "subprocess", "reportbug", "uploader", "updater", "patcher", "benchmark",
        "vconsole", "injector", "scyllahide", "languageselect", "protocolselector",
        "dedicatedserver", "configtool",
    };
    for (const char* s : kSkip) {
        if (lowerName.find(s) != std::string::npos) return true;
    }
    if (lowerName == "launcher.exe" || lowerName == "server.exe" ||
        lowerName == "ds.exe" || lowerName == "settings.exe" ||
        lowerName == "config.exe") {
        return true;
    }
    return false;
}

std::string normalize_path_key(const fs::path& p) {
    std::error_code ec;
    auto lex = fs::weakly_canonical(p, ec);
    return to_lower_ascii(wide_to_utf8((ec ? p : lex).wstring()));
}

uint32_t parse_ini_appid_value(const std::string& text, const std::vector<std::string>& keysLower) {
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.erase(line.begin());
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        const std::string kLow = to_lower_ascii(k);
        for (const auto& wanted : keysLower) {
            if (kLow == wanted) {
                std::string val = line.substr(eq + 1);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t' || val.front() == '"')) {
                    val.erase(val.begin());
                }
                try {
                    const unsigned long v = std::stoul(val);
                    if (v > 0 && v != 480) return static_cast<uint32_t>(v);
                } catch (...) {}
            }
        }
    }
    return 0;
}

bool is_xbox_package_content_dir(const fs::path& dir) {
    std::error_code ec;
    return fs::exists(dir / L"MicrosoftGame.config", ec) ||
           fs::exists(dir / L"appxmanifest.xml", ec) ||
           fs::exists(dir / L"AppxManifest.xml", ec);
}

bool is_skippable_asset_dir(const std::string& lowerName) {
    static const std::unordered_set<std::string> kSkip = {
        "content", "paks", "assets", "streamingassets", "textures", "texture",
        "audio", "sounds", "sound", "soundbanks", "movies", "movie", "videos", "video",
        "shaders", "shader", "resources", "maps", "levels", "saves", "save",
        "saved", "savegames", "cfg", "config", "configs",
        "logs", "log", "locales", "localization", "il2cpp_data", "monobleedingedge", "mono",
        "_commonredist", "_redist", "redist", "redistributables", "redistributable",
        "installerresources", "directx", "dotnet", "wwise", "fmod", "prereq",
        "mods", "modengine2", "workshop", "screenshots", "crash", "crashes", "crashdumps",
        "cache", "temp", "tmp", "extras", "programs", "gamesave", "legacy",
        "media", "art", "models", "meshes", "materials", "animations", "prefabs", "scenes",
        "music", "voice", "voices", "cutscenes", "cinematics", "docs", "documentation",
        "support", "installers", "prerequisites", "easyanticheat", "battleye",
        "packages", "bundles", "assetbundles", "addressables", "aa", "catalogs", "dlc",
        "movies_hd", "localization_data", "shader_cache", "shadercache", "crashreportclient",
        "sdk", "tools", "editor", "debug", "telemetry", "webview", "node_modules", ".git",
    };
    return kSkip.count(lowerName) > 0;
}

bool is_non_game_top_folder(const std::string& lowerName) {
    if (lowerName.empty() || lowerName[0] == '$' || lowerName[0] == '.') return true;
    static const std::unordered_set<std::string> kSkipTop = {
        "windows", "program files", "program files (x86)", "programdata", "users",
        "recovery", "system volume information", "perflogs", "config.msi", "temp",
        "tmp", "windowsapps", "modifiablewindowsapps", "steam", "steamlibrary",
        "splitforgeinstances", "nucleusapp", "projects", "android", "downloads",
        "documents", "pictures", "videos", "music", "onedrivetemp", "inetpub",
        "msi afterburner", "rivatuner statistics server", "riot client", "gamesave",
        "steam controller configs", "steamworks shared", "_commonredist",
        "found.000", "msdownld.tmp", "drivers", "tools", "dolintools", "pc_opt_run",
        "recomp library", "backups", "backup", "arquivos de programas",
        "emulationstation", "emulators", "retrobat", "roms", "bios", "decorations",
        "cheats", "screenshots", "sounds", "saves", "splitforge", "library", "system",
    };
    if (kSkipTop.count(lowerName) > 0) return true;
    if (lowerName.rfind("found.", 0) == 0 || lowerName.rfind("migracao", 0) == 0) return true;
    return false;
}

bool looks_like_dev_repo_dir(const fs::path& dir) {
    std::error_code ec;
    return fs::exists(dir / L".git", ec) ||
           fs::exists(dir / L"CMakeLists.txt", ec) ||
           fs::exists(dir / L"package.json", ec) ||
           fs::exists(dir / L"Cargo.toml", ec) ||
           fs::exists(dir / L"pyproject.toml", ec);
}

bool is_known_game_exe_name(const std::string& lowerExe) {
    static const std::unordered_set<std::string> kKnown = {
        "cs2.exe", "deadlock.exe", "gta5.exe", "robloxplayerbeta.exe",
        "t6mp.exe", "t6zm.exe", "t6sp.exe",
        "t5mp.exe", "t5sp.exe", "blackops.exe", "blackopsmp.exe", "blackops3.exe",
        "iw3mp.exe", "iw3sp.exe", "iw4mp.exe", "iw4sp.exe", "iw5mp.exe", "iw5sp.exe",
        "iw6mp64_ship.exe", "s1_mp64_ship.exe", "codwaw.exe", "codwawmp.exe",
        "valheim.exe", "peak.exe", "sonsoftheforest.exe", "eldenring.exe",
    };
    return kKnown.count(lowerExe) > 0;
}

int64_t get_mtime_ticks(const fs::path& p) {
    // FILETIME direto (100 ns, vale para pastas): no MinGW o fs::last_write_time tem resolução de 1 s e uma mudança
    // no mesmo segundo da varredura passava despercebida pelo cache
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return static_cast<int64_t>((static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                fad.ftLastWriteTime.dwLowDateTime);
}

// Leitura em streaming do global-metadata.dat do Unity IL2CPP para detectar SDKs Photon/EOS/LAN mesmo sem nenhum Managed/*.dll!
void scan_il2cpp_metadata_for_net_sdks(const fs::path& metaPath, GameEntry& g) {
    std::ifstream f(metaPath, std::ios::binary);
    if (!f) return;

    constexpr size_t kChunkSize = 256 * 1024;
    constexpr size_t kOverlap   = 64;
    constexpr size_t kMaxBytes  = 48 * 1024 * 1024;
    std::string buf;
    buf.resize(kChunkSize + kOverlap);
    std::string tail;
    size_t totalRead = 0;

    while (f && totalRead < kMaxBytes) {
        const size_t prefixLen = tail.size();
        if (prefixLen > 0) std::memcpy(buf.data(), tail.data(), prefixLen);
        f.read(buf.data() + prefixLen, static_cast<std::streamsize>(kChunkSize));
        const size_t got = static_cast<size_t>(f.gcount());
        if (got == 0) break;
        totalRead += got;

        const std::string_view view(buf.data(), prefixLen + got);
        if (!g.hasPhotonSdk) {
            if (view.find("PhotonRealtime") != std::string_view::npos ||
                view.find("Photon3Unity3D") != std::string_view::npos ||
                view.find("LoadBalancingClient") != std::string_view::npos ||
                view.find("ns.photonengine.io") != std::string_view::npos) {
                g.hasPhotonSdk   = true;
                g.hasCloudNetSdk = true;
            }
        }
        if (!g.hasCloudNetSdk && view.find("Epic.OnlineServices") != std::string_view::npos) {
            g.hasEosSdk      = true;
            g.hasCloudNetSdk = true;
        }
        if (!g.hasDirectLanSdk) {
            if (view.find("Mirror.NetworkManager") != std::string_view::npos ||
                view.find("FishNet.Managing") != std::string_view::npos ||
                view.find("LiteNetLib") != std::string_view::npos ||
                view.find("Unity.Netcode") != std::string_view::npos) {
                g.hasDirectLanSdk = true;
            }
        }
        if (g.hasPhotonSdk && g.hasCloudNetSdk && g.hasDirectLanSdk) break;

        const size_t keep = std::min(kOverlap, view.size());
        tail.assign(view.data() + (view.size() - keep), keep);
    }
}

void detect_network_hints(GameEntry& g) {
    std::error_code ec;
    const fs::path exeDir = g.executablePath.empty() ? fs::path{} : g.executablePath.parent_path();
    g.hasOnlineFix = fs::exists(g.installDir / L"OnlineFix64.dll", ec) ||
                     fs::exists(g.installDir / L"OnlineFix.ini", ec) ||
                     (!exeDir.empty() && (fs::exists(exeDir / L"OnlineFix64.dll", ec) ||
                                          fs::exists(exeDir / L"OnlineFix.ini", ec)));

    g.hasCloudNetSdk  = false;
    g.hasEosSdk       = false;
    g.hasGalaxySdk    = false;
    g.hasPhotonSdk    = false;
    g.hasDirectLanSdk = false;
    g.hasSteamStubDrm = !g.executablePath.empty() && detect_steamstub_drm(g.executablePath);

    auto scan_dir_flat = [&](const fs::path& dir) {
        if (dir.empty() || !fs::exists(dir, ec)) return;
        for (const auto& entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string fn = to_lower_ascii(wide_to_utf8(entry.path().filename().wstring()));
            if (fn.size() <= 4 || fn.substr(fn.size() - 4) != ".dll") continue;
            if (fn.find("photon") != std::string::npos) {
                g.hasPhotonSdk   = true;
                g.hasCloudNetSdk = true;
            } else if (fn.find("eossdk") != std::string::npos) {
                g.hasEosSdk      = true;
                g.hasCloudNetSdk = true;
            } else if (fn == "galaxy64.dll" || fn == "galaxy.dll") {
                g.hasGalaxySdk   = true;
            } else if (fn.find("mirror") != std::string::npos || fn.find("fishnet") != std::string::npos ||
                       fn.find("litenetlib") != std::string::npos || fn.find("unity.netcode") != std::string::npos ||
                       fn.find("enet") != std::string::npos) {
                g.hasDirectLanSdk = true;
            }
        }
    };

    // Sondagens O(1) direcionadas para pastas de Unity (Mono + IL2CPP) / Unreal / RedpointEOS / Xbox Content / DLLs na raiz
    scan_dir_flat(g.installDir);
    if (!exeDir.empty() && normalize_path_key(exeDir) != normalize_path_key(g.installDir)) {
        scan_dir_flat(exeDir);
        scan_dir_flat(exeDir / L"RedpointEOS");
        scan_dir_flat(exeDir / L"EOS");
    }
    scan_dir_flat(g.installDir / L"Engine" / L"Binaries" / L"Win64");
    for (const auto& sub : fs::directory_iterator(g.installDir, fs::directory_options::skip_permission_denied, ec)) {
        if (!sub.is_directory(ec)) continue;
        const std::string nameLow = to_lower_ascii(wide_to_utf8(sub.path().filename().wstring()));
        if (nameLow.ends_with("_data")) {
            scan_dir_flat(sub.path() / L"Managed");
            scan_dir_flat(sub.path() / L"Plugins" / L"x86_64");
            scan_dir_flat(sub.path() / L"Plugins" / L"x86");
            scan_dir_flat(sub.path() / L"Plugins");
            const fs::path il2cppMeta = sub.path() / L"il2cpp_data" / L"Metadata" / L"global-metadata.dat";
            if (!g.hasPhotonSdk && fs::exists(il2cppMeta, ec)) {
                scan_il2cpp_metadata_for_net_sdks(il2cppMeta, g);
            }
        } else if (nameLow == "binaries" || nameLow == "bin" || nameLow == "x64" || nameLow == "win64") {
            scan_dir_flat(sub.path());
            scan_dir_flat(sub.path() / L"Win64");
            scan_dir_flat(sub.path() / L"x64");
        } else if (nameLow == "content" && is_xbox_package_content_dir(sub.path())) {
            scan_dir_flat(sub.path());
        } else if (!is_skippable_asset_dir(nameLow)) {
            const fs::path ueBin = sub.path() / L"Binaries" / L"Win64";
            if (fs::exists(ueBin, ec)) {
                scan_dir_flat(ueBin);
                scan_dir_flat(ueBin / L"RedpointEOS");
                scan_dir_flat(ueBin / L"EOS");
            }
        }
    }

    if (g.steamAppId == 0) {
        g.steamAppId = detect_steam_appid_from_folder(g.installDir, g.executablePath);
    }
}

std::vector<fs::path> discover_fixed_drives(wchar_t& outSystemDrive) {
    outSystemDrive = L'C';
    wchar_t winDir[MAX_PATH]{};
    if (GetWindowsDirectoryW(winDir, MAX_PATH) >= 2 && winDir[1] == L':') {
        outSystemDrive = static_cast<wchar_t>(std::towupper(winDir[0]));
    }
    std::vector<fs::path> drives;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        if (GetDriveTypeW(root) == DRIVE_FIXED) {
            drives.emplace_back(root);
        }
    }
    return drives;
}

std::string read_reg_string(HKEY hKey, const wchar_t* valueName) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD bytes = sizeof(buf);
    DWORD type  = 0;
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        return wide_to_utf8(buf);
    }
    return {};
}

}  // namespace

// Conteúdo de um steam_appid.txt: aceita BOM UTF-8, UTF-16 LE (Bloco de Notas) e espaços/quebras; só dígitos.
// "-1" ou lixo dão 0 (o stoul aceitava sinal e "-1" virava 4294967295).
static uint32_t parse_appid_text(const std::string& raw) {
    std::string t;
    if (raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
        for (size_t i = 2; i + 1 < raw.size(); i += 2) {
            if (raw[i + 1] != '\0') return 0;  // fora do ASCII: não é um número
            t.push_back(raw[i]);
        }
    } else if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF && static_cast<uint8_t>(raw[1]) == 0xBB &&
               static_cast<uint8_t>(raw[2]) == 0xBF) {
        t = raw.substr(3);
    } else {
        t = raw;
    }
    size_t i = 0;
    while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i]))) ++i;
    uint64_t v = 0;
    size_t digits = 0;
    while (i < t.size() && t[i] >= '0' && t[i] <= '9') {
        v = v * 10 + static_cast<uint64_t>(t[i] - '0');
        if (v > 0xFFFFFFFFull) return 0;
        ++i;
        ++digits;
    }
    while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i]))) ++i;
    if (digits == 0 || i != t.size()) return 0;
    return static_cast<uint32_t>(v);
}

uint32_t detect_steam_appid_from_folder(const fs::path& installDir, const fs::path& exePath) {
    std::error_code ec;
    std::vector<fs::path> probeDirs;
    std::set<std::string> seen;
    auto push_dir = [&](const fs::path& d) {
        if (d.empty() || !fs::is_directory(d, ec)) return;
        const std::string k = normalize_path_key(d);
        if (seen.insert(k).second) probeDirs.push_back(d);
    };
    push_dir(installDir);
    if (!exePath.empty()) push_dir(exePath.parent_path());

    // 1. Prefere o RealAppId do OnlineFix.ini (já que o OnlineFix define steam_appid.txt = 480 Spacewar!)
    for (const auto& dir : probeDirs) {
        const fs::path onlineFixIni = dir / L"OnlineFix.ini";
        if (fs::is_regular_file(onlineFixIni, ec)) {
            if (uint32_t v = parse_ini_appid_value(read_text_file(onlineFixIni), {"realappid"}); v > 0) {
                return v;
            }
        }
    }

    // 2. Verifica steam_appid.txt e steam_settings/steam_appid.txt (ignorando estritamente o 480 Spacewar)
    for (const auto& dir : probeDirs) {
        for (const fs::path& cand : {dir / L"steam_appid.txt", dir / L"steam_settings" / L"steam_appid.txt"}) {
            if (!fs::is_regular_file(cand, ec)) continue;
            const uint32_t v = parse_appid_text(read_text_file(cand));
            if (v > 0 && v != 480) return v;
        }
    }

    // 3. Arquivos INI comuns de jogos avulsos/emuladores (SmartSteamEmu, Goldberg, CODEX, RUNE, FLT, steam_emu.ini)
    static const wchar_t* kIniNames[] = {
        L"steam_emu.ini", L"SmartSteamEmu.ini", L"CODEX.ini", L"RUNE.ini", L"flt.ini", L"ALI213.ini",
    };
    for (const auto& dir : probeDirs) {
        for (const wchar_t* ini : kIniNames) {
            const fs::path cand = dir / ini;
            if (!fs::is_regular_file(cand, ec)) continue;
            if (uint32_t v = parse_ini_appid_value(read_text_file(cand), {"appid", "realappid"}); v > 0) {
                return v;
            }
        }
    }
    return 0;
}

bool has_real_game_fingerprint(const fs::path& gameDir, const fs::path& exePath, bool strict) {
    std::error_code ec;
    if (gameDir.empty() || exePath.empty()) return false;
    if (!fs::is_regular_file(exePath, ec)) return false;
    if (detect_pe_arch(exePath) == PeArch::Unknown) return false;

    const uint64_t exeSize = fs::file_size(exePath, ec);
    if (ec || exeSize < 256) return false;

    // 1. Runtime de engine de jogo conhecida (Unity, Unreal, Source 2, Source, Godot)
    if (detect_engine_hint(gameDir, exePath) != "generic") return true;

    // 2. Executáveis conhecidos de jogos clássicos/avulsos (ex.: Call of Duty Black Ops 2 t6mp/t6zm/t6sp, Roblox etc.)
    const std::string exeLower = to_lower_ascii(wide_to_utf8(exePath.filename().wstring()));
    if (is_known_game_exe_name(exeLower)) return true;

    // 3. Marcadores de Steam / OnlineFix / emulador
    if (!find_steam_api_relative(gameDir).empty()) return true;
    if (detect_steam_appid_from_folder(gameDir, exePath) != 0) return true;

    const fs::path exeDir = exePath.parent_path();
    auto check_dir_markers = [&](const fs::path& d, bool& foundStrong, bool& foundSoft) {
        if (d.empty() || !fs::is_directory(d, ec)) return;
        for (const auto& ent : fs::directory_iterator(d, fs::directory_options::skip_permission_denied, ec)) {
            const std::string fn = to_lower_ascii(wide_to_utf8(ent.path().filename().wstring()));
            if (ent.is_regular_file(ec)) {
                if (fn == "onlinefix64.dll" || fn == "onlinefix.ini" || fn == "steam_appid.txt" ||
                    fn == "steam_emu.ini" || fn == "microsoftgame.config" ||
                    fn == "binkw32.dll" || fn == "bink2w64.dll" || fn == "bink2w32.dll" ||
                    fn == "data.pak" || fn.ends_with(".pak") || fn.ends_with(".vpk") || fn.ends_with(".pck") ||
                    fn.find("eossdk") != std::string::npos ||
                    fn.find("fmod") != std::string::npos ||
                    fn.find("physx") != std::string::npos ||
                    fn.find("oo2core") != std::string::npos ||
                    fn.find("gfsdk") != std::string::npos ||
                    fn.find("nvcloth") != std::string::npos ||
                    fn.find("d3dx9_") != std::string::npos ||
                    fn.find("xinput1_") != std::string::npos ||
                    fn.find("sdl2.dll") != std::string::npos ||
                    fn.find("openal32.dll") != std::string::npos) {
                    foundStrong = true;
                    return;
                }
                if (fn.ends_with(".dll")) foundSoft = true;
            } else if (ent.is_directory(ec)) {
                // Call of Duty (Black Ops 1/2/3: zone\all\*.ff), Bethesda (Data\*.bsa/*.ba2), Unity (*_Data)
                if (fn == "zone" && (fs::exists(ent.path() / L"all", ec) || fs::exists(ent.path() / L"english", ec))) {
                    foundStrong = true;
                    return;
                }
                if (fn.ends_with("_data")) {
                    foundStrong = true;
                    return;
                }
                if (fn == "data" || fn == "assets" || fn == "paks" || fn == "content" ||
                    fn == "sound" || fn == "movies" || fn == "maps" || fn == "shaders") {
                    foundSoft = true;
                }
            }
        }
    };

    bool foundStrong = false;
    bool foundSoft   = false;
    check_dir_markers(gameDir, foundStrong, foundSoft);
    if (!foundStrong && normalize_path_key(exeDir) != normalize_path_key(gameDir)) {
        check_dir_markers(exeDir, foundStrong, foundSoft);
    }
    if (foundStrong) return true;

    // O modo não estrito só é usado dentro de pastas explícitas de biblioteca de jogos (Games/, Jogos/, XboxGames/ etc.)
    if (!strict && exeSize >= 256 * 1024 && foundSoft) {
        return true;
    }
    return false;
}

PeArch detect_pe_arch(const fs::path& filePath) {
    std::ifstream f(filePath, std::ios::binary);
    if (!f) return PeArch::Unknown;

    IMAGE_DOS_HEADER dos{};
    f.read(reinterpret_cast<char*>(&dos), sizeof(dos));
    if (!f || dos.e_magic != IMAGE_DOS_SIGNATURE) return PeArch::Unknown;
    if (dos.e_lfanew < 0 || dos.e_lfanew > 16 * 1024 * 1024) return PeArch::Unknown;

    f.seekg(dos.e_lfanew, std::ios::beg);
    uint32_t sig = 0;
    IMAGE_FILE_HEADER hdr{};
    f.read(reinterpret_cast<char*>(&sig), sizeof(sig));
    f.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!f || sig != IMAGE_NT_SIGNATURE) return PeArch::Unknown;

    if (hdr.Machine == IMAGE_FILE_MACHINE_AMD64) return PeArch::X64;
    if (hdr.Machine == IMAGE_FILE_MACHINE_I386)  return PeArch::X86;
    return PeArch::Unknown;
}

std::vector<std::string> pe_imported_dlls(const fs::path& filePath) {
    std::vector<std::string> out;
    std::ifstream f(filePath, std::ios::binary);
    if (!f) return out;
    // Lê só o necessário por deslocamento: alguns jogos têm .exe de vários GB com dados embutidos
    auto read_at = [&](uint64_t off, void* dst, size_t n) {
        f.clear();
        f.seekg(static_cast<std::streamoff>(off), std::ios::beg);
        f.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
        return static_cast<size_t>(f.gcount()) == n;
    };
    IMAGE_DOS_HEADER dos{};
    if (!read_at(0, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
        dos.e_lfanew > 16 * 1024 * 1024) {
        return out;
    }
    const uint64_t nt = static_cast<uint64_t>(dos.e_lfanew);
    uint32_t sig = 0;
    IMAGE_FILE_HEADER hdr{};
    uint16_t magic = 0;
    if (!read_at(nt, &sig, 4) || sig != IMAGE_NT_SIGNATURE || !read_at(nt + 4, &hdr, sizeof(hdr)) ||
        !read_at(nt + 24, &magic, 2)) {
        return out;
    }
    const uint64_t dataDirs = nt + 24 + (magic == 0x20B ? 112 : 96);
    if (magic != 0x10B && magic != 0x20B) return out;
    std::vector<IMAGE_SECTION_HEADER> secs(std::min<uint16_t>(hdr.NumberOfSections, 96));
    if (secs.empty() || !read_at(nt + 24 + hdr.SizeOfOptionalHeader, secs.data(), secs.size() * sizeof(IMAGE_SECTION_HEADER))) {
        return out;
    }
    auto rva_to_off = [&](uint32_t rva, uint64_t& off) {
        for (const auto& s : secs) {
            const uint32_t span = std::max(s.Misc.VirtualSize, s.SizeOfRawData);
            if (rva >= s.VirtualAddress && rva - s.VirtualAddress < span && rva - s.VirtualAddress < s.SizeOfRawData) {
                off = static_cast<uint64_t>(s.PointerToRawData) + (rva - s.VirtualAddress);
                return true;
            }
        }
        return false;
    };
    auto read_name = [&](uint32_t rva) {
        uint64_t off = 0;
        char buf[260]{};
        if (!rva_to_off(rva, off)) return std::string();
        f.clear();
        f.seekg(static_cast<std::streamoff>(off), std::ios::beg);
        f.read(buf, sizeof(buf) - 1);
        std::string n(buf, strnlen(buf, sizeof(buf) - 1));
        return to_lower_ascii(n);
    };
    // Diretório 1 = importações (descritores de 20 bytes); 13 = importações atrasadas (descritores de 32 bytes)
    const struct { int dir; uint32_t descSize; uint32_t nameField; } kinds[] = {{1, 20, 12}, {13, 32, 4}};
    for (const auto& k : kinds) {
        uint32_t dirRva = 0;
        uint64_t off = 0;
        if (!read_at(dataDirs + static_cast<uint64_t>(k.dir) * 8, &dirRva, 4) || dirRva == 0 || !rva_to_off(dirRva, off)) {
            continue;
        }
        for (int i = 0; i < 512; ++i) {
            uint8_t desc[32]{};
            if (!read_at(off + static_cast<uint64_t>(i) * k.descSize, desc, k.descSize)) break;
            uint32_t nameRva = 0;
            std::memcpy(&nameRva, desc + k.nameField, 4);
            if (nameRva == 0) break;  // descritor final, todo zerado
            std::string n = read_name(nameRva);
            if (!n.empty() && std::find(out.begin(), out.end(), n) == out.end()) out.push_back(std::move(n));
        }
    }
    return out;
}

bool detect_steamstub_drm(const fs::path& filePath) {
    std::ifstream f(filePath, std::ios::binary);
    if (!f) return false;

    IMAGE_DOS_HEADER dos{};
    f.read(reinterpret_cast<char*>(&dos), sizeof(dos));
    if (!f || dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (dos.e_lfanew < 0 || dos.e_lfanew > 16 * 1024 * 1024) return false;

    f.seekg(dos.e_lfanew, std::ios::beg);
    uint32_t sig = 0;
    IMAGE_FILE_HEADER coff{};
    f.read(reinterpret_cast<char*>(&sig), sizeof(sig));
    f.read(reinterpret_cast<char*>(&coff), sizeof(coff));
    if (!f || sig != IMAGE_NT_SIGNATURE) return false;
    if (coff.NumberOfSections == 0 || coff.NumberOfSections > 96 || coff.SizeOfOptionalHeader < 20) return false;

    // Lê o AddressOfEntryPoint (deslocamento +16 dentro do OptionalHeader, tanto em PE32 quanto em PE32+)
    std::vector<uint8_t> opt(coff.SizeOfOptionalHeader, 0);
    f.read(reinterpret_cast<char*>(opt.data()), static_cast<std::streamsize>(opt.size()));
    if (!f) return false;
    uint32_t epRva = 0;
    std::memcpy(&epRva, opt.data() + 16, sizeof(epRva));

    for (uint16_t i = 0; i < coff.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER sec{};
        f.read(reinterpret_cast<char*>(&sec), sizeof(sec));
        if (!f) break;
        if (std::memcmp(sec.Name, ".bind", 5) == 0 && (sec.Name[5] == '\0')) {
            const uint32_t span = std::max(sec.Misc.VirtualSize, sec.SizeOfRawData);
            if (epRva >= sec.VirtualAddress && epRva < sec.VirtualAddress + span) {
                return true;
            }
        }
    }
    return false;
}

std::string detect_engine_hint(const fs::path& installDir, const fs::path& exePath) {
    std::error_code ec;
    auto has = [&](const fs::path& p) { return fs::exists(p, ec); };
    const fs::path exeDir = exePath.empty() ? installDir : exePath.parent_path();
    if (has(installDir / L"UnityPlayer.dll") || has(installDir / L"GameAssembly.dll")) {
        return "unity";
    }
    // Unity até 2017: tudo dentro do .exe, sem UnityPlayer.dll; só a pasta <exe>_Data denuncia
    if (!exePath.empty()) {
        const fs::path data = exeDir / (exePath.stem().wstring() + L"_Data");
        if (has(data / L"Managed") || has(data / L"Mono") || has(data / L"mainData") || has(data / L"data.unity3d") ||
            has(data / L"globalgamemanagers")) {
            return "unity";
        }
    }
    const std::string exeLower = to_lower_ascii(wide_to_utf8(exePath.filename().wstring()));
    if (exeLower.find("-win64-shipping.exe") != std::string::npos ||
        has(installDir / L"Engine" / L"Binaries")) {
        return "unreal";
    }
    // Unreal 3 (UDK, Borderlands, Batman Arkham...): <raiz>\Binaries\Win32|Win64\Jogo.exe com <raiz>\Engine
    if (!exePath.empty()) {
        const std::string plat = to_lower_ascii(wide_to_utf8(exeDir.filename().wstring()));
        const fs::path binaries = exeDir.parent_path();
        if ((plat == "win32" || plat == "win64") && to_lower_ascii(wide_to_utf8(binaries.filename().wstring())) == "binaries" &&
            has(binaries.parent_path() / L"Engine")) {
            return "unreal";
        }
    }
    if (fs::exists(installDir / L"game" / L"bin" / L"win64" / L"engine2.dll", ec)) {
        return "source2";
    }
    if (fs::exists(installDir / L"bin" / L"tier0.dll", ec) || fs::exists(installDir / L"tier0.dll", ec)) {
        return "source";
    }
    if (!exePath.empty()) {
        fs::path pck = exePath;
        pck.replace_extension(L".pck");
        if (fs::exists(pck, ec)) return "godot";
    }
    // GoldSrc (Half-Life 1, Counter-Strike 1.6, Day of Defeat...)
    if (has(exeDir / L"hw.dll") || (exeLower == "hl.exe" && has(exeDir / L"valve"))) return "goldsrc";
    // id Tech 3 e derivadas (Quake 3, Call of Duty 1/2/4, Jedi Academy, Wolfenstein ET): pacotes .pk3/.iwd
    for (const wchar_t* sub : {L"main", L"baseq3", L"base", L"etmain", L"baseoa"}) {
        const fs::path d = exeDir / sub;
        if (!fs::is_directory(d, ec)) continue;
        int seen = 0;
        for (const auto& e : fs::directory_iterator(d, fs::directory_options::skip_permission_denied, ec)) {
            if (++seen > 400) break;
            const std::string ext = to_lower_ascii(wide_to_utf8(e.path().extension().wstring()));
            if (ext == ".pk3" || ext == ".iwd") return "idtech3";
        }
    }
    // NW.js (RPG Maker MV/MZ e outros jogos HTML5 empacotados)
    if (has(exeDir / L"package.json") &&
        (has(exeDir / L"nw.dll") || has(exeDir / L"nw_elf.dll") || has(exeDir / L"nw_100_percent.pak"))) {
        return "nwjs";
    }
    if (has(exeDir / L"data.win")) return "gamemaker";
    if (has(exeDir / L"FNA.dll") || has(exeDir / L"MonoGame.Framework.dll") ||
        has(exeDir / L"Microsoft.Xna.Framework.dll") || has(exeDir / L"Microsoft.Xna.Framework.Game.dll")) {
        return "xna";
    }
    if (fs::is_directory(exeDir / L"renpy", ec) && fs::is_directory(exeDir / L"game", ec)) return "renpy";
    if (has(exeDir / L"CrySystem.dll")) return "cryengine";
    return "generic";
}

std::string engine_display_name(const std::string& hint) {
    if (hint == "unity")   return "Unity";
    if (hint == "unreal")  return "Unreal Engine";
    if (hint == "source")  return "Source";
    if (hint == "source2") return "Source 2";
    if (hint == "godot")   return "Godot";
    if (hint == "goldsrc") return "GoldSrc";
    if (hint == "idtech3") return "id Tech 3";
    if (hint == "nwjs")    return "NW.js (RPG Maker)";
    if (hint == "gamemaker") return "GameMaker";
    if (hint == "xna")     return "XNA / FNA / MonoGame";
    if (hint == "renpy")   return "Ren'Py";
    if (hint == "cryengine") return "CryEngine";
    return "PC Windows";
}

std::string find_steam_api_relative(const fs::path& installDir) {
    std::error_code ec;
    if (!fs::exists(installDir, ec)) return {};

    auto check_dir = [&](const fs::path& dir) -> std::string {
        for (const wchar_t* name : {L"steam_api64.dll", L"steam_api.dll"}) {
            const fs::path cand = dir / name;
            if (fs::exists(cand, ec)) {
                auto rel = fs::relative(cand, installDir, ec);
                if (!ec) return wide_to_utf8(rel.generic_wstring());
            }
        }
        return {};
    };

    // 1. Caminho rápido O(1): raiz, Unity *_Data/Plugins, bin/Win64/x64 padrão e Steamworks da Unreal
    if (auto r = check_dir(installDir); !r.empty()) return r;
    for (const auto& sub : fs::directory_iterator(installDir, fs::directory_options::skip_permission_denied, ec)) {
        if (!sub.is_directory(ec)) continue;
        const std::string low = to_lower_ascii(wide_to_utf8(sub.path().filename().wstring()));
        if (low.ends_with("_data")) {
            if (auto r = check_dir(sub.path() / L"Plugins" / L"x86_64"); !r.empty()) return r;
            if (auto r = check_dir(sub.path() / L"Plugins" / L"x86"); !r.empty()) return r;
            if (auto r = check_dir(sub.path() / L"Plugins"); !r.empty()) return r;
        } else if (low == "bin" || low == "x64" || low == "win64" || low == "binaries") {
            if (auto r = check_dir(sub.path()); !r.empty()) return r;
            if (auto r = check_dir(sub.path() / L"Win64"); !r.empty()) return r;
            if (auto r = check_dir(sub.path() / L"x64"); !r.empty()) return r;
        } else if (low == "engine") {
            const fs::path sw = sub.path() / L"Binaries" / L"ThirdParty" / L"Steamworks";
            if (fs::exists(sw, ec)) {
                for (auto it = fs::recursive_directory_iterator(sw, fs::directory_options::skip_permission_denied, ec);
                     !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                    if (it.depth() > 3) { it.disable_recursion_pending(); continue; }
                    if (!it->is_regular_file(ec)) continue;
                    const std::string fn = to_lower_ascii(wide_to_utf8(it->path().filename().wstring()));
                    if (fn == "steam_api64.dll" || fn == "steam_api.dll") {
                        auto rel = fs::relative(it->path(), installDir, ec);
                        if (!ec) return wide_to_utf8(rel.generic_wstring());
                    }
                }
            }
        } else if (!is_skippable_asset_dir(low)) {
            if (auto r = check_dir(sub.path() / L"Binaries" / L"Win64"); !r.empty()) return r;
        }
    }

    // 2. Busca rasa de reserva com poda (pula todas as pastas de assets/pak/texturas/áudio/shaders)
    const auto opts = fs::directory_options::skip_permission_denied;
    for (auto it = fs::recursive_directory_iterator(installDir, opts, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_directory(ec)) {
            const std::string dn = to_lower_ascii(wide_to_utf8(it->path().filename().wstring()));
            if (it.depth() >= 3 || is_skippable_asset_dir(dn)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        const std::string fn = to_lower_ascii(wide_to_utf8(it->path().filename().wstring()));
        if (fn == "steam_api64.dll" || fn == "steam_api.dll") {
            auto rel = fs::relative(it->path(), installDir, ec);
            if (!ec) return wide_to_utf8(rel.generic_wstring());
        }
    }
    return {};
}

std::atomic<uint64_t> g_folderProbes{0};

fs::path pick_main_executable(const fs::path& gameDir) {
    std::error_code ec;
    if (!fs::exists(gameDir, ec)) return {};

    struct Candidate {
        fs::path path;
        int      score = 0;
        uint64_t size  = 0;
    };
    std::vector<Candidate> cands;
    const std::string dirSlug = slugify(wide_to_utf8(gameDir.filename().wstring()));

    auto consider_exe = [&](const fs::path& p, int depth) {
        const std::string fn = to_lower_ascii(wide_to_utf8(p.filename().wstring()));
        if (is_helper_exe_name(fn)) return;

        std::error_code fec;
        if (!fs::is_regular_file(p, fec)) return;  // Rejeita symlinks quebrados / reparse points órfãos
        const uint64_t sz = fs::file_size(p, fec);
        if (fec || sz < 256) return;               // Rejeita stubs de 0 byte / corrompidos
        if (detect_pe_arch(p) == PeArch::Unknown) return;  // Precisa ser um executável PE de Windows x86 ou x64 de verdade

        int score = 0;
        if (depth == 0) score += 40;
        if (fn.find("-win64-shipping.exe") != std::string::npos) score += 75;
        if (is_known_game_exe_name(fn)) score += 65;
        if (fn == "t6mp.exe") score += 4;
        else if (fn == "t6zm.exe") score += 2;

        const std::string relLow = to_lower_ascii(wide_to_utf8(fs::relative(p, gameDir, fec).generic_wstring()));
        if (!fec) {
            if (relLow.find("game/bin/win64/") != std::string::npos) score += 60;
            else if (relLow.find("binaries/win64/") != std::string::npos) score += 45;
            else if (relLow.rfind("content/", 0) == 0) score += 35;  // Raiz Content\ do Xbox / Game Pass
        }

        const std::string stemSlug = slugify(wide_to_utf8(p.stem().wstring()));
        if (!dirSlug.empty() && stemSlug.size() >= 3 &&
            (stemSlug == dirSlug || dirSlug.find(stemSlug) != std::string::npos ||
             stemSlug.find(dirSlug) != std::string::npos)) {
            score += 50;
        }
        if (sz >= 1024 * 1024) score += 12;
        if (sz >= 20 * 1024 * 1024) score += 8;

        // Penaliza variantes auxiliares/wrappers quando existe um binário principal do jogo ao lado delas
        if (fn.find("launcher") != std::string::npos) score -= 60;
        if (fn.find("auto.exe") != std::string::npos) score -= 25;
        if (fn.find("tool") != std::string::npos || fn.find("editor") != std::string::npos) score -= 40;

        cands.push_back({p, score, sz});
    };

    const auto opts = fs::directory_options::skip_permission_denied;
    for (auto it = fs::recursive_directory_iterator(gameDir, opts, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_directory(ec)) {
            const std::string dn = to_lower_ascii(wide_to_utf8(it->path().filename().wstring()));
            // NÃO pula o Content\ de nível superior em títulos Xbox/Game Pass (MicrosoftGame.config / AppxManifest.xml)
            const bool isXboxContent = (it.depth() == 0 && dn == "content" && is_xbox_package_content_dir(it->path()));
            if (!isXboxContent && (it.depth() >= 3 || is_skippable_asset_dir(dn) || dn.ends_with("_data"))) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (to_lower_ascii(wide_to_utf8(it->path().extension().wstring())) != ".exe") continue;
        consider_exe(it->path(), it.depth());
    }

    if (cands.empty()) return {};
    std::sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.size > b.size;
    });
    return cands.front().path;
}

fs::path GameLibrary::autodetect_goldberg_dir() {
    wchar_t exeBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH * 2);
    const fs::path exeDir = fs::path(exeBuf).parent_path();

    const std::vector<fs::path> candidates = {
        exeDir / L"runtime" / L"steam",
        exeDir / L"runtime" / L"goldberg",
        Logger::default_app_data_root() / L"runtime" / L"steam",
        Logger::default_app_data_root() / L"goldberg",
    };
    std::error_code ec;
    for (const auto& dir : candidates) {
        if (fs::exists(dir / L"steam_api64.dll", ec)) {
            return dir;
        }
    }
    return {};
}

uint64_t GameLibrary::folder_probe_count() { return g_folderProbes.load(); }

fs::path GameLibrary::autodetect_coldclient_dir() {
    wchar_t exeBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH * 2);
    const fs::path exeDir = fs::path(exeBuf).parent_path();

    // Locais do runtime portátil do SplitForge, 100% autocontido (zero dependência de terceiros/Nucleus!)
    const std::vector<fs::path> dirs = {
        exeDir / L"runtime" / L"steam",
        exeDir / L"runtime" / L"coldclient",
        Logger::default_app_data_root() / L"runtime" / L"steam",
        Logger::default_app_data_root() / L"coldclient",
        Logger::default_app_data_root() / L"gbe_fork",
    };

    std::error_code ec;
    fs::path bestDir;
    uint64_t bestSize = 0;
    for (const auto& d : dirs) {
        const fs::path dll = d / L"steamclient64.dll";
        if (!fs::exists(dll, ec)) continue;
        if (detect_pe_arch(dll) != PeArch::X64) continue;
        const uint64_t sz = fs::file_size(dll, ec);
        if (!ec && sz > bestSize) {
            bestSize = sz;
            bestDir  = d;
        }
    }
    return bestDir;
}

bool GameLibrary::load_settings(const fs::path& settingsPath, AppSettings& outSettings) {
    settingsPath_ = settingsPath;
    outSettings = AppSettings{};
    std::error_code ec;
    if (!fs::exists(settingsPath, ec)) {
        outSettings.coldClientDir = autodetect_coldclient_dir();
        outSettings.goldbergDir   = autodetect_goldberg_dir();
        return false;
    }

    // Arquivo ilegível: guarda uma cópia (.bad) antes de o app recomeçar com o padrão e gravar por cima
    auto keep_bad_copy = [&]() {
        std::error_code cec;
        fs::copy_file(settingsPath, settingsPath.wstring() + L".bad", fs::copy_options::overwrite_existing, cec);
    };
    try {
        auto j = nlohmann::json::parse(read_text_file(settingsPath));
        if (!j.is_object()) throw std::runtime_error("a raiz do settings.json não é um objeto");
        bool migrated = false;
        const fs::path ownColdClient = autodetect_coldclient_dir();
        // Um campo com tipo errado (editado à mão) fica no padrão sem derrubar a leitura dos outros
        auto get_bool = [&](const char* key, bool def) {
            auto it = j.find(key);
            return (it != j.end() && it->is_boolean()) ? it->get<bool>() : def;
        };
        auto get_int = [&](const char* key, int64_t def) -> int64_t {
            auto it = j.find(key);
            return (it != j.end() && it->is_number_integer()) ? it->get<int64_t>() : def;
        };

        if (j.contains("coldclient_dir") && j["coldclient_dir"].is_string()) {
            outSettings.coldClientDir = utf8_to_wide(j["coldclient_dir"].get<std::string>());
        }
        // Migra automaticamente de caminhos inexistentes ou pastas externas antigas do NucleusApp assim que o runtime\steam do próprio SplitForge existir
        const std::string ccLower = to_lower_ascii(wide_to_utf8(outSettings.coldClientDir.wstring()));
        const bool ccMissing      = outSettings.coldClientDir.empty() ||
                                    !fs::exists(outSettings.coldClientDir / L"steamclient64.dll", ec);
        const bool ccLegacyExt    = (ccLower.find("nucleusapp") != std::string::npos);
        if (!ownColdClient.empty() && (ccMissing || ccLegacyExt)) {
            outSettings.coldClientDir = ownColdClient;
            if (ccLegacyExt) migrated = true;
        } else if (outSettings.coldClientDir.empty()) {
            outSettings.coldClientDir = ownColdClient;
        }

        if (j.contains("goldberg_dir") && j["goldberg_dir"].is_string()) {
            outSettings.goldbergDir = utf8_to_wide(j["goldberg_dir"].get<std::string>());
        }
        const std::string gbLower = to_lower_ascii(wide_to_utf8(outSettings.goldbergDir.wstring()));
        if (gbLower.find("nucleusapp") != std::string::npos) {
            outSettings.goldbergDir = autodetect_goldberg_dir();
            migrated = true;
        } else if (outSettings.goldbergDir.empty()) {
            outSettings.goldbergDir = autodetect_goldberg_dir();
        }
        if (j.contains("custom_instance_root") && j["custom_instance_root"].is_string()) {
            outSettings.customInstanceRoot = utf8_to_wide(j["custom_instance_root"].get<std::string>());
        }
        outSettings.keepPlayerSaves           = get_bool("keep_player_saves", true);
        outSettings.steamAccountOffset        = static_cast<int>(std::clamp<int64_t>(get_int("steam_account_offset", 0), 0, 1000));
        outSettings.autoBroadcastLocalSubnets = get_bool("auto_broadcast_local_subnets", true);
        outSettings.aspectFitMode             = static_cast<int>(std::clamp<int64_t>(get_int("aspect_fit_mode", 0), 0, 4));
        outSettings.simultaneousLaunch        = get_bool("simultaneous_launch", true);
        outSettings.lowPowerMode              = get_bool("low_power_mode", true);
        outSettings.uiScalePercent            = static_cast<int>(std::clamp<int64_t>(get_int("ui_scale_percent", 0), 0, 175));
        if (j.contains("remote_peer_ips") && j["remote_peer_ips"].is_array()) {
            for (const auto& s : j["remote_peer_ips"]) {
                if (s.is_string() && !s.get<std::string>().empty()) {
                    outSettings.remotePeerIps.push_back(s.get<std::string>());
                }
            }
        }
        outSettings.repositionMod   = static_cast<uint32_t>(std::clamp<int64_t>(get_int("reposition_mod", 0x0002), 0, 0xFFFF));
        outSettings.repositionVk    = static_cast<uint32_t>(std::clamp<int64_t>(get_int("reposition_vk", 'R'), 1, 0xFE));
        outSettings.stopAllMod      = static_cast<uint32_t>(std::clamp<int64_t>(get_int("stop_all_mod", 0x0002), 0, 0xFFFF));
        outSettings.stopAllVk       = static_cast<uint32_t>(std::clamp<int64_t>(get_int("stop_all_vk", 'Q'), 1, 0xFE));

        if (j.contains("extra_steam_libraries") && j["extra_steam_libraries"].is_array()) {
            for (const auto& s : j["extra_steam_libraries"]) {
                if (s.is_string()) outSettings.extraSteamLibraries.push_back(utf8_to_wide(s.get<std::string>()));
            }
        }
        if (j.contains("custom_scan_folders") && j["custom_scan_folders"].is_array()) {
            for (const auto& s : j["custom_scan_folders"]) {
                if (s.is_string()) outSettings.customScanFolders.push_back(utf8_to_wide(s.get<std::string>()));
            }
        }
        if (j.contains("manual_executables") && j["manual_executables"].is_array()) {
            for (const auto& s : j["manual_executables"]) {
                if (s.is_string()) outSettings.manualExecutables.push_back(utf8_to_wide(s.get<std::string>()));
            }
        }
        if (j.contains("hidden_game_ids") && j["hidden_game_ids"].is_array()) {
            for (const auto& s : j["hidden_game_ids"]) {
                if (s.is_string() && !s.get<std::string>().empty()) {
                    outSettings.hiddenGameIds.push_back(s.get<std::string>());
                }
            }
        }
        outSettings.autoScanExternalGames = get_bool("auto_scan_external_games", true);
        if (migrated) {
            save_settings(settingsPath, outSettings);
            Logger::instance().info("Library", "Migrated settings.json to SplitForge's self-contained runtime\\steam.");
        }
        return true;
    } catch (const std::exception& e) {
        Logger::instance().warn("Library", std::string("settings.json ilegível (cópia guardada em .bad): ") + e.what());
        keep_bad_copy();
        outSettings = AppSettings{};
        outSettings.coldClientDir = autodetect_coldclient_dir();
        outSettings.goldbergDir   = autodetect_goldberg_dir();
        return false;
    }
}

bool GameLibrary::save_settings(const fs::path& settingsPath, const AppSettings& settings) {
    settingsPath_ = settingsPath;
    std::error_code ec;
    fs::create_directories(settingsPath.parent_path(), ec);

    nlohmann::json j;
    j["coldclient_dir"]       = wide_to_utf8(settings.coldClientDir.wstring());
    j["goldberg_dir"]         = wide_to_utf8(settings.goldbergDir.wstring());
    j["custom_instance_root"] = wide_to_utf8(settings.customInstanceRoot.wstring());
    j["keep_player_saves"]            = settings.keepPlayerSaves;
    j["steam_account_offset"]         = settings.steamAccountOffset;
    j["auto_broadcast_local_subnets"] = settings.autoBroadcastLocalSubnets;
    j["aspect_fit_mode"]              = settings.aspectFitMode;
    j["simultaneous_launch"]          = settings.simultaneousLaunch;
    j["low_power_mode"]               = settings.lowPowerMode;
    j["ui_scale_percent"]             = settings.uiScalePercent;
    j["remote_peer_ips"]              = settings.remotePeerIps;
    j["reposition_mod"]               = settings.repositionMod;
    j["reposition_vk"]        = settings.repositionVk;
    j["stop_all_mod"]         = settings.stopAllMod;
    j["stop_all_vk"]          = settings.stopAllVk;

    j["extra_steam_libraries"] = nlohmann::json::array();
    for (const auto& p : settings.extraSteamLibraries) j["extra_steam_libraries"].push_back(wide_to_utf8(p.wstring()));
    j["custom_scan_folders"] = nlohmann::json::array();
    for (const auto& p : settings.customScanFolders) j["custom_scan_folders"].push_back(wide_to_utf8(p.wstring()));
    j["manual_executables"] = nlohmann::json::array();
    for (const auto& p : settings.manualExecutables) j["manual_executables"].push_back(wide_to_utf8(p.wstring()));
    j["hidden_game_ids"]          = settings.hiddenGameIds;
    j["auto_scan_external_games"] = settings.autoScanExternalGames;

    return write_text_atomic(settingsPath, j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
}

std::vector<fs::path> GameLibrary::parse_library_folders_vdf(const fs::path& vdfPath) {
    std::vector<fs::path> roots;
    const std::string content = read_text_file(vdfPath);
    if (content.empty()) return roots;

    VdfNode root;
    std::string err;
    if (!parse_vdf(content, root, &err)) {
        Logger::instance().warn("Library", "VDF parse error on " + wide_to_utf8(vdfPath.wstring()) + ": " + err);
        return roots;
    }

    const VdfNode* lf = root.find_child_ci("libraryfolders");
    if (!lf) lf = &root;

    std::set<std::string> seen;
    auto push_unique = [&](const fs::path& p) {
        if (p.empty()) return;
        const std::string k = normalize_path_key(p);
        if (seen.insert(k).second) roots.push_back(p);
    };

    for (const auto& [k, child] : lf->children) {
        if (auto p = child.find_value_ci("path")) {
            push_unique(utf8_to_wide(*p));
        }
    }
    // Formato antigo do libraryfolders.vdf: chaves numéricas apontando direto para caminhos
    for (const auto& [k, v] : lf->values) {
        if (!k.empty() && std::all_of(k.begin(), k.end(), [](unsigned char c) { return std::isdigit(c); })) {
            push_unique(utf8_to_wide(v));
        }
    }
    return roots;
}

bool GameLibrary::parse_app_manifest_acf(const fs::path& acfPath, const fs::path& libraryRoot, GameEntry& outEntry) {
    const std::string content = read_text_file(acfPath);
    if (content.empty()) return false;

    VdfNode root;
    if (!parse_vdf(content, root)) return false;

    const VdfNode* state = root.find_child_ci("AppState");
    if (!state) return false;

    auto appidStr   = state->find_value_ci("appid");
    auto nameStr    = state->find_value_ci("name");
    auto installStr = state->find_value_ci("installdir");
    if (!appidStr || !nameStr || !installStr) return false;
    const std::string nameUtf8    = ensure_valid_utf8(*nameStr);
    const std::string installUtf8 = ensure_valid_utf8(*installStr);

    uint32_t appId = 0;
    try {
        appId = static_cast<uint32_t>(std::stoul(*appidStr));
    } catch (...) {
        return false;
    }
    // Pula o Steamworks Common Redistributables (228980)
    if (appId == 228980) return false;

    // Confere se o StateFlags da Steam inclui StateFullyInstalled (bit 4), quando presente
    if (auto sfStr = state->find_value_ci("StateFlags")) {
        try {
            const unsigned long flags = std::stoul(*sfStr);
            if ((flags & 4ul) == 0) return false;
        } catch (...) {}
    }

    fs::path dir = libraryRoot / L"steamapps" / L"common" / utf8_to_wide(installUtf8);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return false;

    const fs::path exe = pick_main_executable(dir);
    if (exe.empty()) return false;
    const PeArch arch = detect_pe_arch(exe);
    if (arch == PeArch::Unknown) return false;

    outEntry = GameEntry{};
    outEntry.id              = "steam_" + std::to_string(appId);
    outEntry.name            = nameUtf8;
    outEntry.steamAppId      = appId;
    outEntry.source          = GameSource::Steam;
    outEntry.installDir      = dir;
    outEntry.executablePath  = exe;
    outEntry.steamApiRelPath = find_steam_api_relative(dir);
    outEntry.engineHint      = detect_engine_hint(dir, outEntry.executablePath);
    outEntry.arch            = arch;
    detect_network_hints(outEntry);
    return true;
}

std::vector<fs::path> GameLibrary::discover_steam_library_roots(const AppSettings& settings) {
    std::vector<fs::path> steamInstallCandidates;
    std::error_code ec;

    // 1. Verifica HKCU\Software\Valve\Steam (validando que ele tem mesmo o libraryfolders.vdf!)
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD bytes = sizeof(buf);
        DWORD type = 0;
        if (RegQueryValueExW(hKey, L"SteamPath", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            fs::path regPath(buf);
            if (fs::exists(regPath / L"steamapps" / L"libraryfolders.vdf", ec)) {
                steamInstallCandidates.push_back(regPath);
            } else {
                Logger::instance().warn(
                    "Library",
                    "HKCU\\Software\\Valve\\Steam\\SteamPath points to a non-Steam path (" +
                        wide_to_utf8(regPath.wstring()) + "); falling back to standard Steam locations.");
            }
        }
        RegCloseKey(hKey);
    }

    // 2. Raízes padrão da Steam como reserva (nunca bloqueadas por um SteamPath corrompido no HKCU)
    const wchar_t* defaults[] = {
        L"C:\\Program Files (x86)\\Steam",
        L"C:\\Program Files\\Steam",
        L"D:\\Steam",
        L"E:\\Steam",
    };
    for (const wchar_t* p : defaults) {
        if (fs::exists(fs::path(p) / L"steamapps" / L"libraryfolders.vdf", ec)) {
            steamInstallCandidates.push_back(p);
        }
    }

    std::vector<fs::path> libs;
    std::set<std::string> seen;
    auto add_lib = [&](const fs::path& p) {
        if (!fs::exists(p / L"steamapps", ec)) return;
        const std::string key = normalize_path_key(p);
        if (seen.insert(key).second) libs.push_back(p);
    };

    for (const auto& steamRoot : steamInstallCandidates) {
        add_lib(steamRoot);
        for (const auto& p : parse_library_folders_vdf(steamRoot / L"steamapps" / L"libraryfolders.vdf")) {
            add_lib(p);
        }
    }

    // Pastas SteamLibrary avulsas comuns + extras configurados pelo usuário
    for (const wchar_t* extra : {L"D:\\SteamLibrary", L"E:\\SteamLibrary", L"F:\\SteamLibrary"}) {
        add_lib(extra);
    }
    for (const auto& extra : settings.extraSteamLibraries) {
        add_lib(extra);
    }

    return libs;
}

GameEntry GameLibrary::build_entry_from_exe(const fs::path& exePath, GameSource src) {
    GameEntry e{};
    e.executablePath  = exePath;
    e.installDir      = exePath.parent_path();
    e.name            = wide_to_utf8(exePath.stem().wstring());
    e.id              = make_stable_id("custom", e.name, exePath);
    e.source          = src;
    e.steamAppId      = 0;
    e.arch            = detect_pe_arch(exePath);
    e.steamApiRelPath = find_steam_api_relative(e.installDir);
    e.engineHint      = detect_engine_hint(e.installDir, exePath);
    detect_network_hints(e);
    return e;
}

std::vector<GameEntry> GameLibrary::scan_all_games(const AppSettings& settings,
                                                   const fs::path& cachePathOverride,
                                                   bool forceRescan) {
    const uint64_t tStart = GetTickCount64();
    std::vector<GameEntry> games;
    std::set<std::string> seenInstallDirs;
    std::set<std::string> seenExes;
    std::set<std::string> seenIds;
    std::unordered_set<std::string> hiddenIds(settings.hiddenGameIds.begin(), settings.hiddenGameIds.end());
    std::error_code ec;

    // Migração única dos IDs antigos (ver run_legacy_id_migration): só quando o settings.json é conhecido
    const bool migrateIds = !settingsPath_.empty();
    IdMigrationMap idMigrations =
        migrateIds ? load_id_migration_map(settingsPath_.parent_path() / L"id_migration.json") : IdMigrationMap{};
    for (const auto& [legacy, rec] : idMigrations) {
        if (hiddenIds.count(legacy)) hiddenIds.insert(rec.newId);
    }
    std::set<std::string> legacySeenIds;
    IdMigrationMap legacyCandidates;

    auto assign_unique_id = [&](GameEntry& g) {
        if (seenIds.insert(g.id).second) return;
        // Colisão: primeiro tenta um sufixo estável derivado do caminho do exe (não depende da ordem da varredura)
        {
            std::string cand = g.id + "_" + stable_path_hash8(g.executablePath.empty() ? g.installDir : g.executablePath);
            if (seenIds.insert(cand).second) {
                g.id = std::move(cand);
                return;
            }
        }
        std::string base = g.id;
        for (int n = 2; n < 1000; ++n) {
            std::string cand = base + "_" + std::to_string(n);
            if (seenIds.insert(cand).second) {
                g.id = std::move(cand);
                return;
            }
        }
    };
    auto ensure_unique_id = [&](GameEntry& g) {
        if (g.id.empty()) g.id = make_stable_id("folder", g.name, g.installDir);
        // ID que a versão antiga daria a este jogo: slug + _2/_3 na mesma ordem de varredura
        std::string legacy = legacy_base_id(g);
        if (!legacySeenIds.insert(legacy).second) {
            for (int n = 2; n < 1000; ++n) {
                std::string cand = legacy + "_" + std::to_string(n);
                if (legacySeenIds.insert(cand).second) {
                    legacy = std::move(cand);
                    break;
                }
            }
        }
        assign_unique_id(g);
        if (legacy != g.id) {
            legacyCandidates.try_emplace(legacy, IdMigrationRec{g.id, g.installDir, false});
            if (hiddenIds.count(legacy)) hiddenIds.insert(g.id);  // oculto pelo ID antigo continua oculto
        }
    };

    // Cache persistente da biblioteca (invalidado automaticamente por jogo pelo mtime do .acf / installDir)
    constexpr int kLibraryCacheSchema = 7;  // 7: IDs estáveis com hash para nomes não-ASCII
    struct CachedRec {
        int64_t   acfMtime = 0;
        int64_t   dirMtime = 0;
        GameEntry entry;
        int64_t   exeStamp = 0;  // data da pasta do .exe + data do .exe (OnlineFix/SDKs ficam ali, fora da pasta de cima)
    };
    // Antes só a pasta de cima do jogo era conferida: OnlineFix ou .exe novo em Binaries\Win64 não mudam a data dela
    // e o cache devolvia as marcas velhas
    auto exe_stamp = [](const GameEntry& g) -> int64_t {
        if (g.executablePath.empty()) return 0;
        return get_mtime_ticks(g.executablePath.parent_path()) * 31 + get_mtime_ticks(g.executablePath);
    };
    auto make_rec = [&](int64_t acfMt, int64_t dirMt, const GameEntry& g) {
        CachedRec r{acfMt, dirMt, g};
        r.exeStamp = exe_stamp(g);
        return r;
    };
    auto exe_unchanged = [&](const CachedRec& r) { return r.exeStamp != 0 && r.exeStamp == exe_stamp(r.entry); };
    const fs::path cachePath = cachePathOverride.empty()
                                   ? (Logger::default_app_data_root() / L"library_cache.json")
                                   : cachePathOverride;
    std::unordered_map<std::string, CachedRec> oldCache;
    std::unordered_map<std::string, CachedRec> newCache;
    // Pastas recusadas (não são jogo): chave -> {carimbo das datas, quando foi conferida}. Antes não iam para o cache
    // e eram vasculhadas de novo a cada busca.
    struct RejectedRec {
        int64_t stamp = 0;
        int64_t at    = 0;
    };
    std::unordered_map<std::string, RejectedRec> oldRejected;
    std::unordered_map<std::string, RejectedRec> newRejected;
    const int64_t nowUnix = static_cast<int64_t>(std::time(nullptr));
    // Data da pasta + datas das subpastas diretas: um .exe novo em bin\ ou Binaries\ muda o carimbo
    auto rejected_stamp = [](const fs::path& dir) -> int64_t {
        int64_t st = get_mtime_ticks(dir);
        std::error_code sec;
        for (const auto& e : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, sec)) {
            std::error_code dec;
            if (e.is_directory(dec)) st = st * 31 + get_mtime_ticks(e.path());
        }
        return st;
    };
    bool cacheDirty = forceRescan;

    if (!forceRescan && fs::exists(cachePath, ec)) {
        try {
            auto cj = nlohmann::json::parse(read_text_file(cachePath));
            if (cj.value("schema_version", 0) == kLibraryCacheSchema && cj.contains("entries") && cj["entries"].is_array()) {
                for (const auto& item : cj["entries"]) {
                    CachedRec rec;
                    rec.acfMtime              = item.value("acf_mtime", int64_t{0});
                    rec.dirMtime              = item.value("dir_mtime", int64_t{0});
                    rec.exeStamp              = item.value("exe_stamp", int64_t{0});
                    rec.entry.id              = item.value("id", "");
                    rec.entry.name            = item.value("name", "");
                    rec.entry.steamAppId      = item.value("steam_app_id", 0u);
                    rec.entry.source          = static_cast<GameSource>(item.value("source", 0));
                    rec.entry.installDir      = utf8_to_wide(item.value("install_dir", ""));
                    rec.entry.executablePath  = utf8_to_wide(item.value("exe_path", ""));
                    rec.entry.steamApiRelPath = item.value("steam_api_rel", "");
                    rec.entry.engineHint      = item.value("engine", "generic");
                    rec.entry.arch            = static_cast<PeArch>(item.value("arch", 0));
                    rec.entry.hasOnlineFix    = item.value("has_onlinefix", false);
                    rec.entry.hasCloudNetSdk  = item.value("has_cloud_net", false);
                    rec.entry.hasEosSdk       = item.value("has_eos", false);
                    rec.entry.hasGalaxySdk    = item.value("has_galaxy", false);
                    rec.entry.hasPhotonSdk    = item.value("has_photon", false);
                    rec.entry.hasDirectLanSdk = item.value("has_direct_lan", false);
                    rec.entry.hasSteamStubDrm = item.value("has_steamstub_drm", false);
                    const std::string key     = item.value("key", "");
                    if (!key.empty() && !rec.entry.executablePath.empty() && rec.entry.arch != PeArch::Unknown) {
                        oldCache[key] = std::move(rec);
                    }
                }
                if (cj.contains("rejected") && cj["rejected"].is_array()) {
                    for (const auto& item : cj["rejected"]) {
                        const std::string key = item.value("key", "");
                        if (!key.empty()) oldRejected[key] = RejectedRec{item.value("stamp", int64_t{0}), item.value("at", int64_t{0})};
                    }
                }
            } else {
                cacheDirty = true;
            }
        } catch (...) {
            cacheDirty = true;
        }
    }

    int cacheHits = 0;
    int cacheMisses = 0;

    // Scanner de jogos por pasta compartilhado, com cache + validação de assinatura
    auto try_add_folder_game = [&](const fs::path& subDir,
                                   const std::string& displayNameOverride,
                                   const fs::path& explicitExeHint,
                                   bool requireFingerprint,
                                   bool strictFingerprint) {
        std::error_code lec;
        if (!fs::is_directory(subDir, lec)) return;
        const std::string dirKey = normalize_path_key(subDir);
        if (seenInstallDirs.count(dirKey)) return;

        const std::string cKey = "dir:" + dirKey;
        const int64_t dirMt = get_mtime_ticks(subDir);
        auto it = oldCache.find(cKey);
        if (it != oldCache.end() && it->second.dirMtime == dirMt && exe_unchanged(it->second) &&
            fs::is_regular_file(it->second.entry.executablePath, lec) &&
            !is_helper_exe_name(to_lower_ascii(wide_to_utf8(it->second.entry.executablePath.filename().wstring())))) {
            GameEntry g = it->second.entry;
            if (!displayNameOverride.empty()) g.name = displayNameOverride;
            if (!seenExes.insert(normalize_path_key(g.executablePath)).second) return;
            seenInstallDirs.insert(dirKey);
            ensure_unique_id(g);
            newCache[cKey] = make_rec(0, dirMt, g);
            if (!hiddenIds.count(g.id)) games.push_back(std::move(g));
            ++cacheHits;
            return;
        }

        // Já recusada e nada mudou (vale por 24 h, para pegar mudanças mais fundas)
        const std::string rKey = std::string("rej:") + (requireFingerprint ? "1" : "0") + (strictFingerprint ? "1" : "0") +
                                 ":" + dirKey;
        const int64_t rStamp = rejected_stamp(subDir);
        if (auto rit = oldRejected.find(rKey); rit != oldRejected.end() && rit->second.stamp == rStamp &&
                                               nowUnix - rit->second.at < 24 * 3600 && nowUnix >= rit->second.at) {
            newRejected[rKey] = rit->second;
            return;
        }
        auto recusar = [&]() {
            newRejected[rKey] = RejectedRec{rStamp, nowUnix};
            cacheDirty = true;
        };
        g_folderProbes.fetch_add(1);
        fs::path exe;
        if (!explicitExeHint.empty() && fs::is_regular_file(explicitExeHint, lec) &&
            detect_pe_arch(explicitExeHint) != PeArch::Unknown) {
            exe = explicitExeHint;
        } else {
            exe = pick_main_executable(subDir);
        }
        if (exe.empty()) {
            recusar();
            return;
        }
        if (requireFingerprint && !has_real_game_fingerprint(subDir, exe, strictFingerprint)) {
            recusar();
            return;
        }
        if (!seenExes.insert(normalize_path_key(exe)).second) return;

        GameEntry g;
        g.name            = !displayNameOverride.empty()
                                ? displayNameOverride
                                : wide_to_utf8(subDir.filename().wstring());
        g.id              = make_stable_id("folder", g.name, subDir);
        g.source          = GameSource::Folder;
        g.installDir      = subDir;
        g.executablePath  = exe;
        g.arch            = detect_pe_arch(exe);
        g.steamApiRelPath = find_steam_api_relative(subDir);
        g.engineHint      = detect_engine_hint(subDir, exe);
        detect_network_hints(g);
        seenInstallDirs.insert(dirKey);
        ensure_unique_id(g);
        newCache[cKey] = make_rec(0, dirMt, g);
        if (!hiddenIds.count(g.id)) games.push_back(std::move(g));
        ++cacheMisses;
        cacheDirty = true;
    };

    // 1. Manifestos da Steam (.acf) em todas as bibliotecas Steam descobertas
    const auto steamLibs = discover_steam_library_roots(settings);
    for (const auto& lib : steamLibs) {
        const fs::path steamapps = lib / L"steamapps";
        if (!fs::exists(steamapps, ec)) continue;

        for (const auto& entry : fs::directory_iterator(steamapps, fs::directory_options::skip_permission_denied, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string fn = to_lower_ascii(wide_to_utf8(entry.path().filename().wstring()));
            if (fn.rfind("appmanifest_", 0) == 0 && fn.ends_with(".acf")) {
                const std::string cKey = "acf:" + normalize_path_key(entry.path());
                const int64_t acfMt = get_mtime_ticks(entry.path());
                auto it = oldCache.find(cKey);
                if (it != oldCache.end() && it->second.acfMtime == acfMt && exe_unchanged(it->second) &&
                    fs::is_regular_file(it->second.entry.executablePath, ec) &&
                    get_mtime_ticks(it->second.entry.installDir) == it->second.dirMtime) {
                    GameEntry g = it->second.entry;
                    seenInstallDirs.insert(normalize_path_key(g.installDir));
                    seenExes.insert(normalize_path_key(g.executablePath));
                    ensure_unique_id(g);
                    newCache[cKey] = make_rec(acfMt, it->second.dirMtime, g);
                    if (!hiddenIds.count(g.id)) games.push_back(std::move(g));
                    ++cacheHits;
                    continue;
                }

                GameEntry g;
                if (parse_app_manifest_acf(entry.path(), lib, g) && !g.executablePath.empty()) {
                    const int64_t dirMt = get_mtime_ticks(g.installDir);
                    seenInstallDirs.insert(normalize_path_key(g.installDir));
                    seenExes.insert(normalize_path_key(g.executablePath));
                    ensure_unique_id(g);
                    newCache[cKey] = make_rec(acfMt, dirMt, g);
                    if (!hiddenIds.count(g.id)) games.push_back(std::move(g));
                    ++cacheMisses;
                    cacheDirty = true;
                }
            }
        }

        // Pastas sem manifesto / não Steam dentro de steamapps/common: exigem assinatura de jogo ESTRITA
        // para que pastas que sobraram de desinstalações (como stubs de modengine2/tokeer_launcher) NUNCA apareçam como jogos fantasmas!
        const fs::path commonDir = steamapps / L"common";
        if (fs::exists(commonDir, ec)) {
            for (const auto& sub : fs::directory_iterator(commonDir, fs::directory_options::skip_permission_denied, ec)) {
                if (!sub.is_directory(ec)) continue;
                const std::string low = to_lower_ascii(wide_to_utf8(sub.path().filename().wstring()));
                if (is_non_game_top_folder(low)) continue;
                try_add_folder_game(sub.path(), {}, {}, /*requireFingerprint=*/true, /*strictFingerprint=*/true);
            }
        }
    }

    // 2. Descobre automaticamente jogos externos e baixados fora da Steam (Epic, GOG, Ubisoft, Xbox/Game Pass, Games/Jogos, pastas avulsas)
    if (settings.autoScanExternalGames) {
        // 2a. Manifestos da Epic Games Store (%ProgramData%\Epic\EpicGamesLauncher\Data\Manifests\*.item)
        const fs::path epicManifests = L"C:\\ProgramData\\Epic\\EpicGamesLauncher\\Data\\Manifests";
        if (fs::is_directory(epicManifests, ec)) {
            for (const auto& ent : fs::directory_iterator(epicManifests, fs::directory_options::skip_permission_denied, ec)) {
                if (!ent.is_regular_file(ec)) continue;
                if (to_lower_ascii(wide_to_utf8(ent.path().extension().wstring())) != ".item") continue;
                try {
                    auto ej = nlohmann::json::parse(read_text_file(ent.path()));
                    if (ej.value("bIsIncompleteInstall", false)) continue;
                    const std::string installLoc = ej.value("InstallLocation", "");
                    const std::string dispName   = ej.value("DisplayName", "");
                    const std::string launchExe  = ej.value("LaunchExecutable", "");
                    if (installLoc.empty()) continue;
                    const fs::path dir = utf8_to_wide(installLoc);
                    fs::path exeHint;
                    if (!launchExe.empty()) exeHint = dir / utf8_to_wide(launchExe);
                    try_add_folder_game(dir, dispName, exeHint, /*requireFingerprint=*/false, false);
                } catch (...) {}
            }
        }

        // 2b. Registro do GOG Galaxy (HKLM\SOFTWARE\WOW6432Node\GOG.com\Games\*)
        {
            HKEY hGog = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\GOG.com\\Games", 0, KEY_READ, &hGog) == ERROR_SUCCESS) {
                wchar_t subName[256]{};
                for (DWORD idx = 0;; ++idx) {
                    DWORD nameLen = 256;
                    if (RegEnumKeyExW(hGog, idx, subName, &nameLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                    HKEY hSub = nullptr;
                    if (RegOpenKeyExW(hGog, subName, 0, KEY_READ, &hSub) != ERROR_SUCCESS) continue;
                    const std::string pathStr = read_reg_string(hSub, L"path");
                    const std::string nameStr = read_reg_string(hSub, L"gameName");
                    const std::string exeStr  = read_reg_string(hSub, L"exe");
                    RegCloseKey(hSub);
                    if (!pathStr.empty()) {
                        try_add_folder_game(utf8_to_wide(pathStr), nameStr,
                                            exeStr.empty() ? fs::path{} : fs::path(utf8_to_wide(exeStr)),
                                            /*requireFingerprint=*/false, false);
                    }
                }
                RegCloseKey(hGog);
            }
        }

        // 2c. Registro do Ubisoft Connect (HKLM\SOFTWARE\WOW6432Node\Ubisoft\Launcher\Installs\*)
        {
            HKEY hUbi = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Ubisoft\\Launcher\\Installs", 0, KEY_READ, &hUbi) == ERROR_SUCCESS) {
                wchar_t subName[256]{};
                for (DWORD idx = 0;; ++idx) {
                    DWORD nameLen = 256;
                    if (RegEnumKeyExW(hUbi, idx, subName, &nameLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                    HKEY hSub = nullptr;
                    if (RegOpenKeyExW(hUbi, subName, 0, KEY_READ, &hSub) != ERROR_SUCCESS) continue;
                    const std::string dirStr = read_reg_string(hSub, L"InstallDir");
                    RegCloseKey(hSub);
                    if (!dirStr.empty()) {
                        fs::path p = utf8_to_wide(dirStr);
                        if (!p.has_filename()) p = p.parent_path();
                        try_add_folder_game(p, {}, {}, /*requireFingerprint=*/false, false);
                    }
                }
                RegCloseKey(hUbi);
            }
        }

        // 2d. Pastas padrão de bibliotecas externas de jogos em todas as unidades fixas + perfil do usuário
        wchar_t sysDrive = L'C';
        const auto fixedDrives = discover_fixed_drives(sysDrive);
        std::vector<fs::path> containerDirs;
        std::set<std::string> seenContainers;
        auto push_container = [&](const fs::path& d) {
            if (d.empty() || !fs::is_directory(d, ec)) return;
            const std::string k = normalize_path_key(d);
            if (seenContainers.insert(k).second) containerDirs.push_back(d);
        };

        static const wchar_t* kGameContainers[] = {
            L"Games", L"Jogos", L"PC Games", L"XboxGames", L"jogos gamepass",
            L"Epic Games", L"GOG Games", L"EA Games", L"Origin Games", L"Ubisoft",
        };
        for (const auto& drv : fixedDrives) {
            for (const wchar_t* c : kGameContainers) {
                push_container(drv / c);
            }
        }
        wchar_t userProf[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"USERPROFILE", userProf, MAX_PATH) > 0) {
            const fs::path up(userProf);
            push_container(up / L"Games");
            push_container(up / L"Jogos");
        }

        for (const auto& container : containerDirs) {
            for (const auto& sub : fs::directory_iterator(container, fs::directory_options::skip_permission_denied, ec)) {
                if (!sub.is_directory(ec)) continue;
                const std::string low = to_lower_ascii(wide_to_utf8(sub.path().filename().wstring()));
                if (is_non_game_top_folder(low) || looks_like_dev_repo_dir(sub.path())) continue;
                try_add_folder_game(sub.path(), {}, {}, /*requireFingerprint=*/true, /*strictFingerprint=*/false);
            }
        }

        // 2e. Busca inteligente de 1º nível com assinatura em unidades que não são do sistema (ex.: D:\DB Sparking, D:\Black Ops 2)
        //     e pastas de jogos avulsas na Área de Trabalho (ex.: Desktop\Card Wars, Desktop\Black Ops 2)
        auto scan_fingerprinted_root = [&](const fs::path& rootDir) {
            if (!fs::is_directory(rootDir, ec)) return;
            for (const auto& sub : fs::directory_iterator(rootDir, fs::directory_options::skip_permission_denied, ec)) {
                if (!sub.is_directory(ec)) continue;
                const std::string low = to_lower_ascii(wide_to_utf8(sub.path().filename().wstring()));
                if (is_non_game_top_folder(low)) continue;
                if (seenContainers.count(normalize_path_key(sub.path()))) continue;
                if (looks_like_dev_repo_dir(sub.path())) continue;
                try_add_folder_game(sub.path(), {}, {}, /*requireFingerprint=*/true, /*strictFingerprint=*/true);
            }
        };

        for (const auto& drv : fixedDrives) {
            const std::wstring ds = drv.wstring();
            if (!ds.empty() && static_cast<wchar_t>(std::towupper(ds[0])) == sysDrive) continue;
            // Nunca trata as pastas internas de uma unidade portátil do RetroBat como jogos de PC avulsos
            if (fs::exists(drv / L"RetroBat.exe", ec) ||
                fs::exists(drv / L"emulationstation" / L"emulationstation.exe", ec)) {
                continue;
            }
            scan_fingerprinted_root(drv);
        }
        if (userProf[0] != L'\0') {
            scan_fingerprinted_root(fs::path(userProf) / L"Desktop");
        }
    }

    // 3. Pastas personalizadas do usuário (+ Pasta: aceita selecionar UMA pasta-mãe de biblioteca OU uma única pasta de jogo direto!)
    for (const auto& folder : settings.customScanFolders) {
        if (!fs::is_directory(folder, ec)) continue;
        bool hasDirectExe = false;
        for (const auto& ent : fs::directory_iterator(folder, fs::directory_options::skip_permission_denied, ec)) {
            if (!ent.is_regular_file(ec)) continue;
            if (to_lower_ascii(wide_to_utf8(ent.path().extension().wstring())) != ".exe") continue;
            const std::string fn = to_lower_ascii(wide_to_utf8(ent.path().filename().wstring()));
            if (!is_helper_exe_name(fn) && detect_pe_arch(ent.path()) != PeArch::Unknown) {
                hasDirectExe = true;
                break;
            }
        }
        if (hasDirectExe || fs::exists(folder / L"Engine" / L"Binaries", ec) ||
            is_xbox_package_content_dir(folder / L"Content")) {
            try_add_folder_game(folder, {}, {}, /*requireFingerprint=*/false, false);
        } else {
            for (const auto& sub : fs::directory_iterator(folder, fs::directory_options::skip_permission_denied, ec)) {
                if (!sub.is_directory(ec)) continue;
                try_add_folder_game(sub.path(), {}, {}, /*requireFingerprint=*/false, false);
            }
        }
    }

    // 4. Executáveis adicionados manualmente (qualquer jogo de Windows)
    for (const auto& exe : settings.manualExecutables) {
        if (!fs::is_regular_file(exe, ec)) continue;
        const std::string exeKey = normalize_path_key(exe);
        if (!seenExes.insert(exeKey).second) continue;

        const std::string cKey = "exe:" + exeKey;
        const int64_t dirMt = get_mtime_ticks(exe.parent_path());
        auto it = oldCache.find(cKey);
        if (it != oldCache.end() && it->second.dirMtime == dirMt && exe_unchanged(it->second)) {
            GameEntry g = it->second.entry;
            ensure_unique_id(g);
            newCache[cKey] = make_rec(0, dirMt, g);
            if (!hiddenIds.count(g.id)) games.push_back(std::move(g));
            ++cacheHits;
            continue;
        }
        GameEntry g = build_entry_from_exe(exe, GameSource::Manual);
        ensure_unique_id(g);
        newCache[cKey] = make_rec(0, dirMt, g);
        if (!hiddenIds.count(g.id)) games.push_back(std::move(g));
        ++cacheMisses;
        cacheDirty = true;
    }

    if (cacheDirty || newCache.size() != oldCache.size() || newRejected.size() != oldRejected.size()) {
        fs::create_directories(cachePath.parent_path(), ec);
        nlohmann::json cj;
        cj["schema_version"] = kLibraryCacheSchema;
        cj["entries"] = nlohmann::json::array();
        for (const auto& [k, rec] : newCache) {
            cj["entries"].push_back({
                {"key",            k},
                {"acf_mtime",      rec.acfMtime},
                {"dir_mtime",      rec.dirMtime},
                {"exe_stamp",      rec.exeStamp},
                {"id",             rec.entry.id},
                {"name",           rec.entry.name},
                {"steam_app_id",   rec.entry.steamAppId},
                {"source",         static_cast<int>(rec.entry.source)},
                {"install_dir",    wide_to_utf8(rec.entry.installDir.wstring())},
                {"exe_path",       wide_to_utf8(rec.entry.executablePath.wstring())},
                {"steam_api_rel",  rec.entry.steamApiRelPath},
                {"engine",         rec.entry.engineHint},
                {"arch",           static_cast<int>(rec.entry.arch)},
                {"has_onlinefix",     rec.entry.hasOnlineFix},
                {"has_cloud_net",     rec.entry.hasCloudNetSdk},
                {"has_eos",           rec.entry.hasEosSdk},
                {"has_galaxy",        rec.entry.hasGalaxySdk},
                {"has_photon",        rec.entry.hasPhotonSdk},
                {"has_direct_lan",    rec.entry.hasDirectLanSdk},
                {"has_steamstub_drm", rec.entry.hasSteamStubDrm},
            });
        }
        cj["rejected"] = nlohmann::json::array();
        for (const auto& [k, r] : newRejected) {
            cj["rejected"].push_back({{"key", k}, {"stamp", r.stamp}, {"at", r.at}});
        }
        write_text_atomic(cachePath, cj.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    }

    if (migrateIds) run_legacy_id_migration(settingsPath_, settings, legacyCandidates, seenIds, idMigrations);

    std::sort(games.begin(), games.end(), [](const GameEntry& a, const GameEntry& b) {
        return to_lower_ascii(a.name) < to_lower_ascii(b.name);
    });

    const uint64_t elapsedMs = GetTickCount64() - tStart;
    Logger::instance().info(
        "Library",
        "Discovered " + std::to_string(games.size()) + " games in " + std::to_string(elapsedMs) +
            " ms (cache hits=" + std::to_string(cacheHits) + ", scanned=" + std::to_string(cacheMisses) + ").");
    return games;
}

}  // namespace sf
