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
    // Número IG_xx do caminho de um controle XInput. ATENÇÃO: NÃO é o índice do XInput (0..3); é só uma dica de
    // interface do driver. Nunca use para deduzir qual slot de XInput pertence a qual jogador.
    int          igIndex       = -1;
    std::wstring serial;          // Número de série HID (pode vir vazio em muitos controles)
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
    // Caminho de um dispositivo HID ligado por Bluetooth (clássico ou Bluetooth LE)
    static bool is_bluetooth_hid_path(const std::wstring& lowerPath);

    // Registra a janela host para eventos HID RawInput de gamepad em segundo plano (assim o Detectar captura o handle HID exato!)
    static bool register_host_raw_input(HWND hostHwnd);

    // Extrai o devicePath normalizado em minúsculas de um LPARAM de WM_INPUT recebido (retorna vazio se não for gamepad HID)
    static std::wstring extract_hid_gamepad_path_from_wm_input(LPARAM lParam);

    // Lê o número de série HID do dispositivo (vazio se o controle não expõe)
    static std::wstring query_hid_serial(const std::wstring& devicePath);

    // Assinatura barata da lista de dispositivos RawInput (muda quando algo é conectado/desconectado)
    static uint64_t raw_device_list_signature();

    // Lista os endpoints de saída de áudio ativos do Windows via WASAPI COM (somente leitura)
    std::vector<AudioOutputDevice> enumerate_audio_outputs() const;
};

}  // namespace sf
