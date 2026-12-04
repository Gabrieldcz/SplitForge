# SplitForge

Lightweight native Windows 11 (x64) local split-screen orchestrator for **Steam and any non-Steam Windows game**, written in C++20 (Win32 + D3D11 + Dear ImGui + native MinHook runtime DLL).

## Architecture Overview
- **`SplitForge.exe`**: Native Win32 + Direct3D 11 + Dear ImGui host UI (~15–25 MB RAM idle, zero Electron/WebView2, zero global Windows setting changes).
- **`splitforge_hook64.dll`**: Injected 2-stage x64 runtime DLL (initialized outside Windows OS Loader Lock while the target process main thread is suspended, and never unloaded while hooks are active to prevent `0xC0000005` teardown crashes):
  - **XInput Isolation**: Hooks `xinput1_4.dll`, `xinput1_3.dll`, `xinput9_1_0.dll` (including ordinal 100 `XInputGetStateEx` and dynamic `LoadLibraryExW` loads) so each player instance sees only its assigned physical controller at index 0.
  - **Fake Focus & Window Clamp**: Keeps unfocused instances active (`GetForegroundWindow`, `GetActiveWindow`, `GetFocus`, `WM_ACTIVATE`/`WM_KILLFOCUS` filtering), clamps `ClipCursor`, and blocks exclusive fullscreen hijacks.
  - **Per-Player Save/Config Redirection**: Redirects `SHGetKnownFolderPath` (`LocalAppDataLow`, `LocalAppData`, `RoamingAppData`, `Documents`) and `SHGetFolderPathW/A` into each player's isolated `_profile` directory.
  - **Per-Instance Audio Output**: Optional WASAPI COM hook (`IMMDeviceEnumerator::GetDefaultAudioEndpoint`) routing each instance to its chosen Windows playback device without changing Windows system defaults.
  - **Persistent Crash Diagnostics**: `SetUnhandledExceptionFilter` saves stack traces (`StackWalk64`) and `.dmp` minidumps outside ephemeral workspaces in `%LOCALAPPDATA%\SplitForge\logs\`.
- **Zero-Admin NTFS Isolation**: Uses NTFS Directory Junctions + same-drive Hardlinks (works without Windows Developer Mode or admin rights) and reparse-point-safe cleanup that never deletes inside junctions.
- **Declarative JSON Profiles**: Stored in `profiles/` and `%LOCALAPPDATA%\SplitForge\profiles\` with real JSON (dot-path and array-of-objects match), INI, and guarded HKCU registry patching backed by a crash-recovery `BackupJournal`.

## Build (MinGW-w64 GCC + CMake + Ninja)
```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

## Run Isolated Verification Suite
```powershell
.\build\splitforge_tests.exe
```

## Launch App
```powershell
.\build\SplitForge.exe
```
