#include "core/profile/game_profile.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/layout_math.hpp"
#include "shared/utf8_util.hpp"

#include <type_traits>
#include <limits>
#include <windows.h>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace sf {

namespace fs = std::filesystem;

namespace {

void replace_all(std::string& s, std::string_view from, std::string_view to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

nlohmann::json profile_to_json(const GameProfile& p) {
    nlohmann::json j;
    j["schema_version"]  = p.schemaVersion;
    j["id"]              = p.id;
    j["name"]            = p.name;
    j["steam_app_id"]    = p.steamAppId;
    j["executable_name"] = p.executableName;
    j["engine"]          = p.engine;
    j["launch_args"]     = p.launchArgs;
    j["launch_delay_ms"] = p.launchDelayMs;
    j["check_firewall"]  = p.checkFirewall;
    j["allow_without_hook"] = p.allowWithoutHook;
    j["close_grace_ms"]     = p.closeGraceMs;

    j["hooks"] = {
        {"enable_xinput_isolation",   p.hooks.enableXInputIsolation},
        {"enable_rawinput_filter",    p.hooks.enableRawInputFilter},
        {"block_kbm_for_gamepad",     p.hooks.blockKbmForGamepadSlots},
        {"enable_fake_focus",         p.hooks.enableFakeFocus},
        {"enable_window_clamp",       p.hooks.enableWindowClamp},
        {"enable_cursor_clip_clamp",  p.hooks.enableCursorClipClamp},
        {"enable_path_redirect",      p.hooks.enablePathRedirect},
        {"enable_audio_route",        p.hooks.enableAudioRoute},
        {"enable_crash_handler",      p.hooks.enableCrashHandler},
        {"enable_mutex_isolate",      p.hooks.enableMutexIsolate},
        {"enable_game_reg_isolate",   p.hooks.enableGameRegIsolate},
        {"enable_dxgi_no_fullscreen",  p.hooks.enableDxgiNoFullscreen},
        {"enable_lan_socket_bridge",   p.hooks.enableLanSocketBridge},
        {"enable_virtual_loopback_ip", p.hooks.enableVirtualLoopbackIp},
        {"enable_identity_isolate",    p.hooks.enableIdentityIsolate},
        {"strip_borders",              p.hooks.stripBorders},
        {"window_guardian",           p.hooks.windowGuardian},
    };

    j["workspace"] = {
        {"copy_files",        p.workspace.copyFiles},
        {"copy_dirs",         p.workspace.copyDirs},
        {"exclude_names",     p.workspace.excludeNames},
        {"exclude_onlinefix", p.workspace.excludeOnlineFix},
        {"launch_in_place",   p.workspace.launchInPlace},
        {"auto_isolate_save_dirs", p.workspace.autoIsolateSaveDirs},
    };

    j["steam_emu"] = {
        {"enabled",                 p.steamEmu.enabled},
        {"mode",                       p.steamEmu.mode},
        {"allow_external_internet",    p.steamEmu.allowExternalInternet},
        {"enable_local_photon_server", p.steamEmu.enableLocalPhotonServer},
        {"require_steam_closed",       p.steamEmu.requireSteamClosed},
        {"steam_api_rel_path",      p.steamEmu.steamApiRelPath},
        {"base_steam_id",           p.steamEmu.baseSteamId},
        {"listen_port_base",        p.steamEmu.listenPortBase},
        {"custom_broadcasts",       p.steamEmu.customBroadcasts},
        {"offline",                 p.steamEmu.offline},
    };

    j["seed_files"] = nlohmann::json::array();
    for (const auto& sfRule : p.seedFiles) {
        j["seed_files"].push_back({
            {"scope", sfRule.scope},
            {"relative_path", sfRule.relativePath},
        });
    }

    j["config_patches"] = nlohmann::json::array();
    for (const auto& rule : p.configPatches) {
        nlohmann::json rj;
        rj["type"]   = rule.type;
        rj["scope"]  = rule.scope;
        rj["target"] = rule.target;
        rj["operations"] = nlohmann::json::array();
        for (const auto& op : rule.operations) {
            nlohmann::json oj;
            if (!op.path.empty()) {
                oj["path"]  = op.path;
                oj["value"] = op.value;
            }
            if (!op.arrayPath.empty()) {
                oj["array_path"]  = op.arrayPath;
                oj["match_key"]   = op.matchKey;
                oj["match_value"] = op.matchValue;
                oj["set_fields"]  = op.setFields;
            }
            if (!op.section.empty() || !op.key.empty()) {
                oj["section"] = op.section;
                oj["key"]     = op.key;
                oj["value"]   = op.iniValue;
            }
            if (!op.regValueName.empty()) {
                oj["value_name"] = op.regValueName;
                oj["value_type"] = op.regValueType;
                oj["value"]      = op.regValue;
            }
            rj["operations"].push_back(std::move(oj));
        }
        j["config_patches"].push_back(std::move(rj));
    }
    return j;
}

// Leitura tolerante de um campo do perfil: tipo errado (ex. "500" em vez de 500) ou número fora do intervalo do campo
// (porta 70000) dá o valor padrão daquele campo, em vez de derrubar o perfil inteiro com uma exceção
template <class T>
T pv(const nlohmann::json& o, const char* key, T def) {
    if (!o.is_object()) return def;
    const auto it = o.find(key);
    if (it == o.end() || it->is_null()) return def;
    const auto& v = *it;
    if constexpr (std::is_same_v<T, bool>) {
        return v.is_boolean() ? v.get<bool>() : def;
    } else if constexpr (std::is_integral_v<T>) {
        if (v.is_number_unsigned()) {
            const uint64_t x = v.get<uint64_t>();
            return x <= static_cast<uint64_t>(std::numeric_limits<T>::max()) ? static_cast<T>(x) : def;
        }
        if (v.is_number_integer()) {
            const int64_t x = v.get<int64_t>();
            if constexpr (std::is_unsigned_v<T>) {
                if (x < 0 || static_cast<uint64_t>(x) > static_cast<uint64_t>(std::numeric_limits<T>::max())) return def;
            } else {
                if (x < static_cast<int64_t>(std::numeric_limits<T>::min()) ||
                    x > static_cast<int64_t>(std::numeric_limits<T>::max())) return def;
            }
            return static_cast<T>(x);
        }
        return def;
    } else {
        return v.is_string() ? v.get<std::string>() : def;
    }
}

// Lista de textos do perfil: itens que não são texto são ignorados (antes um número no meio derrubava o perfil)
std::vector<std::string> pstrs(const nlohmann::json& o, const char* key) {
    std::vector<std::string> out;
    if (!o.is_object()) return out;
    const auto it = o.find(key);
    if (it == o.end() || !it->is_array()) return out;
    for (const auto& item : *it) {
        if (item.is_string()) out.push_back(item.get<std::string>());
    }
    return out;
}

GameProfile profile_from_json(const nlohmann::json& j) {
    GameProfile p;
    p.schemaVersion  = pv(j, "schema_version", 1);
    p.id             = pv(j, "id", std::string(""));
    p.name           = pv(j, "name", std::string(""));
    p.steamAppId     = pv(j, "steam_app_id", 0u);
    p.executableName = pv(j, "executable_name", std::string(""));
    p.engine         = pv(j, "engine", std::string("generic"));
    p.launchDelayMs  = pv(j, "launch_delay_ms", 0);
    p.checkFirewall  = pv(j, "check_firewall", true);
    p.allowWithoutHook = pv(j, "allow_without_hook", false);
    p.closeGraceMs     = std::clamp(pv(j, "close_grace_ms", 15000), 0, 120000);

    p.launchArgs = pstrs(j, "launch_args");

    if (j.contains("hooks") && j["hooks"].is_object()) {
        const auto& h = j["hooks"];
        p.hooks.enableXInputIsolation   = pv(h, "enable_xinput_isolation", true);
        p.hooks.enableRawInputFilter    = pv(h, "enable_rawinput_filter", false);
        p.hooks.blockKbmForGamepadSlots = pv(h, "block_kbm_for_gamepad", true);
        p.hooks.enableFakeFocus         = pv(h, "enable_fake_focus", true);
        p.hooks.enableWindowClamp       = pv(h, "enable_window_clamp", true);
        p.hooks.enableCursorClipClamp   = pv(h, "enable_cursor_clip_clamp", true);
        p.hooks.enablePathRedirect      = pv(h, "enable_path_redirect", true);
        p.hooks.enableAudioRoute        = pv(h, "enable_audio_route", true);
        p.hooks.enableCrashHandler      = pv(h, "enable_crash_handler", true);
        p.hooks.enableMutexIsolate      = pv(h, "enable_mutex_isolate", true);
        p.hooks.enableGameRegIsolate    = pv(h, "enable_game_reg_isolate", true);
        p.hooks.enableDxgiNoFullscreen  = pv(h, "enable_dxgi_no_fullscreen", true);
        p.hooks.enableLanSocketBridge   = pv(h, "enable_lan_socket_bridge", true);
        p.hooks.enableVirtualLoopbackIp = pv(h, "enable_virtual_loopback_ip", false);
        p.hooks.enableIdentityIsolate   = pv(h, "enable_identity_isolate", true);
        p.hooks.stripBorders            = pv(h, "strip_borders", true);
        p.hooks.windowGuardian          = pv(h, "window_guardian", true);
    }

    if (j.contains("workspace") && j["workspace"].is_object()) {
        const auto& w = j["workspace"];
        p.workspace.copyFiles = pstrs(w, "copy_files");
        p.workspace.copyDirs = pstrs(w, "copy_dirs");
        p.workspace.excludeNames = pstrs(w, "exclude_names");
        p.workspace.excludeOnlineFix = pv(w, "exclude_onlinefix", false);
        p.workspace.launchInPlace    = pv(w, "launch_in_place", false);
        p.workspace.autoIsolateSaveDirs = pv(w, "auto_isolate_save_dirs", true);
    }

    if (j.contains("steam_emu") && j["steam_emu"].is_object()) {
        const auto& s = j["steam_emu"];
        p.steamEmu.enabled                 = pv(s, "enabled", false);
        p.steamEmu.mode                    = pv(s, "mode", std::string("coldclient"));
        p.steamEmu.allowExternalInternet   = pv(s, "allow_external_internet", true);
        p.steamEmu.enableLocalPhotonServer = pv(s, "enable_local_photon_server", false);
        p.steamEmu.requireSteamClosed      = pv(s, "require_steam_closed", false);
        p.steamEmu.steamApiRelPath    = pv(s, "steam_api_rel_path", std::string(""));
        p.steamEmu.baseSteamId        = pv(s, "base_steam_id", 76561197960287930ULL);
        p.steamEmu.listenPortBase     = pv(s, "listen_port_base", static_cast<uint16_t>(47584));
        p.steamEmu.offline            = pv(s, "offline", false);
        p.steamEmu.customBroadcasts = pstrs(s, "custom_broadcasts");
    }

    if (j.contains("seed_files") && j["seed_files"].is_array()) {
        for (const auto& item : j["seed_files"]) {
            SeedFileRule sr;
            sr.scope        = pv(item, "scope", std::string("redirect_local_low"));
            sr.relativePath = pv(item, "relative_path", std::string(""));
            if (!sr.relativePath.empty()) p.seedFiles.push_back(std::move(sr));
        }
    }

    if (j.contains("config_patches") && j["config_patches"].is_array()) {
        for (const auto& rj : j["config_patches"]) {
            ConfigPatchRule rule;
            rule.type   = pv(rj, "type", std::string(""));
            rule.scope  = pv(rj, "scope", std::string(""));
            rule.target = pv(rj, "target", std::string(""));
            if (rj.contains("operations") && rj["operations"].is_array()) {
                for (const auto& oj : rj["operations"]) {
                    PatchOperation op;
                    if (rule.type == "json") {
                        op.path       = pv(oj, "path", std::string(""));
                        if (oj.contains("value")) op.value = oj["value"];
                        op.arrayPath  = pv(oj, "array_path", std::string(""));
                        op.matchKey   = pv(oj, "match_key", std::string(""));
                        op.matchValue = pv(oj, "match_value", std::string(""));
                        if (oj.contains("set_fields")) op.setFields = oj["set_fields"];
                    } else if (rule.type == "ini") {
                        op.section  = pv(oj, "section", std::string(""));
                        op.key      = pv(oj, "key", std::string(""));
                        op.iniValue = pv(oj, "value", std::string(""));
                    } else if (rule.type == "registry") {
                        op.regValueName = pv(oj, "value_name", std::string(""));
                        op.regValueType = pv(oj, "value_type", std::string("dword"));
                        if (oj.contains("value")) {
                            op.regValue = oj["value"].is_string() ? oj["value"].get<std::string>() : oj["value"].dump();
                        }
                    }
                    rule.operations.push_back(std::move(op));
                }
            }
            p.configPatches.push_back(std::move(rule));
        }
    }
    return p;
}

}  // namespace

std::string expand_template_string(const std::string& input, const TemplateVars& vars) {
    std::string out = input;
    replace_all(out, "{WIDTH}",        std::to_string(vars.width));
    replace_all(out, "{HEIGHT}",       std::to_string(vars.height));
    replace_all(out, "{X}",            std::to_string(vars.x));
    replace_all(out, "{Y}",            std::to_string(vars.y));
    replace_all(out, "{ASPECT}",       compute_aspect_ratio_string(vars.width, vars.height));
    replace_all(out, "{PLAYER_NUM}",   std::to_string(vars.playerIndex + 1));
    replace_all(out, "{PLAYER_INDEX}", std::to_string(vars.playerIndex));
    replace_all(out, "{PLAYER_NAME}",  vars.playerName);
    replace_all(out, "{PLAYER_IP}",    "127.0.0." + std::to_string(vars.playerIndex + 1));
    replace_all(out, "{CLIENT_PORT}",  std::to_string(27005 + vars.playerIndex));
    replace_all(out, "{STEAM_ID}",     std::to_string(vars.steamId));
    replace_all(out, "{INSTANCE_DIR}", vars.instanceDir);
    replace_all(out, "{SAVE_DIR}",     vars.saveDir);
    return out;
}

nlohmann::json expand_template_json(const nlohmann::json& val, const TemplateVars& vars) {
    if (val.is_string()) {
        return expand_template_string(val.get<std::string>(), vars);
    }
    if (val.is_object()) {
        nlohmann::json obj = nlohmann::json::object();
        for (auto it = val.begin(); it != val.end(); ++it) {
            obj[it.key()] = expand_template_json(it.value(), vars);
        }
        return obj;
    }
    if (val.is_array()) {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& el : val) {
            arr.push_back(expand_template_json(el, vars));
        }
        return arr;
    }
    return val;
}

bool ProfileManager::load_profile_file(const fs::path& path, GameProfile& outProfile, std::string* outErr) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        if (outErr) *outErr = "Unable to open profile file";
        return false;
    }
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        outProfile = profile_from_json(j);
        outProfile.sourcePath = path;
        if (outProfile.id.empty()) {
            outProfile.id = wide_to_utf8(path.stem().wstring());
        }
        return true;
    } catch (const std::exception& e) {
        if (outErr) *outErr = e.what();
        return false;
    }
}

bool ProfileManager::save_profile_file(const fs::path& path, const GameProfile& profile, std::string* outErr) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    // Escrita atômica: grava num tmp único e troca com MoveFileExW, para um crash no meio nunca deixar o perfil truncado
    const fs::path tmpPath = path.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
                             std::to_wstring(GetCurrentThreadId());
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (outErr) *outErr = "Nao foi possivel gravar o arquivo de perfil.";
            return false;
        }
        ofs << profile_to_json(profile).dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmpPath, ec);
            if (outErr) *outErr = "Falha ao gravar o arquivo de perfil (disco cheio?).";
            return false;
        }
    }
    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        fs::remove(tmpPath, ec);
        if (outErr) *outErr = "Falha ao substituir o arquivo de perfil: " + format_win32_error(err);
        return false;
    }
    return true;
}

std::vector<GameProfile> ProfileManager::load_all_profiles(const std::vector<fs::path>& dirs) {
    std::vector<GameProfile> result;
    std::map<std::string, size_t> indexById;
    std::error_code ec;

    for (const auto& dir : dirs) {
        if (!fs::exists(dir, ec)) continue;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (to_lower_ascii(wide_to_utf8(entry.path().extension().wstring())) != ".json") continue;
            GameProfile prof;
            std::string err;
            if (load_profile_file(entry.path(), prof, &err)) {
                auto it = indexById.find(prof.id);
                if (it != indexById.end()) {
                    // Diretórios posteriores (ex.: perfis do usuário em AppData) sobrescrevem os perfis embutidos
                    result[it->second] = std::move(prof);
                } else {
                    indexById[prof.id] = result.size();
                    result.push_back(std::move(prof));
                }
            } else {
                Logger::instance().warn("Profiles", "Skipped invalid profile " +
                    wide_to_utf8(entry.path().filename().wstring()) + ": " + err);
            }
        }
    }
    return result;
}

GameProfile ProfileManager::make_default_profile_for_game(const GameEntry& game) {
    GameProfile p;
    p.id             = game.id;
    p.name           = game.name;
    p.steamAppId     = game.steamAppId;
    p.executableName = wide_to_utf8(game.executablePath.filename().wstring());
    p.engine         = game.engineHint.empty() ? "generic" : game.engineHint;

    if (p.engine == "unity") {
        p.launchArgs = {
            "-screen-width", "{WIDTH}",
            "-screen-height", "{HEIGHT}",
            "-screen-fullscreen", "0",
            "-popupwindow"
        };
    } else if (p.engine == "unreal") {
        p.launchArgs = {
            "-windowed",
            "-ResX={WIDTH}",
            "-ResY={HEIGHT}",
            "-WinX={X}",
            "-WinY={Y}"
        };
    } else if (p.engine == "source" || p.engine == "source2") {
        // Tela dividida LAN universal do Valve Source / Source 2: +clientport único + IP de loopback via ForceBindIP
        p.launchArgs = {
            "-windowed",
            "-noborder",
            "-w", "{WIDTH}",
            "-h", "{HEIGHT}",
            "-x", "{X}",
            "-y", "{Y}",
            "+clientport", "{CLIENT_PORT}"
        };
        p.hooks.enableVirtualLoopbackIp = true;
    } else if (p.engine == "goldsrc") {
        // Half-Life 1 / CS 1.6: mesmos parâmetros de janela do Source e porta de cliente própria
        p.launchArgs = {
            "-windowed",
            "-w", "{WIDTH}",
            "-h", "{HEIGHT}",
            "+clientport", "{CLIENT_PORT}"
        };
        p.hooks.enableVirtualLoopbackIp = true;
    } else if (p.engine == "idtech3") {
        // Quake 3 / Call of Duty 1-4 / Jedi Academy: modo de vídeo personalizado em janela, na posição do jogador
        p.launchArgs = {
            "+set", "r_fullscreen", "0",
            "+set", "r_mode", "-1",
            "+set", "r_customwidth", "{WIDTH}",
            "+set", "r_customheight", "{HEIGHT}",
            "+set", "vid_xpos", "{X}",
            "+set", "vid_ypos", "{Y}"
        };
        p.hooks.enableVirtualLoopbackIp = true;
    } else if (p.engine == "nwjs") {
        // NW.js abre uma cópia só por pasta de perfil: sem uma pasta por jogador, a 2ª cópia só traz a 1ª para frente
        p.launchArgs = {"--user-data-dir={INSTANCE_DIR}\\nwjs_P{PLAYER_NUM}"};
    } else if (p.engine == "godot") {
        p.launchArgs = {
            "--windowed",
            "--resolution", "{WIDTH}x{HEIGHT}",
            "--position", "{X},{Y}"
        };
        // ENet/WebSocket/SteamMultiplayerPeer do Godot lidam nativamente com várias portas locais; forçar 127.0.0.1 quebra LAN/Internet!
        p.hooks.enableVirtualLoopbackIp = false;
    }

    // Títulos LAN clássicos (Call of Duty Black Ops 1/2/MW, Plutonium etc.) se beneficiam de 127.0.0.1..4 único por jogador
    const std::string exeLow = to_lower_ascii(p.executableName);
    if (exeLow == "t6mp.exe" || exeLow == "t6zm.exe" || exeLow == "t6sp.exe" ||
        exeLow == "t5mp.exe" || exeLow == "iw4mp.exe" || exeLow == "iw5mp.exe" ||
        exeLow == "iw3mp.exe" || exeLow == "codwawmp.exe") {
        p.hooks.enableVirtualLoopbackIp = true;
    }

    if (!game.steamApiRelPath.empty()) {
        p.steamEmu.steamApiRelPath       = game.steamApiRelPath;
        p.steamEmu.mode                  = "coldclient";
        p.steamEmu.allowExternalInternet = true;
        if (game.hasSteamStubDrm && !game.hasOnlineFix) {
            // O Valve SteamStub (.bind) rejeita ColdClient / workspaces realocados com Application load error 3:0000065432.
            // Por padrão usa o modo Steam nativo no próprio local, para o Steam real autenticar legitimamente enquanto o SplitForge isola
            // saves, entradas, mutexes, áudio, foco e janelas de tela dividida.
            p.steamEmu.enabled            = false;
            p.steamEmu.requireSteamClosed = false;
            p.workspace.launchInPlace     = true;
        } else {
            p.steamEmu.enabled            = (game.steamAppId != 0);
            p.steamEmu.requireSteamClosed = (game.steamAppId != 0 && !game.hasOnlineFix);
        }
    } else if (game.hasSteamStubDrm && !game.hasOnlineFix) {
        p.workspace.launchInPlace = true;
    }
    if (game.hasPhotonSdk) {
        // Ativa automaticamente nosso servidor Photon Realtime/PUN2/Voice embutido para QUALQUER jogo Photon (resolve o ReturnCode 32755!)
        p.steamEmu.enableLocalPhotonServer = true;
    }
    return p;
}

const GameProfile* ProfileManager::match_profile(const std::vector<GameProfile>& profiles, const GameEntry& game) {
    // O perfil salvo para este jogo (id = id do jogo) sempre vence
    if (!game.id.empty()) {
        for (const auto& p : profiles) {
            if (p.id == game.id) return &p;
        }
    }
    if (game.steamAppId != 0) {
        for (const auto& p : profiles) {
            if (p.steamAppId == game.steamAppId && p.id != "generic_template") return &p;
        }
    }
    const std::string exeLower = to_lower_ascii(wide_to_utf8(game.executablePath.filename().wstring()));
    if (!exeLower.empty()) {
        for (const auto& p : profiles) {
            // Perfis que o usuário salvou para OUTRO jogo (id custom_/steam_) não valem só pelo nome do exe:
            // dois jogos RPG Maker com Game.exe dividiriam argumentos, patches, pasta da cópia e saves.
            const bool savedForAnotherGame =
                (p.id.rfind("custom_", 0) == 0 || p.id.rfind("steam_", 0) == 0) && p.id != game.id;
            if (savedForAnotherGame) continue;
            if (!p.executableName.empty() && to_lower_ascii(p.executableName) == exeLower) {
                return &p;
            }
        }
    }
    return nullptr;
}

}  // namespace sf
