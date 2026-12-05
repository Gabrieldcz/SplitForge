// Tela de jogar com amigos pela internet (conexão direta e modo alternativo por VPN/LAN).
#include "ui/app_ui_internal.hpp"

namespace sf {

using namespace ui_detail;

void SplitForgeApp::draw_network_view() {
    ImGui::BeginChild("NetworkScroll", ImVec2(0.0f, 0.0f), false);
    ImGui::SetCursorPos(ImVec2(s(32.0f), s(26.0f)));
    const float maxW = std::min(s(940.0f), ImGui::GetContentRegionAvail().x - s(64.0f));
    ImGui::BeginChild("NetworkInner", ImVec2(maxW, 0.0f), false, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (fonts_.title) ImGui::PushFont(fonts_.title);
    ImGui::Text("Amigos Remotos (Direto P2P — Sem Radmin e Sem ZeroTier)");
    if (fonts_.title) ImGui::PopFont();
    ImGui::TextWrapped(
        "Seu proprio PC vira o servidor criptografado (IPv6 direto + STUN + UPnP automatico em 1 porta UDP): "
        "jogue com ate 6 pessoas por monitor enquanto amigos em outro estado entram direto no seu PC, sem pagar servidor e sem instalar VPN.");
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    const DirectTunnelStatus dt = directTunnel_.get_status();
    const bool dtBusy = directNetBusy_.load();
    const uint16_t sharePort = activeProfile_.steamEmu.listenPortBase ? activeProfile_.steamEmu.listenPortBase : 47584;

    // === SEÇÃO A: PC HOST = SERVIDOR (ZERO VPN!) ===
    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("1. Hospedar no Meu PC (Modo Servidor Direto)");
    if (fonts_.heading) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.102f, 0.116f, 0.141f, 1.0f));
    ImGui::BeginChild("DirectHostCard", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (!dt.running) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Porta direta do jogo (opcional — 0 = automatico Steam/Photon, 2456 = Valheim):");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(s(110.0f));
        ImGui::InputInt("##d_gport", &directGamePort_, 0, 0);
        directGamePort_ = std::clamp(directGamePort_, 0, 65530);

        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Offset Steam do amigo no convite:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(s(110.0f));
        ImGui::InputInt("##d_off", &inviteOffsetChoice_, 4, 4);
        inviteOffsetChoice_ = std::clamp(inviteOffsetChoice_, 4, 200);
        ImGui::Spacing();

        ImGui::BeginDisabled(dtBusy);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.176f, 0.643f, 0.306f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.224f, 0.725f, 0.365f, 1.0f));
        if (ImGui::Button(dtBusy ? "Iniciando Servidor Direto (STUN/UPnP)..." : "Hospedar Servidor Direto no Meu PC (Sem VPN)",
                          ImVec2(s(390.0f), s(40.0f)))) {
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
        }
        ImGui::PopStyleColor(2);
        ImGui::EndDisabled();
    } else if (dt.mode == DirectTunnelMode::Host) {
        ImGui::TextColored(ImVec4(0.32f, 0.88f, 0.56f, 1.0f),
                           "SERVIDOR DIRETO ATIVO (AES-256 + HMAC) • UDP %u • %zu amigo(s) conectado(s)",
                           static_cast<unsigned>(dt.boundV6Port ? dt.boundV6Port : dt.boundV4Port),
                           dt.peers.size());
        ImGui::TextDisabled("Diagnostico real: %s", dt.natProbe.summary.c_str());
        if (dt.natProbe.upnp.found) {
            ImGui::TextDisabled("Roteador UPnP: %s • Porta mapeada: %s%s",
                                dt.natProbe.upnp.gatewayName.c_str(),
                                dt.natProbe.upnp.mapped ? "SIM" : "NAO",
                                dt.natProbe.routerBehindCgnat ? " (IPv4 em CGNAT — usando IPv6 direto/Hole Punch)" : "");
        }
        ImGui::Spacing();

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.945f, 0.561f, 0.263f, 1.0f));
        if (ImGui::Button("Copiar Convite Direto (SF2)", ImVec2(s(240.0f), s(38.0f)))) {
            ImGui::SetClipboardText(dt.inviteCode.c_str());
            show_toast("Convite Direto SF2 copiado! Envie para seu amigo colar no SplitForge dele.", false, 5500);
        }
        ImGui::PopStyleColor(2);
        ImGui::SameLine(0.0f, s(10.0f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.20f, 0.22f, 1.0f));
        ImGui::BeginDisabled(directNetStopping_.load());
        if (ImGui::Button(directNetStopping_.load() ? "Encerrando..." : "Encerrar Servidor Direto", ImVec2(s(200.0f), s(38.0f)))) {
            begin_async_net_stop();
        }
        ImGui::EndDisabled();
        ImGui::PopStyleColor();

        ImGui::Spacing();
        ImGui::TextDisabled("Se o roteador/CGNAT bloquear entrada direta, peca o codigo SFP do amigo e cole abaixo (Hole Punch simultaneo):");
        ImGui::SetNextItemWidth(-s(200.0f));
        ImGui::InputTextWithHint("##sfp_in", "SFP|2804:...|177.x.x.x|...|...|...", directPunchInBuf_, sizeof(directPunchInBuf_));
        ImGui::SameLine();
        if (ImGui::Button("Perfurar NAT (SFP)", ImVec2(-1.0f, 0.0f))) {
            PunchReturnCode pr{};
            if (DirectNat::decode_punch_return(directPunchInBuf_, pr) && directTunnel_.add_guest_punch_return(pr)) {
                directPunchInBuf_[0] = '\0';
                show_toast("Hole Punch simultaneo enviado! O amigo deve conectar em segundos.", false, 5000);
            } else {
                show_toast("Codigo SFP invalido.", true, 4500);
            }
        }

        if (!dt.peers.empty()) {
            ImGui::Spacing();
            if (ImGui::BeginTable("DirectPeersTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("IP Virtual", ImGuiTableColumnFlags_WidthFixed, s(120.0f));
                ImGui::TableSetupColumn("Endereco Remoto", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthFixed, s(80.0f));
                ImGui::TableSetupColumn("Pacotes", ImGuiTableColumnFlags_WidthFixed, s(140.0f));
                ImGui::TableHeadersRow();
                for (const auto& p : dt.peers) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); ImGui::TextColored(ImVec4(0.32f, 0.88f, 0.56f, 1.0f), "%s", p.virtualIp.c_str());
                    ImGui::TableSetColumnIndex(1); ImGui::Text("%s", p.remoteEndpoint.c_str());
                    ImGui::TableSetColumnIndex(2);
                    if (p.rttMs >= 0) ImGui::Text("%d ms", p.rttMs); else ImGui::TextDisabled("...");
                    ImGui::TableSetColumnIndex(3); ImGui::Text("%llu rx / %llu tx", (unsigned long long)p.rxPackets, (unsigned long long)p.txPackets);
                }
                ImGui::EndTable();
            }
        }
    } else {
        ImGui::TextDisabled("Voce esta conectado como Convidado em outro servidor. Desconecte abaixo para hospedar.");
    }

    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // === SEÇÃO B: ENTRAR DIRETO NO PC DO AMIGO (ZERO VPN!) ===
    if (fonts_.heading) ImGui::PushFont(fonts_.heading);
    ImGui::Text("2. Entrar no Servidor de Outro PC (Direto Sem VPN)");
    if (fonts_.heading) ImGui::PopFont();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.102f, 0.116f, 0.141f, 1.0f));
    ImGui::BeginChild("DirectGuestCard", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar);

    if (dt.mode != DirectTunnelMode::Guest) {
        ImGui::TextDisabled("Cole aqui o Convite Direto (SF2|...) recebido do seu amigo:");
        ImGui::SetNextItemWidth(-s(240.0f));
        ImGui::InputTextWithHint("##sf2_in", "SF2|2804:...|177.x.x.x|47590|...", directInviteInBuf_, sizeof(directInviteInBuf_));
        ImGui::SameLine();
        ImGui::BeginDisabled(dtBusy || dt.running);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.894f, 0.482f, 0.180f, 1.0f));
        if (ImGui::Button(dtBusy ? "Conectando..." : "Conectar Direto (Sem VPN)", ImVec2(-1.0f, 0.0f))) {
            DirectInvite inv{};
            if (DirectNat::decode_direct_invite(directInviteInBuf_, inv)) {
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
                show_toast("Conectando direto ao PC do Host (criptografado, sem VPN)...", false, 5000);
            } else {
                show_toast("Codigo SF2 invalido. Peca ao Host para clicar em 'Copiar Convite Direto (SF2)'.", true, 5500);
            }
        }
        ImGui::PopStyleColor();
        ImGui::EndDisabled();
    } else {
        if (dt.connected) {
            ImGui::TextColored(ImVec4(0.32f, 0.88f, 0.56f, 1.0f),
                               "CONECTADO AO HOST • %s • Ping: %d ms • Slot Virtual 127.10.0.%u",
                               dt.activeTransport.c_str(), dt.rttMs >= 0 ? dt.rttMs : 0,
                               static_cast<unsigned>(dt.localSlot));
            ImGui::TextDisabled("Volte na Biblioteca e clique em 'Jogar em Tela Dividida' — Steam LAN, Photon e LAN direta ja trafegam pelo tunel.");
            ImGui::TextDisabled("Trafego criptografado: %llu UDP • %llu streams TCP • %llu KB",
                                (unsigned long long)dt.udpRelayed,
                                (unsigned long long)dt.tcpStreamsOpened,
                                (unsigned long long)(dt.tcpBytesRelayed / 1024));
        } else {
            ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f),
                               "Tentando conexao direta (IPv6 + IPv4)... Se demorar mais de 5s, envie o codigo SFP abaixo para o Host.");
        }
        ImGui::Spacing();
        if (!dt.punchReturnCode.empty()) {
            if (ImGui::Button("Copiar Codigo de Retorno (SFP - Hole Punch)", ImVec2(s(320.0f), s(36.0f)))) {
                ImGui::SetClipboardText(dt.punchReturnCode.c_str());
                show_toast("Codigo SFP copiado! Envie ao Host para perfurar o NAT simultaneamente.", false, 5500);
            }
            ImGui::SameLine(0.0f, s(10.0f));
        }
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.20f, 0.22f, 1.0f));
        ImGui::BeginDisabled(directNetStopping_.load());
        const bool disconnectClicked =
            ImGui::Button(directNetStopping_.load() ? "Desconectando..." : "Desconectar", ImVec2(s(140.0f), s(36.0f)));
        ImGui::EndDisabled();
        if (disconnectClicked) {
            begin_async_net_stop();
            settings_.steamAccountOffset = 0;
            library_.save_settings(settingsPath_, settings_);
        }
        ImGui::PopStyleColor();
    }

    {
        std::lock_guard<std::mutex> lk(asyncMu_);
        if (!directNetLastErr_.empty()) {
            ImGui::TextColored(ImVec4(0.95f, 0.38f, 0.38f, 1.0f), "Erro DirectNet: %s", directNetLastErr_.c_str());
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // === SEÇÃO C: MODO OPCIONAL LEGADO DE VPN / LAN MANUAL ===
    if (ImGui::TreeNode("Modo Alternativo: VPN Externa ou LAN Manual (Radmin / Tailscale / SF1)")) {
        ImGui::Spacing();
        if (ImGui::SmallButton("Atualizar Interfaces")) {
            networkAdapters_ = LanNetwork::enumerate_ipv4_adapters();
        }
        ImGui::Spacing();

        if (ImGui::BeginTable("AdaptersTbl", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Tipo", ImGuiTableColumnFlags_WidthFixed, s(120.0f));
            ImGui::TableSetupColumn("Interface", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("IPv4", ImGuiTableColumnFlags_WidthFixed, s(155.0f));
            ImGui::TableSetupColumn("Acoes", ImGuiTableColumnFlags_WidthFixed, s(265.0f));
            ImGui::TableHeadersRow();

            for (size_t i = 0; i < networkAdapters_.size(); ++i) {
                const auto& a = networkAdapters_[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextColored(a.isVirtualLan ? ImVec4(0.32f, 0.88f, 0.56f, 1.0f) : ImVec4(0.76f, 0.80f, 0.86f, 1.0f),
                                   "%s", a.kind.c_str());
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
                if (ImGui::SmallButton("Convite SF1")) {
                    const std::string code = LanNetwork::encode_invite_code({a.ipv4, sharePort, inviteOffsetChoice_});
                    ImGui::SetClipboardText(code.c_str());
                    show_toast("Convite SF1 copiado (" + code + ")!", false, 6000);
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Aplicar convite SF1 (VPN/LAN manual):");
        ImGui::SetNextItemWidth(-s(290.0f));
        ImGui::InputTextWithHint("##inv_in", "SF1|26.15.80.12|47584|4", inviteCodeBuf_, sizeof(inviteCodeBuf_));
        ImGui::SameLine();
        if (ImGui::Button("Aplicar SF1", ImVec2(s(145.0f), 0.0f))) {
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
                show_toast("Convite SF1 aplicado! Host " + inv.hostIp, false, 5000);
            } else {
                show_toast("Codigo SF1 invalido.", true, 5000);
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Modo Host (+0)", ImVec2(-1.0f, 0.0f))) {
            settings_.steamAccountOffset = 0;
            library_.save_settings(settingsPath_, settings_);
            begin_async_preflight();
        }

        bool dirty = false;
        ImGui::Spacing();
        ImGui::SetNextItemWidth(s(280.0f));
        ImGui::InputTextWithHint("##peer_ip", "Adicionar IPv4 manual", newPeerIpBuf_, sizeof(newPeerIpBuf_));
        ImGui::SameLine();
        if (ImGui::Button("Adicionar IP", ImVec2(s(135.0f), 0.0f))) {
            const std::string ip(newPeerIpBuf_);
            if (LanNetwork::is_valid_ipv4(ip)) {
                if (std::find(settings_.remotePeerIps.begin(), settings_.remotePeerIps.end(), ip) == settings_.remotePeerIps.end()) {
                    settings_.remotePeerIps.push_back(ip);
                    dirty = true;
                }
                newPeerIpBuf_[0] = '\0';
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

        if (ImGui::Checkbox("Broadcast automatico nas sub-redes LAN ativas", &settings_.autoBroadcastLocalSubnets)) {
            dirty = true;
        }
        ImGui::SetNextItemWidth(s(160.0f));
        if (ImGui::InputInt("Offset de Conta Steam (0=Host, 4=Amigo 1, 8=Amigo 2)", &settings_.steamAccountOffset, 4, 4)) {
            settings_.steamAccountOffset = std::clamp(settings_.steamAccountOffset, 0, 1000);
            dirty = true;
        }
        if (dirty) {
            library_.save_settings(settingsPath_, settings_);
            begin_async_preflight();
        }
        ImGui::TreePop();
    }

    ImGui::EndChild();
    ImGui::Dummy(ImVec2(0.0f, s(28.0f)));
    ImGui::EndChild();
}

}  // namespace sf
