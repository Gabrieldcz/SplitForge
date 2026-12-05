// Aba Avançado do jogo (perfil JSON, hooks e Steam LAN).
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::draw_profile_subtab(const GameEntry& game) {
    const float maxW = std::min(s(920.0f), ImGui::GetContentRegionAvail().x - s(28.0f));
    ImGui::BeginChild("ProfileForm", ImVec2(maxW, 0.0f), false, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("Avancado — %s", activeProfile_.name.c_str());
    if (fonts_.heading) ImGui::PopFont();
    ImGui::TextDisabled("%s", activeProfile_.sourcePath.empty()
                                  ? "Configuracao automatica (salve em JSON se personalizar algo)"
                                  : wide_to_utf8(activeProfile_.sourcePath.wstring()).c_str());
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Hooks Universais de Compatibilidade");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::Columns(2, nullptr, false);
    ImGui::Checkbox("Isolar Controles (XInput + HID + WinRT + DInput + WinMM)", &activeProfile_.hooks.enableXInputIsolation);
    ImGui::Checkbox("Fake Focus simultaneo (WndProc)",                          &activeProfile_.hooks.enableFakeFocus);
    ImGui::Checkbox("Prender Janela no Slot + Display Virtual",                 &activeProfile_.hooks.enableWindowClamp);
    ImGui::Checkbox("Bloquear Fullscreen Exclusivo (DXGI)",                     &activeProfile_.hooks.enableDxgiNoFullscreen);
    ImGui::Checkbox("Isolar Mutex / Multi-Instancia",                           &activeProfile_.hooks.enableMutexIsolate);
    ImGui::Checkbox("Isolar Registro HKCU por Jogador",                         &activeProfile_.hooks.enableGameRegIsolate);
    ImGui::Checkbox("Ponte LAN/VPN Universal (SO_REUSEADDR + Broadcast)",       &activeProfile_.hooks.enableLanSocketBridge);
    ImGui::Checkbox("IP Local Unico 127.0.0.1..12 por Jogador (ForceBindIP)",   &activeProfile_.hooks.enableVirtualLoopbackIp);
    ImGui::Checkbox("Isolar Nome de Usuario/PC por Jogador (Unreal/LAN ID)",    &activeProfile_.hooks.enableIdentityIsolate);
    ImGui::Checkbox("Remover Bordas (Borderless)",                              &activeProfile_.hooks.stripBorders);
    ImGui::NextColumn();
    ImGui::Checkbox("Bloquear Teclado/Mouse em Slots de Controle",              &activeProfile_.hooks.blockKbmForGamepadSlots);
    ImGui::Checkbox("Confinar ClipCursor no Slot",                              &activeProfile_.hooks.enableCursorClipClamp);
    ImGui::Checkbox("Isolar Saves por Jogador (AppData/LocalLow)",              &activeProfile_.hooks.enablePathRedirect);
    ImGui::Checkbox("Roteamento de Audio WASAPI por Instancia",                 &activeProfile_.hooks.enableAudioRoute);
    ImGui::Checkbox("Window Guardian (SetWinEventHook)",                        &activeProfile_.hooks.windowGuardian);
    ImGui::Checkbox("Captura de Crash (MiniDump)",                              &activeProfile_.hooks.enableCrashHandler);
    ImGui::Checkbox("Verificacao Read-Only de Firewall",                        &activeProfile_.checkFirewall);
    ImGui::Columns(1);

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Lancamento, Steam LAN e Photon Local");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputText("Argumentos ({WIDTH} {HEIGHT} {X} {Y} {ASPECT} {PLAYER_NUM})",
                         launchArgsBuf_, sizeof(launchArgsBuf_))) {
        activeProfile_.launchArgs = split_args(launchArgsBuf_);
    }
    ImGui::SetNextItemWidth(s(170.0f));
    ImGui::InputInt("Atraso manual entre instancias (ms, 0 = simultaneo)", &activeProfile_.launchDelayMs, 250, 1000);
    activeProfile_.launchDelayMs = std::clamp(activeProfile_.launchDelayMs, 0, 20000);

    bool emuChanged = false;
    emuChanged |= ImGui::Checkbox("Ativar Emulador Steam LAN", &activeProfile_.steamEmu.enabled);
    int modeIdx = (to_lower_ascii(activeProfile_.steamEmu.mode) == "replace_api") ? 1 : 0;
    const char* modes[] = {
        "ColdClient Virtualizado (gbe_fork steamclient64.dll — Recomendado)",
        "Substituir steam_api64.dll (Goldberg classico)",
    };
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::Combo("Modo Steam LAN", &modeIdx, modes, IM_ARRAYSIZE(modes))) {
        activeProfile_.steamEmu.mode = (modeIdx == 1) ? "replace_api" : "coldclient";
        emuChanged = true;
    }
    emuChanged |= ImGui::Checkbox("Servidor Photon Local Embutido (UDP 5058/5055/5056 — corrige erro 32755)",
                                  &activeProfile_.steamEmu.enableLocalPhotonServer);
    emuChanged |= ImGui::Checkbox("Permitir internet externa (disable_lan_only=1 — Photon/EOS/VPN)",
                                  &activeProfile_.steamEmu.allowExternalInternet);
    emuChanged |= ImGui::Checkbox("Avisar se a Steam estiver aberta", &activeProfile_.steamEmu.requireSteamClosed);
    emuChanged |= ImGui::Checkbox("Executar na pasta original (in-place — evita erro Steam 3:0000065432 em jogos SteamStub .bind)",
                                  &activeProfile_.workspace.launchInPlace);
    if (activeProfile_.engine == "unreal") {
        auto find_null_oss = [&]() {
            return std::find_if(activeProfile_.launchArgs.begin(), activeProfile_.launchArgs.end(),
                                [](const std::string& a) { return to_lower_ascii(a) == "-onlinesubsystem=null"; });
        };
        bool useUnrealNullOss = (find_null_oss() != activeProfile_.launchArgs.end());
        if (ImGui::Checkbox("Usar subsistema LAN nativo da Unreal (-OnlineSubsystem=Null)", &useUnrealNullOss)) {
            if (useUnrealNullOss) {
                activeProfile_.launchArgs.push_back("-OnlineSubsystem=Null");
            } else {
                activeProfile_.launchArgs.erase(
                    std::remove_if(activeProfile_.launchArgs.begin(), activeProfile_.launchArgs.end(),
                                   [](const std::string& a) { return to_lower_ascii(a) == "-onlinesubsystem=null"; }),
                    activeProfile_.launchArgs.end());
            }
            copy_to_buf(launchArgsBuf_, sizeof(launchArgsBuf_), join_args(activeProfile_.launchArgs));
        }
    }
    ImGui::Checkbox("Isolar/ignorar OnlineFix na instancia", &activeProfile_.workspace.excludeOnlineFix);
    ImGui::Checkbox("Modo LAN Offline", &activeProfile_.steamEmu.offline);

    int portInt = static_cast<int>(activeProfile_.steamEmu.listenPortBase);
    ImGui::SetNextItemWidth(s(170.0f));
    if (ImGui::InputInt("Porta UDP LAN Compartilhada", &portInt, 1, 10)) {
        activeProfile_.steamEmu.listenPortBase = static_cast<uint16_t>(std::clamp(portInt, 1024, 65000));
    }

    ImGui::SetNextItemWidth(-s(150.0f));
    if (ImGui::InputText("Caminho relativo da steam_api64.dll", steamApiRelBuf_, sizeof(steamApiRelBuf_))) {
        activeProfile_.steamEmu.steamApiRelPath = steamApiRelBuf_;
        emuChanged = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Auto-Detectar", ImVec2(-1.0f, 0.0f))) {
        const auto rel = find_steam_api_relative(game.installDir);
        if (!rel.empty()) {
            activeProfile_.steamEmu.steamApiRelPath = rel;
            copy_to_buf(steamApiRelBuf_, sizeof(steamApiRelBuf_), rel);
            emuChanged = true;
        }
    }
    if (emuChanged) begin_async_preflight();

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.945f, 0.561f, 0.263f, 1.0f));
    if (ImGui::Button("Salvar Perfil JSON", ImVec2(s(200.0f), s(38.0f)))) {
        const fs::path dst = appDataDir_ / L"profiles" / utf8_to_wide(activeProfile_.id + ".json");
        std::string err;
        if (ProfileManager::save_profile_file(dst, activeProfile_, &err)) {
            activeProfile_.sourcePath = dst;
            begin_async_startup(true);
            show_toast("Perfil salvo em " + wide_to_utf8(dst.filename().wstring()), false, 5000);
        } else {
            show_toast("Erro ao salvar perfil: " + err, true, 8000);
        }
    }
    ImGui::PopStyleColor(2);

    ImGui::EndChild();
}

}  // namespace sf
