#include "core/launcher/injector.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <psapi.h>

#include <cstring>
#include <fstream>
#include <iterator>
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

namespace {

template <typename T>
bool read_le(const std::vector<uint8_t>& d, size_t off, T& out) {
    if (off > d.size() || d.size() - off < sizeof(T)) return false;
    std::memcpy(&out, d.data() + off, sizeof(T));
    return true;
}

// Base de uma DLL de imagem mapeada no alvo, procurada pelo fim do caminho (funciona com o processo suspenso,
// antes de o loader montar a lista de módulos). Só olha abaixo de 4 GB (módulos de 32 bits).
uint32_t find_mapped_image_base32(HANDLE hProcess, const std::wstring& pathSuffixLower) {
    uintptr_t addr = 0x10000;
    MEMORY_BASIC_INFORMATION mbi{};
    wchar_t name[MAX_PATH * 2]{};
    while (addr < 0xFFFF0000ULL && VirtualQueryEx(hProcess, reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (mbi.Type == MEM_IMAGE && mbi.AllocationBase == mbi.BaseAddress) {
            const DWORD n = GetMappedFileNameW(hProcess, mbi.BaseAddress, name, static_cast<DWORD>(std::size(name)));
            if (n > 0) {
                const std::wstring low = to_lower_wide(std::wstring(name, n));
                if (low.size() >= pathSuffixLower.size() &&
                    low.compare(low.size() - pathSuffixLower.size(), pathSuffixLower.size(), pathSuffixLower) == 0) {
                    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
                }
            }
        }
        if (next <= addr) break;
        addr = next;
    }
    return 0;
}

// Memória executável no alvo abaixo de 2 GB (endereço que um código de 32 bits alcança), também num processo WOW64
// que ainda não inicializou: o ZeroBits do NtAllocateVirtualMemory, quando maior que 32, é uma máscara do endereço.
void* alloc_low_exec(HANDLE hProcess, size_t bytes) {
    using NtAllocFn = LONG(NTAPI*)(HANDLE, PVOID*, ULONG_PTR, PSIZE_T, ULONG, ULONG);
    static const auto ntAlloc = reinterpret_cast<NtAllocFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtAllocateVirtualMemory")));
    if (!ntAlloc) return nullptr;
    PVOID base = nullptr;
    SIZE_T size = bytes;
    const LONG st = ntAlloc(hProcess, &base, 0x7FFFFFFF, &size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    return st >= 0 ? base : nullptr;
}

}  // namespace

bool pe_export_rva(const std::filesystem::path& dllPath, const char* exportName, uint32_t& outRva, std::string* outErr) {
    outRva = 0;
    auto fail = [&](const std::string& why) {
        if (outErr) *outErr = why;
        return false;
    };
    std::ifstream f(dllPath, std::ios::binary);
    if (!f) return fail("nao foi possivel abrir " + wide_to_utf8(dllPath.filename().wstring()));
    const std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());

    uint16_t mz = 0;
    uint32_t peOff = 0, peSig = 0;
    if (!read_le(d, 0, mz) || mz != 0x5A4D || !read_le(d, 0x3C, peOff) || !read_le(d, peOff, peSig) ||
        peSig != 0x00004550) {
        return fail("arquivo nao e um PE valido");
    }
    uint16_t numSections = 0, optSize = 0, magic = 0;
    const size_t opt = static_cast<size_t>(peOff) + 24;
    if (!read_le(d, peOff + 6, numSections) || !read_le(d, peOff + 20, optSize) || !read_le(d, opt, magic)) {
        return fail("cabecalho PE truncado");
    }
    size_t dataDirs = 0;
    if (magic == 0x10B) {
        dataDirs = opt + 96;   // PE32
    } else if (magic == 0x20B) {
        dataDirs = opt + 112;  // PE32+
    } else {
        return fail("tipo de PE desconhecido");
    }
    uint32_t expRva = 0, expSize = 0;
    if (!read_le(d, dataDirs, expRva) || !read_le(d, dataDirs + 4, expSize) || expRva == 0) {
        return fail("DLL sem exportacoes");
    }
    const size_t secTable = opt + optSize;
    auto rva_to_off = [&](uint32_t rva, size_t& off) {
        for (uint16_t i = 0; i < numSections; ++i) {
            const size_t s = secTable + static_cast<size_t>(i) * 40;
            uint32_t vsize = 0, va = 0, rawSize = 0, rawPtr = 0;
            if (!read_le(d, s + 8, vsize) || !read_le(d, s + 12, va) || !read_le(d, s + 16, rawSize) ||
                !read_le(d, s + 20, rawPtr)) {
                return false;
            }
            const uint32_t span = std::max(vsize, rawSize);
            if (rva >= va && rva - va < span) {
                if (rva - va >= rawSize) return false;  // fora dos dados do arquivo
                off = static_cast<size_t>(rawPtr) + (rva - va);
                return off < d.size();
            }
        }
        return false;
    };
    size_t expOff = 0;
    uint32_t numFuncs = 0, numNames = 0, funcsRva = 0, namesRva = 0, ordsRva = 0;
    if (!rva_to_off(expRva, expOff) || !read_le(d, expOff + 20, numFuncs) || !read_le(d, expOff + 24, numNames) ||
        !read_le(d, expOff + 28, funcsRva) || !read_le(d, expOff + 32, namesRva) || !read_le(d, expOff + 36, ordsRva)) {
        return fail("tabela de exportacao invalida");
    }
    size_t namesOff = 0, ordsOff = 0, funcsOff = 0;
    if (!rva_to_off(namesRva, namesOff) || !rva_to_off(ordsRva, ordsOff) || !rva_to_off(funcsRva, funcsOff)) {
        return fail("tabela de exportacao invalida");
    }
    const size_t wantLen = std::strlen(exportName);
    for (uint32_t i = 0; i < numNames; ++i) {
        uint32_t nameRva = 0;
        size_t nameOff = 0;
        if (!read_le(d, namesOff + static_cast<size_t>(i) * 4, nameRva) || !rva_to_off(nameRva, nameOff)) continue;
        if (d.size() - nameOff <= wantLen || std::memcmp(d.data() + nameOff, exportName, wantLen) != 0 ||
            d[nameOff + wantLen] != 0) {
            continue;
        }
        uint16_t ord = 0;
        uint32_t fnRva = 0;
        if (!read_le(d, ordsOff + static_cast<size_t>(i) * 2, ord) || ord >= numFuncs ||
            !read_le(d, funcsOff + static_cast<size_t>(ord) * 4, fnRva) || fnRva == 0) {
            return fail("exportacao invalida");
        }
        if (fnRva >= expRva && fnRva - expRva < expSize) return fail("exportacao encaminhada para outra DLL");
        outRva = fnRva;
        return true;
    }
    return fail(std::string("exportacao nao encontrada: ") + exportName);
}

bool is_wow64_target(HANDLE hProcess) {
    BOOL wow = FALSE;
    return IsWow64Process(hProcess, &wow) && wow;
}

bool load_library_wow64(HANDLE hProcess, const std::filesystem::path& dllPath, uint32_t& outBase, std::string* outErr) {
    outBase = 0;
    auto fail = [&](const std::string& why) {
        if (outErr) *outErr = why;
        return false;
    };
    wchar_t wowDir[MAX_PATH]{};
    const UINT n = GetSystemWow64DirectoryW(wowDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return fail("Windows sem WOW64");
    uint32_t ldrRva = 0;
    std::string err;
    if (!pe_export_rva(std::filesystem::path(wowDir) / L"ntdll.dll", "LdrLoadDll", ldrRva, &err)) {
        return fail("ntdll de 32 bits: " + err);
    }
    const uint32_t ntdll32 = find_mapped_image_base32(hProcess, L"\\syswow64\\ntdll.dll");
    if (!ntdll32) return fail("ntdll de 32 bits nao encontrado no processo alvo");
    const uint32_t ldrLoadDll = ntdll32 + ldrRva;

    // Bloco no alvo: [0] UNICODE_STRING de 32 bits {Length, MaximumLength, Buffer}, [8] base devolvida,
    // [16] caminho em UTF-16, depois o código x86 alinhado a 16
    const std::wstring wPath = dllPath.wstring();
    const size_t pathBytes = (wPath.size() + 1) * sizeof(wchar_t);
    if (pathBytes > 0xFFFE) return fail("caminho da DLL longo demais");
    const size_t codeOff = (16 + pathBytes + 15) & ~static_cast<size_t>(15);
    const uint8_t codeTemplate[] = {
        0x8B, 0x44, 0x24, 0x04,        // mov eax, [esp+4]      ; bloco
        0x8D, 0x48, 0x08,              // lea ecx, [eax+8]      ; &base
        0x51,                          // push ecx              ; BaseAddress
        0x50,                          // push eax              ; DllName (UNICODE_STRING*)
        0x6A, 0x00,                    // push 0                ; DllCharacteristics
        0x6A, 0x00,                    // push 0                ; SearchPath
        0xB8, 0, 0, 0, 0,              // mov eax, LdrLoadDll
        0xFF, 0xD0,                    // call eax
        0xC2, 0x04, 0x00,              // ret 4                 ; código de saída = NTSTATUS
    };
    std::vector<uint8_t> block(codeOff + sizeof(codeTemplate), 0);
    void* remote = alloc_low_exec(hProcess, block.size());
    if (!remote) return fail("sem memoria no processo alvo: " + format_win32_error(GetLastError()));
    const auto remote32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(remote));
    const auto len = static_cast<uint16_t>(pathBytes - sizeof(wchar_t));
    const auto maxLen = static_cast<uint16_t>(pathBytes);
    const uint32_t bufAddr = remote32 + 16;
    std::memcpy(block.data() + 0, &len, 2);
    std::memcpy(block.data() + 2, &maxLen, 2);
    std::memcpy(block.data() + 4, &bufAddr, 4);
    std::memcpy(block.data() + 16, wPath.c_str(), pathBytes);
    std::memcpy(block.data() + codeOff, codeTemplate, sizeof(codeTemplate));
    std::memcpy(block.data() + codeOff + 14, &ldrLoadDll, 4);

    SIZE_T written = 0;
    if (!WriteProcessMemory(hProcess, remote, block.data(), block.size(), &written) || written != block.size()) {
        const DWORD e = GetLastError();
        VirtualFreeEx(hProcess, remote, 0, MEM_RELEASE);
        return fail("WriteProcessMemory falhou: " + format_win32_error(e));
    }
    FlushInstructionCache(hProcess, remote, block.size());

    auto* start = reinterpret_cast<LPTHREAD_START_ROUTINE>(static_cast<uintptr_t>(remote32 + codeOff));
    HANDLE th = CreateRemoteThread(hProcess, nullptr, 0, start, remote, 0, nullptr);
    if (!th) {
        const DWORD e = GetLastError();
        VirtualFreeEx(hProcess, remote, 0, MEM_RELEASE);
        return fail("CreateRemoteThread (32 bits) falhou: " + format_win32_error(e));
    }
    const DWORD w = WaitForSingleObject(th, 15000);
    DWORD status = 0;
    GetExitCodeThread(th, &status);
    CloseHandle(th);
    if (w != WAIT_OBJECT_0) return fail("tempo esgotado esperando o LdrLoadDll de 32 bits");  // não libera: ainda em uso

    uint32_t base = 0;
    SIZE_T rd = 0;
    const bool okRead = ReadProcessMemory(hProcess, static_cast<uint8_t*>(remote) + 8, &base, 4, &rd) && rd == 4;
    VirtualFreeEx(hProcess, remote, 0, MEM_RELEASE);
    if (static_cast<LONG>(status) < 0) {
        char b[16]{};
        std::snprintf(b, sizeof(b), "%08lX", static_cast<unsigned long>(status));
        return fail(std::string("LdrLoadDll de 32 bits falhou (NTSTATUS 0x") + b + ")");
    }
    if (!okRead || base == 0) return fail("LdrLoadDll de 32 bits nao devolveu a base da DLL");
    outBase = base;
    return true;
}

std::filesystem::path hook_dll_for_arch(const std::filesystem::path& hook64Path, bool target32) {
    return target32 ? hook64Path.parent_path() / L"splitforge_hook32.dll" : hook64Path;
}

namespace {

// Etapa 2 comum às duas arquiteturas: roda SplitForge_InitHooks fora do Loader Lock e confere o handshake
bool run_remote_init(HANDLE hProcess, DWORD targetPid, LPTHREAD_START_ROUTINE remoteInitAddr, HookConfig* mappedCfg,
                     const char* archLabel, std::string* outErr) {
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
        char b[16]{};
        std::snprintf(b, sizeof(b), "%X", static_cast<uint32_t>(InterlockedCompareExchange(&mappedCfg->activeHooksMask, 0, 0)));
        Logger::instance().info("Injector", "Injected PID " + std::to_string(targetPid) + " OK (" + archLabel +
                                                ", activeHooksMask=0x" + b + ")");
    }
    return true;
}

// Jogo de 32 bits: splitforge_hook32.dll pelo LdrLoadDll de 32 bits e SplitForge_InitHooks pelo RVA lido do arquivo
bool inject_hook32(HANDLE hProcess, DWORD targetPid, const std::filesystem::path& hook32, HookConfig* mappedCfg,
                   std::string* outErr) {
    std::error_code ec;
    if (!std::filesystem::exists(hook32, ec)) {
        if (outErr) *outErr = "Jogo de 32 bits: splitforge_hook32.dll nao encontrada ao lado do SplitForge.exe";
        return false;
    }
    const auto full = std::filesystem::weakly_canonical(hook32, ec);
    const std::filesystem::path dll = ec ? hook32 : full;
    // stdcall de 32 bits pode vir decorado pelo compilador (SplitForge_InitHooks@4)
    uint32_t initRva = 0;
    std::string err;
    for (const char* name : {"SplitForge_InitHooks", "SplitForge_InitHooks@4", "_SplitForge_InitHooks@4"}) {
        if (pe_export_rva(dll, name, initRva, &err)) break;
    }
    if (initRva == 0) {
        if (outErr) *outErr = "splitforge_hook32.dll sem SplitForge_InitHooks: " + err;
        return false;
    }
    uint32_t base = 0;
    if (!load_library_wow64(hProcess, dll, base, outErr)) return false;
    auto initAddr = reinterpret_cast<LPTHREAD_START_ROUTINE>(static_cast<uintptr_t>(base + initRva));
    return run_remote_init(hProcess, targetPid, initAddr, mappedCfg, "x86", outErr);
}

}  // namespace

bool inject_hook_dll_suspended(HANDLE hProcess,
                               DWORD targetPid,
                               const std::filesystem::path& hookDllPath,
                               HookConfig* mappedCfg,
                               std::string* outErr) {
    if (is_wow64_target(hProcess)) {
        return inject_hook32(hProcess, targetPid, hook_dll_for_arch(hookDllPath, true), mappedCfg, outErr);
    }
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
    return run_remote_init(hProcess, targetPid, remoteInitAddr, mappedCfg, "x64", outErr);
}

}  // namespace sf
