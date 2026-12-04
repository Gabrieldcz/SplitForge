#pragma once

#include <windows.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace sf {

struct XInputSlotState {
    int      slot          = 0;
    bool     connected     = false;
    uint16_t buttons       = 0;
    bool     anyActiveNow  = false;  // True quando algum botão ou analógico está sendo pressionado
    uint32_t packetNumber  = 0;
    float    activityLevel = 0.0f;   // Medidor visual 0..1 para a UI
};

struct HidGamepadInfo {
    HANDLE       rawHandle     = nullptr;
    std::wstring devicePath;      // RIDI_DEVICENAME normalizado em minúsculas (\\?\hid#vid_...#...)
    std::string  productName;     // Nome USB/HID amigável (ex.: "GameSir ..." ou "8BitDo ...")
    uint16_t     vid           = 0;
    uint16_t     pid           = 0;
    int          igIndex       = -1;  // Dica IG_00..IG_03 extraída, se existir
    bool         activeNow     = false;
    uint64_t     lastInputTick = 0;
};

struct AudioOutputDevice {
    std::wstring endpointId;   // Vazio significa "Padrão do sistema Windows"
    std::string  friendlyName;
    bool         isDefault = false;
};

class DeviceManager {
public:
    // Consulta os 4 slots físicos de XInput (0..3)
    std::array<XInputSlotState, 4> poll_xinput_slots() const;

    // Lista todos os gamepads/joysticks HID RawInput conectados, com nomes amigáveis de produto e VID/PID
    std::vector<HidGamepadInfo> enumerate_hid_gamepads() const;

    // Registra a janela host para eventos HID RawInput de gamepad em segundo plano (assim o Detectar captura o handle HID exato!)
    static bool register_host_raw_input(HWND hostHwnd);

    // Extrai o devicePath normalizado em minúsculas de um LPARAM de WM_INPUT recebido (retorna vazio se não for gamepad HID)
    static std::wstring extract_hid_gamepad_path_from_wm_input(LPARAM lParam);

    // Lista os endpoints de saída de áudio ativos do Windows via WASAPI COM (somente leitura)
    std::vector<AudioOutputDevice> enumerate_audio_outputs() const;
};

}  // namespace sf
