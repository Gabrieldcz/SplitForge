#include "core/profile/game_profile.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/layout_math.hpp"
#include "shared/utf8_util.hpp"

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

GameProfile profile_from_json(const nlohmann::json& j) {
    GameProfile p;
    p.schemaVersion  = j.value("schema_version", 1);
    p.id             = j.value("id", "");
    p.name           = j.value("name", "");
    p.steamAppId     = j.value("steam_app_id", 0u);
    p.executableName = j.value("executable_name", "");
    p.engine         = j.value("engine", "generic");
    p.launchDelayMs  = j.value("launch_delay_ms", 0);
    p.checkFirewall  = j.value("check_firewall", true);
    p.allowWithoutHook = j.value("allow_without_hook", false);
    p.closeGraceMs     = std::clamp(j.value("close_grace_ms", 15000), 0, 120000);

    if (j.contains("launch_args") && j["launch_args"].is_array()) {
        p.launchArgs = j["launch_args"].get<std::vector<std::string>>();
    }

    if (j.contains("hooks") && j["hooks"].is_object()) {
        const auto& h = j["hooks"];
        p.hooks.enableXInputIsolation   = h.value("enable_xinput_isolation", true);
        p.hooks.enableRawInputFilter    = h.value("enable_rawinput_filter", false);
        p.hooks.blockKbmForGamepadSlots = h.value("block_kbm_for_gamepad", true);
        p.hooks.enableFakeFocus         = h.value("enable_fake_focus", true);
        p.hooks.enableWindowClamp       = h.value("enable_window_clamp", true);
        p.hooks.enableCursorClipClamp   = h.value("enable_cursor_clip_clamp", true);
        p.hooks.enablePathRedirect      = h.value("enable_path_redirect", true);
        p.hooks.enableAudioRoute        = h.value("enable_audio_route", true);
        p.hooks.enableCrashHandler      = h.value("enable_crash_handler", true);
        p.hooks.enableMutexIsolate      = h.value("enable_mutex_isolate", true);
        p.hooks.enableGameRegIsolate    = h.value("enable_game_reg_isolate", true);
        p.hooks.enableDxgiNoFullscreen  = h.value("enable_dxgi_no_fullscreen", true);
        p.hooks.enableLanSocketBridge   = h.value("enable_lan_socket_bridge", true);
        p.hooks.enableVirtualLoopbackIp = h.value("enable_virtual_loopback_ip", false);
        p.hooks.enableIdentityIsolate   = h.value("enable_identity_isolate", true);
        p.hooks.stripBorders            = h.value("strip_borders", true);
        p.hooks.windowGuardian          = h.value("window_guardian", true);
    }

    if (j.contains("workspace") && j["workspace"].is_object()) {
        const auto& w = j["workspace"];
        if (w.contains("copy_files") && w["copy_files"].is_array())
            p.workspace.copyFiles = w["copy_files"].get<std::vector<std::string>>();
        if (w.contains("copy_dirs") && w["copy_dirs"].is_array())
            p.workspace.copyDirs = w["copy_dirs"].get<std::vector<std::string>>();
        if (w.contains("exclude_names") && w["exclude_names"].is_array())
            p.workspace.excludeNames = w["exclude_names"].get<std::vector<std::string>>();
        p.workspace.excludeOnlineFix = w.value("exclude_onlinefix", false);
        p.workspace.launchInPlace    = w.value("launch_in_place", false);
        p.workspace.autoIsolateSaveDirs = w.value("auto_isolate_save_dirs", true);
    }

    if (j.contains("steam_emu") && j["steam_emu"].is_object()) {
        const auto& s = j["steam_emu"];
        p.steamEmu.enabled                 = s.value("enabled", false);
        p.steamEmu.mode                    = s.value("mode", "coldclient");
        p.steamEmu.allowExternalInternet   = s.value("allow_external_internet", true);
        p.steamEmu.enableLocalPhotonServer = s.value("enable_local_photon_server", false);
        p.steamEmu.requireSteamClosed      = s.value("require_steam_closed", false);
        p.steamEmu.steamApiRelPath    = s.value("steam_api_rel_path", "");
        p.steamEmu.baseSteamId        = s.value("base_steam_id", 76561197960287930ULL);
        p.steamEmu.listenPortBase     = s.value("listen_port_base", static_cast<uint16_t>(47584));
        p.steamEmu.offline            = s.value("offline", false);
        if (s.contains("custom_broadcasts") && s["custom_broadcasts"].is_array())
            p.steamEmu.customBroadcasts = s["custom_broadcasts"].get<std::vector<std::string>>();
    }

    if (j.contains("seed_files") && j["seed_files"].is_array()) {
        for (const auto& item : j["seed_files"]) {
            SeedFileRule sr;
            sr.scope        = item.value("scope", "redirect_local_low");
            sr.relativePath = item.value("relative_path", "");
            if (!sr.relativePath.empty()) p.seedFiles.push_back(std::move(sr));
        }
    }

    if (j.contains("config_patches") && j["config_patches"].is_array()) {
        for (const auto& rj : j["config_patches"]) {
            ConfigPatchRule rule;
            rule.type   = rj.value("type", "");
            rule.scope  = rj.value("scope", "");
            rule.target = rj.value("target", "");
            if (rj.contains("operations") && rj["operations"].is_array()) {
                for (const auto& oj : rj["operations"]) {
                    PatchOperation op;
                    if (rule.type == "json") {
                        op.path       = oj.value("path", "");
                        if (oj.contains("value")) op.value = oj["value"];
                        op.arrayPath  = oj.value("array_path", "");
                        op.matchKey   = oj.value("match_key", "");
                        op.matchValue = oj.value("match_value", "");
                        if (oj.contains("set_fields")) op.setFields = oj["set_fields"];
                    } else if (rule.type == "ini") {
                        op.section  = oj.value("section", "");
                        op.key      = oj.value("key", "");
                        op.iniValue = oj.value("value", "");
                    } else if (rule.type == "registry") {
                        op.regValueName = oj.value("value_name", "");
                        op.regValueType = oj.value("value_type", "dword");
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
