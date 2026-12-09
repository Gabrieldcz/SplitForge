cmake_minimum_required(VERSION 3.24)
project(SplitForge VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Garante que CMakeLists antigos de terceiros (ex.: MinHook) configurem sem erros no CMake 4.x
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

include(FetchContent)

# 1. nlohmann/json v3.12.0
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.12.0
    GIT_SHALLOW TRUE
)
set(JSON_BuildTests OFF CACHE INTERNAL "")
set(JSON_Install OFF CACHE INTERNAL "")
FetchContent_MakeAvailable(nlohmann_json)

# 2. MinHook v1.3.4 (compila os 4 fontes C diretamente para uma ligação estática limpa no MinGW e no MSVC)
FetchContent_Declare(
    minhook_src
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG v1.3.4
    GIT_SHALLOW TRUE
)
FetchContent_GetProperties(minhook_src)
if(NOT minhook_src_POPULATED)
    FetchContent_MakeAvailable(minhook_src)
endif()

add_library(splitforge_minhook STATIC
    ${minhook_src_SOURCE_DIR}/src/buffer.c
    ${minhook_src_SOURCE_DIR}/src/hook.c
    ${minhook_src_SOURCE_DIR}/src/trampoline.c
    ${minhook_src_SOURCE_DIR}/src/hde/hde64.c
)
target_include_directories(splitforge_minhook PUBLIC ${minhook_src_SOURCE_DIR}/include)
target_compile_definitions(splitforge_minhook PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

# 3. Dear ImGui v1.91.9b (backends Win32 + D3D11)
FetchContent_Declare(
    imgui_src
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.9b
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(imgui_src)

add_library(splitforge_imgui STATIC
    ${imgui_src_SOURCE_DIR}/imgui.cpp
    ${imgui_src_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_src_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_src_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_src_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_src_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(splitforge_imgui PUBLIC
    ${imgui_src_SOURCE_DIR}
    ${imgui_src_SOURCE_DIR}/backends
)
target_compile_definitions(splitforge_imgui PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# Definições de compilação comuns do Windows e flags de runtime estático para builds MinGW independentes
set(SF_COMMON_DEFS
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A000008
    FD_SETSIZE=1024
)

set(SF_COMMON_LINK_OPTIONS "")
if(MINGW)
    list(APPEND SF_COMMON_LINK_OPTIONS
        -static
        -static-libgcc
        -static-libstdc++
    )
endif()

# Módulo compartilhado só de headers
add_library(splitforge_shared INTERFACE)
target_include_directories(splitforge_shared INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)

# Biblioteca estática do núcleo
add_library(splitforge_core STATIC
    core/diagnostics/logger.cpp
    core/library/vdf_parser.cpp
    core/library/game_art.cpp
    core/library/game_library.cpp
    core/profile/game_profile.cpp
    core/patcher/config_patcher.cpp
    core/patcher/backup_journal.cpp
    core/workspace/workspace_builder.cpp
    core/steam_emu/steam_emu_manager.cpp
    core/input/device_manager.cpp
    core/window/window_manager.cpp
    core/network/lan_network.cpp
    core/network/direct_nat.cpp
    core/network/direct_tunnel.cpp
    core/photon/photon_crypto.cpp
    core/photon/photon_protocol.cpp
    core/photon/photon_server.cpp
    core/launcher/preflight.cpp
    core/launcher/injector.cpp
    core/launcher/session_manager.cpp
    core/retrobat/retrobat_sync.cpp
)
target_include_directories(splitforge_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/core
)
target_compile_definitions(splitforge_core PUBLIC ${SF_COMMON_DEFS})
target_link_libraries(splitforge_core PUBLIC
    splitforge_shared
    nlohmann_json::nlohmann_json
    user32
    gdi32
    advapi32
    shell32
    ole32
    oleaut32
    uuid
    dwmapi
    xinput1_4
    comdlg32
    psapi
    iphlpapi
    ws2_32
    bcrypt
    winhttp
    windowscodecs
)
if(MSVC)
    target_compile_options(splitforge_core PRIVATE /W4 /utf-8)
else()
    target_compile_options(splitforge_core PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif()

# DLL nativa de hook injetada (x64)
add_library(splitforge_hook64 SHARED
    hook/dllmain.cpp
    hook/crash_handler.cpp
    hook/hooks_xinput.cpp
    hook/hooks_focus.cpp
    hook/hooks_paths.cpp
    hook/hooks_audio.cpp
    hook/hooks_steam_coldclient.cpp
    hook/hooks_photon_dns.cpp
    hook/hooks_mutex.cpp
    hook/hooks_dxgi.cpp
    hook/hooks_lan_socket.cpp
    hook/hooks_identity.cpp
)
set_target_properties(splitforge_hook64 PROPERTIES
    PREFIX ""
    OUTPUT_NAME "splitforge_hook64"
)
target_include_directories(splitforge_hook64 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/hook
)
target_compile_definitions(splitforge_hook64 PRIVATE ${SF_COMMON_DEFS})
target_link_libraries(splitforge_hook64 PRIVATE
    splitforge_shared
    splitforge_minhook
    user32
    kernel32
    advapi32
    shell32
    ole32
    uuid
    dbghelp
    psapi
)
if(MINGW)
    target_link_options(splitforge_hook64 PRIVATE ${SF_COMMON_LINK_OPTIONS})
endif()
if(MSVC)
    target_compile_options(splitforge_hook64 PRIVATE /W4 /utf-8)
else()
    target_compile_options(splitforge_hook64 PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif()

# Aplicativo desktop principal (Win32 + D3D11 + Dear ImGui + ícone embutido como recurso)
add_executable(SplitForge WIN32
    ui/main.cpp
    ui/app_ui.cpp
    ui/app_tasks.cpp
    ui/view_library.cpp
    ui/view_session.cpp
    ui/view_profile.cpp
    ui/view_network.cpp
    ui/view_settings_logs.cpp
    ui/view_retrobat.cpp
    ui/texture_manager.cpp
    ui/ui_widgets.cpp
    ui/splitforge.rc
)
target_include_directories(SplitForge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/ui
)
target_compile_definitions(SplitForge PRIVATE ${SF_COMMON_DEFS})
target_link_libraries(SplitForge PRIVATE
    splitforge_core
    splitforge_imgui
    d3d11
    dxgi
    d3dcompiler
    dwmapi
    windowscodecs
)
if(MINGW)
    target_link_options(SplitForge PRIVATE -municode ${SF_COMMON_LINK_OPTIONS})
endif()
if(MSVC)
    target_compile_options(SplitForge PRIVATE /W4 /utf-8)
else()
    target_compile_options(SplitForge PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif()

# Copia os perfis declarativos, os arquivos da marca e o runtime portátil para junto dos binários gerados
add_custom_command(TARGET SplitForge POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/profiles
        $<TARGET_FILE_DIR:SplitForge>/profiles
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/assets
        $<TARGET_FILE_DIR:SplitForge>/assets
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/runtime
        $<TARGET_FILE_DIR:SplitForge>/runtime
    COMMENT "Copying declarative game profiles, brand assets, and portable runtime to output directory"
)

# Executável-alvo fictício isolado para o teste de injeção ao vivo e verificação dos hooks
add_executable(splitforge_dummy_target
    tests/dummy_target.cpp
)
target_compile_definitions(splitforge_dummy_target PRIVATE ${SF_COMMON_DEFS})
target_link_libraries(splitforge_dummy_target PRIVATE
    splitforge_shared
    user32
    advapi32
    shell32
    ole32
    uuid
    xinput1_4
    ws2_32
)
if(MINGW)
    target_link_options(splitforge_dummy_target PRIVATE -municode ${SF_COMMON_LINK_OPTIONS})
endif()

# Suíte de testes unitários e de integração
add_executable(splitforge_tests
    tests/test_main.cpp
    ui/texture_manager.cpp
)
target_include_directories(splitforge_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/ui
)
target_compile_definitions(splitforge_tests PRIVATE ${SF_COMMON_DEFS})
target_link_libraries(splitforge_tests PRIVATE
    splitforge_core
    splitforge_imgui
    d3d11
    windowscodecs
)
if(MINGW)
    target_link_options(splitforge_tests PRIVATE ${SF_COMMON_LINK_OPTIONS})
endif()
add_dependencies(splitforge_tests SplitForge splitforge_hook64 splitforge_dummy_target)
