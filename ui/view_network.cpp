// Tela de jogar com amigos pela internet (conexão direta e, em "Avançado", o modo alternativo por VPN/LAN).
//
// O que o usuário comum usa fica no topo com nomes simples ("Abrir sala", "Copiar convite", "Entrar").
// Termos técnicos (portas, offset da conta Steam, NAT, UPnP, convite SF1, estatísticas) ficam na seção
// recolhida "Avançado" no fim da tela.
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

namespace {
std::filesystem::path self_exe_path() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return std::filesystem::path(buf);
}
}  // namespace

void SplitForgeApp::check_direct_firewall_async() {
    run_net_task([this]() {
        const DirectNetFirewallState fw = PreflightChecker::check_direct_net_firewall(self_exe_path());
        std::string why;
        if (fw.blockAllInbound) {
            why = "o Windows está bloqueando todas as conexões de entrada";
        } else if (fw.udpBlocked) {
            why = "existe uma regra do firewall bloqueando o SplitForge (talvez alguém clicou em Cancelar no aviso do Windows)";
        } else if (!fw.udpAllowed) {
            why = "o SplitForge ainda não tem permissão para receber conexões";
        }
        {
            std::lock_guard<std::mutex> lk(asyncMu_);
            directFwProfile_   = fw.profileName;
            directFwBlockText_ = why;
        }
        directFwNeedsFix_.store(fw.needs_fix());
        directFwChecked_.store(true);
    });
}

void SplitForgeApp::draw_network_view() {
    ImGui::BeginChild("NetworkScroll", ImVec2(0.0f, 0.0f), false);
    ImGui::SetCursorPos(ImVec2(s(32.0f), s(26.0f)));
    const float maxW = std::min(s(940.0f), ImGui::GetContentRegionAvail().x - s(64.0f));
    ImGui::BeginChild("NetworkInner", ImVec2(maxW, 0.0f), ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);

    if (fonts_.title) ImGui::PushFont(fonts_.title);
    ImGui::Text("Jogar com amigos pela internet");
    if (fonts_.title) ImGui::PopFont();
    ImGui::TextWrapped(
        "Seu PC vira o anfitrião e seus amigos entram direto nele, com conexão criptografada. "
        "Não precisa instalar VPN (Radmin, ZeroTier) nem pagar servidor.");
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    const DirectTunnelStatus dt = directTunnel_.get_status();
    const bool dtBusy     = directNetBusy_.load();
    const bool dtStopping = directNetStopping_.load();
    const uint16_t sharePort = activeProfile_.steamEmu.listenPortBase ? activeProfile_.steamEmu.listenPortBase : 47584;

    const ImVec4 kGreen(0.32f, 0.88f, 0.56f, 1.0f);
    const ImVec4 kAmber(0.95f, 0.72f, 0.25f, 1.0f);
    const ImVec4 kRed(0.95f, 0.38f, 0.38f, 1.0f);

    // === 1. RECEBER AMIGOS NO MEU PC ===
    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("1. Receber amigos no meu PC");
    if (fonts_.heading) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::vec(theme::kSurface));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(16.0f), s(14.0f)));
    // AutoResizeY: o cartão tem a altura do conteúdo (sem isso ocupava o resto da tela e escondia a seção 2)
    ImGui::BeginChild("DirectHostCard", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar);

    if (!dt.running) {
        ImGui::TextDisabled("Abra uma sala e mande o convite para seus amigos.");
        ImGui::Spacing();
        ImGui::BeginDisabled(dtBusy || dtStopping);
        if (ui::Button(dtBusy ? "Abrindo sala…" : "Abrir sala no meu PC", ui::ButtonKind::Primary, ImVec2(s(240.0f), s(40.0f)), theme::icon::Globe)) {
            directNetBusy_.store(true);
            {
                std::lock_guard<std::mutex> lk(asyncMu_);
                directNetLastErr_.clear();
            }
            DirectTunnelConfig dcfg;
            dcfg.tunnelPort   = 47590;
            dcfg.steamPort    = sharePort;
            dcfg.gamePort     = static_cast<uint16_t>(directGamePort_);
            dcfg.inviteOffset = inviteOffsetChoice_;
            run_net_task([this, dcfg]() {
                std::string err;
                if (!directTunnel_.start_host(dcfg, &err)) {
                    std::lock_guard<std::mutex> lk(asyncMu_);
                    directNetLastErr_ = err;
                }
                directNetBusy_.store(false);
            });
            check_direct_firewall_async();
        }
        ImGui::EndDisabled();
    } else if (dt.mode == DirectTunnelMode::Host) {
        ImGui::TextColored(kGreen, "Sala aberta  •  %zu amigo(s) conectado(s)", dt.peers.size());
        if (!dt.problemMessage.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, kAmber);
            ImGui::TextWrapped("%s", dt.problemMessage.c_str());
            ImGui::PopStyleColor();
        }
        // Firewall do Windows fechado: amigos de fora não chegam até aqui (a não ser pelo código de resposta)
        if (directFwChecked_.load() && directFwNeedsFix_.load()) {
            std::string why, prof;
            {
                std::lock_guard<std::mutex> lk(asyncMu_);
                why  = directFwBlockText_;
                prof = directFwProfile_;
            }
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, kAmber);
            ImGui::TextWrapped("O Firewall do Windows pode barrar seus amigos: %s (rede %s).", why.c_str(), prof.c_str());
            ImGui::PopStyleColor();
            ImGui::TextDisabled("Liberar pede permissão de administrador e vale só para o SplitForge.");
            const bool fixing = directFwFixing_.load();
            ImGui::BeginDisabled(fixing);
            if (ui::Button(fixing ? "Liberando…" : "Liberar no firewall", ui::ButtonKind::Secondary,
                           ImVec2(s(200.0f), s(34.0f)), theme::icon::Lock)) {
                directFwFixing_.store(true);
                run_net_task([this]() {
                    std::string err;
                    const bool ok = PreflightChecker::request_direct_net_firewall_fix(self_exe_path(), &err);
                    if (ok) {
                        post_toast_from_worker("Pronto: o SplitForge foi liberado no Firewall do Windows.", false, 5000);
                    } else {
                        post_toast_from_worker(err.empty() ? "Não deu para liberar no firewall." : err, true, 6000);
                    }
                    directFwFixing_.store(false);
                });
                check_direct_firewall_async();
            }
            ImGui::EndDisabled();
        }
        ImGui::Spacing();

        if (ui::Button("Copiar convite", ui::ButtonKind::Primary, ImVec2(s(200.0f), s(38.0f)), theme::icon::Copy)) {
            ImGui::SetClipboardText(dt.inviteCode.c_str());
            show_toast("Convite copiado! Mande para seu amigo colar no SplitForge dele.", false, 5500);
        }
        ImGui::SameLine(0.0f, s(10.0f));
        ImGui::BeginDisabled(dtStopping);
        if (ui::Button(dtStopping ? "Fechando…" : "Fechar sala", ui::ButtonKind::Danger, ImVec2(s(160.0f), s(38.0f)), theme::icon::Stop)) {
            begin_async_net_stop();
        }
        ImGui::EndDisabled();

        // Amigo não conseguiu entrar: o código de resposta dele abre caminho pelo roteador dos dois lados
        ImGui::Spacing();
        ImGui::TextWrapped("Seu amigo não conseguiu entrar? Peça a ele o código de resposta que aparece na tela dele e cole aqui:");
        ImGui::SetNextItemWidth(-s(210.0f));
        ImGui::InputTextWithHint("##sfp_in", "Código de resposta (começa com SFP|)", directPunchInBuf_, sizeof(directPunchInBuf_));
        ImGui::SameLine();
        if (ImGui::Button("Usar código do amigo", ImVec2(-1.0f, 0.0f))) {
            PunchReturnCode pr{};
            if (DirectNat::decode_punch_return(directPunchInBuf_, pr) && directTunnel_.add_guest_punch_return(pr)) {
                directPunchInBuf_[0] = '\0';
                show_toast("Código recebido! Seu amigo deve conectar em alguns segundos.", false, 5000);
            } else {
                show_toast("Esse código de resposta não é válido. Peça ao amigo para copiar de novo.", true, 4500);
            }
        }

        if (!dt.peers.empty()) {
            ImGui::Spacing();
            if (ImGui::BeginTable("DirectPeersSimple", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Amigo", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthFixed, s(100.0f));
                ImGui::TableHeadersRow();
                int n = 1;
                for (const auto& p : dt.peers) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); ImGui::TextColored(kGreen, "Amigo %d", n++);
                    ImGui::TableSetColumnIndex(1);
                    if (p.rttMs >= 0) ImGui::Text("%d ms", p.rttMs); else ImGui::TextDisabled("…");
                }
                ImGui::EndTable();
            }
        }
    } else {
        ImGui::TextDisabled("Você está conectado na sala de outro PC. Desconecte abaixo para abrir a sua.");
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // === 2. ENTRAR NA SALA DE UM AMIGO ===
    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("2. Entrar na sala de um amigo");
    if (fonts_.heading) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::vec(theme::kSurface));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(16.0f), s(14.0f)));
    ImGui::BeginChild("DirectGuestCard", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar);

    if (dt.mode != DirectTunnelMode::Guest) {
        ImGui::TextDisabled("Cole aqui o convite que seu amigo mandou:");
        ImGui::SetNextItemWidth(-s(170.0f));
        ImGui::InputTextWithHint("##sf2_in", "Convite (começa com SF3|)", directInviteInBuf_, sizeof(directInviteInBuf_));
        ImGui::SameLine();
        ImGui::BeginDisabled(dtBusy || dt.running || dtStopping);
        if (ui::Button(dtBusy ? "Conectando…" : "Entrar", ui::ButtonKind::Primary, ImVec2(-1.0f, 0.0f), theme::icon::Link)) {
            DirectInvite inv{};
            std::string decodeErr;
            if (DirectNat::decode_direct_invite(directInviteInBuf_, inv, &decodeErr)) {
                settings_.steamAccountOffset = inv.accountOffset;
                activeProfile_.steamEmu.listenPortBase = inv.steamPort;
                activeProfile_.steamEmu.allowExternalInternet = true;
                library_.save_settings(settingsPath_, settings_);
                begin_async_preflight();

                directNetBusy_.store(true);
                {
                    std::lock_guard<std::mutex> lk(asyncMu_);
                    directNetLastErr_.clear();
                }
                DirectTunnelConfig gcfg;
                gcfg.steamPort = inv.steamPort;
                gcfg.gamePort  = inv.gamePort;
                run_net_task([this, inv, gcfg]() {
                    std::string err;
                    if (!directTunnel_.start_guest(inv, gcfg, &err)) {
                        std::lock_guard<std::mutex> lk(asyncMu_);
                        directNetLastErr_ = err;
                    }
                    directNetBusy_.store(false);
                });
                show_toast("Conectando ao PC do seu amigo…", false, 5000);
            } else {
                show_toast(decodeErr.empty() ? "Esse convite não é válido. Peça ao seu amigo para clicar em \"Copiar convite\" de novo."
                                             : decodeErr, true, 6500);
            }
        }
        ImGui::EndDisabled();
    } else {
        if (dt.hostLost) {
            ImGui::TextColored(kAmber, "Reconectando ao Host…");
            ImGui::TextDisabled("O PC do seu amigo parou de responder. O SplitForge tenta de novo sozinho.");
        } else if (dt.connected) {
            ImGui::TextColored(kGreen, "Conectado ao seu amigo  •  Ping: %d ms", dt.rttMs >= 0 ? dt.rttMs : 0);
            ImGui::TextDisabled("Agora volte à Biblioteca e clique em \"Jogar em Tela Dividida\".");
        } else {
            ImGui::TextColored(kAmber, "Tentando conectar…");
            ImGui::TextWrapped("Se demorar mais de 5 segundos, copie o código de resposta abaixo e mande para o seu amigo colar na tela dele.");
        }
        ImGui::Spacing();
        if (!dt.punchReturnCode.empty()) {
            if (ImGui::Button("Copiar código de resposta", ImVec2(s(240.0f), s(36.0f)))) {
                ImGui::SetClipboardText(dt.punchReturnCode.c_str());
                show_toast("Código de resposta copiado! Mande para o seu amigo.", false, 5500);
            }
            ImGui::SameLine(0.0f, s(10.0f));
        }
        ImGui::BeginDisabled(dtStopping);
        const bool disconnectClicked =
            ui::Button(dtStopping ? "Desconectando…" : "Desconectar", ui::ButtonKind::Danger, ImVec2(s(160.0f), s(36.0f)), theme::icon::Stop);
        ImGui::EndDisabled();
        if (disconnectClicked) {
            begin_async_net_stop();
            settings_.steamAccountOffset = 0;
            library_.save_settings(settingsPath_, settings_);
        }
    }

    if (!dt.problemMessage.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kAmber);
        ImGui::TextWrapped("%s", dt.problemMessage.c_str());
        ImGui::PopStyleColor();
    }
    {
        std::lock_guard<std::mutex> lk(asyncMu_);
        if (!directNetLastErr_.empty()) {
            // O núcleo pode devolver o erro em inglês/técnico: mostra uma frase simples em português
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, kRed);
            ImGui::TextWrapped("Não foi possível conectar: %s", ui_logic::friendly_error_text(directNetLastErr_).c_str());
            ImGui::PopStyleColor();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // === AVANÇADO (recolhido): opções técnicas, diagnóstico e o modo alternativo por VPN/LAN ===
    if (ImGui::CollapsingHeader("Avançado")) {
        ImGui::Spacing();
        ImGui::TextDisabled("Só mexa aqui se souber o que está fazendo ou se o suporte pedir.");
        ImGui::Spacing();

        // Opções da sala (só podem mudar com a sala fechada)
        if (fonts_.bold) ImGui::PushFont(fonts_.bold);
        ImGui::Text("Opções da sala");
        if (fonts_.bold) ImGui::PopFont();
        ImGui::BeginDisabled(dt.running);
        ImGui::SetNextItemWidth(s(120.0f));
        ImGui::InputInt("Porta direta do jogo (0 = automática pela Steam/Photon; ex.: 2456 no Valheim)", &directGamePort_, 0, 0);
        directGamePort_ = std::clamp(directGamePort_, 0, 65530);
        ImGui::SetNextItemWidth(s(120.0f));
        ImGui::InputInt("Número da conta Steam do amigo no convite (offset)", &inviteOffsetChoice_, 4, 4);
        inviteOffsetChoice_ = std::clamp(inviteOffsetChoice_, 4, 200);
        ImGui::EndDisabled();

        // Diagnóstico da conexão atual
        if (dt.running) {
            ImGui::Spacing();
            if (fonts_.bold) ImGui::PushFont(fonts_.bold);
            ImGui::Text("Diagnóstico da conexão");
            if (fonts_.bold) ImGui::PopFont();
            if (dt.mode == DirectTunnelMode::Host) {
                ImGui::TextDisabled("Túnel criptografado (AES-256 + HMAC) na porta UDP %u",
                                    static_cast<unsigned>(dt.boundV6Port ? dt.boundV6Port : dt.boundV4Port));
                ImGui::TextDisabled("Rede: %s", dt.natProbe.summary.c_str());
                if (dt.natProbe.upnp.found) {
                    ImGui::TextDisabled("Roteador UPnP: %s  •  Porta aberta no roteador: %s%s",
                                        dt.natProbe.upnp.gatewayName.c_str(),
                                        dt.natProbe.upnp.mapped ? "sim" : "não",
                                        dt.natProbe.routerBehindCgnat ? " (IPv4 em CGNAT — usando IPv6 direto/hole punch)" : "");
                }
                if (!dt.peers.empty() &&
                    ImGui::BeginTable("DirectPeersTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("IP virtual", ImGuiTableColumnFlags_WidthFixed, s(120.0f));
                    ImGui::TableSetupColumn("Endereço remoto", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthFixed, s(80.0f));
                    ImGui::TableSetupColumn("Pacotes", ImGuiTableColumnFlags_WidthFixed, s(150.0f));
                    ImGui::TableHeadersRow();
                    for (const auto& p : dt.peers) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0); ImGui::TextColored(kGreen, "%s", p.virtualIp.c_str());
                        ImGui::TableSetColumnIndex(1); ImGui::Text("%s", p.remoteEndpoint.c_str());
                        ImGui::TableSetColumnIndex(2);
                        if (p.rttMs >= 0) ImGui::Text("%d ms", p.rttMs); else ImGui::TextDisabled("…");
                        ImGui::TableSetColumnIndex(3);
                        ImGui::Text("%llu receb. / %llu env.", (unsigned long long)p.rxPackets, (unsigned long long)p.txPackets);
                    }
                    ImGui::EndTable();
                }
            } else {
                ImGui::TextDisabled("Caminho: %s  •  Vaga virtual 127.10.0.%u",
                                    dt.activeTransport.empty() ? "procurando…" : dt.activeTransport.c_str(),
                                    static_cast<unsigned>(dt.localSlot));
                ImGui::TextDisabled("Steam LAN, Photon e LAN direta passam pelo túnel criptografado.");
                ImGui::TextDisabled("Tráfego: %llu pacotes UDP  •  %llu conexões TCP  •  %llu KB",
                                    (unsigned long long)dt.udpRelayed,
                                    (unsigned long long)dt.tcpStreamsOpened,
                                    (unsigned long long)(dt.tcpBytesRelayed / 1024));
            }
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        // Modo alternativo: VPN própria ou rede local (convite SF1)
        if (ImGui::TreeNode("Usar VPN própria ou rede local (Radmin, Tailscale, convite SF1)")) {
            ImGui::Spacing();
            if (ImGui::SmallButton("Atualizar placas de rede")) {
                networkAdapters_ = LanNetwork::enumerate_ipv4_adapters();
            }
            ImGui::Spacing();

            if (ImGui::BeginTable("AdaptersTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Tipo", ImGuiTableColumnFlags_WidthFixed, s(120.0f));
                ImGui::TableSetupColumn("Placa de rede", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("IPv4", ImGuiTableColumnFlags_WidthFixed, s(155.0f));
                ImGui::TableSetupColumn("Ações", ImGuiTableColumnFlags_WidthFixed, s(265.0f));
                ImGui::TableHeadersRow();

                for (size_t i = 0; i < networkAdapters_.size(); ++i) {
                    const auto& a = networkAdapters_[i];
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextColored(a.isVirtualLan ? kGreen : ImVec4(0.76f, 0.80f, 0.86f, 1.0f), "%s", a.kind.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::Text("%s", a.friendlyName.c_str());
                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%s", a.ipv4.c_str());
                    ImGui::TableSetColumnIndex(3);
                    if (ImGui::SmallButton("Copiar IP")) {
                        ImGui::SetClipboardText(a.ipv4.c_str());
                        show_toast("IP copiado: " + a.ipv4, false, 4000);
                    }
                    ImGui::SameLine(0.0f, s(6.0f));
                    if (ImGui::SmallButton("Copiar convite SF1")) {
                        const std::string code = LanNetwork::encode_invite_code({a.ipv4, sharePort, inviteOffsetChoice_});
                        ImGui::SetClipboardText(code.c_str());
                        show_toast("Convite SF1 copiado (" + code + ")!", false, 6000);
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }

            ImGui::Spacing();
            ImGui::TextDisabled("Usar um convite SF1 recebido (VPN ou rede local):");
            ImGui::SetNextItemWidth(-s(290.0f));
            ImGui::InputTextWithHint("##inv_in", "SF1|26.15.80.12|47584|4", inviteCodeBuf_, sizeof(inviteCodeBuf_));
            ImGui::SameLine();
            if (ImGui::Button("Usar convite SF1", ImVec2(s(145.0f), 0.0f))) {
                InviteCode inv{};
                if (LanNetwork::decode_invite_code(inviteCodeBuf_, inv)) {
                    if (std::find(settings_.remotePeerIps.begin(), settings_.remotePeerIps.end(), inv.hostIp) == settings_.remotePeerIps.end()) {
                        settings_.remotePeerIps.push_back(inv.hostIp);
                    }
                    settings_.steamAccountOffset = inv.accountOffset;
                    activeProfile_.steamEmu.listenPortBase = inv.port;
                    activeProfile_.steamEmu.allowExternalInternet = true;
                    playerCount_ = 1;
                    recompute_slot_rects();
                    library_.save_settings(settingsPath_, settings_);
                    begin_async_preflight();
                    show_toast("Convite SF1 aplicado! Anfitrião: " + inv.hostIp, false, 5000);
                } else {
                    show_toast("Esse convite SF1 não é válido.", true, 5000);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Sou o anfitrião (+0)", ImVec2(-1.0f, 0.0f))) {
                settings_.steamAccountOffset = 0;
                library_.save_settings(settingsPath_, settings_);
                begin_async_preflight();
            }

            bool dirty = false;
            ImGui::Spacing();
            ImGui::SetNextItemWidth(s(280.0f));
            ImGui::InputTextWithHint("##peer_ip", "Adicionar IPv4 de outro PC", newPeerIpBuf_, sizeof(newPeerIpBuf_));
            ImGui::SameLine();
            if (ImGui::Button("Adicionar IP", ImVec2(s(135.0f), 0.0f))) {
                const std::string ip(newPeerIpBuf_);
                if (LanNetwork::is_valid_ipv4(ip)) {
                    if (std::find(settings_.remotePeerIps.begin(), settings_.remotePeerIps.end(), ip) == settings_.remotePeerIps.end()) {
                        settings_.remotePeerIps.push_back(ip);
                        dirty = true;
                    }
                    newPeerIpBuf_[0] = '\0';
                } else {
                    show_toast("Esse IP não é válido (exemplo: 26.15.80.12).", true, 4000);
                }
            }

            if (!settings_.remotePeerIps.empty()) {
                for (size_t i = 0; i < settings_.remotePeerIps.size(); ++i) {
                    ImGui::PushID(900 + static_cast<int>(i));
                    ImGui::BulletText("%s", settings_.remotePeerIps[i].c_str());
                    ImGui::SameLine(s(220.0f));
                    if (ImGui::SmallButton("Remover")) {
                        settings_.remotePeerIps.erase(settings_.remotePeerIps.begin() + static_cast<ptrdiff_t>(i));
                        dirty = true;
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
            }

            if (ui::Toggle("Avisar automaticamente as redes locais ativas (broadcast)", &settings_.autoBroadcastLocalSubnets)) {
                dirty = true;
            }
            ImGui::SetNextItemWidth(s(160.0f));
            if (ImGui::InputInt("Conta Steam deste PC (0 = anfitrião, 4 = amigo 1, 8 = amigo 2)", &settings_.steamAccountOffset, 4, 4)) {
                settings_.steamAccountOffset = std::clamp(settings_.steamAccountOffset, 0, 1000);
                dirty = true;
            }
            if (dirty) {
                library_.save_settings(settingsPath_, settings_);
                begin_async_preflight();
            }
            ImGui::TreePop();
        }
    }

    ImGui::EndChild();
    ImGui::Dummy(ImVec2(0.0f, s(28.0f)));
    ImGui::EndChild();
}

}  // namespace sf
