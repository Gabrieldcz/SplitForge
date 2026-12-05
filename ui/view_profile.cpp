// Aba Avançado do jogo (perfil JSON, opções de compatibilidade e Steam LAN).
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::draw_profile_subtab(const GameEntry& game) {
    const float maxW = std::min(s(920.0f), ImGui::GetContentRegionAvail().x - s(28.0f));
    ImGui::BeginChild("ProfileForm", ImVec2(maxW, 0.0f), ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);

    // Caixa de seleção com nome simples; o termo técnico aparece ao passar o mouse
    auto check = [&](const char* label, const char* techTip, bool* value) {
        const bool changed = ImGui::Checkbox(label, value);
        if (techTip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", techTip);
        return changed;
    };

    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("Avançado — %s", activeProfile_.name.c_str());
    if (fonts_.heading) ImGui::PopFont();
    ImGui::TextDisabled("%s", activeProfile_.sourcePath.empty()
                                  ? "Configuração automática (salve o perfil se mudar algo)"
                                  : wide_to_utf8(activeProfile_.sourcePath.wstring()).c_str());
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Compatibilidade da tela dividida");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::TextDisabled("Passe o mouse sobre cada opção para ver o detalhe técnico.");
    ImGui::Spacing();

    ImGui::Columns(2, nullptr, false);
    check("Cada jogador só vê o próprio controle", "Isola XInput, HID, WinRT, DirectInput e WinMM por cópia do jogo",
          &activeProfile_.hooks.enableXInputIsolation);
    check("Todas as telas ativas ao mesmo tempo", "Foco falso simultâneo (WndProc / GetForegroundWindow)",
          &activeProfile_.hooks.enableFakeFocus);
    check("Manter cada janela no seu pedaço da tela", "Prende a janela no slot e simula um monitor virtual do tamanho dele",
          &activeProfile_.hooks.enableWindowClamp);
    check("Impedir tela cheia exclusiva", "Bloqueia o modo fullscreen exclusivo do DXGI",
          &activeProfile_.hooks.enableDxgiNoFullscreen);
    check("Permitir abrir o jogo várias vezes", "Isola os mutex de instância única",
          &activeProfile_.hooks.enableMutexIsolate);
    check("Registro do Windows separado por jogador", "Redireciona as chaves HKCU do jogo por jogador",
          &activeProfile_.hooks.enableGameRegIsolate);
    check("Fazer as cópias se encontrarem na rede local", "Ponte LAN/VPN: SO_REUSEADDR + repasse de broadcast",
          &activeProfile_.hooks.enableLanSocketBridge);
    check("Endereço de rede próprio para cada jogador", "IP local 127.0.0.1 a 127.0.0.12 por jogador (estilo ForceBindIP)",
          &activeProfile_.hooks.enableVirtualLoopbackIp);
    check("Nome de usuário e de PC diferentes por jogador", "Identidade separada por cópia (Unreal / ID de LAN)",
          &activeProfile_.hooks.enableIdentityIsolate);
    check("Janelas sem borda", "Remove a moldura da janela (borderless)",
          &activeProfile_.hooks.stripBorders);
    ImGui::NextColumn();
    check("Teclado e mouse só para quem não usa controle", "Bloqueia teclado/mouse nas cópias com controle",
          &activeProfile_.hooks.blockKbmForGamepadSlots);
    check("Prender o mouse na tela do jogador", "Limita o ClipCursor ao slot",
          &activeProfile_.hooks.enableCursorClipClamp);
    check("Save separado para cada jogador", "Redireciona AppData, LocalLow e Documentos para a pasta _profile do jogador",
          &activeProfile_.hooks.enablePathRedirect);
    check("Som de cada jogador na saída escolhida", "Roteamento de áudio WASAPI por cópia do jogo",
          &activeProfile_.hooks.enableAudioRoute);
    check("Reposicionar janelas que saírem do lugar", "Window Guardian (SetWinEventHook)",
          &activeProfile_.hooks.windowGuardian);
    check("Salvar relatório quando o jogo travar", "Captura de travamento com minidump (.dmp)",
          &activeProfile_.hooks.enableCrashHandler);
    check("Verificar o firewall (sem mudar nada)", "Só leitura das regras do Firewall do Windows",
          &activeProfile_.checkFirewall);
    ImGui::Columns(1);

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (fonts_.bold) ImGui::PushFont(fonts_.bold);
    ImGui::Text("Abertura do jogo e multijogador local");
    if (fonts_.bold) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##launch_args", "Argumentos de linha de comando (opcional)", launchArgsBuf_, sizeof(launchArgsBuf_));
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Pode usar {WIDTH} {HEIGHT} {X} {Y} {ASPECT} {PLAYER_NUM}");
    }
    if (ImGui::IsItemEdited()) {
        activeProfile_.launchArgs = split_args(launchArgsBuf_);
    }
    ImGui::SetNextItemWidth(s(170.0f));
    ImGui::InputInt("Espera entre abrir cada cópia (ms, 0 = todas juntas)", &activeProfile_.launchDelayMs, 250, 1000);
    activeProfile_.launchDelayMs = std::clamp(activeProfile_.launchDelayMs, 0, 20000);

    bool emuChanged = false;
    emuChanged |= check("Simular a Steam para jogar em rede local", "Emulador Steam LAN (gbe_fork / Goldberg)",
                        &activeProfile_.steamEmu.enabled);
    int modeIdx = (to_lower_ascii(activeProfile_.steamEmu.mode) == "replace_api") ? 1 : 0;
    const char* modes[] = {
        "Recomendado: ColdClient (gbe_fork steamclient64.dll)",
        "Substituir a steam_api64.dll (Goldberg clássico)",
    };
    ImGui::SetNextItemWidth(-s(190.0f));
    if (ImGui::Combo("Modo do emulador", &modeIdx, modes, IM_ARRAYSIZE(modes))) {
        activeProfile_.steamEmu.mode = (modeIdx == 1) ? "replace_api" : "coldclient";
        emuChanged = true;
    }
    emuChanged |= check("Servidor Photon local (corrige o erro 32755)", "Servidor Photon embutido nas portas UDP 5058/5055/5056",
                        &activeProfile_.steamEmu.enableLocalPhotonServer);
    emuChanged |= check("Permitir internet (Photon, EOS, VPN)", "disable_lan_only=1 no emulador",
                        &activeProfile_.steamEmu.allowExternalInternet);
    emuChanged |= check("Avisar se a Steam estiver aberta", nullptr, &activeProfile_.steamEmu.requireSteamClosed);
    emuChanged |= check("Rodar na pasta original do jogo",
                        "Execução in-place: evita o erro Steam 3:0000065432 em jogos com SteamStub (.bind)",
                        &activeProfile_.workspace.launchInPlace);
    if (activeProfile_.engine == "unreal") {
        auto find_null_oss = [&]() {
            return std::find_if(activeProfile_.launchArgs.begin(), activeProfile_.launchArgs.end(),
                                [](const std::string& a) { return to_lower_ascii(a) == "-onlinesubsystem=null"; });
        };
        bool useUnrealNullOss = (find_null_oss() != activeProfile_.launchArgs.end());
        if (check("Usar o modo de rede local nativo da Unreal", "Adiciona -OnlineSubsystem=Null", &useUnrealNullOss)) {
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
    check("Ignorar o OnlineFix nas cópias", "Isola/ignora os arquivos do OnlineFix na pasta da instância",
          &activeProfile_.workspace.excludeOnlineFix);
    check("Modo offline (só rede local)", nullptr, &activeProfile_.steamEmu.offline);
    check("Separar sozinho as pastas de save de cada jogador",
          "workspace.auto_isolate_save_dirs: pastas Saves/Saved/Config/Profiles viram cópias por jogador (nunca junção/hardlink)",
          &activeProfile_.workspace.autoIsolateSaveDirs);
    check("Permitir jogar mesmo sem o hook", "allow_without_hook: inicia com 2+ jogadores mesmo sem o hook (jogo 32 bits ou injeção falhou)",
          &activeProfile_.allowWithoutHook);
    if (activeProfile_.allowWithoutHook) {
        ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f),
                           "Atenção: sem o hook os saves em AppData/Documentos ficam COMPARTILHADOS entre os jogadores.");
    }
    int graceSec = activeProfile_.closeGraceMs / 1000;
    ImGui::SetNextItemWidth(s(170.0f));
    if (ImGui::InputInt("Espera para os jogos salvarem ao encerrar (segundos)", &graceSec, 1, 5)) {
        activeProfile_.closeGraceMs = std::clamp(graceSec, 0, 120) * 1000;
    }

    int portInt = static_cast<int>(activeProfile_.steamEmu.listenPortBase);
    ImGui::SetNextItemWidth(s(170.0f));
    if (ImGui::InputInt("Porta da rede local (UDP, compartilhada)", &portInt, 1, 10)) {
        activeProfile_.steamEmu.listenPortBase = static_cast<uint16_t>(std::clamp(portInt, 1024, 65000));
    }

    ImGui::SetNextItemWidth(-s(150.0f));
    ImGui::InputTextWithHint("##steamapi_rel", "Caminho da steam_api64.dll dentro do jogo", steamApiRelBuf_, sizeof(steamApiRelBuf_));
    if (ImGui::IsItemEdited()) {
        activeProfile_.steamEmu.steamApiRelPath = steamApiRelBuf_;
        emuChanged = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Detectar", ImVec2(-1.0f, 0.0f))) {
        const auto rel = find_steam_api_relative(game.installDir);
        if (!rel.empty()) {
            activeProfile_.steamEmu.steamApiRelPath = rel;
            copy_to_buf(steamApiRelBuf_, sizeof(steamApiRelBuf_), rel);
            emuChanged = true;
        } else {
            show_toast("Não achei a steam_api64.dll na pasta do jogo.", true, 4500);
        }
    }
    if (emuChanged) begin_async_preflight();

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.945f, 0.561f, 0.263f, 1.0f));
    if (ImGui::Button("Salvar perfil", ImVec2(s(200.0f), s(38.0f)))) {
        const fs::path dst = appDataDir_ / L"profiles" / utf8_to_wide(activeProfile_.id + ".json");
        std::string err;
        if (ProfileManager::save_profile_file(dst, activeProfile_, &err)) {
            activeProfile_.sourcePath = dst;
            begin_async_startup(true);
            show_toast("Perfil salvo em " + wide_to_utf8(dst.filename().wstring()), false, 5000);
        } else {
            show_toast("Não foi possível salvar o perfil: " + ui_logic::friendly_error_text(err), true, 8000);
        }
    }
    ImGui::PopStyleColor(2);

    ImGui::EndChild();
}

}  // namespace sf
