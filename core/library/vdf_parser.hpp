#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace sf {

struct VdfNode {
    std::map<std::string, std::string> values;
    std::map<std::string, VdfNode>     children;

    std::optional<std::string> find_value_ci(std::string_view key) const;
    const VdfNode*             find_child_ci(std::string_view key) const;
};

// Parses Valve KeyValues (libraryfolders.vdf, appmanifest_*.acf) into a structured tree.
bool parse_vdf(std::string_view text, VdfNode& outRoot, std::string* outError = nullptr);

}  // namespace sf
