#include "core/patcher/config_patcher.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <nlohmann/json.hpp>
#include <shlobj.h>
#include <windows.h>

#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>

namespace sf {

namespace fs = std::filesystem;

namespace {

std::vector<std::string> split_dot_path(const std::string& path) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : path) {
        if (c == '.') {
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    return parts;
}

nlohmann::json* navigate_or_create_path(nlohmann::json& root, const std::string& dotPath) {
    const auto parts = split_dot_path(dotPath);
    if (parts.empty()) return nullptr;
    nlohmann::json* cur = &root;
    for (size_t i = 0; i < parts.size(); ++i) {
        // Só cria o que falta: um nó intermediário que já é lista/texto/número é dado do jogo e não pode
        // ser trocado por um objeto vazio (isso apagava tudo que estava dentro dele).
        if (cur->is_null()) *cur = nlohmann::json::object();
        if (!cur->is_object()) return nullptr;
        cur = &((*cur)[parts[i]]);
    }
    return cur;
}

std::string trim_ws(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

fs::path get_host_known_folder(const std::string& scope) {
    const KNOWNFOLDERID* fid = nullptr;
    if (scope == "redirect_local_low")      fid = &FOLDERID_LocalAppDataLow;
    else if (scope == "redirect_app_data")  fid = &FOLDERID_RoamingAppData;
    else if (scope == "redirect_local_app_data") fid = &FOLDERID_LocalAppData;
    else if (scope == "redirect_documents") fid = &FOLDERID_Documents;
    if (!fid) return {};

    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(*fid, 0, nullptr, &raw)) && raw) {
        fs::path p(raw);
        CoTaskMemFree(raw);
        return p;
    }
    return {};
}

fs::path resolve_scope_dir(const std::string& scope, const PatchScopeDirs& dirs) {
    if (scope == "instance_file")           return dirs.instanceDir;
    if (scope == "redirect_local_low")      return dirs.redirectLocalAppDataLow;
    if (scope == "redirect_app_data")       return dirs.redirectAppData;
    if (scope == "redirect_local_app_data") return dirs.redirectLocalAppData;
    if (scope == "redirect_documents")      return dirs.redirectDocuments;
    return {};
}

// Tmp único por processo+thread: patches paralelos (um por jogador) nunca disputam o mesmo arquivo temporário
fs::path unique_tmp_path(const fs::path& target) {
    return target.wstring() + L".sf_tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
           std::to_wstring(GetCurrentThreadId());
}

// Mutex por caminho de destino (minúsculo): serializa ler-alterar-gravar do MESMO arquivo entre threads
std::mutex& mutex_for_path(const fs::path& target) {
    static std::mutex mapMu;
    static std::map<std::wstring, std::unique_ptr<std::mutex>> locks;
    std::error_code ec;
    fs::path norm = fs::weakly_canonical(target, ec);
    if (ec) norm = target.lexically_normal();
    const std::wstring key = to_lower_wide(norm.wstring());
    std::lock_guard<std::mutex> lock(mapMu);
    auto& slot = locks[key];
    if (!slot) slot = std::make_unique<std::mutex>();
    return *slot;
}

// Verdadeiro se algum componente entre 'base' (exclusivo) e o diretório de 'target' for junção/symlink
// (gravar ali alteraria a instalação real do jogo, compartilhada entre jogadores)
bool crosses_reparse_point(const fs::path& base, const fs::path& target) {
    std::error_code ec;
    const fs::path rel = fs::relative(target.parent_path(), base, ec);
    if (ec) return true;
    fs::path cur = base;
    for (const auto& part : rel) {
        if (part == L"." ) continue;
        if (part == L"..") return true;
        cur /= part;
        const DWORD a = GetFileAttributesW(cur.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
    }
    return false;
}

// Verdadeiro se 'target' sai de 'base' (caminho absoluto, ".." ou outro disco) depois de normalizado
bool escapes_base(const fs::path& base, const fs::path& target) {
    const fs::path rel = target.lexically_normal().lexically_relative(base.lexically_normal());
    if (rel.empty()) return true;
    const auto first = *rel.begin();
    return first == L".." || rel.is_absolute();
}

// Lê o arquivo de texto corretamente esteja ele em UTF-8 puro, UTF-8 com BOM (Unity/C#) ou UTF-16 LE com BOM (INI da Unreal)
// outHadUtf8Bom: o arquivo começava com EF BB BF (o patch grava de volta com ele)
bool read_text_file_normalized(const fs::path& filePath, std::string& outUtf8, bool& outWasUtf16Le,
                               bool* outHadUtf8Bom = nullptr) {
    outUtf8.clear();
    outWasUtf16Le = false;
    if (outHadUtf8Bom) *outHadUtf8Bom = false;
    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs) return false;
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        if (outHadUtf8Bom) *outHadUtf8Bom = true;
        outUtf8 = raw.substr(3);
        return true;
    }
    if (raw.size() >= 2 &&
        static_cast<unsigned char>(raw[0]) == 0xFF &&
        static_cast<unsigned char>(raw[1]) == 0xFE) {
        outWasUtf16Le = true;
        const size_t wlen = (raw.size() - 2) / 2;
        if (wlen > 0) {
            std::wstring ws(wlen, L'\0');
            std::memcpy(ws.data(), raw.data() + 2, wlen * sizeof(wchar_t));
            outUtf8 = wide_to_utf8(ws);
        }
        return true;
    }
    outUtf8 = std::move(raw);
    return true;
}

}  // namespace

bool ConfigPatcher::patch_json_file(const fs::path& filePath,
                                    const std::vector<PatchOperation>& ops,
                                    const TemplateVars& vars,
                                    std::string* outErr) {
    std::lock_guard<std::mutex> pathLock(mutex_for_path(filePath));
    nlohmann::json root = nlohmann::json::object();
    std::error_code ec;
    // O arquivo volta na mesma codificação em que estava (UTF-16 ou UTF-8 com BOM): antes virava UTF-8 sem BOM
    bool jsonWasUtf16 = false;
    bool jsonHadBom   = false;
    if (fs::exists(filePath, ec)) {
        std::string text;
        if (!read_text_file_normalized(filePath, text, jsonWasUtf16, &jsonHadBom)) {
            if (outErr) *outErr = "Unable to open JSON file: " + wide_to_utf8(filePath.wstring());
            return false;
        }
        if (!trim_ws(text).empty()) {
            try {
                root = nlohmann::json::parse(text);
                if (!root.is_object()) {
                    // Raiz em lista/valor: regravar como objeto apagaria o conteúdo original do jogo
                    if (outErr) *outErr = "O arquivo " + wide_to_utf8(filePath.wstring()) +
                                          " nao comeca com um objeto JSON; o patch foi recusado para nao apagar o conteudo dele.";
                    return false;
                }
            } catch (const std::exception& e) {
                if (outErr) *outErr = std::string("Invalid JSON in ") + wide_to_utf8(filePath.wstring()) + ": " + e.what();
                return false;
            }
        }
    }

    for (const auto& op : ops) {
        if (!op.arrayPath.empty() && !op.matchKey.empty()) {
            nlohmann::json* arr = navigate_or_create_path(root, op.arrayPath);
            if (!arr) continue;
            if (!arr->is_array()) *arr = nlohmann::json::array();

            const std::string wantedMatch = expand_template_string(op.matchValue, vars);
            const nlohmann::json expandedFields = expand_template_json(op.setFields, vars);

            nlohmann::json* targetObj = nullptr;
            for (auto& item : *arr) {
                if (item.is_object() && item.contains(op.matchKey)) {
                    const auto& mk = item[op.matchKey];
                    const std::string mkStr = mk.is_string() ? mk.get<std::string>() : mk.dump();
                    if (mkStr == wantedMatch) {
                        targetObj = &item;
                        break;
                    }
                }
            }

            if (!targetObj) {
                nlohmann::json newObj = nlohmann::json::object();
                newObj[op.matchKey] = wantedMatch;
                arr->push_back(std::move(newObj));
                targetObj = &arr->back();
            }

            if (expandedFields.is_object()) {
                for (auto it = expandedFields.begin(); it != expandedFields.end(); ++it) {
                    (*targetObj)[it.key()] = it.value();
                }
            }
        } else if (!op.path.empty()) {
            nlohmann::json* slot = navigate_or_create_path(root, op.path);
            if (slot) {
                *slot = expand_template_json(op.value, vars);
            }
        }
    }

    fs::create_directories(filePath.parent_path(), ec);
    const fs::path tmpPath = unique_tmp_path(filePath);
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (outErr) *outErr = "Nao foi possivel gravar o JSON alterado: " + wide_to_utf8(filePath.wstring());
            return false;
        }
        const std::string outText = root.dump(2) + "\n";
        if (jsonWasUtf16) {
            const uint8_t bom16[2] = {0xFF, 0xFE};
            ofs.write(reinterpret_cast<const char*>(bom16), 2);
            const std::wstring wOut = utf8_to_wide(outText);
            ofs.write(reinterpret_cast<const char*>(wOut.data()),
                      static_cast<std::streamsize>(wOut.size() * sizeof(wchar_t)));
        } else {
            if (jsonHadBom) ofs.write("\xEF\xBB\xBF", 3);
            ofs << outText;
        }
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmpPath, ec);
            if (outErr) *outErr = "Falha ao gravar o JSON alterado (disco cheio?): " + wide_to_utf8(filePath.wstring());
            return false;
        }
    }
    if (!MoveFileExW(tmpPath.c_str(), filePath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD mvErr = GetLastError();
        fs::remove(tmpPath, ec);
        if (outErr) *outErr = "Falha ao substituir o JSON " + wide_to_utf8(filePath.wstring()) + ": " + format_win32_error(mvErr);
        return false;
    }
    return true;
}

bool ConfigPatcher::patch_ini_file(const fs::path& filePath,
                                   const std::vector<PatchOperation>& ops,
                                   const TemplateVars& vars,
                                   std::string* outErr) {
    std::lock_guard<std::mutex> pathLock(mutex_for_path(filePath));
    std::vector<std::string> lines;
    bool wasUtf16Le = false;
    bool hadUtf8Bom = false;
    std::error_code ec;
    if (fs::exists(filePath, ec)) {
        std::string text;
        if (!read_text_file_normalized(filePath, text, wasUtf16Le, &hadUtf8Bom)) {
            if (outErr) *outErr = "Unable to open INI file: " + wide_to_utf8(filePath.wstring());
            return false;
        }
        std::istringstream iss(text);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
        }
    }

    for (const auto& op : ops) {
        if (op.key.empty()) continue;
        const std::string wantSection = to_lower_ascii(trim_ws(op.section));
        const std::string wantKey     = to_lower_ascii(trim_ws(op.key));
        const std::string newVal      = expand_template_string(op.iniValue, vars);
        const std::string newLine     = op.key + "=" + newVal;

        std::string currentSection;
        int sectionStartIdx = -1;
        int sectionEndIdx   = static_cast<int>(lines.size());
        bool updated        = false;

        for (size_t i = 0; i < lines.size(); ++i) {
            const std::string t = trim_ws(lines[i]);
            if (t.empty() || t[0] == ';' || t[0] == '#') continue;

            // Cabeçalho de seção, aceitando comentário depois do "]" ("[Video] ; gráficos")
            size_t close = std::string::npos;
            if (t.front() == '[') {
                close = t.find(']');
                if (close != std::string::npos) {
                    const std::string rest = trim_ws(t.substr(close + 1));
                    if (!rest.empty() && rest[0] != ';' && rest[0] != '#') close = std::string::npos;
                }
            }
            if (close != std::string::npos) {
                if (sectionStartIdx >= 0 && currentSection == wantSection) {
                    sectionEndIdx = static_cast<int>(i);
                    break;
                }
                currentSection = to_lower_ascii(trim_ws(t.substr(1, close - 1)));
                if (currentSection == wantSection) {
                    sectionStartIdx = static_cast<int>(i);
                }
                continue;
            }

            if (currentSection == wantSection) {
                const size_t eq = lines[i].find('=');
                if (eq != std::string::npos) {
                    const std::string k = to_lower_ascii(trim_ws(lines[i].substr(0, eq)));
                    if (k == wantKey) {
                        lines[i] = newLine;
                        updated  = true;
                        break;
                    }
                }
            }
        }

        if (!updated) {
            if (wantSection.empty()) {
                lines.insert(lines.begin(), newLine);
            } else if (sectionStartIdx >= 0) {
                lines.insert(lines.begin() + sectionEndIdx, newLine);
            } else {
                if (!lines.empty() && !lines.back().empty()) lines.push_back("");
                lines.push_back("[" + op.section + "]");
                lines.push_back(newLine);
            }
        }
    }

    fs::create_directories(filePath.parent_path(), ec);
    const fs::path tmpPath = unique_tmp_path(filePath);
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (outErr) *outErr = "Nao foi possivel gravar o INI alterado: " + wide_to_utf8(filePath.wstring());
            return false;
        }
        if (wasUtf16Le) {
            const uint8_t bom[2] = {0xFF, 0xFE};
            ofs.write(reinterpret_cast<const char*>(bom), 2);
            std::string joined;
            for (const auto& l : lines) {
                joined += l;
                joined += "\r\n";
            }
            const std::wstring wOut = utf8_to_wide(joined);
            if (!wOut.empty()) {
                ofs.write(reinterpret_cast<const char*>(wOut.data()),
                          static_cast<std::streamsize>(wOut.size() * sizeof(wchar_t)));
            }
        } else {
            if (hadUtf8Bom) ofs.write("\xEF\xBB\xBF", 3);
            for (const auto& l : lines) {
                ofs << l << "\r\n";
            }
        }
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmpPath, ec);
            if (outErr) *outErr = "Falha ao gravar o INI alterado (disco cheio?): " + wide_to_utf8(filePath.wstring());
            return false;
        }
    }
    if (!MoveFileExW(tmpPath.c_str(), filePath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD mvErr = GetLastError();
        fs::remove(tmpPath, ec);
        if (outErr) *outErr = "Falha ao substituir o INI " + wide_to_utf8(filePath.wstring()) + ": " + format_win32_error(mvErr);
        return false;
    }
    return true;
}

bool ConfigPatcher::patch_hkcu_registry(const std::string& subkey,
                                        const std::vector<PatchOperation>& ops,
                                        const TemplateVars& vars,
                                        BackupJournal& journal,
                                        std::string* outErr) {
    if (!BackupJournal::is_safe_hkcu_subkey(subkey)) {
        if (outErr) *outErr = "Chave de registro recusada por seguranca (HKCU\\" + subkey + ").";
        return false;
    }

    // Guarda qual parte do caminho ainda não existia, para a restauração apagar as chaves que criamos
    const std::string createdRoot = BackupJournal::first_missing_hkcu_key(subkey);
    HKEY hKey = nullptr;
    const std::wstring wSub = utf8_to_wide(subkey);
    DWORD disp = 0;
    const LONG openRc = RegCreateKeyExW(
        HKEY_CURRENT_USER, wSub.c_str(), 0, nullptr, 0, KEY_SET_VALUE | KEY_READ, nullptr, &hKey, &disp);
    if (openRc != ERROR_SUCCESS) {
        if (outErr) *outErr = "Failed opening HKCU\\" + subkey + ": " + format_win32_error(static_cast<DWORD>(openRc));
        return false;
    }

    bool ok = true;
    for (const auto& op : ops) {
        if (op.regValueName.empty()) continue;
        if (!journal.record_hkcu_value(subkey, op.regValueName, outErr, createdRoot)) {
            ok = false;
            break;
        }

        const std::wstring wName = utf8_to_wide(op.regValueName);
        const std::string expanded = expand_template_string(op.regValue, vars);
        const std::string typeLower = to_lower_ascii(op.regValueType);

        if (typeLower == "dword") {
            // Decimal ou hexadecimal com 0x (como os tweaks de registro costumam vir), inteiro e até 0xFFFFFFFF.
            // Antes "0x10" virava 0 e lixo gravava 0 sem aviso.
            const std::string txt = trim_ws(expanded);
            const bool isHex = txt.size() > 2 && txt[0] == '0' && (txt[1] == 'x' || txt[1] == 'X');
            const std::string digits = isHex ? txt.substr(2) : txt;
            uint64_t acc = 0;
            bool valid = !digits.empty() && digits.size() <= (isHex ? 8u : 10u);
            for (char c : digits) {
                if (!valid) break;
                int d = -1;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (isHex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (isHex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
                if (d < 0) valid = false;
                else acc = acc * (isHex ? 16u : 10u) + static_cast<uint64_t>(d);
            }
            if (!valid || acc > 0xFFFFFFFFull) {
                if (outErr) *outErr = "O valor \"" + expanded + "\" do perfil nao e um numero valido para " + op.regValueName +
                                      " (REG_DWORD); o patch foi recusado.";
                ok = false;
                break;
            }
            const DWORD val = static_cast<DWORD>(acc);
            const LONG rc = RegSetValueExW(hKey, wName.c_str(), 0, REG_DWORD,
                                           reinterpret_cast<const BYTE*>(&val), sizeof(val));
            if (rc != ERROR_SUCCESS) {
                if (outErr) *outErr = "Failed setting REG_DWORD " + op.regValueName;
                ok = false;
                break;
            }
        } else {
            const std::wstring wVal = utf8_to_wide(expanded);
            const LONG rc = RegSetValueExW(
                hKey, wName.c_str(), 0, REG_SZ,
                reinterpret_cast<const BYTE*>(wVal.c_str()),
                static_cast<DWORD>((wVal.size() + 1) * sizeof(wchar_t)));
            if (rc != ERROR_SUCCESS) {
                if (outErr) *outErr = "Failed setting REG_SZ " + op.regValueName;
                ok = false;
                break;
            }
        }
    }

    RegCloseKey(hKey);
    return ok;
}

void ConfigPatcher::seed_isolated_files(const GameProfile& profile, const PatchScopeDirs& dirs) {
    std::error_code ec;
    for (const auto& rule : profile.seedFiles) {
        const fs::path hostBase   = get_host_known_folder(rule.scope);
        const fs::path targetBase = resolve_scope_dir(rule.scope, dirs);
        if (hostBase.empty() || targetBase.empty()) continue;

        const fs::path src = hostBase / utf8_to_wide(rule.relativePath);
        const fs::path dst = targetBase / utf8_to_wide(rule.relativePath);
        if (escapes_base(hostBase, src) || escapes_base(targetBase, dst)) {
            Logger::instance().warn("Patcher", "seed_files recusado (caminho fora da pasta do jogador): " + rule.relativePath);
            continue;
        }
        if (fs::exists(src, ec) && !fs::exists(dst, ec)) {
            fs::create_directories(dst.parent_path(), ec);
            fs::copy_file(src, dst, fs::copy_options::none, ec);
            if (!ec) {
                Logger::instance().info("Patcher", "Seeded player config from host: " + rule.relativePath);
            }
        }
    }
}

bool ConfigPatcher::apply_profile_patches(const GameProfile& profile,
                                          const PatchScopeDirs& dirs,
                                          const TemplateVars& vars,
                                          BackupJournal& journal,
                                          std::string* outErr) {
    for (const auto& rule : profile.configPatches) {
        const std::string t = to_lower_ascii(rule.type);
        if (t == "registry" || rule.scope == "hkcu") {
            if (!patch_hkcu_registry(rule.target, rule.operations, vars, journal, outErr)) {
                return false;
            }
            continue;
        }

        fs::path targetPath;
        bool needsBackup = false;
        if (rule.scope == "host_file") {
            targetPath  = utf8_to_wide(expand_template_string(rule.target, vars));
            needsBackup = true;
        } else {
            const fs::path base = resolve_scope_dir(rule.scope, dirs);
            if (base.empty()) continue;
            targetPath = base / utf8_to_wide(rule.target);
            if (escapes_base(base, targetPath)) {
                // Um alvo com ..\.. ou caminho absoluto num perfil sairia da pasta do jogador e gravaria sem backup
                if (outErr) *outErr = "O arquivo \"" + rule.target + "\" do perfil aponta para fora da pasta permitida; "
                                      "o patch foi recusado.";
                return false;
            }
            if (rule.scope == "instance_file") {
                if (dirs.instanceIsRealInstall) {
                    // Modo in-place: o alvo é um arquivo da instalação REAL. Faz backup no journal (restaurado no fim da sessão)
                    needsBackup = true;
                    Logger::instance().warn("Patcher", "In-place instance_file patch touches the real game file (backed up in journal): " +
                                                       rule.target);
                } else if (crosses_reparse_point(base, targetPath)) {
                    // Dentro de uma junção: gravar aqui mudaria a instalação real sem backup. Recusa.
                    if (outErr) *outErr = "O arquivo \"" + rule.target + "\" do perfil fica dentro de uma pasta compartilhada "
                                          "com a instalacao real do jogo; o patch foi recusado para nao alterar o jogo original.";
                    return false;
                }
            }
        }

        if (needsBackup) {
            if (!journal.record_file(targetPath, outErr)) return false;
        }

        if (t == "json") {
            if (!patch_json_file(targetPath, rule.operations, vars, outErr)) return false;
        } else if (t == "ini") {
            if (!patch_ini_file(targetPath, rule.operations, vars, outErr)) return false;
        } else {
            Logger::instance().warn("Patcher", "Unknown config patch type: " + rule.type);
        }
    }
    return true;
}

}  // namespace sf
