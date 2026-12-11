#include "core/launcher/injector.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <psapi.h>

#include <vector>

namespace sf {

namespace {

HMODULE find_remote_module_base(HANDLE hProcess, const std::wstring& dllFileName) {
    const std::wstring wantLower = to_lower_wide(dllFileName);
    std::vector<HMODULE> mods(512);
    DWORD needed = 0;
    if (!EnumProcessModulesEx(hProcess, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)),
                              &needed, LIST_MODULES_64BIT)) {
        return nullptr;
    }
    const size_t count = std::min(mods.size(), static_cast<size_t>(needed / sizeof(HMODULE)));
    wchar_t baseName[MAX_PATH]{};
    for (size_t i = 0; i < count; ++i) {
        if (GetModuleBaseNameW(hProcess, mods[i], baseName, MAX_PATH) > 0) {
            if (to_lower_wide(baseName) == wantLower) {
                return mods[i];
            }
        }
    }
    return nullptr;
}

bool compute_export_rva(const std::filesystem::path& dllPath, const char* exportName, uintptr_t& outRva, std::string* outErr) {
    HMODULE localMod = LoadLibraryExW(dllPath.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!localMod) {
        if (outErr) *outErr = "LoadLibraryExW(DONT_RESOLVE_DLL_REFERENCES) failed: " + format_win32_error(GetLastError());
        return false;
    }
    FARPROC proc = GetProcAddress(localMod, exportName);
    if (!proc) {
        const DWORD err = GetLastError();
        FreeLibrary(localMod);
        if (outErr) *outErr = std::string("Missing export ") + exportName + ": " + format_win32_error(err);
        return false;
    }
    outRva = reinterpret_cast<uintptr_t>(proc) - reinterpret_cast<uintptr_t>(localMod);
    FreeLibrary(localMod);
    return true;
}

}  // namespace

bool pe_export_rva(const std::filesystem::path&, const char*, uint32_t& outRva, std::string* outErr) {
    outRva = 0;
    if (outErr) *outErr = "nao implementado";
    return false;
}

bool is_wow64_target(HANDLE) { return false; }

bool load_library_wow64(HANDLE, const std::filesystem::path&, uint32_t& outBase, std::string* outErr) {
    outBase = 0;
    if (outErr) *outErr = "nao implementado";
    return false;
}

std::filesystem::path hook_dll_for_arch(const std::filesystem::path& hook64Path, bool) { return hook64Path; }

bool inject_hook_dll_suspended(HANDLE hProcess,
                               DWORD targetPid,
                               const std::filesystem::path& hookDllPath,
                               HookConfig* mappedCfg,
                               std::string* outErr) {
    std::error_code ec;
    const auto fullDllPath = std::filesystem::weakly_canonical(hookDllPath, ec);
    const std::wstring wPath = (ec ? hookDllPath : fullDllPath).wstring();

    uintptr_t initExportRva = 0;
    if (!compute_export_rva(wPath, "SplitForge_InitHooks", initExportRva, outErr)) {
        return false;
    }

    const size_t pathBytes = (wPath.size() + 1) * sizeof(wchar_t);
    void* remotePath = VirtualAllocEx(hProcess, nullptr, pathBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remotePath) {
        if (outErr) *outErr = "VirtualAllocEx failed: " + format_win32_error(GetLastError());
        return false;
    }

    SIZE_T written = 0;
    if (!WriteProcessMemory(hProcess, remotePath, wPath.c_str(), pathBytes, &written) || written != pathBytes) {
        const DWORD err = GetLastError();
        VirtualFreeEx(hProcess, remotePath, 0, MEM_RELEASE);
        if (outErr) *outErr = "WriteProcessMemory failed: " + format_win32_error(err);
        return false;
    }

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto loadLibAddr = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<void*>(GetProcAddress(k32, "LoadLibraryW")));
    if (!loadLibAddr) {
        VirtualFreeEx(hProcess, remotePath, 0, MEM_RELEASE);
        if (outErr) *outErr = "Failed to resolve kernel32!LoadLibraryW";
        return false;
    }

    // Etapa 1: carrega a DLL no alvo suspenso (DllMain retorna na hora)
    HANDLE hLoadThread = CreateRemoteThread(hProcess, nullptr, 0, loadLibAddr, remotePath, 0, nullptr);
    if (!hLoadThread) {
        const DWORD err = GetLastError();
        VirtualFreeEx(hProcess, remotePath, 0, MEM_RELEASE);
        if (outErr) *outErr = "CreateRemoteThread(LoadLibraryW) failed: " + format_win32_error(err);
        return false;
    }

    const DWORD wait1 = WaitForSingleObject(hLoadThread, 15000);
    CloseHandle(hLoadThread);

    if (wait1 != WAIT_OBJECT_0) {
        // NÃO libera remotePath: o LoadLibraryW remoto ainda pode estar lendo esse texto. Vazar alguns bytes
        // no processo alvo é muito melhor do que um acesso a memória liberada (crash do jogo).
        if (outErr) *outErr = "Timed out waiting for remote LoadLibraryW";
        return false;
    }
    VirtualFreeEx(hProcess, remotePath, 0, MEM_RELEASE);

    // Localiza o endereço base completo de 64 bits de splitforge_hook64.dll no processo remoto
    HMODULE remoteBase = find_remote_module_base(hProcess, hookDllPath.filename().wstring());
    if (!remoteBase) {
        if (outErr) *outErr = "Remote LoadLibraryW succeeded but module not found in target process (check architecture / dependencies).";
        return false;
    }

    // Etapa 2: executa SplitForge_InitHooks totalmente fora do Loader Lock do sistema
    auto remoteInitAddr = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<uintptr_t>(remoteBase) + initExportRva);
    HANDLE hInitThread = CreateRemoteThread(hProcess, nullptr, 0, remoteInitAddr, nullptr, 0, nullptr);
    if (!hInitThread) {
        if (outErr) *outErr = "CreateRemoteThread(SplitForge_InitHooks) failed: " + format_win32_error(GetLastError());
        return false;
    }

    const DWORD wait2 = WaitForSingleObject(hInitThread, 15000);
    DWORD initExit = 0;
    GetExitCodeThread(hInitThread, &initExit);
    CloseHandle(hInitThread);

    if (wait2 != WAIT_OBJECT_0) {
        if (outErr) *outErr = "Timed out waiting for SplitForge_InitHooks";
        return false;
    }

    if (mappedCfg) {
        const LONG done = InterlockedCompareExchange(&mappedCfg->hookInitDone, 0, 0);
        if (done != 1) {
            if (outErr) *outErr = "SplitForge_InitHooks reported failure (code=" + std::to_string(initExit) + ")";
            return false;
        }
        Logger::instance().info(
            "Injector",
            "Injected PID " + std::to_string(targetPid) + " OK (activeHooksMask=0x" +
                [mask = static_cast<uint32_t>(InterlockedCompareExchange(&mappedCfg->activeHooksMask, 0, 0))]() {
                    char b[16]{};
                    std::snprintf(b, sizeof(b), "%X", mask);
                    return std::string(b);
                }() + ")");
    }
    return true;
}

}  // namespace sf
