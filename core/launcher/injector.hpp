#pragma once

#include "shared/ipc_protocol.hpp"

#include <windows.h>

#include <filesystem>
#include <string>

namespace sf {

// Injeta splitforge_hook64.dll num processo alvo x64 SUSPENSO em 2 etapas seguras quanto ao loader lock:
//   Etapa 1: LoadLibraryW(dllPath) remoto — DllMain não faz nenhum trabalho pesado sob o Loader Lock.
//   Etapa 2: localiza a base do módulo remoto via EnumProcessModulesEx e chama SplitForge_InitHooks().
bool inject_hook_dll_suspended(HANDLE hProcess,
                               DWORD targetPid,
                               const std::filesystem::path& hookDllPath,
                               HookConfig* mappedCfg,
                               std::string* outErr = nullptr);

}  // namespace sf
