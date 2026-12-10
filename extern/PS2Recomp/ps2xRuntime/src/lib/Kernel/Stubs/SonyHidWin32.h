#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ps2_stubs
{
    static constexpr uint16_t kSonyVendorId = 0x054Cu;
    static constexpr uint16_t kSonyPidDualShock4V1 = 0x05C4u;
    static constexpr uint16_t kSonyPidDualShock4V2 = 0x09CCu;
    static constexpr uint16_t kSonyPidDualShock4Adapter = 0x0BA0u;
    static constexpr uint16_t kSonyPidDualSense = 0x0CE6u;
    static constexpr uint16_t kSonyPidDualSenseEdge = 0x0DF2u;

    static constexpr size_t kSonyHidMaxDevices = 2u;
    static constexpr size_t kSonyDs4UsbRumbleBytes = 32u;
    static constexpr size_t kSonyDs4BtRumbleBytes = 78u;
    static constexpr size_t kSonyDualSenseUsbRumbleBytes = 48u;
    static constexpr size_t kSonyDualSenseBtRumbleBytes = 78u;

    enum class SonyControllerModel : uint8_t
    {
        None = 0,
        DualShock4 = 1,
        DualSense = 2,
        DualSenseEdge = 3,
    };

    enum class SonyHidTransport : uint8_t
    {
        None = 0,
        USB = 1,
        Bluetooth = 2,
    };

    struct SonyHidParsedState
    {
        uint16_t buttons = 0xFFFFu; // PS2 active-low button mask
        uint8_t lx = 0x80u;
        uint8_t ly = 0x80u;
        uint8_t rx = 0x80u;
        uint8_t ry = 0x80u;
        uint8_t l2Pressure = 0u;
        uint8_t r2Pressure = 0u;
        bool psButton = false;
        bool touchpadClick = false;
    };

    struct SonyHidDeviceSnapshot
    {
        bool connected = false;
        SonyControllerModel model = SonyControllerModel::None;
        SonyHidTransport transport = SonyHidTransport::None;
        uint16_t productId = 0u;
        std::string name;
        SonyHidParsedState state{};
    };

    struct SonyLightbarColor
    {
        uint8_t r = 0x00u;
        uint8_t g = 0x24u;
        uint8_t b = 0x80u;
    };

    struct SonyOutputReportParams
    {
        uint8_t smallMotor = 0u;
        uint8_t largeMotor = 0u;
        bool updateLightbar = false;
        SonyLightbarColor lightbar{};
        bool updatePlayerLeds = false;
        uint8_t playerLeds = 0x04u; // DualSense / Edge Player 1 center LED (bit 2)
        bool resetDualSenseLightbarSetup = false; // 1-shot BT/init fade-out of default boot animation
        uint8_t btSequence4Bit = 0u;
    };

    // Pure-logic helpers (cross-platform and directly unit-testable without physical hardware).
    SonyControllerModel classifySonyProductId(uint16_t vendorId, uint16_t productId) noexcept;
    SonyHidTransport detectSonyHidTransport(uint16_t productId, uint16_t inputReportByteLength) noexcept;
    const char *sonyControllerDefaultName(SonyControllerModel model) noexcept;
    SonyLightbarColor sonyDefaultRestingLightbar(SonyControllerModel model) noexcept;
    SonyLightbarColor evaluateSonyLightbarPulse(SonyLightbarColor restingColor,
                                                SonyLightbarColor pulseColor,
                                                int64_t elapsedMs,
                                                uint32_t durationMs,
                                                bool &outActive) noexcept;
    bool isSonyHidFatalDisconnectError(uint32_t win32Error) noexcept;
    void resetSonyHidDeviceSnapshot(SonyHidDeviceSnapshot &snapshot) noexcept;

    // IEEE 802.3 CRC-32 seeded with virtual 0xA2 BT HID OUTPUT header prefix over data[0..len-1].
    uint32_t computeSonyBtOutputCrc32(const uint8_t *data, size_t len) noexcept;

    // Parses DS4 USB (0x01, o=0), DS4 BT (0x11, o=2), DualSense/Edge USB (0x01, o=0),
    // DualSense/Edge BT enhanced (0x31, o=1), and DualSense/Edge BT unenhanced fallback (0x01).
    bool parseSonyInputReport(SonyControllerModel model,
                              SonyHidTransport transport,
                              const uint8_t *report,
                              size_t len,
                              SonyHidParsedState &outState) noexcept;

    // Builds combined rumble + optional lightbar / player-LED output reports:
    // - DS4 USB: 32B (0x05)
    // - DS4 BT:  78B (0x11 + IEEE 802.3 CRC-32 at [74..77])
    // - DualSense / Edge USB: 48B (0x02)
    // - DualSense / Edge BT:  78B (0x31 + 4-bit rolling seq + IEEE 802.3 CRC-32 at [74..77])
    // Returns packet length in bytes, or 0 on invalid arguments/capacity.
    size_t buildSonyOutputReport(SonyControllerModel model,
                                 SonyHidTransport transport,
                                 const SonyOutputReportParams &params,
                                 uint8_t *outBuf,
                                 size_t outCapacity) noexcept;

    // Builds dual-motor rumble-only packets (backwards-compatible wrapper around buildSonyOutputReport).
    size_t buildSonyRumbleReport(SonyControllerModel model,
                                 SonyHidTransport transport,
                                 uint8_t smallMotor,
                                 uint8_t largeMotor,
                                 uint8_t btSequence4Bit,
                                 uint8_t *outBuf,
                                 size_t outCapacity) noexcept;

    // Native Windows HID background service (safe no-ops on non-Win32 targets).
    void sonyHidStart();
    void sonyHidShutdown();
    bool sonyHidGetDeviceSnapshot(size_t slot, SonyHidDeviceSnapshot &outSnapshot);
    size_t sonyHidConnectedCount();
    void sonyHidSetRumble(size_t slot, uint8_t smallMotor, uint8_t largeMotor);
    void sonyHidStopAllRumble();
    void sonyHidPulseLightbar(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs);
}
