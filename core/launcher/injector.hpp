#pragma once

#include "shared/ipc_protocol.hpp"

#include <windows.h>

#include <filesystem>
#include <string>

namespace sf {

// Injects splitforge_hook64.dll into a SUSPENDED x64 target process in 2 loader-lock-safe stages:
//   Stage 1: Remote LoadLibraryW(dllPath) — DllMain does zero heavy work under Loader Lock.
//   Stage 2: Locate remote module base via EnumProcessModulesEx and invoke SplitForge_InitHooks().
bool inject_hook_dll_suspended(HANDLE hProcess,
                               DWORD targetPid,
                               const std::filesystem::path& hookDllPath,
                               HookConfig* mappedCfg,
                               std::string* outErr = nullptr);

}  // namespace sf
