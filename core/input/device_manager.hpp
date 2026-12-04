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
    bool     anyActiveNow  = false;  // True when any button or stick is actively pressed
    uint32_t packetNumber  = 0;
    float    activityLevel = 0.0f;   // 0..1 visual meter for UI
};

struct HidGamepadInfo {
    HANDLE       rawHandle     = nullptr;
    std::wstring devicePath;      // Normalized lowercase RIDI_DEVICENAME (\\?\hid#vid_...#...)
    std::string  productName;     // Friendly USB/HID name (e.g. "GameSir ..." or "8BitDo ...")
    uint16_t     vid           = 0;
    uint16_t     pid           = 0;
    int          igIndex       = -1;  // Parsed IG_00..IG_03 hint if present
    bool         activeNow     = false;
    uint64_t     lastInputTick = 0;
};

struct AudioOutputDevice {
    std::wstring endpointId;   // Empty means "Windows System Default"
    std::string  friendlyName;
    bool         isDefault = false;
};

class DeviceManager {
public:
    // Polls all 4 XInput hardware slots (0..3)
    std::array<XInputSlotState, 4> poll_xinput_slots() const;

    // Enumerates all connected RawInput HID gamepads/joysticks with friendly product names & VID/PID
    std::vector<HidGamepadInfo> enumerate_hid_gamepads() const;

    // Registers host window for background RawInput HID gamepad events (so Detect captures exact HID handle!)
    static bool register_host_raw_input(HWND hostHwnd);

    // Extracts normalized lowercase devicePath from an incoming WM_INPUT LPARAM (returns empty if not HID gamepad)
    static std::wstring extract_hid_gamepad_path_from_wm_input(LPARAM lParam);

    // Enumerates active Windows audio render endpoints via WASAPI COM (read-only)
    std::vector<AudioOutputDevice> enumerate_audio_outputs() const;
};

}  // namespace sf
