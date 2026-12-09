#include "core/input/device_manager.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <mmdeviceapi.h>
#include <objbase.h>
#include <propidl.h>
#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace sf {

namespace {

const CLSID kClsidMMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIidIMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};

using HidD_GetProductStringFn      = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using HidD_GetSerialNumberStringFn = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using HidD_GetManufacturerStringFn = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);

std::string query_hid_friendly_name(const std::wstring& devicePath, uint16_t vid, uint16_t pid) {
    static HMODULE hidMod = LoadLibraryW(L"hid.dll");
    static auto fnProd = hidMod ? reinterpret_cast<HidD_GetProductStringFn>(
        reinterpret_cast<void*>(GetProcAddress(hidMod, "HidD_GetProductString"))) : nullptr;
    static auto fnMfg = hidMod ? reinterpret_cast<HidD_GetManufacturerStringFn>(
        reinterpret_cast<void*>(GetProcAddress(hidMod, "HidD_GetManufacturerString"))) : nullptr;

    std::string prod;
    std::string mfg;

    HANDLE h = CreateFileW(devicePath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        wchar_t buf[128]{};
        if (fnProd && fnProd(h, buf, sizeof(buf))) {
            prod = wide_to_utf8(buf);
        }
        std::wmemset(buf, 0, 128);
        if (fnMfg && fnMfg(h, buf, sizeof(buf))) {
            mfg = wide_to_utf8(buf);
        }
        CloseHandle(h);
    }

    auto trim = [](std::string& s) {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
        while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    };
    trim(prod);
    trim(mfg);

    // Dica amigável de fabricante como alternativa para controles comuns
    if (prod.empty()) {
        if (vid == 0x3537) prod = "GameSir Controller";
        else if (vid == 0x2DC8) prod = "8BitDo Controller";
        else if (vid == 0x045E) prod = "Xbox Controller";
        else if (vid == 0x054C) prod = "PlayStation Controller";
        else {
            char hex[64]{};
            std::snprintf(hex, sizeof(hex), "HID Gamepad (%04X:%04X)", vid, pid);
            prod = hex;
        }
    } else if (!mfg.empty() && to_lower_ascii(prod).find(to_lower_ascii(mfg)) == std::string::npos &&
               to_lower_ascii(mfg) != "microsoft") {
        prod = mfg + " " + prod;
    }

    // Acrescenta uma tag curta de VID se ajudar
    if (vid == 0x3537 && to_lower_ascii(prod).find("gamesir") == std::string::npos) {
        prod = "GameSir (" + prod + ")";
    } else if (vid == 0x2DC8 && to_lower_ascii(prod).find("8bitdo") == std::string::npos) {
        prod = "8BitDo (" + prod + ")";
    }
    return prod;
}

// Extrai o número IG_xx do caminho (dica de interface do driver XInput; NÃO é o índice 0..3 do XInput)
int parse_ig_index(const std::wstring& lowerPath) {
    const size_t pos = lowerPath.find(L"&ig_");
    if (pos == std::wstring::npos || pos + 6 > lowerPath.size()) return -1;
    const wchar_t c1 = lowerPath[pos + 4];
    const wchar_t c2 = lowerPath[pos + 5];
    auto hex = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        return -1;
    };
    const int hi = hex(c1);
    const int lo = hex(c2);
    if (hi < 0 || lo < 0) return -1;
    return (hi << 4) | lo;
}

bool is_hid_gamepad_device(HANDLE hDev, uint16_t& outVid, uint16_t& outPid, std::wstring& outLowerPath) {
    RID_DEVICE_INFO info{};
    info.cbSize = sizeof(info);
    UINT infoSize = sizeof(info);
    if (GetRawInputDeviceInfoW(hDev, RIDI_DEVICEINFO, &info, &infoSize) == static_cast<UINT>(-1)) {
        return false;
    }
    if (info.dwType != RIM_TYPEHID) return false;
    // Generic Desktop (0x01): Joystick (0x04), Gamepad (0x05), Controle multieixo (0x08)
    if (info.hid.usUsagePage != 0x01 ||
        (info.hid.usUsage != 0x04 && info.hid.usUsage != 0x05 && info.hid.usUsage != 0x08)) {
        return false;
    }

    UINT nameChars = 0;
    if (GetRawInputDeviceInfoW(hDev, RIDI_DEVICENAME, nullptr, &nameChars) != 0 || nameChars == 0) {
        return false;
    }
    std::wstring path(nameChars, L'\0');
    if (GetRawInputDeviceInfoW(hDev, RIDI_DEVICENAME, path.data(), &nameChars) == static_cast<UINT>(-1)) {
        return false;
    }
    while (!path.empty() && path.back() == L'\0') path.pop_back();
    if (path.empty()) return false;

    outVid       = static_cast<uint16_t>(info.hid.dwVendorId & 0xFFFFu);
    outPid       = static_cast<uint16_t>(info.hid.dwProductId & 0xFFFFu);
    outLowerPath = to_lower_wide(path);
    return true;
}

}  // namespace

std::array<XInputSlotState, 4> DeviceManager::poll_xinput_slots() const {
    std::array<XInputSlotState, 4> out{};
    for (int i = 0; i < 4; ++i) {
        out[i].slot = i;
        XINPUT_STATE st{};
        const DWORD rc = XInputGetState(static_cast<DWORD>(i), &st);
        if (rc == ERROR_SUCCESS) {
            out[i].connected    = true;
            out[i].buttons      = st.Gamepad.wButtons;
            out[i].packetNumber = st.dwPacketNumber;
            const int maxStick = std::max({
                std::abs(static_cast<int>(st.Gamepad.sThumbLX)),
                std::abs(static_cast<int>(st.Gamepad.sThumbLY)),
                std::abs(static_cast<int>(st.Gamepad.sThumbRX)),
                std::abs(static_cast<int>(st.Gamepad.sThumbRY)),
            });
            const int maxTrig = std::max<int>(st.Gamepad.bLeftTrigger, st.Gamepad.bRightTrigger);
            const bool stickActive = maxStick > 11000;
            const bool trigActive  = maxTrig > 50;
            out[i].anyActiveNow = (st.Gamepad.wButtons != 0) || stickActive || trigActive;
            if (st.Gamepad.wButtons != 0) {
                out[i].activityLevel = 1.0f;
            } else {
                out[i].activityLevel = std::max(
                    std::clamp((maxStick - 6000) / 26000.0f, 0.0f, 1.0f),
                    std::clamp(maxTrig / 255.0f, 0.0f, 1.0f));
            }
        }
    }
    return out;
}

std::vector<HidGamepadInfo> DeviceManager::enumerate_hid_gamepads() const {
    std::vector<HidGamepadInfo> list;
    UINT count = 0;
    std::vector<RAWINPUTDEVICELIST> devs;
    // A lista pode crescer entre as duas chamadas (controle sendo plugado): tenta de novo em vez de devolver vazio
    for (int tentativa = 0; tentativa < 4; ++tentativa) {
        if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || count == 0) return list;
        devs.resize(count + 4);
        UINT cap = static_cast<UINT>(devs.size());
        const UINT got = GetRawInputDeviceList(devs.data(), &cap, sizeof(RAWINPUTDEVICELIST));
        if (got != static_cast<UINT>(-1)) {
            count = got;
            break;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || tentativa == 3) return list;
    }

    for (UINT i = 0; i < count; ++i) {
        if (devs[i].dwType != RIM_TYPEHID) continue;
        uint16_t vid = 0, pid = 0;
        std::wstring lowerPath;
        if (!is_hid_gamepad_device(devs[i].hDevice, vid, pid, lowerPath)) continue;

        HidGamepadInfo gp;
        gp.rawHandle   = devs[i].hDevice;
        gp.devicePath  = lowerPath;
        gp.vid         = vid;
        gp.pid         = pid;
        gp.igIndex     = parse_ig_index(lowerPath);
        gp.productName = query_hid_friendly_name(lowerPath, vid, pid);
        if (is_bluetooth_hid_path(lowerPath)) gp.productName += " (Bluetooth)";
        gp.serial      = query_hid_serial(lowerPath);
        list.push_back(std::move(gp));
    }

    // Ordem determinística por VID/PID e caminho. O IG_xx não é usado: ele não corresponde ao índice do XInput.
    std::stable_sort(list.begin(), list.end(), [](const HidGamepadInfo& a, const HidGamepadInfo& b) {
        if (a.vid != b.vid) return a.vid < b.vid;
        if (a.pid != b.pid) return a.pid < b.pid;
        return a.devicePath < b.devicePath;
    });
    return list;
}

bool DeviceManager::is_bluetooth_hid_path(const std::wstring& lowerPath) {
    // Bluetooth clássico usa o serviço HID 0x1124 e o Bluetooth LE o HID-over-GATT 0x1812:
    //   ex.: hid#{00001124-0000-1000-8000-00805f9b34fb}_vid&0002054c_pid&09cc#... (controle de PS4 por Bluetooth)
    return lowerPath.find(L"{00001124-0000-1000-8000-00805f9b34fb}") != std::wstring::npos ||
           lowerPath.find(L"{00001812-0000-1000-8000-00805f9b34fb}") != std::wstring::npos ||
           lowerPath.find(L"bthenum") != std::wstring::npos || lowerPath.find(L"bthledevice") != std::wstring::npos;
}

std::wstring DeviceManager::query_hid_serial(const std::wstring& devicePath) {
    static HMODULE hidMod = LoadLibraryW(L"hid.dll");
    static auto fnSerial = hidMod ? reinterpret_cast<HidD_GetSerialNumberStringFn>(
        reinterpret_cast<void*>(GetProcAddress(hidMod, "HidD_GetSerialNumberString"))) : nullptr;
    if (!fnSerial || devicePath.empty()) return {};
    HANDLE h = CreateFileW(devicePath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    wchar_t buf[128]{};
    std::wstring out;
    if (fnSerial(h, buf, sizeof(buf) - sizeof(wchar_t))) {
        out = buf;
        while (!out.empty() && (out.back() == L' ' || out.back() == L'\0')) out.pop_back();
    }
    CloseHandle(h);
    return out;
}

uint64_t DeviceManager::raw_device_list_signature() {
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0) return 0;
    std::vector<RAWINPUTDEVICELIST> devs(count);
    if (count > 0 && GetRawInputDeviceList(devs.data(), &count, sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1)) {
        return 0;
    }
    // FNV-1a sobre os handles (os handles mudam quando um dispositivo reconecta)
    uint64_t h = 1469598103934665603ULL ^ count;
    for (UINT i = 0; i < count; ++i) {
        const uint64_t v = reinterpret_cast<uintptr_t>(devs[i].hDevice) ^ (static_cast<uint64_t>(devs[i].dwType) << 56);
        for (int b = 0; b < 8; ++b) {
            h ^= (v >> (b * 8)) & 0xFFu;
            h *= 1099511628211ULL;
        }
    }
    return h;
}

bool DeviceManager::register_host_raw_input(HWND hostHwnd) {
    if (!hostHwnd) return false;
    // Sem RIDEV_INPUTSINK: só recebe os controles com o SplitForge em primeiro plano (onde fica o "Detectar").
    // Em segundo plano, com os jogos rodando, cada leitura de controle (250 a 1000 por segundo) acordava a interface.
    RAWINPUTDEVICE rids[2]{};
    rids[0].usUsagePage = 0x01;
    rids[0].usUsage     = 0x05;  // Gamepad
    rids[0].dwFlags     = 0;
    rids[0].hwndTarget  = hostHwnd;

    rids[1].usUsagePage = 0x01;
    rids[1].usUsage     = 0x04;  // Joystick
    rids[1].dwFlags     = 0;
    rids[1].hwndTarget  = hostHwnd;

    return RegisterRawInputDevices(rids, 2, sizeof(RAWINPUTDEVICE)) != FALSE;
}

std::wstring DeviceManager::extract_hid_gamepad_path_from_wm_input(LPARAM lParam) {
    RAWINPUTHEADER hdr{};
    UINT sz = sizeof(hdr);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_HEADER, &hdr, &sz, sizeof(RAWINPUTHEADER)) != sizeof(hdr)) {
        return {};
    }
    if (hdr.dwType != RIM_TYPEHID || !hdr.hDevice) return {};

    uint16_t vid = 0, pid = 0;
    std::wstring lowerPath;
    if (!is_hid_gamepad_device(hdr.hDevice, vid, pid, lowerPath)) return {};
    return lowerPath;
}

std::vector<AudioOutputDevice> DeviceManager::enumerate_audio_outputs() const {
    std::vector<AudioOutputDevice> devices;
    devices.push_back(AudioOutputDevice{L"", "System Default (Windows)", true});

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool didInit = SUCCEEDED(coHr);

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(
        kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
        kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) {
        if (didInit) CoUninitialize();
        return devices;
    }

    std::wstring defaultId;
    IMMDevice* defDev = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &defDev)) && defDev) {
        LPWSTR idStr = nullptr;
        if (SUCCEEDED(defDev->GetId(&idStr)) && idStr) {
            defaultId = idStr;
            CoTaskMemFree(idStr);
        }
        defDev->Release();
    }

    IMMDeviceCollection* collection = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) && collection) {
        UINT count = 0;
        if (SUCCEEDED(collection->GetCount(&count))) {
            for (UINT i = 0; i < count; ++i) {
                IMMDevice* dev = nullptr;
                if (FAILED(collection->Item(i, &dev)) || !dev) continue;

                AudioOutputDevice item;
                LPWSTR idStr = nullptr;
                if (SUCCEEDED(dev->GetId(&idStr)) && idStr) {
                    item.endpointId = idStr;
                    item.isDefault  = (!defaultId.empty() && defaultId == item.endpointId);
                    CoTaskMemFree(idStr);
                }

                IPropertyStore* props = nullptr;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
                    PROPVARIANT var{};
                    PropVariantInit(&var);
                    if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &var)) &&
                        var.vt == VT_LPWSTR && var.pwszVal) {
                        item.friendlyName = wide_to_utf8(var.pwszVal);
                        if (item.isDefault) item.friendlyName += " [Default]";
                    }
                    PropVariantClear(&var);
                    props->Release();
                }

                if (item.friendlyName.empty()) {
                    item.friendlyName = "Audio Device #" + std::to_string(i + 1);
                }
                if (!item.endpointId.empty()) {
                    devices.push_back(std::move(item));
                }
                dev->Release();
            }
        }
        collection->Release();
    }

    enumerator->Release();
    if (didInit) CoUninitialize();
    return devices;
}

}  // namespace sf
