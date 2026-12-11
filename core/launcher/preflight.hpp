#pragma once

#include "core/library/game_library.hpp"
#include "core/profile/game_profile.hpp"

#include <string>
#include <vector>

namespace sf {

enum class CheckSeverity {
    Ok      = 0,
    Warning = 1,
    Blocker = 2,
};

struct PreflightItem {
    CheckSeverity severity = CheckSeverity::Ok;
    std::string   title;
    std::string   detail;
};

// Situação do Firewall do Windows para o DirectNet (o anfitrião precisa receber UDP da internet)
struct DirectNetFirewallState {
    bool        queried          = false;  // conseguiu ler a política
    bool        enabledOnCurrent = false;  // firewall ligado no perfil de rede em uso (Privada/Pública/Domínio)
    bool        blockAllInbound  = false;  // "Bloquear todas as conexões de entrada" marcado
    bool        udpAllowed       = false;  // regra de entrada que libera UDP do SplitForge no perfil atual
    bool        udpBlocked       = false;  // regra de entrada que BLOQUEIA o SplitForge (vence qualquer liberação)
    std::string profileName;               // "Privada", "Pública", "Domínio"
    // true quando amigos de fora provavelmente não conseguem chegar até este PC
    bool needs_fix() const { return queried && enabledOnCurrent && (blockAllInbound || udpBlocked || !udpAllowed); }
};

// DLL de hook que serve para o executável (x64 -> splitforge_hook64.dll, x86 -> splitforge_hook32.dll ao lado).
// Vazio quando não há DLL para essa arquitetura.
std::filesystem::path hook_dll_for_target(const std::filesystem::path& hook64Path, PeArch arch);

struct PreflightReport {
    std::vector<PreflightItem> items;
    bool hasBlockers() const {
        for (const auto& i : items) {
            if (i.severity == CheckSeverity::Blocker) return true;
        }
        return false;
    }
};

class PreflightChecker {
public:
    static bool is_process_running_by_name(const std::wstring& exeName);

    // Inspeção somente leitura do Firewall do Windows via INetFwPolicy2 (nunca altera regras do firewall)
    static PreflightItem check_firewall_for_exe(const std::filesystem::path& exePath);

    // Só leitura: olha protocolo (UDP/qualquer), direção (entrada) e o perfil de rede em uso, não só o nome do .exe
    static DirectNetFirewallState check_direct_net_firewall(const std::filesystem::path& exePath);
    // Parâmetros do cmd.exe que removem as regras de entrada antigas do exe (inclusive bloqueios) e criam uma de liberação
    static std::wstring direct_net_firewall_fix_params(const std::filesystem::path& exePath);
    // Roda o comando acima como administrador (o Windows mostra o UAC). Espera terminar. false = recusado ou falhou.
    static bool request_direct_net_firewall_fix(const std::filesystem::path& exePath, std::string* err = nullptr);

    static PreflightReport run_checks(const GameEntry& game,
                                      const GameProfile& profile,
                                      const AppSettings& settings,
                                      const std::filesystem::path& hookDllPath,
                                      int playerCount,
                                      bool includeSlowFirewallCheck = false);
};

}  // namespace sf
