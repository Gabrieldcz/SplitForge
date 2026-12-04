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

    static PreflightReport run_checks(const GameEntry& game,
                                      const GameProfile& profile,
                                      const AppSettings& settings,
                                      const std::filesystem::path& hookDllPath,
                                      int playerCount,
                                      bool includeSlowFirewallCheck = false);
};

}  // namespace sf
