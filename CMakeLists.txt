cmake_minimum_required(VERSION 3.24)
project(SplitForge VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Garante que CMakeLists antigos de terceiros (ex.: MinHook) configurem sem erros no CMake 4.x
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

include(FetchContent)

# Build só da DLL de hook de 32 bits (jogos antigos x86). O build principal chama este mesmo CMakeLists com um
# GCC i686 quando encontra um (veja SF_I686_GXX no fim do arquivo).
option(SF_HOOK32_ONLY "Compila só a splitforge_hook32.dll" OFF)

# Fontes da DLL de hook (as mesmas nas duas arquiteturas)
set(SF_HOOK_SOURCES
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
    hook/hooks_d3d9.cpp
    hook/hooks_d3d8.cpp
    hook/hooks_lan_socket.cpp
    hook/hooks_identity.cpp
)

if(NOT SF_HOOK32_ONLY)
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
endif()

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

# Desmontador de instruções do MinHook: hde32 para a DLL de 32 bits, hde64 para o resto
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(SF_MINHOOK_HDE ${minhook_src_SOURCE_DIR}/src/hde/hde32.c)
else()
    set(SF_MINHOOK_HDE ${minhook_src_SOURCE_DIR}/src/hde/hde64.c)
endif()
add_library(splitforge_minhook STATIC
    ${minhook_src_SOURCE_DIR}/src/buffer.c
    ${minhook_src_SOURCE_DIR}/src/hook.c
    ${minhook_src_SOURCE_DIR}/src/trampoline.c
    ${SF_MINHOOK_HDE}
)
target_include_directories(splitforge_minhook PUBLIC ${minhook_src_SOURCE_DIR}/include)
target_compile_definitions(splitforge_minhook PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

if(NOT SF_HOOK32_ONLY)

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
endif()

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

# DLL de hook injetada no jogo (splitforge_hook64.dll ou splitforge_hook32.dll)
function(sf_add_hook_dll target)
    add_library(${target} SHARED ${SF_HOOK_SOURCES})
    set_target_properties(${target} PROPERTIES PREFIX "" OUTPUT_NAME "${target}")
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/hook
    )
    target_compile_definitions(${target} PRIVATE ${SF_COMMON_DEFS})
    target_link_libraries(${target} PRIVATE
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
        target_link_options(${target} PRIVATE ${SF_COMMON_LINK_OPTIONS})
        if(CMAKE_SIZEOF_VOID_P EQUAL 4)
            # Exporta SplitForge_InitHooks sem a decoração @4 do stdcall
            target_link_options(${target} PRIVATE -Wl,--kill-at)
        endif()
    endif()
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
    endif()
endfunction()

if(SF_HOOK32_ONLY)
    sf_add_hook_dll(splitforge_hook32)
    # Alvo de teste de 32 bits: a suíte injeta a hook32 nele para provar o caminho dos jogos de 32 bits de ponta a ponta
    add_executable(splitforge_dummy_target32 tests/dummy_target.cpp)
    target_compile_definitions(splitforge_dummy_target32 PRIVATE ${SF_COMMON_DEFS})
    target_include_directories(splitforge_dummy_target32 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(splitforge_dummy_target32 PRIVATE user32 advapi32 shell32 ole32 uuid xinput1_4 ws2_32)
    target_link_options(splitforge_dummy_target32 PRIVATE -municode ${SF_COMMON_LINK_OPTIONS})
    return()
endif()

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
sf_add_hook_dll(splitforge_hook64)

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

# DLL de hook de 32 bits para jogos antigos (x86): compilada por um GCC i686 separado, se houver um.
# Sem ele, o SplitForge funciona igual, só não isola jogos de 32 bits (o pré-teste avisa).
find_program(SF_I686_GXX
    NAMES i686-w64-mingw32-g++ i686-w64-mingw32-g++.exe
    PATHS C:/Tools/winlibs32/mingw32/bin C:/msys64/mingw32/bin C:/mingw32/bin
)
if(SF_I686_GXX)
    get_filename_component(SF_I686_BIN "${SF_I686_GXX}" DIRECTORY)
    find_program(SF_I686_GCC NAMES i686-w64-mingw32-gcc i686-w64-mingw32-gcc.exe HINTS "${SF_I686_BIN}" NO_DEFAULT_PATH)
    include(ExternalProject)
    ExternalProject_Add(splitforge_hook32_build
        SOURCE_DIR       ${CMAKE_CURRENT_SOURCE_DIR}
        BINARY_DIR       ${CMAKE_BINARY_DIR}/hook32
        CMAKE_GENERATOR  ${CMAKE_GENERATOR}
        CMAKE_ARGS
            -DSF_HOOK32_ONLY=ON
            -DCMAKE_BUILD_TYPE=Release
            -DCMAKE_C_COMPILER=${SF_I686_GCC}
            -DCMAKE_CXX_COMPILER=${SF_I686_GXX}
            -DFETCHCONTENT_SOURCE_DIR_MINHOOK_SRC=${minhook_src_SOURCE_DIR}
        BUILD_ALWAYS     ON
        INSTALL_COMMAND  ${CMAKE_COMMAND} -E copy_if_different
                         ${CMAKE_BINARY_DIR}/hook32/splitforge_hook32.dll ${CMAKE_BINARY_DIR}/splitforge_hook32.dll
                 COMMAND ${CMAKE_COMMAND} -E copy_if_different
                         ${CMAKE_BINARY_DIR}/hook32/splitforge_dummy_target32.exe ${CMAKE_BINARY_DIR}/splitforge_dummy_target32.exe
    )
    add_dependencies(SplitForge splitforge_hook32_build)
    add_dependencies(splitforge_tests splitforge_hook32_build)
    message(STATUS "SplitForge: splitforge_hook32.dll (jogos de 32 bits) com ${SF_I686_GXX}")
else()
    message(STATUS "SplitForge: sem GCC i686 (SF_I686_GXX); a splitforge_hook32.dll de jogos de 32 bits nao sera compilada")
endif()
