#pragma once

#include "shared/ipc_protocol.hpp"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <string>

namespace sf {

// Lê a tabela de exportação de um PE (32 ou 64 bits) direto do arquivo, sem carregar a DLL.
bool pe_export_rva(const std::filesystem::path& dllPath, const char* exportName, uint32_t& outRva,
                   std::string* outErr = nullptr);

// O processo alvo roda em 32 bits (WOW64)?
bool is_wow64_target(HANDLE hProcess);

// Carrega uma DLL de 32 bits num processo WOW64, inclusive recém-criado e suspenso (antes de existir o kernel32
// de 32 bits nele), chamando o ntdll!LdrLoadDll de 32 bits por um trecho de código x86. outBase = base da DLL no alvo.
bool load_library_wow64(HANDLE hProcess, const std::filesystem::path& dllPath, uint32_t& outBase,
                        std::string* outErr = nullptr);

// DLL de hook para a arquitetura do alvo: splitforge_hook32.dll fica ao lado da splitforge_hook64.dll.
std::filesystem::path hook_dll_for_arch(const std::filesystem::path& hook64Path, bool target32);

// Injeta splitforge_hook64.dll num processo alvo x64 SUSPENSO em 2 etapas seguras quanto ao loader lock:
//   Etapa 1: LoadLibraryW(dllPath) remoto — DllMain não faz nenhum trabalho pesado sob o Loader Lock.
//   Etapa 2: localiza a base do módulo remoto via EnumProcessModulesEx e chama SplitForge_InitHooks().
bool inject_hook_dll_suspended(HANDLE hProcess,
                               DWORD targetPid,
                               const std::filesystem::path& hookDllPath,
                               HookConfig* mappedCfg,
                               std::string* outErr = nullptr);

}  // namespace sf
