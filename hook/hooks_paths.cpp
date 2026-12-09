#include "hook/hook_state.hpp"
#include "hook/hook_logic.hpp"

#include "shared/utf8_util.hpp"

#include <MinHook.h>
#include <objbase.h>
#include <shlobj.h>
#include <windows.h>

#include <cstring>

namespace sf::hook {

namespace {

// KNOWNFOLDERIDs oficiais do Windows explícitos (evita diferenças de link entre MinGW/MSVC)
const GUID kFidRoamingAppData  = {0x3EB685DB, 0x65F9, 0x4CF6, {0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D}};
const GUID kFidLocalAppData    = {0xF1B32785, 0x6FBA, 0x4FCF, {0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91}};
const GUID kFidLocalAppDataLow = {0xA520A1A4, 0x1780, 0x4FF6, {0xBD, 0x18, 0x16, 0x73, 0x43, 0xC5, 0xAF, 0x16}};
const GUID kFidDocuments       = {0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7}};
const GUID kFidSavedGames      = {0x4C5C32FF, 0xBB9D, 0x43B0, {0xB5, 0xB4, 0x2D, 0x72, 0xE5, 0x4E, 0xAA, 0xA4}};

// <_profile>\Saved Games do jogador (montado uma vez na instalação a partir das pastas já redirecionadas)
wchar_t g_redirectSavedGames[sf::kMaxPathBuf]{};

const wchar_t* map_known_folder(REFKNOWNFOLDERID rfid) {
    const auto& cfg = state().cfg;
    if (IsEqualGUID(rfid, kFidLocalAppDataLow) && cfg.redirectLocalAppDataLow[0] != L'\0') {
        return cfg.redirectLocalAppDataLow;
    }
    if (IsEqualGUID(rfid, kFidLocalAppData) && cfg.redirectLocalAppData[0] != L'\0') {
        return cfg.redirectLocalAppData;
    }
    if (IsEqualGUID(rfid, kFidRoamingAppData) && cfg.redirectAppData[0] != L'\0') {
        return cfg.redirectAppData;
    }
    if (IsEqualGUID(rfid, kFidDocuments) && cfg.redirectDocuments[0] != L'\0') {
        return cfg.redirectDocuments;
    }
    if (IsEqualGUID(rfid, kFidSavedGames) && g_redirectSavedGames[0] != L'\0') {
        return g_redirectSavedGames;
    }
    return nullptr;
}

const wchar_t* map_csidl(int csidl) {
    const int base = csidl & 0x00FF;
    const auto& cfg = state().cfg;
    if (base == CSIDL_APPDATA && cfg.redirectAppData[0] != L'\0') {
        return cfg.redirectAppData;
    }
    if (base == CSIDL_LOCAL_APPDATA && cfg.redirectLocalAppData[0] != L'\0') {
        return cfg.redirectLocalAppData;
    }
    if (base == CSIDL_PERSONAL && cfg.redirectDocuments[0] != L'\0') {
        return cfg.redirectDocuments;
    }
    return nullptr;
}

void ensure_dir_exists(const wchar_t* dir) {
    if (!dir || dir[0] == L'\0') return;
    SHCreateDirectoryExW(nullptr, dir, nullptr);
}

using SHGetKnownFolderPathFn = HRESULT(WINAPI*)(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*);
using SHGetFolderPathWFn     = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
using SHGetFolderPathAFn     = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPSTR);

SHGetKnownFolderPathFn g_origSHGetKnownFolderPath = nullptr;
SHGetFolderPathWFn     g_origSHGetFolderPathW     = nullptr;
SHGetFolderPathAFn     g_origSHGetFolderPathA     = nullptr;
TlsSlot                g_pathTls{};

HRESULT WINAPI Detour_SHGetKnownFolderPath(REFKNOWNFOLDERID rfid, DWORD dwFlags, HANDLE hToken, PWSTR* ppszPath) {
    TlsReentryGuard guard(g_pathTls);
    // Mantém caches de shader da GPU (DXCache da NVIDIA, D3DSCache) e caminhos de certificados/SO do Windows compartilhados no host;
    // isola 100% dos caminhos de save de jogo/engine/JIT no diretório _profile de cada jogador.
    if (guard.entered && is_active() && has_flag(sf::HookFlag_PathRedirect) && ppszPath &&
        !is_caller_os_or_driver_module(/*skipShellThunks=*/true)) {
        if (const wchar_t* mapped = map_known_folder(rfid)) {
            ensure_dir_exists(mapped);
            const size_t len = wcslen(mapped);
            auto* out = reinterpret_cast<PWSTR>(CoTaskMemAlloc((len + 1) * sizeof(wchar_t)));
            if (out) {
                std::wmemcpy(out, mapped, len + 1);
                *ppszPath = out;
                if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->pathRedirectCount);
                return S_OK;
            }
        }
    }
    return g_origSHGetKnownFolderPath ? g_origSHGetKnownFolderPath(rfid, dwFlags, hToken, ppszPath) : E_FAIL;
}

namespace logic = sf::hook::logic;

// Nome curto 8.3 (só ASCII, cabe em MAX_PATH) para caminhos longos ou com letras fora da página de código
std::wstring short_path_of(std::wstring_view path) {
    const std::wstring z(path);
    wchar_t buf[MAX_PATH];
    const DWORD n = GetShortPathNameW(z.c_str(), buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::wstring(buf, n);
}

HRESULT WINAPI Detour_SHGetFolderPathW(HWND hwnd, int csidl, HANDLE hToken, DWORD dwFlags, LPWSTR pszPath) {
    TlsReentryGuard guard(g_pathTls);
    if (guard.entered && is_active() && has_flag(sf::HookFlag_PathRedirect) && pszPath &&
        !is_caller_os_or_driver_module(/*skipShellThunks=*/true)) {
        if (const wchar_t* mapped = map_csidl(csidl)) {
            ensure_dir_exists(mapped);
            if (logic::copy_redirect_path_w(mapped, pszPath, MAX_PATH, short_path_of) != logic::RedirectCopy::Ok) {
                return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
            }
            if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->pathRedirectCount);
            return S_OK;
        }
    }
    return g_origSHGetFolderPathW ? g_origSHGetFolderPathW(hwnd, csidl, hToken, dwFlags, pszPath) : E_FAIL;
}

HRESULT WINAPI Detour_SHGetFolderPathA(HWND hwnd, int csidl, HANDLE hToken, DWORD dwFlags, LPSTR pszPath) {
    TlsReentryGuard guard(g_pathTls);
    if (guard.entered && is_active() && has_flag(sf::HookFlag_PathRedirect) && pszPath &&
        !is_caller_os_or_driver_module(/*skipShellThunks=*/true)) {
        if (const wchar_t* mapped = map_csidl(csidl)) {
            ensure_dir_exists(mapped);
            if (logic::copy_redirect_path_a(mapped, pszPath, MAX_PATH, CP_ACP, short_path_of) != logic::RedirectCopy::Ok) {
                return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);  // nunca a pasta real: saves misturados
            }
            if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->pathRedirectCount);
            return S_OK;
        }
    }
    return g_origSHGetFolderPathA ? g_origSHGetFolderPathA(hwnd, csidl, hToken, dwFlags, pszPath) : E_FAIL;
}

}  // namespace

bool install_path_redirect_hooks() {
    g_pathTls.init();
    {
        // FOLDERID_SavedGames -> <_profile>\Saved Games (a pasta é criada na primeira consulta, como as outras)
        const auto& cfg = state().cfg;
        const std::wstring savedGames = logic::derive_saved_games_dir(
            cfg.redirectDocuments, cfg.redirectAppData, cfg.redirectLocalAppData, cfg.redirectLocalAppDataLow);
        if (!savedGames.empty() && savedGames.size() < sf::kMaxPathBuf) {
            sf::safe_wcscpy(g_redirectSavedGames, sf::kMaxPathBuf, savedGames);
            hook_log("Saved Games redirected to %ls", g_redirectSavedGames);
        }
    }
    HMODULE sh32 = GetModuleHandleW(L"shell32.dll");
    if (!sh32) sh32 = LoadLibraryW(L"shell32.dll");
    if (!sh32) return false;

    bool ok = false;
    auto hook_api = [&](const char* name, void* detour, void** orig) {
        void* addr = reinterpret_cast<void*>(GetProcAddress(sh32, name));
        if (addr && MH_CreateHook(addr, detour, orig) == MH_OK) ok = true;
    };

    hook_api("SHGetKnownFolderPath", reinterpret_cast<void*>(&Detour_SHGetKnownFolderPath),
             reinterpret_cast<void**>(&g_origSHGetKnownFolderPath));
    hook_api("SHGetFolderPathW",     reinterpret_cast<void*>(&Detour_SHGetFolderPathW),
             reinterpret_cast<void**>(&g_origSHGetFolderPathW));
    hook_api("SHGetFolderPathA",     reinterpret_cast<void*>(&Detour_SHGetFolderPathA),
             reinterpret_cast<void**>(&g_origSHGetFolderPathA));

    if (ok) {
        record_active_hook_flag(sf::HookFlag_PathRedirect);
        hook_log("Installed per-player save/AppData path redirection hooks.");
    }
    return ok;
}

}  // namespace sf::hook
