#include "core/library/game_art.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <fstream>
#include <set>
#include <string>

namespace sf {

namespace fs = std::filesystem;

namespace {

bool is_hex40(std::string_view s) {
    if (s.size() != 40) return false;
    for (char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

std::string norm_key(const fs::path& p) {
    std::error_code ec;
    auto lex = fs::weakly_canonical(p, ec);
    return to_lower_ascii(wide_to_utf8((ec ? p : lex).wstring()));
}

int64_t file_mtime(const fs::path& p) {
    std::error_code ec;
    const auto ft = fs::last_write_time(p, ec);
    if (ec) return 0;
    return static_cast<int64_t>(ft.time_since_epoch().count());
}

bool valid_nonempty_file(const fs::path& p) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return false;
    const auto sz = fs::file_size(p, ec);
    return !ec && sz >= 64;
}

std::wstring strip_icon_path(std::wstring raw) {
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'"')) raw.erase(raw.begin());
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'"' || raw.back() == L'\0')) raw.pop_back();
    const auto comma = raw.rfind(L',');
    if (comma != std::wstring::npos && comma + 1 < raw.size()) {
        bool allDigits = true;
        for (size_t i = comma + 1; i < raw.size(); ++i) {
            if (!std::iswdigit(raw[i]) && raw[i] != L'-') { allDigits = false; break; }
        }
        if (allDigits) raw.resize(comma);
    }
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'"')) raw.pop_back();
    return raw;
}

bool has_valid_image_magic(const std::vector<uint8_t>& data) {
    if (data.size() < 64) return false;
    // JPEG: FF D8 FF
    if (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) return true;
    // PNG: 89 50 4E 47 0D 0A 1A 0A
    if (data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4E && data[3] == 0x47 &&
        data[4] == 0x0D && data[5] == 0x0A && data[6] == 0x1A && data[7] == 0x0A) {
        return true;
    }
    return false;
}

std::wstring g_artHost  = L"shared.fastly.steamstatic.com";
uint16_t     g_artPort  = INTERNET_DEFAULT_HTTPS_PORT;
bool         g_artHttps = true;

// answered = o servidor deu uma resposta definitiva (imagem completa salva ou "não existe"). Falha de rede, tempo
// esgotado ou resposta cortada no meio deixam answered = false: vale tentar de novo numa próxima vez.
bool http_download_image_file(const std::wstring& pathOnHost, const fs::path& destFile,
                              const std::atomic<bool>* cancelFlag, bool* answered = nullptr) {
    if (answered) *answered = false;
    if (cancelFlag && cancelFlag->load()) return false;
    HINTERNET hSession = WinHttpOpen(L"SplitForge/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 1500, 1500, 1500, 2500);

    HINTERNET hConnect = WinHttpConnect(hSession, g_artHost.c_str(), g_artPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", pathOnHost.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, g_artHttps ? WINHTTP_FLAG_SECURE : 0);
    bool saved = false;
    if (hReq) {
        if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD statusCode = 0;
            DWORD statusSize = sizeof(statusCode);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX) &&
                statusCode != 200) {
                if (answered) *answered = (statusCode == 404 || statusCode == 403 || statusCode == 410);
            } else if (statusCode == 200) {
                // Tamanho anunciado: o corpo tem de chegar inteiro (antes um pedaço cortado com cabeçalho de JPEG era salvo)
                DWORD contentLen = 0;
                DWORD clSize     = sizeof(contentLen);
                const bool hasLen = WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                                        WINHTTP_HEADER_NAME_BY_INDEX, &contentLen, &clSize,
                                                        WINHTTP_NO_HEADER_INDEX) != FALSE;
                bool readFailed = false;
                std::vector<uint8_t> body;
                body.reserve(128 * 1024);
                constexpr size_t kMaxImageBytes = 8 * 1024 * 1024;
                while (!cancelFlag || !cancelFlag->load()) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                        readFailed = true;  // conexão caiu no meio
                        break;
                    }
                    if (avail == 0) break;
                    if (body.size() + avail > kMaxImageBytes) {
                        body.clear();
                        readFailed = true;
                        break;
                    }
                    const size_t oldSz = body.size();
                    body.resize(oldSz + avail);
                    DWORD got = 0;
                    if (!WinHttpReadData(hReq, body.data() + oldSz, avail, &got)) {
                        body.clear();
                        readFailed = true;
                        break;
                    }
                    body.resize(oldSz + got);
                }
                if (hasLen && body.size() != contentLen) readFailed = true;
                const bool complete = !readFailed && (!cancelFlag || !cancelFlag->load());
                if (complete && !has_valid_image_magic(body) && answered) *answered = true;  // resposta, mas não é imagem
                if (complete && has_valid_image_magic(body)) {
                    std::error_code ec;
                    fs::create_directories(destFile.parent_path(), ec);
                    const fs::path tmp = destFile.wstring() + L".tmp";
                    {
                        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
                        if (ofs) ofs.write(reinterpret_cast<const char*>(body.data()),
                                           static_cast<std::streamsize>(body.size()));
                    }
                    std::error_code sec;
                    const bool wrote = fs::file_size(tmp, sec) == body.size() && !sec;  // disco cheio: não troca a capa
                    if (wrote && MoveFileExW(tmp.c_str(), destFile.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                        saved = true;
                        if (answered) *answered = true;
                    } else {
                        fs::remove(tmp, ec);
                    }
                }
            }
        }
        WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return saved;
}

}  // namespace

fs::path default_art_cache_dir() {
    return Logger::default_app_data_root() / L"art_cache";
}

std::vector<fs::path> discover_steam_cache_dirs() {
    std::vector<fs::path> dirs;
    std::set<std::string> seen;
    std::error_code ec;

    auto add_if_exists = [&](const fs::path& p) {
        if (p.empty() || !fs::is_directory(p, ec)) return;
        const std::string k = norm_key(p);
        if (seen.insert(k).second) dirs.push_back(p);
    };

    // 1. Valida HKCU\Software\Valve\Steam\SteamPath (protege contra valores de registro velhos/corrompidos)
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD bytes = sizeof(buf);
        DWORD type  = 0;
        if (RegQueryValueExW(hKey, L"SteamPath", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ)) {
            add_if_exists(fs::path(buf) / L"appcache" / L"librarycache");
        }
        RegCloseKey(hKey);
    }

    // 2. Instalações padrão da Steam
    const wchar_t* candidates[] = {
        L"C:\\Program Files (x86)\\Steam\\appcache\\librarycache",
        L"C:\\Program Files\\Steam\\appcache\\librarycache",
        L"D:\\Steam\\appcache\\librarycache",
        L"E:\\Steam\\appcache\\librarycache",
    };
    for (const wchar_t* p : candidates) {
        add_if_exists(p);
    }

    // 3. Arte local em cache do SplitForge (baixada uma vez para jogos externos que têm um AppID real da Steam)
    add_if_exists(default_art_cache_dir());
    return dirs;
}

fs::path find_steam_uninstall_icon(uint32_t steamAppId) {
    if (steamAppId == 0 || steamAppId == 480) return {};
    const std::wstring subKey =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Steam App " + std::to_wstring(steamAppId);

    const DWORD views[] = {KEY_READ | KEY_WOW64_64KEY, KEY_READ | KEY_WOW64_32KEY};
    for (DWORD access : views) {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey.c_str(), 0, access, &hKey) != ERROR_SUCCESS) continue;
        wchar_t buf[MAX_PATH * 2]{};
        DWORD bytes = sizeof(buf);
        DWORD type  = 0;
        const LONG rc = RegQueryValueExW(hKey, L"DisplayIcon", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bytes);
        RegCloseKey(hKey);
        if (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
            const fs::path ico = strip_icon_path(buf);
            if (!ico.empty() && valid_nonempty_file(ico)) {
                const std::string ext = to_lower_ascii(wide_to_utf8(ico.extension().wstring()));
                if (ext == ".ico" || ext == ".png" || ext == ".jpg") return ico;
            }
        }
    }
    return {};
}

GameArtPaths find_steam_art(uint32_t steamAppId,
                            const std::vector<fs::path>& cacheDirs,
                            bool checkRegistryIcon) {
    GameArtPaths art{};
    // Nunca carrega arte da Steam para AppID 0 ou 480 (placeholder Spacewar usado por OnlineFix/Goldberg)
    if (steamAppId == 0 || steamAppId == 480) return art;

    if (checkRegistryIcon) {
        art.iconPath = find_steam_uninstall_icon(steamAppId);
    }

    const std::wstring idStr = std::to_wstring(steamAppId);
    std::error_code ec;

    int64_t heroMt    = -1;
    int64_t logoMt    = -1;
    int64_t headerMt  = -1;
    int64_t capsuleMt = -1;
    int64_t iconMt    = -1;

    auto consider_file = [&](const fs::path& p, bool allowHexIcon, bool preferDirect) {
        if (!valid_nonempty_file(p)) return;
        const std::string fn   = to_lower_ascii(wide_to_utf8(p.filename().wstring()));
        const std::string stem = to_lower_ascii(wide_to_utf8(p.stem().wstring()));
        const std::string ext  = to_lower_ascii(wide_to_utf8(p.extension().wstring()));
        const int64_t mt       = file_mtime(p) + (preferDirect ? 1000000000LL : 0LL);

        // Ignora explicitamente as imagens borradas de placeholder
        if (fn.find("blur") != std::string::npos) return;

        if (fn == "library_hero.jpg" || fn == "library_hero.png") {
            if (art.heroPath.empty() || mt > heroMt) {
                art.heroPath = p;
                heroMt       = mt;
            }
        } else if (fn == "logo.png" || fn == "library_logo.png") {
            if (art.logoPath.empty() || mt > logoMt) {
                art.logoPath = p;
                logoMt       = mt;
            }
        } else if (fn == "library_header.jpg" || fn == "header.jpg" ||
                   fn == "library_header.png" || fn == "header.png") {
            if (art.headerPath.empty() || mt > headerMt) {
                art.headerPath = p;
                headerMt       = mt;
            }
        } else if (fn == "library_600x900.jpg" || fn == "library_capsule.jpg" ||
                   fn == "library_600x900.png" || fn == "library_capsule.png") {
            if (art.capsulePath.empty() || mt > capsuleMt) {
                art.capsulePath = p;
                capsuleMt       = mt;
            }
        } else if (art.iconPath.empty() || iconMt >= 0) {
            // Só troca o ícone se ele ainda não veio do .ico em alta resolução do desinstalador da Steam (iconMt == -1 quando vem do registro)
            const bool isNamedIcon = (fn == "icon.ico" || fn == "icon.png" || fn == "icon.jpg");
            const bool isSteamHashIcon = allowHexIcon && is_hex40(stem) && (ext == ".jpg" || ext == ".ico" || ext == ".png");
            if ((isNamedIcon || isSteamHashIcon) && (art.iconPath.empty() || mt > iconMt)) {
                art.iconPath = p;
                iconMt       = mt;
            }
        }
    };

    for (const auto& root : cacheDirs) {
        const fs::path sub = root / idStr;
        if (fs::is_directory(sub, ec)) {
            std::vector<fs::path> subDirs;
            for (const auto& ent : fs::directory_iterator(sub, fs::directory_options::skip_permission_denied, ec)) {
                if (ent.is_regular_file(ec)) {
                    consider_file(ent.path(), true, true);
                } else if (ent.is_directory(ec)) {
                    subDirs.push_back(ent.path());
                }
            }
            // A Steam 2025/2026 guarda hero, logo e library_header em subpastas de 1 nível com hash SHA-1
            for (const auto& hdir : subDirs) {
                for (const auto& ent : fs::directory_iterator(hdir, fs::directory_options::skip_permission_denied, ec)) {
                    if (ent.is_regular_file(ec)) {
                        consider_file(ent.path(), false, false);
                    }
                }
            }
        }

        // Nomenclatura antiga e plana do librarycache da Steam (<appid>_library_hero.jpg etc.)
        if (art.heroPath.empty() && valid_nonempty_file(root / (idStr + L"_library_hero.jpg")))
            art.heroPath = root / (idStr + L"_library_hero.jpg");
        if (art.logoPath.empty() && valid_nonempty_file(root / (idStr + L"_logo.png")))
            art.logoPath = root / (idStr + L"_logo.png");
        if (art.headerPath.empty() && valid_nonempty_file(root / (idStr + L"_header.jpg")))
            art.headerPath = root / (idStr + L"_header.jpg");
        if (art.capsulePath.empty() && valid_nonempty_file(root / (idStr + L"_library_600x900.jpg")))
            art.capsulePath = root / (idStr + L"_library_600x900.jpg");
        if (art.iconPath.empty() && valid_nonempty_file(root / (idStr + L"_icon.jpg")))
            art.iconPath = root / (idStr + L"_icon.jpg");
    }

    if (art.heroPath.empty()) art.heroPath = art.headerPath;
    return art;
}

fs::path find_preferred_icon_exe(const fs::path& installDir, const fs::path& exePath) {
    if (exePath.empty() || installDir.empty()) return exePath;
    const std::string fn = to_lower_ascii(wide_to_utf8(exePath.filename().wstring()));
    if (fn.find("-win64-shipping.exe") == std::string::npos) {
        return exePath;
    }

    // Jogos Unreal colocam o ícone próprio de verdade no .exe inicializador da raiz (ex.: SparkingZERO.exe),
    // enquanto o <Game>-Win64-Shipping.exe dentro de Binaries\Win64\ muitas vezes só tem o ícone genérico 'U' da Unreal.
    std::error_code ec;
    if (!fs::is_directory(installDir, ec)) return exePath;

    const std::string shippingPrefix = fn.substr(0, fn.find("-win64-shipping.exe"));
    fs::path bestRoot;
    uint64_t bestScore = 0;

    for (const auto& ent : fs::directory_iterator(installDir, fs::directory_options::skip_permission_denied, ec)) {
        if (!ent.is_regular_file(ec)) continue;
        if (to_lower_ascii(wide_to_utf8(ent.path().extension().wstring())) != ".exe") continue;
        const std::string rfn   = to_lower_ascii(wide_to_utf8(ent.path().filename().wstring()));
        const std::string rstem = to_lower_ascii(wide_to_utf8(ent.path().stem().wstring()));
        if (rfn.find("unins") != std::string::npos || rfn.find("setup") != std::string::npos ||
            rfn.find("crash") != std::string::npos || rfn.find("redist") != std::string::npos ||
            rfn.find("install") != std::string::npos) {
            continue;
        }
        uint64_t score = 1;
        if (!shippingPrefix.empty() && (rstem == shippingPrefix || rstem.find(shippingPrefix) != std::string::npos)) {
            score = 100;
        }
        if (score > bestScore) {
            bestScore = score;
            bestRoot  = ent.path();
        }
    }
    return bestRoot.empty() ? exePath : bestRoot;
}

void set_art_cdn_host_for_tests(const std::wstring& host, uint16_t port, bool https) {
    g_artHost  = host.empty() ? L"shared.fastly.steamstatic.com" : host;
    g_artPort  = host.empty() ? static_cast<uint16_t>(INTERNET_DEFAULT_HTTPS_PORT) : port;
    g_artHttps = host.empty() ? true : https;
}

bool fetch_missing_steam_cdn_art(uint32_t steamAppId,
                                 const fs::path& artCacheRoot,
                                 GameArtPaths& inOutArt,
                                 const std::atomic<bool>* cancelFlag) {
    if (steamAppId == 0 || steamAppId == 480 || artCacheRoot.empty()) return false;
    if (cancelFlag && cancelFlag->load()) return false;
    const bool needHero   = inOutArt.heroPath.empty();
    const bool needLogo   = inOutArt.logoPath.empty();
    const bool needHeader = inOutArt.headerPath.empty();
    if (!needHero && !needLogo && !needHeader) return false;

    std::error_code ec;
    const fs::path appDir    = artCacheRoot / std::to_wstring(steamAppId);
    const fs::path stampFile = appDir / L".checked";
    if (fs::exists(stampFile, ec)) {
        return false;
    }

    fs::create_directories(appDir, ec);
    const std::wstring baseUrl = L"/store_item_assets/steam/apps/" + std::to_wstring(steamAppId) + L"/";
    bool updated = false;
    // Só marca como visto quando o servidor respondeu de verdade a todos os pedidos (sem internet ou com a conexão
    // caindo, antes o carimbo era gravado e a capa nunca mais era buscada)
    bool allAnswered = true;
    bool answered    = false;

    if (needHero && (!cancelFlag || !cancelFlag->load())) {
        const fs::path dst = appDir / L"library_hero.jpg";
        if (http_download_image_file(baseUrl + L"library_hero.jpg", dst, cancelFlag, &answered)) {
            inOutArt.heroPath = dst;
            updated = true;
        }
        allAnswered = allAnswered && answered;
    }
    if (needLogo && (!cancelFlag || !cancelFlag->load())) {
        const fs::path dst = appDir / L"logo.png";
        if (http_download_image_file(baseUrl + L"logo.png", dst, cancelFlag, &answered)) {
            inOutArt.logoPath = dst;
            updated = true;
        }
        allAnswered = allAnswered && answered;
    }
    if (needHeader && (!cancelFlag || !cancelFlag->load())) {
        const fs::path dst = appDir / L"header.jpg";
        if (http_download_image_file(baseUrl + L"header.jpg", dst, cancelFlag, &answered)) {
            inOutArt.headerPath = dst;
            if (inOutArt.heroPath.empty()) inOutArt.heroPath = dst;
            updated = true;
        }
        allAnswered = allAnswered && answered;
    }

    // Só grava o carimbo .checked quando o download não foi cancelado no meio
    if (allAnswered && (!cancelFlag || !cancelFlag->load())) {
        std::ofstream ofs(stampFile, std::ios::binary | std::ios::trunc);
        if (ofs) ofs << (updated ? "ok" : "checked");
    }
    return updated;
}

}  // namespace sf
