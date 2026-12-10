#include "SonyHidWin32.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#endif

namespace ps2_stubs
{
    namespace
    {
        constexpr uint16_t kPs2BtnSelect = 1u << 0;
        constexpr uint16_t kPs2BtnL3 = 1u << 1;
        constexpr uint16_t kPs2BtnR3 = 1u << 2;
        constexpr uint16_t kPs2BtnStart = 1u << 3;
        constexpr uint16_t kPs2BtnUp = 1u << 4;
        constexpr uint16_t kPs2BtnRight = 1u << 5;
        constexpr uint16_t kPs2BtnDown = 1u << 6;
        constexpr uint16_t kPs2BtnLeft = 1u << 7;
        constexpr uint16_t kPs2BtnL2 = 1u << 8;
        constexpr uint16_t kPs2BtnR2 = 1u << 9;
        constexpr uint16_t kPs2BtnL1 = 1u << 10;
        constexpr uint16_t kPs2BtnR1 = 1u << 11;
        constexpr uint16_t kPs2BtnTriangle = 1u << 12;
        constexpr uint16_t kPs2BtnCircle = 1u << 13;
        constexpr uint16_t kPs2BtnCross = 1u << 14;
        constexpr uint16_t kPs2BtnSquare = 1u << 15;

        constexpr uint8_t kTriggerDigitalThreshold = 64u;

        void decodeSonyCommonFields(uint8_t lx,
                                    uint8_t ly,
                                    uint8_t rx,
                                    uint8_t ry,
                                    uint8_t b0,
                                    uint8_t b1,
                                    uint8_t b2,
                                    uint8_t l2Analog,
                                    uint8_t r2Analog,
                                    SonyHidParsedState &outState) noexcept
        {
            uint16_t buttons = 0xFFFFu;
            auto press = [&buttons](uint16_t mask, bool down) noexcept
            {
                if (down)
                {
                    buttons = static_cast<uint16_t>(buttons & ~mask);
                }
            };

            const uint8_t hat = static_cast<uint8_t>(b0 & 0x0Fu);
            switch (hat)
            {
            case 0u:
                press(kPs2BtnUp, true);
                break;
            case 1u:
                press(kPs2BtnUp, true);
                press(kPs2BtnRight, true);
                break;
            case 2u:
                press(kPs2BtnRight, true);
                break;
            case 3u:
                press(kPs2BtnDown, true);
                press(kPs2BtnRight, true);
                break;
            case 4u:
                press(kPs2BtnDown, true);
                break;
            case 5u:
                press(kPs2BtnDown, true);
                press(kPs2BtnLeft, true);
                break;
            case 6u:
                press(kPs2BtnLeft, true);
                break;
            case 7u:
                press(kPs2BtnUp, true);
                press(kPs2BtnLeft, true);
                break;
            default:
                break;
            }

            press(kPs2BtnSquare, (b0 & 0x10u) != 0u);
            press(kPs2BtnCross, (b0 & 0x20u) != 0u);
            press(kPs2BtnCircle, (b0 & 0x40u) != 0u);
            press(kPs2BtnTriangle, (b0 & 0x80u) != 0u);

            press(kPs2BtnL1, (b1 & 0x01u) != 0u);
            press(kPs2BtnR1, (b1 & 0x02u) != 0u);
            press(kPs2BtnL2, ((b1 & 0x04u) != 0u) || (l2Analog >= kTriggerDigitalThreshold));
            press(kPs2BtnR2, ((b1 & 0x08u) != 0u) || (r2Analog >= kTriggerDigitalThreshold));
            press(kPs2BtnSelect, (b1 & 0x10u) != 0u); // Share (DS4) / Create (DualSense)
            press(kPs2BtnStart, (b1 & 0x20u) != 0u);  // Options
            press(kPs2BtnL3, (b1 & 0x40u) != 0u);
            press(kPs2BtnR3, (b1 & 0x80u) != 0u);

            outState.buttons = buttons;
            outState.lx = lx;
            outState.ly = ly;
            outState.rx = rx;
            outState.ry = ry;
            outState.l2Pressure = l2Analog;
            outState.r2Pressure = r2Analog;
            outState.psButton = (b2 & 0x01u) != 0u;
            outState.touchpadClick = (b2 & 0x02u) != 0u;
        }

        const std::array<uint32_t, 256> &ieeeCrc32Table() noexcept
        {
            static const std::array<uint32_t, 256> kTable = []() noexcept
            {
                std::array<uint32_t, 256> table{};
                for (uint32_t i = 0u; i < 256u; ++i)
                {
                    uint32_t c = i;
                    for (int bit = 0; bit < 8; ++bit)
                    {
                        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
                    }
                    table[i] = c;
                }
                return table;
            }();
            return kTable;
        }

        void writeLe32(uint8_t *dst, uint32_t val) noexcept
        {
            dst[0] = static_cast<uint8_t>(val & 0xFFu);
            dst[1] = static_cast<uint8_t>((val >> 8u) & 0xFFu);
            dst[2] = static_cast<uint8_t>((val >> 16u) & 0xFFu);
            dst[3] = static_cast<uint8_t>((val >> 24u) & 0xFFu);
        }
    } // namespace

    SonyControllerModel classifySonyProductId(uint16_t vendorId, uint16_t productId) noexcept
    {
        if (vendorId != kSonyVendorId)
        {
            return SonyControllerModel::None;
        }
        switch (productId)
        {
        case kSonyPidDualShock4V1:
        case kSonyPidDualShock4V2:
        case kSonyPidDualShock4Adapter:
            return SonyControllerModel::DualShock4;
        case kSonyPidDualSense:
            return SonyControllerModel::DualSense;
        case kSonyPidDualSenseEdge:
            return SonyControllerModel::DualSenseEdge;
        default:
            return SonyControllerModel::None;
        }
    }

    SonyHidTransport detectSonyHidTransport(uint16_t productId, uint16_t inputReportByteLength) noexcept
    {
        if (productId == kSonyPidDualShock4Adapter)
        {
            return (inputReportByteLength >= 64u) ? SonyHidTransport::USB : SonyHidTransport::None;
        }
        if (inputReportByteLength == 64u)
        {
            return SonyHidTransport::USB;
        }
        if (inputReportByteLength > 64u)
        {
            return SonyHidTransport::Bluetooth;
        }
        return SonyHidTransport::None;
    }

    const char *sonyControllerDefaultName(SonyControllerModel model) noexcept
    {
        switch (model)
        {
        case SonyControllerModel::DualShock4:
            return "DualShock 4";
        case SonyControllerModel::DualSense:
            return "DualSense";
        case SonyControllerModel::DualSenseEdge:
            return "DualSense Edge";
        default:
            return "Unknown";
        }
    }

    SonyLightbarColor sonyDefaultRestingLightbar(SonyControllerModel model) noexcept
    {
        switch (model)
        {
        case SonyControllerModel::DualShock4:
            return SonyLightbarColor{0x00u, 0x24u, 0x80u};
        case SonyControllerModel::DualSense:
        case SonyControllerModel::DualSenseEdge:
            return SonyLightbarColor{0x00u, 0x20u, 0x70u};
        default:
            return SonyLightbarColor{0x00u, 0x00u, 0x00u};
        }
    }

    SonyLightbarColor evaluateSonyLightbarPulse(SonyLightbarColor restingColor,
                                                SonyLightbarColor pulseColor,
                                                int64_t elapsedMs,
                                                uint32_t durationMs,
                                                bool &outActive) noexcept
    {
        if (durationMs == 0u || elapsedMs >= static_cast<int64_t>(durationMs))
        {
            outActive = false;
            return restingColor;
        }
        outActive = true;
        if (elapsedMs <= 0)
        {
            return pulseColor;
        }
        const int64_t dur = static_cast<int64_t>(durationMs);
        const int64_t holdMs = (dur * 55) / 100;
        if (elapsedMs <= holdMs || holdMs >= dur)
        {
            return pulseColor;
        }
        const int64_t fadeDur = dur - holdMs;
        const int64_t fadeElapsed = elapsedMs - holdMs;
        const float tLinear = std::clamp(
            static_cast<float>(fadeElapsed) / static_cast<float>(fadeDur), 0.0f, 1.0f);
        const float t = tLinear * tLinear * (3.0f - 2.0f * tLinear);
        auto lerpU8 = [t](uint8_t a, uint8_t b) noexcept -> uint8_t
        {
            const float v = static_cast<float>(a) + (static_cast<float>(b) - static_cast<float>(a)) * t;
            return static_cast<uint8_t>(std::clamp(static_cast<int>(v + 0.5f), 0, 255));
        };
        return SonyLightbarColor{
            lerpU8(pulseColor.r, restingColor.r),
            lerpU8(pulseColor.g, restingColor.g),
            lerpU8(pulseColor.b, restingColor.b),
        };
    }

    bool isSonyHidFatalDisconnectError(uint32_t win32Error) noexcept
    {
        switch (win32Error)
        {
        case 2u:    // ERROR_FILE_NOT_FOUND
        case 5u:    // ERROR_ACCESS_DENIED (revoked handle)
        case 6u:    // ERROR_INVALID_HANDLE
        case 21u:   // ERROR_NOT_READY
        case 22u:   // ERROR_BAD_COMMAND
        case 31u:   // ERROR_GEN_FAILURE
        case 433u:  // ERROR_NO_SUCH_DEVICE
        case 995u:  // ERROR_OPERATION_ABORTED
        case 1167u: // ERROR_DEVICE_NOT_CONNECTED
            return true;
        default:
            return false;
        }
    }

    void resetSonyHidDeviceSnapshot(SonyHidDeviceSnapshot &snapshot) noexcept
    {
        snapshot.connected = false;
        snapshot.model = SonyControllerModel::None;
        snapshot.transport = SonyHidTransport::None;
        snapshot.productId = 0u;
        snapshot.name.clear();
        snapshot.state = SonyHidParsedState{};
    }

    uint32_t computeSonyBtOutputCrc32(const uint8_t *data, size_t len) noexcept
    {
        const auto &table = ieeeCrc32Table();
        uint32_t crc = 0xFFFFFFFFu;
        // Sony BT HID OUTPUT report CRC-32 is seeded with the virtual 0xA2 BT transaction header byte.
        crc = table[(crc ^ 0xA2u) & 0xFFu] ^ (crc >> 8u);
        if (data != nullptr)
        {
            for (size_t i = 0u; i < len; ++i)
            {
                crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        return ~crc;
    }

    bool parseSonyInputReport(SonyControllerModel model,
                              SonyHidTransport transport,
                              const uint8_t *report,
                              size_t len,
                              SonyHidParsedState &outState) noexcept
    {
        if (!report || len == 0u || model == SonyControllerModel::None || transport == SonyHidTransport::None)
        {
            return false;
        }

        const uint8_t reportId = report[0];
        if (model == SonyControllerModel::DualShock4)
        {
            if (reportId == 0x01u)
            {
                // DS4 USB (o=0) and DS4 BT unenhanced fallback (o=0)
                if (len < 10u)
                {
                    return false;
                }
                decodeSonyCommonFields(report[1], report[2], report[3], report[4],
                                       report[5], report[6], report[7],
                                       report[8], report[9], outState);
                return true;
            }
            if (reportId == 0x11u)
            {
                // DS4 BT enhanced (o=2)
                if (len < 12u)
                {
                    return false;
                }
                constexpr size_t o = 2u;
                decodeSonyCommonFields(report[1u + o], report[2u + o], report[3u + o], report[4u + o],
                                       report[5u + o], report[6u + o], report[7u + o],
                                       report[8u + o], report[9u + o], outState);
                return true;
            }
            return false;
        }

        // DualSense and DualSense Edge share identical HID input report formats.
        if (model == SonyControllerModel::DualSense || model == SonyControllerModel::DualSenseEdge)
        {
            if (reportId == 0x01u && transport == SonyHidTransport::USB)
            {
                // DualSense / Edge USB (o=0): lx, ly, rx, ry, l2, r2, seq, b0, b1, b2
                if (len < 11u)
                {
                    return false;
                }
                decodeSonyCommonFields(report[1], report[2], report[3], report[4],
                                       report[8], report[9], report[10],
                                       report[5], report[6], outState);
                return true;
            }
            if (reportId == 0x31u)
            {
                // DualSense / Edge BT enhanced (o=1): bt_hdr at [1], then USB payload starting at [2]
                if (len < 12u)
                {
                    return false;
                }
                constexpr size_t o = 1u;
                decodeSonyCommonFields(report[1u + o], report[2u + o], report[3u + o], report[4u + o],
                                       report[8u + o], report[9u + o], report[10u + o],
                                       report[5u + o], report[6u + o], outState);
                return true;
            }
            if (reportId == 0x01u && transport == SonyHidTransport::Bluetooth)
            {
                // DualSense / Edge BT unenhanced fallback (0x01): DS4-compatible 10-byte HID layout
                if (len < 10u)
                {
                    return false;
                }
                decodeSonyCommonFields(report[1], report[2], report[3], report[4],
                                       report[5], report[6], report[7],
                                       report[8], report[9], outState);
                return true;
            }
            return false;
        }

        return false;
    }

    size_t buildSonyOutputReport(SonyControllerModel model,
                                 SonyHidTransport transport,
                                 const SonyOutputReportParams &params,
                                 uint8_t *outBuf,
                                 size_t outCapacity) noexcept
    {
        if (!outBuf || model == SonyControllerModel::None || transport == SonyHidTransport::None)
        {
            return 0u;
        }

        if (model == SonyControllerModel::DualShock4)
        {
            const uint8_t validFlag0 = static_cast<uint8_t>(0x01u | (params.updateLightbar ? 0x02u : 0x00u));
            if (transport == SonyHidTransport::USB)
            {
                if (outCapacity < kSonyDs4UsbRumbleBytes)
                {
                    return 0u;
                }
                std::memset(outBuf, 0, kSonyDs4UsbRumbleBytes);
                outBuf[0] = 0x05u;             // Report ID
                outBuf[1] = validFlag0;        // valid_flag0: motor rumble (+ optional lightbar RGB)
                outBuf[4] = params.smallMotor; // motor_right (high-frequency)
                outBuf[5] = params.largeMotor; // motor_left (low-frequency)
                if (params.updateLightbar)
                {
                    outBuf[6] = params.lightbar.r;
                    outBuf[7] = params.lightbar.g;
                    outBuf[8] = params.lightbar.b;
                }
                return kSonyDs4UsbRumbleBytes;
            }
            if (transport == SonyHidTransport::Bluetooth)
            {
                if (outCapacity < kSonyDs4BtRumbleBytes)
                {
                    return 0u;
                }
                std::memset(outBuf, 0, kSonyDs4BtRumbleBytes);
                outBuf[0] = 0x11u;             // Report ID
                outBuf[1] = 0xC0u;             // HID + CRC-32 enabled
                outBuf[2] = 0x00u;             // audio control
                outBuf[3] = validFlag0;        // valid_flag0: motor rumble (+ optional lightbar RGB)
                outBuf[6] = params.smallMotor; // motor_right (high-frequency)
                outBuf[7] = params.largeMotor; // motor_left (low-frequency)
                if (params.updateLightbar)
                {
                    outBuf[8] = params.lightbar.r;
                    outBuf[9] = params.lightbar.g;
                    outBuf[10] = params.lightbar.b;
                }
                const uint32_t crc = computeSonyBtOutputCrc32(outBuf, 74u);
                writeLe32(outBuf + 74u, crc);
                return kSonyDs4BtRumbleBytes;
            }
            return 0u;
        }

        if (model == SonyControllerModel::DualSense || model == SonyControllerModel::DualSenseEdge)
        {
            const uint8_t validFlag1 = static_cast<uint8_t>(
                (params.updateLightbar ? 0x04u : 0x00u) |
                (params.updatePlayerLeds ? 0x10u : 0x00u));
            const uint8_t validFlag2 = params.resetDualSenseLightbarSetup ? 0x02u : 0x00u;
            const uint8_t lightbarSetup = params.resetDualSenseLightbarSetup ? 0x02u : 0x00u;

            if (transport == SonyHidTransport::USB)
            {
                if (outCapacity < kSonyDualSenseUsbRumbleBytes)
                {
                    return 0u;
                }
                std::memset(outBuf, 0, kSonyDualSenseUsbRumbleBytes);
                outBuf[0] = 0x02u;             // Report ID
                outBuf[1] = 0x03u;             // COMPATIBLE_VIBRATION | HAPTICS_SELECT
                outBuf[2] = validFlag1;        // valid_flag1 (lightbar + player indicator enables)
                outBuf[3] = params.smallMotor; // motor_right (high-frequency)
                outBuf[4] = params.largeMotor; // motor_left (low-frequency)
                outBuf[39] = validFlag2;       // valid_flag2 (LIGHTBAR_SETUP_CONTROL_ENABLE)
                outBuf[42] = lightbarSetup;    // lightbar_setup (LIGHT_OUT)
                if (params.updatePlayerLeds)
                {
                    outBuf[43] = 0x01u; // led_brightness: medium/subtle
                    outBuf[44] = static_cast<uint8_t>(params.playerLeds & 0x3Fu);
                }
                if (params.updateLightbar)
                {
                    outBuf[45] = params.lightbar.r;
                    outBuf[46] = params.lightbar.g;
                    outBuf[47] = params.lightbar.b;
                }
                return kSonyDualSenseUsbRumbleBytes;
            }
            if (transport == SonyHidTransport::Bluetooth)
            {
                if (outCapacity < kSonyDualSenseBtRumbleBytes)
                {
                    return 0u;
                }
                std::memset(outBuf, 0, kSonyDualSenseBtRumbleBytes);
                outBuf[0] = 0x31u;                                                  // Report ID
                outBuf[1] = static_cast<uint8_t>((params.btSequence4Bit & 0x0Fu) << 4u); // 4-bit rolling sequence
                outBuf[2] = 0x10u;                                                  // DS_OUTPUT_TAG
                outBuf[3] = 0x03u;                                                  // COMPATIBLE_VIBRATION | HAPTICS_SELECT
                outBuf[4] = validFlag1;                                             // valid_flag1
                outBuf[5] = params.smallMotor;                                      // motor_right (high-frequency)
                outBuf[6] = params.largeMotor;                                      // motor_left (low-frequency)
                outBuf[41] = validFlag2;                                            // valid_flag2
                outBuf[44] = lightbarSetup;                                         // lightbar_setup
                if (params.updatePlayerLeds)
                {
                    outBuf[45] = 0x01u; // led_brightness: medium/subtle
                    outBuf[46] = static_cast<uint8_t>(params.playerLeds & 0x3Fu);
                }
                if (params.updateLightbar)
                {
                    outBuf[47] = params.lightbar.r;
                    outBuf[48] = params.lightbar.g;
                    outBuf[49] = params.lightbar.b;
                }
                const uint32_t crc = computeSonyBtOutputCrc32(outBuf, 74u);
                writeLe32(outBuf + 74u, crc);
                return kSonyDualSenseBtRumbleBytes;
            }
            return 0u;
        }

        return 0u;
    }

    size_t buildSonyRumbleReport(SonyControllerModel model,
                                 SonyHidTransport transport,
                                 uint8_t smallMotor,
                                 uint8_t largeMotor,
                                 uint8_t btSequence4Bit,
                                 uint8_t *outBuf,
                                 size_t outCapacity) noexcept
    {
        SonyOutputReportParams params{};
        params.smallMotor = smallMotor;
        params.largeMotor = largeMotor;
        params.btSequence4Bit = btSequence4Bit;
        return buildSonyOutputReport(model, transport, params, outBuf, outCapacity);
    }

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    namespace
    {
        // Minimal ABI-exact Win32 SetupAPI & HID structs (zero external WDK/SDK lib dependency).
#if defined(_WIN64)
#pragma pack(push, 8)
#else
#pragma pack(push, 1)
#endif
        struct SpDeviceInterfaceDataCompat
        {
            DWORD cbSize;
            GUID InterfaceClassGuid;
            DWORD Flags;
            ULONG_PTR Reserved;
        };

        struct SpDeviceInterfaceDetailDataWCompat
        {
            DWORD cbSize;
            WCHAR DevicePath[1];
        };
#pragma pack(pop)

#if defined(_WIN64)
        static_assert(sizeof(SpDeviceInterfaceDataCompat) == 32u, "SP_DEVICE_INTERFACE_DATA x64 size mismatch");
        static_assert(sizeof(SpDeviceInterfaceDetailDataWCompat) == 8u, "SP_DEVICE_INTERFACE_DETAIL_DATA_W x64 size mismatch");
#else
        static_assert(sizeof(SpDeviceInterfaceDataCompat) == 28u, "SP_DEVICE_INTERFACE_DATA x86 size mismatch");
        static_assert(sizeof(SpDeviceInterfaceDetailDataWCompat) == 6u, "SP_DEVICE_INTERFACE_DETAIL_DATA_W x86 size mismatch");
#endif

        struct HiddAttributesCompat
        {
            ULONG Size;
            USHORT VendorID;
            USHORT ProductID;
            USHORT VersionNumber;
        };
        static_assert(sizeof(HiddAttributesCompat) == 12u, "HIDD_ATTRIBUTES size mismatch");

        struct HidpCapsCompat
        {
            USHORT Usage;
            USHORT UsagePage;
            USHORT InputReportByteLength;
            USHORT OutputReportByteLength;
            USHORT FeatureReportByteLength;
            USHORT Reserved[17];
            USHORT NumberLinkCollectionNodes;
            USHORT NumberInputButtonCaps;
            USHORT NumberInputValueCaps;
            USHORT NumberInputDataIndices;
            USHORT NumberOutputButtonCaps;
            USHORT NumberOutputValueCaps;
            USHORT NumberOutputDataIndices;
            USHORT NumberFeatureButtonCaps;
            USHORT NumberFeatureValueCaps;
            USHORT NumberFeatureDataIndices;
        };
        static_assert(sizeof(HidpCapsCompat) == 64u, "HIDP_CAPS size mismatch");

        constexpr DWORD kDigcfPresent = 0x00000002u;
        constexpr DWORD kDigcfDeviceInterface = 0x00000010u;
        constexpr LONG kHidpStatusSuccess = 0x00110000L;

        using PfnHidD_GetHidGuid = void(__stdcall *)(GUID *);
        using PfnHidD_GetAttributes = BOOLEAN(__stdcall *)(HANDLE, HiddAttributesCompat *);
        using PfnHidD_GetPreparsedData = BOOLEAN(__stdcall *)(HANDLE, void **);
        using PfnHidD_FreePreparsedData = BOOLEAN(__stdcall *)(void *);
        using PfnHidP_GetCaps = LONG(__stdcall *)(void *, HidpCapsCompat *);
        using PfnHidD_GetFeature = BOOLEAN(__stdcall *)(HANDLE, PVOID, ULONG);
        using PfnHidD_GetProductString = BOOLEAN(__stdcall *)(HANDLE, PVOID, ULONG);

        using PfnSetupDiGetClassDevsW = HANDLE(__stdcall *)(const GUID *, PCWSTR, HWND, DWORD);
        using PfnSetupDiEnumDeviceInterfaces = BOOL(__stdcall *)(HANDLE, void *, const GUID *, DWORD, SpDeviceInterfaceDataCompat *);
        using PfnSetupDiGetDeviceInterfaceDetailW = BOOL(__stdcall *)(HANDLE, SpDeviceInterfaceDataCompat *, SpDeviceInterfaceDetailDataWCompat *, DWORD, DWORD *, void *);
        using PfnSetupDiDestroyDeviceInfoList = BOOL(__stdcall *)(HANDLE);

        struct Win32HidApi
        {
            bool loaded = false;
            PfnHidD_GetHidGuid getHidGuid = nullptr;
            PfnHidD_GetAttributes getAttributes = nullptr;
            PfnHidD_GetPreparsedData getPreparsedData = nullptr;
            PfnHidD_FreePreparsedData freePreparsedData = nullptr;
            PfnHidP_GetCaps getCaps = nullptr;
            PfnHidD_GetFeature getFeature = nullptr;
            PfnHidD_GetProductString getProductString = nullptr;

            PfnSetupDiGetClassDevsW getClassDevsW = nullptr;
            PfnSetupDiEnumDeviceInterfaces enumDeviceInterfaces = nullptr;
            PfnSetupDiGetDeviceInterfaceDetailW getDeviceInterfaceDetailW = nullptr;
            PfnSetupDiDestroyDeviceInfoList destroyDeviceInfoList = nullptr;

            bool ensureLoaded()
            {
                if (loaded)
                {
                    return getHidGuid != nullptr && getClassDevsW != nullptr;
                }
                loaded = true;

                HMODULE hidMod = LoadLibraryA("hid.dll");
                HMODULE setupMod = LoadLibraryA("setupapi.dll");
                if (!hidMod || !setupMod)
                {
                    return false;
                }

                getHidGuid = reinterpret_cast<PfnHidD_GetHidGuid>(GetProcAddress(hidMod, "HidD_GetHidGuid"));
                getAttributes = reinterpret_cast<PfnHidD_GetAttributes>(GetProcAddress(hidMod, "HidD_GetAttributes"));
                getPreparsedData = reinterpret_cast<PfnHidD_GetPreparsedData>(GetProcAddress(hidMod, "HidD_GetPreparsedData"));
                freePreparsedData = reinterpret_cast<PfnHidD_FreePreparsedData>(GetProcAddress(hidMod, "HidD_FreePreparsedData"));
                getCaps = reinterpret_cast<PfnHidP_GetCaps>(GetProcAddress(hidMod, "HidP_GetCaps"));
                getFeature = reinterpret_cast<PfnHidD_GetFeature>(GetProcAddress(hidMod, "HidD_GetFeature"));
                getProductString = reinterpret_cast<PfnHidD_GetProductString>(GetProcAddress(hidMod, "HidD_GetProductString"));

                getClassDevsW = reinterpret_cast<PfnSetupDiGetClassDevsW>(GetProcAddress(setupMod, "SetupDiGetClassDevsW"));
                enumDeviceInterfaces = reinterpret_cast<PfnSetupDiEnumDeviceInterfaces>(GetProcAddress(setupMod, "SetupDiEnumDeviceInterfaces"));
                getDeviceInterfaceDetailW = reinterpret_cast<PfnSetupDiGetDeviceInterfaceDetailW>(GetProcAddress(setupMod, "SetupDiGetDeviceInterfaceDetailW"));
                destroyDeviceInfoList = reinterpret_cast<PfnSetupDiDestroyDeviceInfoList>(GetProcAddress(setupMod, "SetupDiDestroyDeviceInfoList"));

                const bool ok = getHidGuid && getAttributes && getPreparsedData &&
                                freePreparsedData && getCaps && getFeature &&
                                getClassDevsW && enumDeviceInterfaces &&
                                getDeviceInterfaceDetailW && destroyDeviceInfoList;
                if (!ok)
                {
                    getHidGuid = nullptr;
                    getClassDevsW = nullptr;
                }
                return ok;
            }
        };

        int64_t steadyNowMs() noexcept
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        std::wstring normalizeWidePath(const std::wstring &path)
        {
            std::wstring out = path;
            for (wchar_t &ch : out)
            {
                if (ch >= L'A' && ch <= L'Z')
                {
                    ch = static_cast<wchar_t>(ch - L'A' + L'a');
                }
            }
            return out;
        }

        std::string wideToTrimmedUtf8(const wchar_t *wstr, size_t maxChars)
        {
            if (!wstr || maxChars == 0u)
            {
                return {};
            }
            size_t len = 0u;
            while (len < maxChars && wstr[len] != L'\0')
            {
                ++len;
            }
            if (len == 0u)
            {
                return {};
            }
            const int utf8Len = WideCharToMultiByte(CP_UTF8, 0u, wstr, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
            if (utf8Len <= 0)
            {
                return {};
            }
            std::string out(static_cast<size_t>(utf8Len), '\0');
            WideCharToMultiByte(CP_UTF8, 0u, wstr, static_cast<int>(len), out.data(), utf8Len, nullptr, nullptr);
            while (!out.empty() && (out.back() == ' ' || out.back() == '\t' || out.back() == '\r' || out.back() == '\n'))
            {
                out.pop_back();
            }
            size_t start = 0u;
            while (start < out.size() && (out[start] == ' ' || out[start] == '\t'))
            {
                ++start;
            }
            return (start > 0u) ? out.substr(start) : out;
        }

        struct DeviceSlot
        {
            bool open = false;
            bool writable = false;
            std::wstring normalizedPath;
            HANDLE handle = INVALID_HANDLE_VALUE;
            SonyControllerModel model = SonyControllerModel::None;
            SonyHidTransport transport = SonyHidTransport::None;
            uint16_t productId = 0u;
            std::string name;
            uint16_t inputReportLen = 0u;
            uint16_t outputReportLen = 0u;
            OVERLAPPED readOv{};
            HANDLE readEvent = nullptr;
            bool readPending = false;
            std::vector<uint8_t> readBuf;
            OVERLAPPED writeOv{};
            HANDLE writeEvent = nullptr;
            uint8_t btSeq = 0u;
            uint8_t sentSmall = 0u;
            uint8_t sentLarge = 0u;
            bool hasSentRumble = false;
            int64_t lastRumbleSentMs = 0;
            bool needsDualSenseSetup = false;
            bool needsInitialLightbar = false;
            bool hasSentLightbar = false;
            bool wasPulseActive = false;
            SonyLightbarColor sentLightbar{};
            int64_t lastLightbarSentMs = 0;
            uint64_t appliedPulseGen = 0u;
            uint32_t consecutiveWriteTimeouts = 0u;
        };

        struct RumbleCommand
        {
            uint8_t smallMotor = 0u;
            uint8_t largeMotor = 0u;
            bool dirty = false;
            bool forceZero = false;
        };

        struct LightbarPulseState
        {
            bool active = false;
            SonyLightbarColor color{};
            int64_t startMs = 0;
            uint32_t durationMs = 0u;
            uint64_t generation = 0u;
        };

        class SonyHidManager
        {
        public:
            SonyHidManager() = default;

            ~SonyHidManager()
            {
                shutdown();
            }

            void start()
            {
                std::lock_guard<std::mutex> lock(m_lifecycleMutex);
                if (m_running)
                {
                    return;
                }
                if (!m_api.ensureLoaded())
                {
                    return;
                }
                m_stopRequested.store(false, std::memory_order_release);
                m_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (!m_wakeEvent)
                {
                    return;
                }
                m_running = true;
                m_runningAtomic.store(true, std::memory_order_release);
                m_thread = std::thread(&SonyHidManager::threadMain, this, m_wakeEvent);
            }

            void shutdown()
            {
                std::thread toJoin;
                HANDLE eventToClose = nullptr;
                {
                    std::lock_guard<std::mutex> lock(m_lifecycleMutex);
                    if (!m_running)
                    {
                        return;
                    }
                    m_running = false;
                    m_runningAtomic.store(false, std::memory_order_release);
                    m_stopRequested.store(true, std::memory_order_release);
                    if (m_wakeEvent)
                    {
                        SetEvent(m_wakeEvent);
                    }
                    toJoin = std::move(m_thread);
                    eventToClose = m_wakeEvent;
                    m_wakeEvent = nullptr;
                }
                if (toJoin.joinable())
                {
                    toJoin.join();
                }
                if (eventToClose)
                {
                    CloseHandle(eventToClose);
                }
            }

            bool getSnapshot(size_t slot, SonyHidDeviceSnapshot &outSnapshot)
            {
                if (slot >= kSonyHidMaxDevices)
                {
                    resetSonyHidDeviceSnapshot(outSnapshot);
                    return false;
                }
                std::lock_guard<std::mutex> lock(m_stateMutex);
                outSnapshot = m_published[slot];
                return outSnapshot.connected;
            }

            size_t connectedCount()
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                size_t count = 0u;
                for (const SonyHidDeviceSnapshot &s : m_published)
                {
                    if (s.connected)
                    {
                        ++count;
                    }
                }
                return count;
            }

            void setRumble(size_t slot, uint8_t smallMotor, uint8_t largeMotor)
            {
                if (slot >= kSonyHidMaxDevices)
                {
                    return;
                }
                bool wake = false;
                {
                    std::lock_guard<std::mutex> lock(m_rumbleMutex);
                    RumbleCommand &cmd = m_rumbleCmds[slot];
                    if (cmd.smallMotor != smallMotor || cmd.largeMotor != largeMotor)
                    {
                        cmd.smallMotor = smallMotor;
                        cmd.largeMotor = largeMotor;
                        cmd.dirty = true;
                        if (smallMotor == 0u && largeMotor == 0u)
                        {
                            cmd.forceZero = true;
                        }
                        wake = true;
                    }
                }
                if (wake)
                {
                    signalWake();
                }
            }

            void stopAllRumble()
            {
                bool wake = false;
                {
                    std::lock_guard<std::mutex> lock(m_rumbleMutex);
                    for (size_t i = 0u; i < kSonyHidMaxDevices; ++i)
                    {
                        RumbleCommand &cmd = m_rumbleCmds[i];
                        const bool hadNonZero = (cmd.smallMotor != 0u || cmd.largeMotor != 0u || cmd.dirty);
                        cmd.smallMotor = 0u;
                        cmd.largeMotor = 0u;
                        if (hadNonZero || m_slotHadRumble[i].load(std::memory_order_acquire))
                        {
                            cmd.dirty = true;
                            cmd.forceZero = true;
                            wake = true;
                        }
                    }
                }
                if (wake)
                {
                    signalWake();
                }
            }

            void pulseLightbar(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs)
            {
                if (durationMs == 0u || !m_runningAtomic.load(std::memory_order_acquire) || connectedCount() == 0u)
                {
                    return;
                }
                const uint32_t clampedDuration = std::clamp<uint32_t>(durationMs, 1u, 30000u);
                {
                    std::lock_guard<std::mutex> lock(m_rumbleMutex);
                    m_pulse.active = true;
                    m_pulse.color = SonyLightbarColor{r, g, b};
                    m_pulse.startMs = steadyNowMs();
                    m_pulse.durationMs = clampedDuration;
                    ++m_pulse.generation;
                }
                signalWake();
            }

        private:
            static constexpr int64_t kScanIntervalMs = 1200;
            static constexpr int64_t kRumbleMinIntervalMs = 10; // <= 100 Hz
            static constexpr int64_t kLightbarFadeIntervalMs = 33; // ~30 Hz smooth fade
            static constexpr uint32_t kMaxConsecutiveWriteTimeouts = 3u;

            void signalWake()
            {
                std::lock_guard<std::mutex> lock(m_lifecycleMutex);
                if (m_running && m_wakeEvent)
                {
                    SetEvent(m_wakeEvent);
                }
            }

            void publishSlotClear(size_t idx)
            {
                {
                    std::lock_guard<std::mutex> lock(m_stateMutex);
                    resetSonyHidDeviceSnapshot(m_published[idx]);
                }
                m_slotHadRumble[idx].store(false, std::memory_order_release);
            }

            void publishSlotMetadata(size_t idx, const DeviceSlot &slot)
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                SonyHidDeviceSnapshot &pub = m_published[idx];
                pub.connected = true;
                pub.model = slot.model;
                pub.transport = slot.transport;
                pub.productId = slot.productId;
                pub.name = slot.name;
                pub.state = SonyHidParsedState{};
            }

            void publishSlotInput(size_t idx, const SonyHidParsedState &parsed)
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                if (m_published[idx].connected)
                {
                    m_published[idx].state = parsed;
                }
            }

            bool writeOutputPacket(DeviceSlot &slot, const SonyOutputReportParams &params)
            {
                if (!slot.open || !slot.writable || slot.handle == INVALID_HANDLE_VALUE || !slot.writeEvent)
                {
                    return true;
                }

                uint8_t packet[78]{};
                SonyOutputReportParams effParams = params;
                effParams.btSequence4Bit = slot.btSeq;
                const size_t pktLen = buildSonyOutputReport(slot.model,
                                                            slot.transport,
                                                            effParams,
                                                            packet,
                                                            sizeof(packet));
                if (pktLen == 0u)
                {
                    return true;
                }

                if ((slot.model == SonyControllerModel::DualSense || slot.model == SonyControllerModel::DualSenseEdge) &&
                    slot.transport == SonyHidTransport::Bluetooth)
                {
                    slot.btSeq = static_cast<uint8_t>((slot.btSeq + 1u) & 0x0Fu);
                }

                size_t writeLen = pktLen;
                if (slot.outputReportLen > pktLen && slot.outputReportLen <= 512u)
                {
                    writeLen = slot.outputReportLen;
                }

                std::vector<uint8_t> writeBuf(writeLen, 0u);
                std::memcpy(writeBuf.data(), packet, pktLen);

                ResetEvent(slot.writeEvent);
                std::memset(&slot.writeOv, 0, sizeof(slot.writeOv));
                slot.writeOv.hEvent = slot.writeEvent;

                DWORD bytesWritten = 0u;
                const BOOL ok = WriteFile(slot.handle,
                                          writeBuf.data(),
                                          static_cast<DWORD>(writeBuf.size()),
                                          &bytesWritten,
                                          &slot.writeOv);
                if (!ok)
                {
                    const DWORD err = GetLastError();
                    if (err == ERROR_IO_PENDING)
                    {
                        const DWORD waitRes = WaitForSingleObject(slot.writeEvent, 30u);
                        if (waitRes == WAIT_OBJECT_0)
                        {
                            if (!GetOverlappedResult(slot.handle, &slot.writeOv, &bytesWritten, FALSE))
                            {
                                const DWORD ovErr = GetLastError();
                                if (isSonyHidFatalDisconnectError(static_cast<uint32_t>(ovErr)))
                                {
                                    return false;
                                }
                            }
                            else
                            {
                                slot.consecutiveWriteTimeouts = 0u;
                            }
                        }
                        else
                        {
                            CancelIoEx(slot.handle, &slot.writeOv);
                            if (!GetOverlappedResult(slot.handle, &slot.writeOv, &bytesWritten, TRUE))
                            {
                                const DWORD cancelErr = GetLastError();
                                if (cancelErr != ERROR_OPERATION_ABORTED &&
                                    isSonyHidFatalDisconnectError(static_cast<uint32_t>(cancelErr)))
                                {
                                    return false;
                                }
                            }
                            if (waitRes == WAIT_FAILED)
                            {
                                return false;
                            }
                            ++slot.consecutiveWriteTimeouts;
                            if (slot.consecutiveWriteTimeouts >= kMaxConsecutiveWriteTimeouts)
                            {
                                return false;
                            }
                        }
                    }
                    else if (isSonyHidFatalDisconnectError(static_cast<uint32_t>(err)))
                    {
                        return false;
                    }
                }
                else
                {
                    slot.consecutiveWriteTimeouts = 0u;
                }
                return true;
            }

            void closeSlot(size_t idx, bool sendZeroFirst)
            {
                DeviceSlot &slot = m_slots[idx];
                if (!slot.open)
                {
                    return;
                }
                if (sendZeroFirst && slot.writable && (slot.hasSentRumble || slot.sentSmall != 0u || slot.sentLarge != 0u))
                {
                    SonyOutputReportParams zeroParams{};
                    zeroParams.smallMotor = 0u;
                    zeroParams.largeMotor = 0u;
                    (void)writeOutputPacket(slot, zeroParams);
                }
                if (slot.handle != INVALID_HANDLE_VALUE)
                {
                    // Cancel all pending overlapped I/O on this handle before closing to prevent stale completions.
                    CancelIoEx(slot.handle, nullptr);
                    if (slot.readPending)
                    {
                        DWORD ignored = 0u;
                        GetOverlappedResult(slot.handle, &slot.readOv, &ignored, TRUE);
                        slot.readPending = false;
                    }
                    CloseHandle(slot.handle);
                    slot.handle = INVALID_HANDLE_VALUE;
                }
                if (slot.readEvent)
                {
                    CloseHandle(slot.readEvent);
                    slot.readEvent = nullptr;
                }
                if (slot.writeEvent)
                {
                    CloseHandle(slot.writeEvent);
                    slot.writeEvent = nullptr;
                }
                slot = DeviceSlot{};
                {
                    std::lock_guard<std::mutex> lock(m_rumbleMutex);
                    m_rumbleCmds[idx] = RumbleCommand{};
                }
                publishSlotClear(idx);
            }

            bool unlockBluetoothReports(HANDLE handle, SonyControllerModel model, uint16_t featureReportLen)
            {
                if (!m_api.getFeature)
                {
                    return true;
                }
                const uint8_t reportId = (model == SonyControllerModel::DualShock4) ? 0x02u : 0x05u;
                const size_t minSize = (model == SonyControllerModel::DualShock4) ? 37u : 41u;
                const size_t primarySize = std::max<size_t>(minSize, static_cast<size_t>(featureReportLen));

                std::vector<uint8_t> buf(primarySize, 0u);
                buf[0] = reportId;
                if (m_api.getFeature(handle, buf.data(), static_cast<ULONG>(buf.size())))
                {
                    return true;
                }
                DWORD err = GetLastError();
                if (primarySize != minSize)
                {
                    std::vector<uint8_t> fallback(minSize, 0u);
                    fallback[0] = reportId;
                    if (m_api.getFeature(handle, fallback.data(), static_cast<ULONG>(fallback.size())))
                    {
                        return true;
                    }
                    err = GetLastError();
                }
                // Abort opening stale/disconnected handles, but tolerate driver-level unsupported feature quirks.
                return !isSonyHidFatalDisconnectError(static_cast<uint32_t>(err));
            }

            bool armAsyncRead(size_t idx)
            {
                DeviceSlot &slot = m_slots[idx];
                if (!slot.open || slot.handle == INVALID_HANDLE_VALUE || !slot.readEvent || slot.readBuf.empty())
                {
                    return false;
                }

                // Drain up to 16 immediately-available reports per wake so we stay fresh without starving rumble/stop.
                for (int burst = 0; burst < 16; ++burst)
                {
                    ResetEvent(slot.readEvent);
                    std::memset(&slot.readOv, 0, sizeof(slot.readOv));
                    slot.readOv.hEvent = slot.readEvent;

                    DWORD bytesRead = 0u;
                    const BOOL ok = ReadFile(slot.handle,
                                             slot.readBuf.data(),
                                             static_cast<DWORD>(slot.readBuf.size()),
                                             &bytesRead,
                                             &slot.readOv);
                    if (ok)
                    {
                        if (bytesRead > 0u)
                        {
                            SonyHidParsedState parsed{};
                            if (parseSonyInputReport(slot.model, slot.transport, slot.readBuf.data(), bytesRead, parsed))
                            {
                                publishSlotInput(idx, parsed);
                            }
                        }
                        slot.readPending = false;
                        continue;
                    }

                    const DWORD err = GetLastError();
                    if (err == ERROR_IO_PENDING)
                    {
                        slot.readPending = true;
                        return true;
                    }
                    return false;
                }

                // Re-arm once after burst drain if still synchronous
                ResetEvent(slot.readEvent);
                std::memset(&slot.readOv, 0, sizeof(slot.readOv));
                slot.readOv.hEvent = slot.readEvent;
                DWORD bytesRead = 0u;
                const BOOL ok = ReadFile(slot.handle,
                                         slot.readBuf.data(),
                                         static_cast<DWORD>(slot.readBuf.size()),
                                         &bytesRead,
                                         &slot.readOv);
                if (ok)
                {
                    if (bytesRead > 0u)
                    {
                        SonyHidParsedState parsed{};
                        if (parseSonyInputReport(slot.model, slot.transport, slot.readBuf.data(), bytesRead, parsed))
                        {
                            publishSlotInput(idx, parsed);
                        }
                    }
                    // Signal readEvent so next loop drains any remaining packet without starving.
                    slot.readPending = false;
                    return true;
                }
                if (GetLastError() == ERROR_IO_PENDING)
                {
                    slot.readPending = true;
                    return true;
                }
                return false;
            }

            size_t openSlotCount() const noexcept
            {
                size_t count = 0u;
                for (const DeviceSlot &slot : m_slots)
                {
                    if (slot.open)
                    {
                        ++count;
                    }
                }
                return count;
            }

            bool isPathAlreadyOpen(const std::wstring &normalizedPath) const
            {
                for (const DeviceSlot &slot : m_slots)
                {
                    if (slot.open && slot.normalizedPath == normalizedPath)
                    {
                        return true;
                    }
                }
                return false;
            }

            void scanForDevices()
            {
                if (openSlotCount() >= kSonyHidMaxDevices)
                {
                    return;
                }

                GUID hidGuid{};
                m_api.getHidGuid(&hidGuid);

                HANDLE devInfo = m_api.getClassDevsW(&hidGuid, nullptr, nullptr, kDigcfPresent | kDigcfDeviceInterface);
                if (devInfo == INVALID_HANDLE_VALUE)
                {
                    return;
                }

                for (DWORD index = 0u; openSlotCount() < kSonyHidMaxDevices; ++index)
                {
                    SpDeviceInterfaceDataCompat ifaceData{};
                    ifaceData.cbSize = sizeof(SpDeviceInterfaceDataCompat);
                    if (!m_api.enumDeviceInterfaces(devInfo, nullptr, &hidGuid, index, &ifaceData))
                    {
                        break;
                    }

                    DWORD requiredSize = 0u;
                    m_api.getDeviceInterfaceDetailW(devInfo, &ifaceData, nullptr, 0u, &requiredSize, nullptr);
                    if (requiredSize <= sizeof(SpDeviceInterfaceDetailDataWCompat) || requiredSize > 65536u)
                    {
                        continue;
                    }

                    std::vector<uint8_t> detailBuf(requiredSize, 0u);
                    auto *detail = reinterpret_cast<SpDeviceInterfaceDetailDataWCompat *>(detailBuf.data());
                    detail->cbSize = sizeof(SpDeviceInterfaceDetailDataWCompat);
                    if (!m_api.getDeviceInterfaceDetailW(devInfo, &ifaceData, detail, requiredSize, nullptr, nullptr))
                    {
                        continue;
                    }

                    const std::wstring rawPath(detail->DevicePath);
                    const std::wstring normPath = normalizeWidePath(rawPath);
                    if (normPath.empty() || isPathAlreadyOpen(normPath))
                    {
                        continue;
                    }

                    bool writable = true;
                    HANDLE h = CreateFileW(rawPath.c_str(),
                                           GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           nullptr,
                                           OPEN_EXISTING,
                                           FILE_FLAG_OVERLAPPED,
                                           nullptr);
                    if (h == INVALID_HANDLE_VALUE)
                    {
                        writable = false;
                        h = CreateFileW(rawPath.c_str(),
                                        GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_OVERLAPPED,
                                        nullptr);
                        if (h == INVALID_HANDLE_VALUE)
                        {
                            continue;
                        }
                    }

                    HiddAttributesCompat attrs{};
                    attrs.Size = sizeof(HiddAttributesCompat);
                    if (!m_api.getAttributes(h, &attrs))
                    {
                        CloseHandle(h);
                        continue;
                    }

                    const SonyControllerModel model = classifySonyProductId(attrs.VendorID, attrs.ProductID);
                    if (model == SonyControllerModel::None)
                    {
                        CloseHandle(h);
                        continue;
                    }

                    void *preparsed = nullptr;
                    if (!m_api.getPreparsedData(h, &preparsed) || !preparsed)
                    {
                        CloseHandle(h);
                        continue;
                    }

                    HidpCapsCompat caps{};
                    const LONG capsStatus = m_api.getCaps(preparsed, &caps);
                    m_api.freePreparsedData(preparsed);
                    if (capsStatus != kHidpStatusSuccess)
                    {
                        CloseHandle(h);
                        continue;
                    }

                    // Filter to Generic Desktop Gamepad (0x01 / 0x05) or Joystick (0x01 / 0x04),
                    // skipping auxiliary audio/headset/vendor HID collections.
                    if (caps.UsagePage != 0x0001u || (caps.Usage != 0x0005u && caps.Usage != 0x0004u))
                    {
                        CloseHandle(h);
                        continue;
                    }

                    const SonyHidTransport transport = detectSonyHidTransport(attrs.ProductID, caps.InputReportByteLength);
                    if (transport == SonyHidTransport::None)
                    {
                        CloseHandle(h);
                        continue;
                    }

                    if (transport == SonyHidTransport::Bluetooth)
                    {
                        if (!unlockBluetoothReports(h, model, caps.FeatureReportByteLength))
                        {
                            CloseHandle(h);
                            continue;
                        }
                    }

                    std::string productName = sonyControllerDefaultName(model);
                    if (m_api.getProductString)
                    {
                        wchar_t prodBuf[128]{};
                        if (m_api.getProductString(h, prodBuf, static_cast<ULONG>(sizeof(prodBuf))))
                        {
                            const std::string parsedName = wideToTrimmedUtf8(prodBuf, 127u);
                            if (!parsedName.empty())
                            {
                                // Keep canonical model label when Windows reports generic "Wireless Controller".
                                if (parsedName != "Wireless Controller")
                                {
                                    productName = parsedName;
                                }
                            }
                        }
                    }

                    size_t freeIdx = kSonyHidMaxDevices;
                    for (size_t s = 0u; s < kSonyHidMaxDevices; ++s)
                    {
                        if (!m_slots[s].open)
                        {
                            freeIdx = s;
                            break;
                        }
                    }
                    if (freeIdx >= kSonyHidMaxDevices)
                    {
                        CloseHandle(h);
                        break;
                    }

                    HANDLE readEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    HANDLE writeEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    if (!readEvt || !writeEvt)
                    {
                        if (readEvt)
                            CloseHandle(readEvt);
                        if (writeEvt)
                            CloseHandle(writeEvt);
                        CloseHandle(h);
                        continue;
                    }

                    DeviceSlot &slot = m_slots[freeIdx];
                    slot = DeviceSlot{};
                    slot.open = true;
                    slot.writable = writable;
                    slot.normalizedPath = normPath;
                    slot.handle = h;
                    slot.model = model;
                    slot.transport = transport;
                    slot.productId = attrs.ProductID;
                    slot.name = productName;
                    slot.inputReportLen = caps.InputReportByteLength;
                    slot.outputReportLen = caps.OutputReportByteLength;
                    slot.readEvent = readEvt;
                    slot.writeEvent = writeEvt;
                    slot.readBuf.resize(std::max<size_t>(static_cast<size_t>(caps.InputReportByteLength), 64u), 0u);
                    slot.needsDualSenseSetup = writable &&
                                               (model == SonyControllerModel::DualSense ||
                                                model == SonyControllerModel::DualSenseEdge);
                    slot.needsInitialLightbar = writable;
                    {
                        std::lock_guard<std::mutex> lock(m_rumbleMutex);
                        m_rumbleCmds[freeIdx] = RumbleCommand{};
                    }

                    publishSlotMetadata(freeIdx, slot);
                    if (!armAsyncRead(freeIdx))
                    {
                        closeSlot(freeIdx, false);
                    }
                }

                m_api.destroyDeviceInfoList(devInfo);
            }

            int64_t processPendingOutputs(int64_t nowMs)
            {
                int64_t nextDueWaitMs = -1;
                auto scheduleWait = [&nextDueWaitMs](int64_t waitMs) noexcept
                {
                    if (waitMs < 1)
                    {
                        waitMs = 1;
                    }
                    if (nextDueWaitMs < 0 || waitMs < nextDueWaitMs)
                    {
                        nextDueWaitMs = waitMs;
                    }
                };

                LightbarPulseState pulseCopy{};
                {
                    std::lock_guard<std::mutex> lock(m_rumbleMutex);
                    pulseCopy = m_pulse;
                }

                bool anySlotActivePulse = false;

                for (size_t i = 0u; i < kSonyHidMaxDevices; ++i)
                {
                    DeviceSlot &slot = m_slots[i];
                    if (!slot.open)
                    {
                        continue;
                    }

                    if (!slot.writable)
                    {
                        std::lock_guard<std::mutex> lock(m_rumbleMutex);
                        m_rumbleCmds[i].dirty = false;
                        m_rumbleCmds[i].forceZero = false;
                        continue;
                    }

                    // DualSense / Edge requires a one-shot LIGHT_OUT setup packet before RGB takes over.
                    if (slot.needsDualSenseSetup)
                    {
                        SonyOutputReportParams setupParams{};
                        setupParams.smallMotor = slot.sentSmall;
                        setupParams.largeMotor = slot.sentLarge;
                        setupParams.resetDualSenseLightbarSetup = true;
                        if (!writeOutputPacket(slot, setupParams))
                        {
                            closeSlot(i, false);
                            continue;
                        }
                        slot.needsDualSenseSetup = false;
                        slot.lastLightbarSentMs = nowMs;
                        scheduleWait(15);
                        continue;
                    }

                    uint8_t desiredSmall = slot.sentSmall;
                    uint8_t desiredLarge = slot.sentLarge;
                    bool rumbleWantsSend = false;
                    bool isForceZero = false;

                    {
                        std::lock_guard<std::mutex> lock(m_rumbleMutex);
                        RumbleCommand &cmd = m_rumbleCmds[i];
                        if (cmd.dirty)
                        {
                            desiredSmall = cmd.smallMotor;
                            desiredLarge = cmd.largeMotor;
                            isForceZero = cmd.forceZero || (desiredSmall == 0u && desiredLarge == 0u);
                            const int64_t elapsed = nowMs - slot.lastRumbleSentMs;
                            if (isForceZero || !slot.hasSentRumble || elapsed >= kRumbleMinIntervalMs)
                            {
                                rumbleWantsSend = true;
                                cmd.dirty = false;
                                cmd.forceZero = false;
                            }
                            else
                            {
                                scheduleWait(kRumbleMinIntervalMs - elapsed);
                            }
                        }
                    }

                    const SonyLightbarColor resting = sonyDefaultRestingLightbar(slot.model);
                    bool pulseActive = false;
                    SonyLightbarColor desiredColor = resting;
                    if (pulseCopy.active)
                    {
                        desiredColor = evaluateSonyLightbarPulse(resting,
                                                                 pulseCopy.color,
                                                                 nowMs - pulseCopy.startMs,
                                                                 pulseCopy.durationMs,
                                                                 pulseActive);
                    }
                    if (pulseActive)
                    {
                        anySlotActivePulse = true;
                    }

                    const bool colorDiffers = (!slot.hasSentLightbar ||
                                               slot.sentLightbar.r != desiredColor.r ||
                                               slot.sentLightbar.g != desiredColor.g ||
                                               slot.sentLightbar.b != desiredColor.b);
                    const bool isNewPulseStart = pulseActive && (slot.appliedPulseGen != pulseCopy.generation);
                    const bool isPulseExpiration = (!pulseActive && slot.wasPulseActive);

                    bool lightbarWantsSend = false;
                    if (slot.needsInitialLightbar || isNewPulseStart || isPulseExpiration)
                    {
                        lightbarWantsSend = true;
                    }
                    else if (colorDiffers)
                    {
                        const int64_t lbElapsed = nowMs - slot.lastLightbarSentMs;
                        if (lbElapsed >= kLightbarFadeIntervalMs)
                        {
                            lightbarWantsSend = true;
                        }
                        else
                        {
                            scheduleWait(kLightbarFadeIntervalMs - lbElapsed);
                        }
                    }

                    if (pulseActive)
                    {
                        const int64_t elapsed = nowMs - pulseCopy.startMs;
                        const int64_t dur = static_cast<int64_t>(pulseCopy.durationMs);
                        const int64_t holdMs = (dur * 55) / 100;
                        if (elapsed < holdMs)
                        {
                            scheduleWait(holdMs - elapsed);
                        }
                        else
                        {
                            scheduleWait(std::min<int64_t>(kLightbarFadeIntervalMs, std::max<int64_t>(1, dur - elapsed)));
                        }
                    }

                    const bool rumbleChanged = rumbleWantsSend &&
                                               (!slot.hasSentRumble ||
                                                slot.sentSmall != desiredSmall ||
                                                slot.sentLarge != desiredLarge ||
                                                isForceZero);

                    if (rumbleChanged || lightbarWantsSend)
                    {
                        SonyOutputReportParams outParams{};
                        outParams.smallMotor = rumbleWantsSend ? desiredSmall : slot.sentSmall;
                        outParams.largeMotor = rumbleWantsSend ? desiredLarge : slot.sentLarge;
                        outParams.updateLightbar = lightbarWantsSend;
                        outParams.lightbar = desiredColor;
                        outParams.updatePlayerLeds = slot.needsInitialLightbar &&
                                                     (slot.model == SonyControllerModel::DualSense ||
                                                      slot.model == SonyControllerModel::DualSenseEdge);
                        outParams.playerLeds = (i == 0u) ? 0x04u : 0x0Au;

                        if (!writeOutputPacket(slot, outParams))
                        {
                            closeSlot(i, false);
                            continue;
                        }
                        if (rumbleWantsSend)
                        {
                            slot.sentSmall = outParams.smallMotor;
                            slot.sentLarge = outParams.largeMotor;
                            slot.hasSentRumble = true;
                            slot.lastRumbleSentMs = nowMs;
                            m_slotHadRumble[i].store(outParams.smallMotor != 0u || outParams.largeMotor != 0u,
                                                     std::memory_order_release);
                        }
                        if (lightbarWantsSend)
                        {
                            slot.needsInitialLightbar = false;
                            slot.hasSentLightbar = true;
                            slot.sentLightbar = desiredColor;
                            slot.lastLightbarSentMs = nowMs;
                            slot.wasPulseActive = pulseActive;
                            if (pulseActive)
                            {
                                slot.appliedPulseGen = pulseCopy.generation;
                            }
                        }
                    }
                }

                if (pulseCopy.active && !anySlotActivePulse &&
                    (nowMs - pulseCopy.startMs) >= static_cast<int64_t>(pulseCopy.durationMs))
                {
                    std::lock_guard<std::mutex> lock(m_rumbleMutex);
                    if (m_pulse.generation == pulseCopy.generation)
                    {
                        m_pulse.active = false;
                    }
                }

                return nextDueWaitMs;
            }

            void threadMain(HANDLE wakeEvent)
            {
                int64_t lastScanMs = 0;

                while (!m_stopRequested.load(std::memory_order_acquire))
                {
                    const int64_t nowMs = steadyNowMs();
                    if (openSlotCount() < kSonyHidMaxDevices && (lastScanMs == 0 || (nowMs - lastScanMs) >= kScanIntervalMs))
                    {
                        scanForDevices();
                        lastScanMs = steadyNowMs();
                    }

                    const int64_t outputWaitMs = processPendingOutputs(steadyNowMs());

                    HANDLE handles[1u + kSonyHidMaxDevices]{};
                    size_t slotForHandle[1u + kSonyHidMaxDevices]{};
                    DWORD handleCount = 0u;

                    handles[handleCount] = wakeEvent;
                    slotForHandle[handleCount] = kSonyHidMaxDevices;
                    ++handleCount;

                    bool anyNeedsImmediateArm = false;
                    for (size_t i = 0u; i < kSonyHidMaxDevices; ++i)
                    {
                        if (m_slots[i].open)
                        {
                            if (!m_slots[i].readPending)
                            {
                                if (!armAsyncRead(i))
                                {
                                    closeSlot(i, false);
                                    continue;
                                }
                                if (!m_slots[i].readPending)
                                {
                                    anyNeedsImmediateArm = true;
                                }
                            }
                            if (m_slots[i].open && m_slots[i].readPending && m_slots[i].readEvent)
                            {
                                handles[handleCount] = m_slots[i].readEvent;
                                slotForHandle[handleCount] = i;
                                ++handleCount;
                            }
                        }
                    }

                    DWORD timeoutMs = INFINITE;
                    if (anyNeedsImmediateArm)
                    {
                        timeoutMs = 1u;
                    }
                    else
                    {
                        int64_t desiredWait = -1;
                        if (outputWaitMs >= 0)
                        {
                            desiredWait = outputWaitMs;
                        }
                        if (openSlotCount() < kSonyHidMaxDevices)
                        {
                            const int64_t elapsedSinceScan = steadyNowMs() - lastScanMs;
                            const int64_t scanRemain = std::max<int64_t>(10, kScanIntervalMs - elapsedSinceScan);
                            if (desiredWait < 0 || scanRemain < desiredWait)
                            {
                                desiredWait = scanRemain;
                            }
                        }
                        if (desiredWait >= 0)
                        {
                            timeoutMs = static_cast<DWORD>(std::clamp<int64_t>(desiredWait, 1, 60000));
                        }
                    }

                    const DWORD waitRes = WaitForMultipleObjects(handleCount, handles, FALSE, timeoutMs);
                    if (m_stopRequested.load(std::memory_order_acquire))
                    {
                        break;
                    }

                    if (waitRes == WAIT_FAILED)
                    {
                        Sleep(50u);
                        continue;
                    }

                    if (waitRes >= WAIT_OBJECT_0 + 1u && waitRes < WAIT_OBJECT_0 + handleCount)
                    {
                        const size_t idx = slotForHandle[waitRes - WAIT_OBJECT_0];
                        if (idx < kSonyHidMaxDevices && m_slots[idx].open && m_slots[idx].readPending)
                        {
                            DeviceSlot &slot = m_slots[idx];
                            DWORD bytesRead = 0u;
                            if (!GetOverlappedResult(slot.handle, &slot.readOv, &bytesRead, FALSE))
                            {
                                const DWORD ovErr = GetLastError();
                                if (ovErr != ERROR_IO_INCOMPLETE)
                                {
                                    slot.readPending = false;
                                    closeSlot(idx, false);
                                }
                            }
                            else
                            {
                                slot.readPending = false;
                                if (bytesRead > 0u)
                                {
                                    SonyHidParsedState parsed{};
                                    if (parseSonyInputReport(slot.model, slot.transport, slot.readBuf.data(), bytesRead, parsed))
                                    {
                                        publishSlotInput(idx, parsed);
                                    }
                                }
                                if (!armAsyncRead(idx))
                                {
                                    closeSlot(idx, false);
                                }
                            }
                        }
                    }
                }

                // Send explicit zero-rumble and cancel/close all handles cleanly on shutdown.
                for (size_t i = 0u; i < kSonyHidMaxDevices; ++i)
                {
                    closeSlot(i, true);
                }
            }

            Win32HidApi m_api{};
            std::mutex m_lifecycleMutex;
            bool m_running = false;
            std::atomic<bool> m_runningAtomic{false};
            std::atomic<bool> m_stopRequested{false};
            HANDLE m_wakeEvent = nullptr;
            std::thread m_thread;

            std::array<DeviceSlot, kSonyHidMaxDevices> m_slots{};

            std::mutex m_stateMutex;
            std::array<SonyHidDeviceSnapshot, kSonyHidMaxDevices> m_published{};

            std::mutex m_rumbleMutex;
            std::array<RumbleCommand, kSonyHidMaxDevices> m_rumbleCmds{};
            LightbarPulseState m_pulse{};
            std::atomic<bool> m_slotHadRumble[kSonyHidMaxDevices]{};
        };

        SonyHidManager &sonyHidManager()
        {
            static SonyHidManager s_manager;
            return s_manager;
        }
    } // namespace

    void sonyHidStart()
    {
        sonyHidManager().start();
    }

    void sonyHidShutdown()
    {
        sonyHidManager().shutdown();
    }

    bool sonyHidGetDeviceSnapshot(size_t slot, SonyHidDeviceSnapshot &outSnapshot)
    {
        return sonyHidManager().getSnapshot(slot, outSnapshot);
    }

    size_t sonyHidConnectedCount()
    {
        return sonyHidManager().connectedCount();
    }

    void sonyHidSetRumble(size_t slot, uint8_t smallMotor, uint8_t largeMotor)
    {
        sonyHidManager().setRumble(slot, smallMotor, largeMotor);
    }

    void sonyHidStopAllRumble()
    {
        sonyHidManager().stopAllRumble();
    }

    void sonyHidPulseLightbar(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs)
    {
        sonyHidManager().pulseLightbar(r, g, b, durationMs);
    }
#else
    void sonyHidStart() {}
    void sonyHidShutdown() {}
    bool sonyHidGetDeviceSnapshot(size_t, SonyHidDeviceSnapshot &outSnapshot)
    {
        resetSonyHidDeviceSnapshot(outSnapshot);
        return false;
    }
    size_t sonyHidConnectedCount() { return 0u; }
    void sonyHidSetRumble(size_t, uint8_t, uint8_t) {}
    void sonyHidStopAllRumble() {}
    void sonyHidPulseLightbar(uint8_t, uint8_t, uint8_t, uint32_t) {}
#endif
} // namespace ps2_stubs
