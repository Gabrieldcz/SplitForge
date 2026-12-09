#include "core/library/vdf_parser.hpp"

#include "shared/utf8_util.hpp"

#include <cctype>
#include <vector>

namespace sf {

std::optional<std::string> VdfNode::find_value_ci(std::string_view key) const {
    const std::string lk = to_lower_ascii(key);
    for (const auto& [k, v] : values) {
        if (to_lower_ascii(k) == lk) return v;
    }
    return std::nullopt;
}

const VdfNode* VdfNode::find_child_ci(std::string_view key) const {
    const std::string lk = to_lower_ascii(key);
    for (const auto& [k, child] : children) {
        if (to_lower_ascii(k) == lk) return &child;
    }
    return nullptr;
}

namespace {

struct Token {
    enum Type { String, LBrace, RBrace } type;
    std::string text;
};

bool tokenize_vdf(std::string_view src, std::vector<Token>& tokens, std::string* err) {
    size_t i = 0;
    const size_t n = src.size();

    // Pula o BOM UTF-8, se houver
    if (n >= 3 && static_cast<unsigned char>(src[0]) == 0xEF &&
        static_cast<unsigned char>(src[1]) == 0xBB &&
        static_cast<unsigned char>(src[2]) == 0xBF) {
        i = 3;
    }

    while (i < n) {
        const char c = src[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (c == '{') {
            tokens.push_back({Token::LBrace, "{"});
            ++i;
            continue;
        }
        if (c == '}') {
            tokens.push_back({Token::RBrace, "}"});
            ++i;
            continue;
        }
        if (c == '"') {
            ++i;
            std::string s;
            bool closed = false;
            while (i < n) {
                if (src[i] == '\\' && i + 1 < n) {
                    const char next = src[i + 1];
                    // Só os escapes do KeyValues da Valve; qualquer outra barra é literal ("D:\SteamLibrary" escrito sem
                    // escapar por ferramentas de terceiros virava "D:SteamLibrary")
                    if (next == 'n') s.push_back('\n');
                    else if (next == 't') s.push_back('\t');
                    else if (next == '\\' || next == '"') s.push_back(next);
                    else {
                        s.push_back('\\');
                        ++i;
                        continue;
                    }
                    i += 2;
                } else if (src[i] == '"') {
                    ++i;
                    closed = true;
                    break;
                } else {
                    s.push_back(src[i++]);
                }
            }
            if (!closed) {
                if (err) *err = "Unterminated quoted string in VDF";
                return false;
            }
            tokens.push_back({Token::String, std::move(s)});
            continue;
        }

        // Token solto sem aspas
        std::string s;
        while (i < n && !std::isspace(static_cast<unsigned char>(src[i])) &&
               src[i] != '{' && src[i] != '}' && src[i] != '"') {
            s.push_back(src[i++]);
        }
        if (!s.empty()) {
            tokens.push_back({Token::String, std::move(s)});
        }
    }
    return true;
}

constexpr int kMaxVdfDepth = 64;  // Arquivos reais da Steam têm 3 ou 4 níveis; mais que isso é arquivo corrompido

bool parse_block(const std::vector<Token>& tokens, size_t& pos, VdfNode& node, bool expectRBrace, std::string* err,
                 int depth = 0) {
    if (depth > kMaxVdfDepth) {
        if (err) *err = "VDF nested too deep (corrupted file?)";
        return false;
    }
    while (pos < tokens.size()) {
        if (tokens[pos].type == Token::RBrace) {
            if (expectRBrace) {
                ++pos;
                return true;
            }
            if (err) *err = "Unexpected '}' at top level";
            return false;
        }
        if (tokens[pos].type != Token::String) {
            if (err) *err = "Expected key string in VDF";
            return false;
        }
        const std::string key = tokens[pos++].text;
        if (pos >= tokens.size()) {
            if (err) *err = "Unexpected end of VDF after key: " + key;
            return false;
        }

        if (tokens[pos].type == Token::LBrace) {
            ++pos;
            VdfNode child;
            if (!parse_block(tokens, pos, child, true, err, depth + 1)) return false;
            node.children[key] = std::move(child);
        } else if (tokens[pos].type == Token::String) {
            node.values[key] = tokens[pos++].text;
        } else {
            if (err) *err = "Unexpected token after key: " + key;
            return false;
        }
    }
    if (expectRBrace) {
        if (err) *err = "Missing closing '}' in VDF";
        return false;
    }
    return true;
}

}  // namespace

bool parse_vdf(std::string_view text, VdfNode& outRoot, std::string* outError) {
    outRoot = VdfNode{};
    std::vector<Token> tokens;
    if (!tokenize_vdf(text, tokens, outError)) {
        return false;
    }
    size_t pos = 0;
    return parse_block(tokens, pos, outRoot, false, outError);
}

}  // namespace sf
