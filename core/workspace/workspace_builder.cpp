#include "core/workspace/workspace_builder.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <vector>

namespace sf {

namespace fs = std::filesystem;

namespace {

// Layout documentado do REPARSE_DATA_BUFFER do Windows para IO_REPARSE_TAG_MOUNT_POINT
struct MountPointReparseHeader {
    ULONG  ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    USHORT SubstituteNameOffset;
    USHORT SubstituteNameLength;
    USHORT PrintNameOffset;
    USHORT PrintNameLength;
};

constexpr size_t kMountPointPathOffset = sizeof(MountPointReparseHeader);

// Margem de segurança exigida além dos bytes copiados (logs, shaders, saves novos do jogo)
constexpr uint64_t kFreeSpaceMarginBytes = 512ULL * 1024ULL * 1024ULL;
// Se uma junção falhar, só copia a subpasta no lugar dela se ela for pequena; acima disso aborta com mensagem clara
constexpr uint64_t kJunctionFallbackMaxBytes = 128ULL * 1024ULL * 1024ULL;
// Profundidade máxima da varredura de pastas de save (evita andar por árvores patológicas)
constexpr int kSaveScanMaxDepth = 12;

std::string norm_rel_lower(std::string_view s) {
    std::string out = to_lower_ascii(s);
    for (char& c : out) {
        if (c == '\\') c = '/';
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    while (!out.empty() && out.back() == '/') out.pop_back();
    return out;
}

std::string rel_lower_of(const fs::path& rel) {
    return norm_rel_lower(wide_to_utf8(rel.wstring()));
}

bool is_reparse_point(const fs::path& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

// Sobe até achar um ancestral existente (a pasta de instâncias pode ainda não existir)
fs::path existing_ancestor(const fs::path& p) {
    std::error_code ec;
    fs::path cur = fs::absolute(p, ec);
    if (ec) cur = p;
    while (!cur.empty()) {
        if (GetFileAttributesW(cur.c_str()) != INVALID_FILE_ATTRIBUTES) return cur;
        const fs::path parent = cur.parent_path();
        if (parent == cur) break;
        cur = parent;
    }
    return {};
}

bool same_volume(const fs::path& a, const fs::path& b) {
    std::wstring fsA, fsB;
    uint64_t freeA = 0, freeB = 0;
    uint32_t serA = 0, serB = 0;
    if (WorkspaceBuilder::query_volume_info(a, fsA, freeA, &serA) &&
        WorkspaceBuilder::query_volume_info(b, fsB, freeB, &serB)) {
        return serA != 0 && serA == serB;
    }
    // Alternativa: compara a letra da unidade
    const std::wstring ra = to_lower_wide(a.root_name().wstring());
    const std::wstring rb = to_lower_wide(b.root_name().wstring());
    return !ra.empty() && ra == rb;
}

bool fs_supports_links(const std::wstring& fsName) {
    const std::wstring low = to_lower_wide(fsName);
    return low == L"ntfs" || low == L"refs";
}

std::string human_mb(uint64_t bytes) {
    return std::to_string((bytes + (1024ULL * 1024ULL) - 1) / (1024ULL * 1024ULL)) + " MB";
}

bool has_any_excluded_direct_child(const fs::path& dir, const std::set<std::string>& excludeNames) {
    if (excludeNames.empty()) return false;
    std::error_code ec;
    for (const auto& ex : excludeNames) {
        if (fs::exists(dir / utf8_to_wide(ex), ec)) {
            return true;
        }
    }
    return false;
}

bool is_auto_copy_mutable_file(const fs::path& srcFile, const std::string& nameLower, const std::string& relLower) {
    // Só copia automaticamente arquivos pequenos de config/log/estado em pouca profundidade (raiz / pasta do exe / pastas de config de 1 nível)
    // para que jogos multi-instância NUNCA batam em ERROR_SHARING_VIOLATION nem corrompam o diretório de instalação original do jogo!
    const size_t slashes = static_cast<size_t>(std::count(relLower.begin(), relLower.end(), '/'));
    if (slashes > 3) return false;

    const size_t dot = nameLower.rfind('.');
    if (dot == std::string::npos) return false;
    const std::string ext = nameLower.substr(dot);
    const bool mutableExt =
        (ext == ".ini" || ext == ".cfg" || ext == ".log" || ext == ".json" || ext == ".xml" ||
         ext == ".sav" || ext == ".db"  || ext == ".sqlite" || ext == ".sqlite3" ||
         ext == ".yaml" || ext == ".yml" || ext == ".toml" || ext == ".prefs");
    if (!mutableExt) return false;

    std::error_code ec;
    const uintmax_t sz = fs::file_size(srcFile, ec);
    return !ec && sz <= (2ULL * 1024ULL * 1024ULL);  // <= 2 MB
}

// Soma o tamanho de uma árvore (sem seguir junções), parando assim que passar de 'limit'
uint64_t tree_size_capped(const fs::path& dir, uint64_t limit) {
    uint64_t total = 0;
    std::vector<fs::path> stack{dir};
    while (!stack.empty() && total <= limit) {
        const fs::path cur = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW((cur / L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                    FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                stack.push_back(cur / fd.cFileName);
            } else {
                total += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            }
        } while (total <= limit && FindNextFileW(h, &fd));
        FindClose(h);
    }
    return total;
}

bool files_equal(const fs::path& a, const fs::path& b) {
    std::error_code ec1, ec2;
    const auto sa = fs::file_size(a, ec1);
    const auto sb = fs::file_size(b, ec2);
    if (ec1 || ec2 || sa != sb) return false;
    std::ifstream fa(a, std::ios::binary);
    std::ifstream fb(b, std::ios::binary);
    if (!fa || !fb) return false;
    std::vector<char> ba(64 * 1024), bb(64 * 1024);
    while (fa && fb) {
        fa.read(ba.data(), static_cast<std::streamsize>(ba.size()));
        fb.read(bb.data(), static_cast<std::streamsize>(bb.size()));
        const auto na = fa.gcount();
        const auto nb = fb.gcount();
        if (na != nb) return false;
        if (na == 0) break;
        if (std::memcmp(ba.data(), bb.data(), static_cast<size_t>(na)) != 0) return false;
    }
    return true;
}

// Quantos nomes (hardlinks) o arquivo tem. 1 = arquivo próprio do workspace; >1 = hardlink para a instalação real
DWORD file_link_count(const fs::path& p) {
    HANDLE h = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    return ok ? info.nNumberOfLinks : 0;
}

// Verdadeiro se algum componente entre 'base' (exclusivo) e 'target' (inclusivo) for junção/symlink
bool path_crosses_reparse(const fs::path& base, const fs::path& target) {
    std::error_code ec;
    const fs::path rel = fs::relative(target, base, ec);
    if (ec || rel.empty()) return true;
    fs::path cur = base;
    for (const auto& part : rel) {
        if (part == L"..") return true;
        cur /= part;
        if (is_reparse_point(cur)) return true;
    }
    return false;
}

// Copia um arquivo para 'dst' sem nunca escrever através de um hardlink existente (apaga o nome antigo antes)
bool copy_file_unlinked(const fs::path& src, const fs::path& dst, std::string* outErr) {
    std::error_code ec;
    if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (!DeleteFileW(dst.c_str())) {
            if (outErr) *outErr = "DeleteFileW " + wide_to_utf8(dst.wstring()) + ": " + format_win32_error(GetLastError());
            return false;
        }
    }
    fs::create_directories(dst.parent_path(), ec);
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        if (outErr) *outErr = "copy_file " + wide_to_utf8(src.wstring()) + ": " + ec.message();
        return false;
    }
    return true;
}

// Contexto compartilhado do espelhamento (montagem real ou estimativa sem gravar nada)
struct MirrorCtx {
    bool                         dryRun        = false;
    bool                         sameVol       = true;
    bool                         autoSaveDirs  = true;
    std::set<std::string>        copyFiles;
    std::set<std::string>        copyDirs;
    std::set<std::string>        realDirAncestors;
    std::set<std::string>        excludeNames;
    uint64_t                     bytesToCopy   = 0;
    size_t                       filesToCopy   = 0;
    InstanceWorkspace*           stats         = nullptr;
    std::string                  userErr;       // Mensagem em português para o usuário
};

bool needs_real_dir_for_rel(const fs::path& srcSubDir, const std::string& relLower, const MirrorCtx& ctx) {
    const std::string prefix = relLower.empty() ? "" : (relLower + "/");
    for (const auto& f : ctx.copyFiles) {
        if (prefix.empty() || f.rfind(prefix, 0) == 0) return true;
    }
    for (const auto& d : ctx.copyDirs) {
        if (d == relLower || prefix.empty() || d.rfind(prefix, 0) == 0) return true;
    }
    for (const auto& rd : ctx.realDirAncestors) {
        if (rd == relLower || (!rd.empty() && rd.rfind(prefix, 0) == 0)) return true;
    }
    // Só evita a junction se esta pasta REALMENTE contém um arquivo/pasta excluído diretamente dentro dela!
    // Mantém pastas pesadas de assets (Content/, Game_Data/, Paks/) como junctions NTFS instantâneas O(1) mesmo em jogos Steam LAN!
    return has_any_excluded_direct_child(srcSubDir, ctx.excludeNames);
}

// Varre só diretórios da instalação procurando pastas com nome de save/config em qualquer nível
void scan_save_like_dirs(const fs::path& dir, const std::string& relPrefix, int depth, const MirrorCtx& ctx,
                         std::set<std::string>& out) {
    if (depth > kSaveScanMaxDepth) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW((dir / L"*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;  // Nunca segue junções/symlinks da instalação
        const std::string nameLower = to_lower_ascii(wide_to_utf8(fd.cFileName));
        if (ctx.excludeNames.count(nameLower)) continue;
        const std::string rel = relPrefix.empty() ? nameLower : (relPrefix + "/" + nameLower);
        if (ctx.copyDirs.count(rel)) continue;  // Já vai ser copiada inteira
        if (WorkspaceBuilder::is_save_like_dir_name(nameLower)) {
            out.insert(rel);
            continue;  // A subárvore inteira já vai ser copiada
        }
        scan_save_like_dirs(dir / fd.cFileName, rel, depth + 1, ctx, out);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

bool copy_one_file(const fs::path& src, const fs::path& dst, const std::string& relLower, MirrorCtx& ctx,
                   std::string* outErr) {
    std::error_code ec;
    const uintmax_t sz = fs::file_size(src, ec);
    ctx.bytesToCopy += ec ? 0 : static_cast<uint64_t>(sz);
    ++ctx.filesToCopy;
    if (ctx.dryRun) return true;
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        if (outErr) *outErr = "Failed copying file " + relLower + ": " + ec.message();
        ctx.userErr = "Nao foi possivel copiar o arquivo \"" + relLower + "\" do jogo (" + ec.message() + ").";
        return false;
    }
    ++ctx.stats->filesCopied;
    return true;
}

bool mirror_directory_recursive(const fs::path& srcDir,
                                const fs::path& dstDir,
                                const std::string& relPrefixLower,
                                bool forceCopy,
                                MirrorCtx& ctx,
                                std::string* outErr) {
    std::error_code ec;
    if (!ctx.dryRun) {
        fs::create_directories(dstDir, ec);
        if (ec) {
            if (outErr) *outErr = "Failed to create workspace dir " + wide_to_utf8(dstDir.wstring()) + ": " + ec.message();
            ctx.userErr = "Nao foi possivel criar a pasta " + wide_to_utf8(dstDir.wstring()) + " (" + ec.message() + ").";
            return false;
        }
    }

    for (const auto& entry : fs::directory_iterator(srcDir, fs::directory_options::skip_permission_denied, ec)) {
        const std::wstring nameW = entry.path().filename().wstring();
        const std::string nameLower = to_lower_ascii(wide_to_utf8(nameW));
        if (ctx.excludeNames.count(nameLower)) continue;

        const std::string relLower = relPrefixLower.empty() ? nameLower : (relPrefixLower + "/" + nameLower);
        const fs::path dstItem = dstDir / nameW;
        std::error_code tec;

        if (entry.is_directory(tec)) {
            // Dentro de copy_dirs ou de uma pasta de save/config: todo descendente vira diretório REAL com arquivos COPIADOS
            const bool childForce = forceCopy || ctx.copyDirs.count(relLower) > 0 ||
                                    (ctx.autoSaveDirs && WorkspaceBuilder::is_save_like_dir_name(nameLower));
            if (childForce && !forceCopy && ctx.stats) {
                ++ctx.stats->saveDirsIsolated;
            }
            const bool mustRealDir = childForce || needs_real_dir_for_rel(entry.path(), relLower, ctx);
            if (!mustRealDir) {
                if (ctx.dryRun) continue;  // Junção não custa espaço
                std::string jErr;
                if (WorkspaceBuilder::create_directory_junction(dstItem, entry.path(), &jErr)) {
                    ++ctx.stats->junctionsCreated;
                    continue;
                }
                // Sem junção, só copia a subpasta se ela for pequena; nunca duplica dezenas de GB por jogador
                const uint64_t subSize = tree_size_capped(entry.path(), kJunctionFallbackMaxBytes);
                if (subSize > kJunctionFallbackMaxBytes) {
                    if (outErr) *outErr = "Junction failed for " + relLower + ": " + jErr;
                    ctx.userErr = "Nao foi possivel criar a juncao de pasta para \"" + relLower +
                                  "\". Confira se a pasta de instancias esta num disco NTFS e se voce tem permissao de escrita nela.";
                    return false;
                }
                Logger::instance().warn("Workspace", "Junction failed for " + relLower + " (" + jErr +
                                                     "); copying this small folder (" + human_mb(subSize) + ") instead.");
            }
            if (!mirror_directory_recursive(entry.path(), dstItem, relLower, childForce, ctx, outErr)) {
                return false;
            }
        } else if (entry.is_regular_file(tec)) {
            const bool mustCopy = forceCopy || ctx.copyFiles.count(relLower) > 0 ||
                                  is_auto_copy_mutable_file(entry.path(), nameLower, relLower);
            if (!mustCopy && ctx.sameVol) {
                if (ctx.dryRun) continue;  // Hardlink não custa espaço
                if (CreateHardLinkW(dstItem.c_str(), entry.path().c_str(), nullptr)) {
                    ++ctx.stats->hardlinksCreated;
                    continue;
                }
                Logger::instance().warn("Workspace", "Hardlink failed for " + relLower + " (" +
                                                     format_win32_error(GetLastError()) + "); copying instead.");
            }
            // Copia arquivos mutáveis/de save ou como alternativa entre volumes diferentes
            if (!copy_one_file(entry.path(), dstItem, relLower, ctx, outErr)) return false;
        }
    }
    return true;
}

// Monta o contexto (listas de copiar/excluir/pastas reais) a partir do perfil — usado pela montagem e pela estimativa
void build_mirror_ctx(const fs::path& gameInstallDir, const fs::path& gameExePath, const GameProfile& profile,
                      MirrorCtx& ctx, std::vector<std::string>* outExcludeList) {
    std::error_code ec;
    for (const auto& f : profile.workspace.copyFiles) ctx.copyFiles.insert(norm_rel_lower(f));
    if (profile.steamEmu.enabled && profile.steamEmu.mode == "replace_api" &&
        !profile.steamEmu.steamApiRelPath.empty()) {
        ctx.copyFiles.insert(norm_rel_lower(profile.steamEmu.steamApiRelPath));
    }
    // Alvos de patch instance_file SEMPRE viram cópias próprias do jogador (nunca hardlink/junção para a instalação real)
    for (const auto& rule : profile.configPatches) {
        if (rule.scope == "instance_file" && !rule.target.empty()) {
            ctx.copyFiles.insert(norm_rel_lower(rule.target));
        }
    }

    for (const auto& d : profile.workspace.copyDirs) {
        const std::string n = norm_rel_lower(d);
        if (!n.empty()) ctx.copyDirs.insert(n);
    }

    // Mantém o diretório pai do executável e o do steam_api64.dll como diretórios reais
    // (nunca junctions compartilhadas) para que steam_appid.txt e arquivos auxiliares mutáveis NUNCA sejam gravados no diretório real de instalação do jogo!
    const fs::path relExeForDirs = fs::relative(gameExePath, gameInstallDir, ec);
    if (!ec && !relExeForDirs.empty() && relExeForDirs.has_parent_path()) {
        const std::string exeParentRel = rel_lower_of(relExeForDirs.parent_path());
        if (!exeParentRel.empty() && exeParentRel != ".") {
            ctx.realDirAncestors.insert(exeParentRel);
        }
    }
    if (profile.steamEmu.enabled && !profile.steamEmu.steamApiRelPath.empty()) {
        const fs::path apiParent = fs::path(utf8_to_wide(profile.steamEmu.steamApiRelPath)).parent_path();
        const std::string apiParentRel = rel_lower_of(apiParent);
        if (!apiParentRel.empty() && apiParentRel != ".") {
            ctx.realDirAncestors.insert(apiParentRel);
        }
    }

    for (const auto& ex : profile.workspace.excludeNames) ctx.excludeNames.insert(to_lower_ascii(ex));
    if (profile.steamEmu.enabled && profile.steamEmu.mode != "replace_api") {
        ctx.excludeNames.insert("steamclient64.dll");
        ctx.excludeNames.insert("steamclient.dll");
    }
    if (profile.steamEmu.enabled) {
        // Nos dois modos o SplitForge grava o próprio steam_appid.txt e a pasta steam_settings em cada cópia.
        // Se viessem do jogo como hardlink/junção, essa gravação alteraria a instalação real (e todos os
        // jogadores gravariam no mesmo arquivo).
        ctx.excludeNames.insert("steam_appid.txt");
        ctx.excludeNames.insert("steam_settings");
    }
    if (profile.workspace.excludeOnlineFix) {
        ctx.excludeNames.insert("onlinefix64.dll");
        ctx.excludeNames.insert("onlinefix.ini");
        ctx.excludeNames.insert("winmm.dll");
        ctx.excludeNames.insert("dlllist.txt");
        ctx.excludeNames.insert("custom.dll");
        ctx.excludeNames.insert("steamoverlay64.dll");
    }

    ctx.autoSaveDirs = profile.workspace.autoIsolateSaveDirs;
    if (ctx.autoSaveDirs) {
        // Pastas de save/config em QUALQUER nível: os ancestrais delas também viram diretórios reais
        std::set<std::string> saveDirs;
        scan_save_like_dirs(gameInstallDir, "", 0, ctx, saveDirs);
        for (const auto& sd : saveDirs) ctx.realDirAncestors.insert(sd);
    }

    if (outExcludeList) {
        outExcludeList->assign(ctx.excludeNames.begin(), ctx.excludeNames.end());
    }
}

// Lista os arquivos de _profile\game_overlay (caminho relativo original -> caminho no overlay)
std::map<std::string, fs::path> list_overlay_files(const fs::path& overlayDir) {
    std::map<std::string, fs::path> out;
    std::error_code ec;
    if (!fs::is_directory(overlayDir, ec)) return out;
    for (auto it = fs::recursive_directory_iterator(overlayDir, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        const fs::path rel = fs::relative(it->path(), overlayDir, fec);
        if (fec || rel.empty()) continue;
        out[rel_lower_of(rel)] = it->path();
    }
    return out;
}

// Nomes/extensões que o próprio SplitForge implanta ou que não fazem sentido guardar como save do jogador
bool is_overlay_ignored(const std::string& nameLower, const std::vector<std::string>& extraExcludes) {
    static const char* kNames[] = {
        "steamclient64.dll", "steamclient.dll", "steam_appid.txt", "steam_settings",
        "steam_api.dll", "steam_api64.dll", "coldclientloader.ini", "desktop.ini", "thumbs.db",
    };
    for (const char* n : kNames) {
        if (nameLower == n) return true;
    }
    for (const auto& ex : extraExcludes) {
        if (nameLower == ex) return true;
    }
    if (nameLower.find(".sf_tmp") != std::string::npos) return true;
    const size_t dot = nameLower.rfind('.');
    if (dot != std::string::npos) {
        const std::string ext = nameLower.substr(dot);
        if (ext == ".exe" || ext == ".dll" || ext == ".log" || ext == ".dmp" || ext == ".tmp" || ext == ".pdb") {
            return true;
        }
    }
    return false;
}

void preserve_overlay_recursive(const fs::path& curDir, const fs::path& rel, const InstanceWorkspace& ws,
                                const fs::path& overlayDir, size_t& saved, std::string* outErr) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW((curDir / L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        // CRÍTICO: nunca desce em junções (o conteúdo delas é a instalação real, compartilhada)
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        const std::string nameLower = to_lower_ascii(wide_to_utf8(fd.cFileName));
        if (is_overlay_ignored(nameLower, ws.overlayExcludeNames)) continue;
        const fs::path childRel = rel / fd.cFileName;
        const fs::path child    = curDir / fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            preserve_overlay_recursive(child, childRel, ws, overlayDir, saved, outErr);
            continue;
        }
        // Hardlink (mais de 1 nome) = ainda é o arquivo original da instalação; não é save do jogador
        if (file_link_count(child) != 1) continue;

        const fs::path orig = ws.sourceGameDir / childRel;
        const fs::path dst  = overlayDir / childRel;
        std::error_code ec;
        if (fs::is_regular_file(orig, ec) && files_equal(orig, child)) {
            // Igual ao original: não precisa guardar (e remove uma versão antiga do overlay, se existir)
            fs::remove(dst, ec);
            continue;
        }
        if (fs::is_regular_file(dst, ec) && files_equal(dst, child)) continue;

        fs::create_directories(dst.parent_path(), ec);
        const fs::path tmp = dst.wstring() + L".sf_tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
                             std::to_wstring(GetCurrentThreadId());
        fs::copy_file(child, tmp, fs::copy_options::overwrite_existing, ec);
        if (ec || !MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            std::error_code rec;
            fs::remove(tmp, rec);
            const std::string msg = "Falha ao guardar o save " + wide_to_utf8(childRel.wstring()) +
                                    " no perfil do jogador" + (ec ? (": " + ec.message()) : "");
            Logger::instance().warn("Workspace", msg);
            if (outErr) *outErr = msg;
            continue;
        }
        ++saved;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Reaplica os arquivos de _profile\game_overlay dentro de game\ (sempre como arquivos próprios, nunca na instalação real)
size_t apply_overlay_files(const InstanceWorkspace& ws, const std::map<std::string, fs::path>& overlayFiles) {
    size_t applied = 0;
    const fs::path overlayDir = WorkspaceBuilder::game_overlay_dir(ws);
    for (const auto& [relLower, src] : overlayFiles) {
        std::error_code ec;
        const fs::path rel = fs::relative(src, overlayDir, ec);
        if (ec || rel.empty()) continue;
        const fs::path dst = ws.gameLinkDir / rel;
        // Cria os diretórios que faltarem (como pastas reais) e confere que nenhum componente é junção
        fs::create_directories(dst.parent_path(), ec);
        if (path_crosses_reparse(ws.gameLinkDir, dst.parent_path())) {
            Logger::instance().warn("Workspace", "Skipped overlay file inside a junction (would touch the real install): " + relLower);
            continue;
        }
        std::string err;
        if (!copy_file_unlinked(src, dst, &err)) {
            Logger::instance().warn("Workspace", "Could not restore overlay file " + relLower + ": " + err);
            continue;
        }
        ++applied;
    }
    return applied;
}

}  // namespace

bool WorkspaceBuilder::is_save_like_dir_name(std::string_view nameLowerIn) {
    const std::string n = to_lower_ascii(nameLowerIn);
    static const char* kNames[] = {
        "save", "saves", "saved", "savegames", "savedata", "userdata",
        "config", "configs", "profiles", "settings",
    };
    for (const char* k : kNames) {
        if (n == k) return true;
    }
    return false;
}

std::string WorkspaceBuilder::sanitize_instance_id(const std::string& rawId) {
    // Mantém IDs existentes (ASCII [A-Za-z0-9_.-]) idênticos; troca qualquer outra coisa por '_'
    std::string out;
    out.reserve(rawId.size());
    for (unsigned char c : rawId) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '-' || c == '.';
        out.push_back(ok ? static_cast<char>(c) : '_');
    }
    // Nunca deixa ".." (sobe de pasta) nem pontos/espaços nas pontas (o Windows os descarta)
    size_t pos = 0;
    while ((pos = out.find("..", pos)) != std::string::npos) {
        out.replace(pos, 2, "_");
    }
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    while (!out.empty() && out.back() == '.') out.pop_back();
    if (out.size() > 120) out.resize(120);
    if (out.empty()) return "game";
    // Nomes de dispositivo reservados do Windows (CON, NUL, COM1...) não podem ser nome de pasta
    const std::string low = to_lower_ascii(out.substr(0, out.find('.')));
    static const char* kReserved[] = {"con", "prn", "aux", "nul", "com1", "com2", "com3", "com4", "com5",
                                      "com6", "com7", "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4",
                                      "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
    for (const char* r : kReserved) {
        if (low == r) return "_" + out;
    }
    return out;
}

fs::path WorkspaceBuilder::game_overlay_dir(const InstanceWorkspace& ws) {
    return ws.profileDir / L"game_overlay";
}

bool WorkspaceBuilder::query_volume_info(const fs::path& anyPath, std::wstring& outFsName, uint64_t& outFreeBytes,
                                         uint32_t* outSerial) {
    outFsName.clear();
    outFreeBytes = 0;
    const fs::path existing = existing_ancestor(anyPath);
    if (existing.empty()) return false;
    wchar_t volRoot[MAX_PATH + 1]{};
    if (!GetVolumePathNameW(existing.c_str(), volRoot, MAX_PATH)) return false;
    wchar_t fsName[64]{};
    DWORD serial = 0, maxComp = 0, fsFlags = 0;
    if (!GetVolumeInformationW(volRoot, nullptr, 0, &serial, &maxComp, &fsFlags, fsName, 64)) return false;
    outFsName = fsName;
    if (outSerial) *outSerial = serial;
    ULARGE_INTEGER freeToCaller{};
    if (GetDiskFreeSpaceExW(existing.c_str(), &freeToCaller, nullptr, nullptr)) {
        outFreeBytes = freeToCaller.QuadPart;
    }
    return true;
}

bool WorkspaceBuilder::estimate_workspace(const fs::path& gameInstallDir,
                                          const fs::path& gameExePath,
                                          const GameProfile& profile,
                                          const fs::path& instanceRootDir,
                                          WorkspacePlan& outPlan,
                                          std::string* outErr) {
    outPlan = WorkspacePlan{};
    if (!query_volume_info(instanceRootDir, outPlan.fileSystemName, outPlan.freeBytes)) {
        if (outErr) *outErr = "Nao foi possivel ler o volume de " + wide_to_utf8(instanceRootDir.wstring());
        return false;
    }
    outPlan.linksSupported = fs_supports_links(outPlan.fileSystemName);
    outPlan.sameVolume     = outPlan.linksSupported && same_volume(gameInstallDir, instanceRootDir);

    MirrorCtx ctx;
    ctx.dryRun  = true;
    ctx.sameVol = outPlan.sameVolume;
    build_mirror_ctx(gameInstallDir, gameExePath, profile, ctx, nullptr);
    std::string err;
    InstanceWorkspace dummy;
    ctx.stats = &dummy;
    if (!mirror_directory_recursive(gameInstallDir, {}, "", false, ctx, &err)) {
        if (outErr) *outErr = err;
        return false;
    }
    outPlan.bytesToCopy = ctx.bytesToCopy;
    outPlan.filesToCopy = ctx.filesToCopy;
    return true;
}

fs::path WorkspaceBuilder::resolve_instance_root(const fs::path& gameInstallDir,
                                                 const fs::path& customRootOverride,
                                                 const std::string& profileId,
                                                 int playerIndex) {
    fs::path base = customRootOverride;
    if (base.empty()) {
        const fs::path rootDrive = gameInstallDir.root_path();
        if (!rootDrive.empty()) {
            base = rootDrive / L"SplitForgeInstances";
        } else {
            base = Logger::default_app_data_root() / L"instances";
        }
    }
    // O ID vira UM componente seguro: ".." ou ":" nunca escapam da raiz (que pode ser apagada na limpeza!)
    const std::string safeId = sanitize_instance_id(profileId);
    fs::path idDir = base / utf8_to_wide(safeId);
    // Migração de ID: um perfil carregado com o ID antigo (antes da varredura renomear a pasta) segue o marcador
    // "<id antigo>.sf_migrado" até a pasta nova, em vez de criar uma instância vazia
    std::error_code ec;
    if (!fs::exists(idDir, ec)) {
        std::ifstream ifs(base / utf8_to_wide(safeId + ".sf_migrado"), std::ios::binary);
        std::string target;
        if (ifs && std::getline(ifs, target)) {
            while (!target.empty() && (target.back() == '\r' || target.back() == ' ')) target.pop_back();
            if (!target.empty()) {
                const fs::path alt = base / utf8_to_wide(sanitize_instance_id(target));
                if (fs::is_directory(alt, ec)) idDir = alt;
            }
        }
    }
    return idDir / utf8_to_wide("Player" + std::to_string(playerIndex + 1));
}

bool WorkspaceBuilder::create_directory_junction(const fs::path& linkPath,
                                                 const fs::path& targetDir,
                                                 std::string* outErr) {
    std::error_code ec;
    fs::path canonicalTarget = fs::weakly_canonical(targetDir, ec);
    if (ec) canonicalTarget = fs::absolute(targetDir, ec);

    std::wstring printName = canonicalTarget.wstring();
    while (printName.size() > 3 && (printName.back() == L'\\' || printName.back() == L'/')) {
        printName.pop_back();
    }
    const std::wstring substituteName = L"\\??\\" + printName;

    if (!CreateDirectoryW(linkPath.c_str(), nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            if (outErr) *outErr = "CreateDirectoryW failed for junction: " + format_win32_error(err);
            return false;
        }
    }

    HANDLE hDir = CreateFileW(
        linkPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (hDir == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        RemoveDirectoryW(linkPath.c_str());
        if (outErr) *outErr = "CreateFileW failed for junction: " + format_win32_error(err);
        return false;
    }

    const USHORT subBytes   = static_cast<USHORT>(substituteName.size() * sizeof(wchar_t));
    const USHORT printBytes = static_cast<USHORT>(printName.size() * sizeof(wchar_t));
    // Dados após o campo ReparseDataLength: 4 USHORTs (8 bytes) + sub + NUL + print + NUL
    const USHORT dataLen    = static_cast<USHORT>(8 + subBytes + sizeof(wchar_t) + printBytes + sizeof(wchar_t));
    const size_t totalBytes = 8 + dataLen;

    std::vector<uint8_t> buf(totalBytes, 0);
    auto* hdr = reinterpret_cast<MountPointReparseHeader*>(buf.data());
    hdr->ReparseTag           = IO_REPARSE_TAG_MOUNT_POINT;
    hdr->ReparseDataLength    = dataLen;
    hdr->Reserved             = 0;
    hdr->SubstituteNameOffset = 0;
    hdr->SubstituteNameLength = subBytes;
    hdr->PrintNameOffset      = static_cast<USHORT>(subBytes + sizeof(wchar_t));
    hdr->PrintNameLength      = printBytes;

    wchar_t* pathDst = reinterpret_cast<wchar_t*>(buf.data() + kMountPointPathOffset);
    std::wmemcpy(pathDst, substituteName.data(), substituteName.size());
    pathDst[substituteName.size()] = L'\0';
    std::wmemcpy(pathDst + substituteName.size() + 1, printName.data(), printName.size());
    pathDst[substituteName.size() + 1 + printName.size()] = L'\0';

    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(
        hDir, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(totalBytes),
        nullptr, 0, &returned, nullptr);
    const DWORD ioErr = ok ? 0 : GetLastError();
    CloseHandle(hDir);

    if (!ok) {
        RemoveDirectoryW(linkPath.c_str());
        if (outErr) *outErr = "FSCTL_SET_REPARSE_POINT failed: " + format_win32_error(ioErr);
        return false;
    }
    return true;
}

namespace {

// Layout de FILE_DISPOSITION_INFO_EX (Windows 10 1809+), declarado aqui para não depender da versão dos headers
struct SfFileDispositionInfoEx {
    DWORD Flags;
};
constexpr DWORD kDispositionDelete         = 0x00000001;
constexpr DWORD kDispositionPosixSemantics = 0x00000002;
constexpr DWORD kDispositionIgnoreReadOnly = 0x00000010;
constexpr int   kFileDispositionInfoExClass = 21;  // FileDispositionInfoEx

// Apaga um arquivo (ou o próprio link) SEM mexer nos atributos. Só em último caso tira o somente-leitura,
// porque num hardlink os atributos são do arquivo original do jogo.
bool delete_file_preserving_attrs(const fs::path& p) {
    if (DeleteFileW(p.c_str())) return true;
    if (GetLastError() != ERROR_ACCESS_DENIED) return false;

    // 1ª tentativa: exclusão que ignora o somente-leitura (não altera os atributos compartilhados do hardlink)
    HANDLE h = CreateFileW(p.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        SfFileDispositionInfoEx info{kDispositionDelete | kDispositionPosixSemantics | kDispositionIgnoreReadOnly};
        const BOOL ok = SetFileInformationByHandle(h, static_cast<FILE_INFO_BY_HANDLE_CLASS>(kFileDispositionInfoExClass),
                                                   &info, sizeof(info));
        CloseHandle(h);
        if (ok) return true;
    }

    // 2ª tentativa (Windows antigo): tira só o somente-leitura e tenta de novo
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(p.c_str(), attrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
        if (DeleteFileW(p.c_str())) return true;
    }
    return false;
}

}  // namespace

bool WorkspaceBuilder::safe_remove_tree(const fs::path& rootPath, std::string* outErr) {
    const DWORD attrs = GetFileAttributesW(rootPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return true;  // Já não existe
    }

    // CRÍTICO: NUNCA descer recursivamente num ponto de reparse (junction/symlink) — desvincula direto!
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (!RemoveDirectoryW(rootPath.c_str())) {
                if (outErr) *outErr = "Failed removing junction " + wide_to_utf8(rootPath.wstring()) + ": " + format_win32_error(GetLastError());
                return false;
            }
        } else {
            if (!delete_file_preserving_attrs(rootPath)) {
                if (outErr) *outErr = "Failed removing symlink file " + wide_to_utf8(rootPath.wstring());
                return false;
            }
        }
        return true;
    }

    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        // Pode ser um hardlink para a instalação real: nunca troca atributos antes de tentar apagar
        if (!delete_file_preserving_attrs(rootPath)) {
            if (outErr) *outErr = "Failed deleting file " + wide_to_utf8(rootPath.wstring()) + ": " + format_win32_error(GetLastError());
            return false;
        }
        return true;
    }

    // Diretório real: itera com FindFirstFileW do Win32 para tratar cada filho com segurança
    const std::wstring pattern = (rootPath / L"*").wstring();
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    bool allOk = true;
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            const fs::path child = rootPath / fd.cFileName;
            if (!safe_remove_tree(child, outErr)) {
                allOk = false;
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    // Diretórios reais são sempre nossos (nunca compartilhados), então aqui é seguro limpar os atributos
    SetFileAttributesW(rootPath.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!RemoveDirectoryW(rootPath.c_str())) {
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            if (outErr) *outErr = "RemoveDirectoryW failed on " + wide_to_utf8(rootPath.wstring()) + ": " + format_win32_error(err);
            allOk = false;
        }
    }
    return allOk;
}

bool WorkspaceBuilder::build_instance_workspace(const fs::path& gameInstallDir,
                                                const fs::path& gameExePath,
                                                const GameProfile& profile,
                                                const fs::path& customRootOverride,
                                                int playerIndex,
                                                InstanceWorkspace& outWs,
                                                std::string* outErr) {
    outWs = InstanceWorkspace{};
    outWs.playerIndex   = playerIndex;
    outWs.sourceGameDir = gameInstallDir;
    outWs.rootDir     = resolve_instance_root(gameInstallDir, customRootOverride, profile.id, playerIndex);
    outWs.gameLinkDir = outWs.rootDir / L"game";
    outWs.profileDir  = outWs.rootDir / L"_profile";
    outWs.appDataDir         = outWs.profileDir / L"AppData" / L"Roaming";
    outWs.localAppDataDir    = outWs.profileDir / L"AppData" / L"Local";
    outWs.localAppDataLowDir = outWs.profileDir / L"AppData" / L"LocalLow";
    outWs.documentsDir       = outWs.profileDir / L"Documents";

    std::error_code ec;
    fs::create_directories(outWs.appDataDir, ec);
    fs::create_directories(outWs.localAppDataDir, ec);
    fs::create_directories(outWs.localAppDataLowDir, ec);
    fs::create_directories(outWs.documentsDir, ec);
    if (ec) {
        Logger::instance().error("Workspace", "create_directories(_profile) failed: " + ec.message());
        if (outErr) *outErr = "Nao foi possivel criar a pasta de perfil do jogador em " +
                              wide_to_utf8(outWs.profileDir.wstring()) + " (" + ec.message() + ").";
        return false;
    }

    // Modo de execução no próprio local (usado automaticamente para binários Valve SteamStub .bind quando o emulador Steam LAN está DESLIGADO):
    // Mantém o executável dentro do caminho real da biblioteca Steam para o SteamStub passar sem problema, isolando ainda por jogador
    // saves/AppData/Documents em _profile\. NUNCA mexe nem apaga o diretório real do jogo.
    if (profile.workspace.launchInPlace && !profile.steamEmu.enabled) {
        outWs.inPlace        = true;
        outWs.gameLinkDir    = gameInstallDir;
        outWs.executablePath = gameExePath;
        Logger::instance().info(
            "Workspace",
            "Prepared P" + std::to_string(playerIndex + 1) +
                " in-place workspace (real game dir preserved, isolated _profile saves ready).");
        return true;
    }

    // Confere o sistema de arquivos ANTES de montar: sem NTFS/ReFS não há junção nem hardlink, e o jogo inteiro seria copiado
    std::wstring fsName;
    uint64_t freeBytes = 0;
    if (query_volume_info(outWs.rootDir, fsName, freeBytes) && !fs_supports_links(fsName)) {
        Logger::instance().error("Workspace", "Instance root volume is " + wide_to_utf8(fsName) +
                                              " (no junctions/hardlinks): " + wide_to_utf8(outWs.rootDir.wstring()));
        if (outErr) *outErr = "A pasta de instancias (" + wide_to_utf8(outWs.rootDir.parent_path().parent_path().wstring()) +
                              ") esta num disco " + wide_to_utf8(fsName) +
                              ", que nao aceita juncoes nem hardlinks. Escolha uma pasta de instancias num disco NTFS "
                              "(de preferencia o mesmo disco do jogo) nas Opcoes.";
        return false;
    }

    // Limpa só o diretório efêmero de link do jogo (mantém os saves de _profile intactos!)
    std::string rmErr;
    if (!safe_remove_tree(outWs.gameLinkDir, &rmErr)) {
        Logger::instance().error("Workspace", "Could not clear old game dir: " + rmErr);
        if (outErr) *outErr = "Nao foi possivel limpar a pasta antiga do jogador em " +
                              wide_to_utf8(outWs.gameLinkDir.wstring()) +
                              ". Feche qualquer copia do jogo ainda aberta e tente de novo.";
        return false;
    }

    MirrorCtx ctx;
    ctx.stats = &outWs;
    build_mirror_ctx(gameInstallDir, gameExePath, profile, ctx, &outWs.overlayExcludeNames);

    // Saves gravados na pasta do jogo em sessões anteriores: viram cópias próprias e são reaplicados por cima
    const auto overlayFiles = list_overlay_files(game_overlay_dir(outWs));
    for (const auto& [relLower, src] : overlayFiles) {
        (void)src;
        ctx.copyFiles.insert(relLower);
    }

    ctx.sameVol = same_volume(gameInstallDir, outWs.rootDir);

    // Estimativa sem gravar nada: quanto vai ser COPIADO, para nunca encher o disco sem avisar
    {
        MirrorCtx dry = ctx;
        dry.dryRun = true;
        InstanceWorkspace dummy;
        dry.stats = &dummy;
        std::string dErr;
        if (mirror_directory_recursive(gameInstallDir, {}, "", false, dry, &dErr)) {
            if (!ctx.sameVol) {
                Logger::instance().warn(
                    "Workspace",
                    "Instance root is on a different volume than the game: every file in real folders (root, exe dir, "
                    "save/config dirs) will be COPIED (~" + human_mb(dry.bytesToCopy) + " for P" +
                        std::to_string(playerIndex + 1) + "); heavy subfolders still use junctions.");
            }
            if (freeBytes > 0 && dry.bytesToCopy + kFreeSpaceMarginBytes > freeBytes) {
                Logger::instance().error("Workspace", "Not enough free space: need " + human_mb(dry.bytesToCopy) +
                                                      " + margin, free " + human_mb(freeBytes));
                if (outErr) *outErr = "Espaco insuficiente para preparar a pasta do jogador " + std::to_string(playerIndex + 1) +
                                      ": seriam copiados " + human_mb(dry.bytesToCopy) + " e o disco tem " +
                                      human_mb(freeBytes) + " livres. Libere espaco ou use uma pasta de instancias "
                                      "no mesmo disco do jogo.";
                return false;
            }
        }
    }

    std::string techErr;
    if (!mirror_directory_recursive(gameInstallDir, outWs.gameLinkDir, "", false, ctx, &techErr)) {
        Logger::instance().error("Workspace", "Mirror failed for P" + std::to_string(playerIndex + 1) + ": " + techErr);
        if (outErr) *outErr = ctx.userErr.empty() ? ("Falha ao montar a pasta do jogo: " + techErr) : ctx.userErr;
        return false;
    }

    outWs.overlayFilesRestored = apply_overlay_files(outWs, overlayFiles);

    const fs::path relExe = fs::relative(gameExePath, gameInstallDir, ec);
    if (ec || relExe.empty()) {
        outWs.executablePath = outWs.gameLinkDir / gameExePath.filename();
    } else {
        outWs.executablePath = outWs.gameLinkDir / relExe;
    }

    Logger::instance().info(
        "Workspace",
        "Prepared P" + std::to_string(playerIndex + 1) + " workspace (" +
            std::to_string(outWs.junctionsCreated) + " junctions, " +
            std::to_string(outWs.hardlinksCreated) + " hardlinks, " +
            std::to_string(outWs.filesCopied) + " copied files, " +
            std::to_string(outWs.saveDirsIsolated) + " save/config dirs isolated, " +
            std::to_string(outWs.overlayFilesRestored) + " game-folder saves restored).");
    return true;
}

size_t WorkspaceBuilder::preserve_game_overlay(const InstanceWorkspace& ws, std::string* outErr) {
    if (ws.inPlace || ws.sourceGameDir.empty() || ws.gameLinkDir.empty() || ws.profileDir.empty()) return 0;
    std::error_code ec;
    if (!fs::is_directory(ws.gameLinkDir, ec) || is_reparse_point(ws.gameLinkDir)) return 0;
    size_t saved = 0;
    preserve_overlay_recursive(ws.gameLinkDir, fs::path(), ws, game_overlay_dir(ws), saved, outErr);
    if (saved > 0) {
        Logger::instance().info("Workspace", "Preserved " + std::to_string(saved) + " game-folder save file(s) of P" +
                                             std::to_string(ws.playerIndex + 1) + " in _profile\\game_overlay.");
    }
    return saved;
}

bool WorkspaceBuilder::cleanup_workspace(const InstanceWorkspace& ws,
                                         bool keepPlayerSaves,
                                         std::string* outErr) {
    if (ws.rootDir.empty()) return true;
    bool ok = true;
    // PROTEÇÃO CRÍTICA: no modo no próprio local, gameLinkDir aponta para o diretório real de instalação do jogo — NUNCA apague!
    if (!ws.inPlace && !ws.gameLinkDir.empty()) {
        std::error_code ec;
        const std::wstring rootLow = to_lower_wide(fs::weakly_canonical(ws.rootDir, ec).wstring());
        const std::wstring linkLow = to_lower_wide(fs::weakly_canonical(ws.gameLinkDir, ec).wstring());
        if (!rootLow.empty() && linkLow.size() > rootLow.size() && linkLow.rfind(rootLow, 0) == 0) {
            // Antes de apagar game\, guarda no _profile os saves que o jogo gravou dentro da pasta do jogo
            if (keepPlayerSaves) {
                preserve_game_overlay(ws, outErr);
            }
            if (!safe_remove_tree(ws.gameLinkDir, outErr)) ok = false;
        }
    }
    if (!keepPlayerSaves) {
        if (!safe_remove_tree(ws.rootDir, outErr)) ok = false;
    }
    return ok;
}

}  // namespace sf
