#include "core/workspace/workspace_builder.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <cstring>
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

std::string norm_rel_lower(std::string_view s) {
    std::string out = to_lower_ascii(s);
    for (char& c : out) {
        if (c == '\\') c = '/';
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    while (!out.empty() && out.back() == '/') out.pop_back();
    return out;
}

bool is_same_volume(const fs::path& a, const fs::path& b) {
    const std::wstring ra = to_lower_wide(a.root_name().wstring());
    const std::wstring rb = to_lower_wide(b.root_name().wstring());
    return !ra.empty() && ra == rb;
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

bool needs_real_dir_for_rel(const fs::path& srcSubDir,
                            const std::string& relLower,
                            const std::set<std::string>& copyFiles,
                            const std::set<std::string>& copyDirs,
                            const std::set<std::string>& realDirAncestors,
                            const std::set<std::string>& excludeNames) {
    const std::string prefix = relLower.empty() ? "" : (relLower + "/");
    for (const auto& f : copyFiles) {
        if (prefix.empty() || f.rfind(prefix, 0) == 0) return true;
    }
    for (const auto& d : copyDirs) {
        if (d == relLower || prefix.empty() || d.rfind(prefix, 0) == 0) return true;
    }
    for (const auto& rd : realDirAncestors) {
        if (rd == relLower || (!rd.empty() && rd.rfind(prefix, 0) == 0)) return true;
    }
    // Só evita a junction se esta pasta REALMENTE contém um arquivo/pasta excluído diretamente dentro dela!
    // Mantém pastas pesadas de assets (Content/, Game_Data/, Paks/) como junctions NTFS instantâneas O(1) mesmo em jogos Steam LAN!
    if (has_any_excluded_direct_child(srcSubDir, excludeNames)) {
        return true;
    }
    return false;
}

bool mirror_directory_recursive(const fs::path& srcDir,
                                const fs::path& dstDir,
                                const std::string& relPrefixLower,
                                bool sameVol,
                                const std::set<std::string>& copyFiles,
                                const std::set<std::string>& copyDirs,
                                const std::set<std::string>& realDirAncestors,
                                const std::set<std::string>& excludeNames,
                                InstanceWorkspace& stats,
                                std::string* outErr) {
    std::error_code ec;
    fs::create_directories(dstDir, ec);
    if (ec) {
        if (outErr) *outErr = "Failed to create workspace dir " + wide_to_utf8(dstDir.wstring()) + ": " + ec.message();
        return false;
    }

    for (const auto& entry : fs::directory_iterator(srcDir, fs::directory_options::skip_permission_denied, ec)) {
        const std::wstring nameW = entry.path().filename().wstring();
        const std::string nameLower = to_lower_ascii(wide_to_utf8(nameW));
        if (excludeNames.count(nameLower)) continue;

        const std::string relLower = relPrefixLower.empty() ? nameLower : (relPrefixLower + "/" + nameLower);
        const fs::path dstItem = dstDir / nameW;

        if (entry.is_directory(ec)) {
            const bool mustRealDir = needs_real_dir_for_rel(
                entry.path(), relLower, copyFiles, copyDirs, realDirAncestors, excludeNames);
            if (!mustRealDir) {
                if (WorkspaceBuilder::create_directory_junction(dstItem, entry.path(), outErr)) {
                    ++stats.junctionsCreated;
                    continue;
                }
                // Volta para recursão de diretório real se a criação da junction falhar
                Logger::instance().warn("Workspace", "Junction fallback to recursion for " + relLower);
            }
            if (!mirror_directory_recursive(entry.path(), dstItem, relLower, sameVol,
                                            copyFiles, copyDirs, realDirAncestors, excludeNames, stats, outErr)) {
                return false;
            }
        } else if (entry.is_regular_file(ec)) {
            const bool mustCopy = copyFiles.count(relLower) > 0 ||
                                  is_auto_copy_mutable_file(entry.path(), nameLower, relLower);
            if (!mustCopy && sameVol) {
                if (CreateHardLinkW(dstItem.c_str(), entry.path().c_str(), nullptr)) {
                    ++stats.hardlinksCreated;
                    continue;
                }
            }
            // Copia arquivos mutáveis ou como alternativa entre volumes diferentes
            fs::copy_file(entry.path(), dstItem, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                if (outErr) *outErr = "Failed copying file " + relLower + ": " + ec.message();
                return false;
            }
            ++stats.filesCopied;
        }
    }
    return true;
}

}  // namespace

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
    const std::string safeId = profileId.empty() ? "game" : profileId;
    return base / utf8_to_wide(safeId) / utf8_to_wide("Player" + std::to_string(playerIndex + 1));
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
            SetFileAttributesW(rootPath.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!DeleteFileW(rootPath.c_str())) {
                if (outErr) *outErr = "Failed removing symlink file " + wide_to_utf8(rootPath.wstring());
                return false;
            }
        }
        return true;
    }

    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        SetFileAttributesW(rootPath.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!DeleteFileW(rootPath.c_str())) {
            if (outErr) *outErr = "Failed deleting file " + wide_to_utf8(rootPath.wstring());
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
    outWs.playerIndex = playerIndex;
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

    // Limpa só o diretório efêmero de link do jogo (mantém os saves de _profile intactos!)
    if (!safe_remove_tree(outWs.gameLinkDir, outErr)) {
        return false;
    }

    std::set<std::string> copyFiles;
    for (const auto& f : profile.workspace.copyFiles) copyFiles.insert(norm_rel_lower(f));
    if (profile.steamEmu.enabled && profile.steamEmu.mode == "replace_api" &&
        !profile.steamEmu.steamApiRelPath.empty()) {
        copyFiles.insert(norm_rel_lower(profile.steamEmu.steamApiRelPath));
    }

    std::set<std::string> copyDirs;
    for (const auto& d : profile.workspace.copyDirs) copyDirs.insert(norm_rel_lower(d));

    // Mantém o diretório pai do executável e o do steam_api64.dll como diretórios reais
    // (nunca junctions compartilhadas) para que steam_appid.txt e arquivos auxiliares mutáveis NUNCA sejam gravados no diretório real de instalação do jogo!
    std::set<std::string> realDirAncestors;
    {
        const fs::path relExeForDirs = fs::relative(gameExePath, gameInstallDir, ec);
        if (!ec && !relExeForDirs.empty() && relExeForDirs.has_parent_path()) {
            const std::string exeParentRel = norm_rel_lower(wide_to_utf8(relExeForDirs.parent_path().wstring()));
            if (!exeParentRel.empty() && exeParentRel != ".") {
                realDirAncestors.insert(exeParentRel);
            }
        }
        if (profile.steamEmu.enabled && !profile.steamEmu.steamApiRelPath.empty()) {
            const fs::path apiParent = fs::path(utf8_to_wide(profile.steamEmu.steamApiRelPath)).parent_path();
            const std::string apiParentRel = norm_rel_lower(wide_to_utf8(apiParent.wstring()));
            if (!apiParentRel.empty() && apiParentRel != ".") {
                realDirAncestors.insert(apiParentRel);
            }
        }
    }

    std::set<std::string> excludeNames;
    for (const auto& ex : profile.workspace.excludeNames) excludeNames.insert(to_lower_ascii(ex));
    if (profile.steamEmu.enabled && profile.steamEmu.mode != "replace_api") {
        excludeNames.insert("steamclient64.dll");
        excludeNames.insert("steamclient.dll");
        excludeNames.insert("steam_appid.txt");
        excludeNames.insert("steam_settings");
    }
    if (profile.workspace.excludeOnlineFix) {
        excludeNames.insert("onlinefix64.dll");
        excludeNames.insert("onlinefix.ini");
        excludeNames.insert("winmm.dll");
        excludeNames.insert("dlllist.txt");
        excludeNames.insert("custom.dll");
        excludeNames.insert("steamoverlay64.dll");
    }

    const bool sameVol = is_same_volume(gameInstallDir, outWs.gameLinkDir);
    if (!sameVol) {
        Logger::instance().warn(
            "Workspace",
            "Instance root is on a different drive than the game; top-level mutable files will copy instead of hardlink (subfolders still use junctions).");
    }

    if (!mirror_directory_recursive(gameInstallDir, outWs.gameLinkDir, "", sameVol,
                                    copyFiles, copyDirs, realDirAncestors, excludeNames, outWs, outErr)) {
        return false;
    }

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
            std::to_string(outWs.filesCopied) + " copied files).");
    return true;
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
            ok = safe_remove_tree(ws.gameLinkDir, outErr);
        }
    }
    if (!keepPlayerSaves) {
        if (!safe_remove_tree(ws.rootDir, outErr)) ok = false;
    }
    return ok;
}

}  // namespace sf
