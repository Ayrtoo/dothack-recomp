#pragma once

#include "ps2_stubs.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ps2_stubs
{
    void PadSyncCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadEnterPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadExitPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadGetButtonMask(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadGetDmaStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadGetFrameCount(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadGetModVersion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadGetPortMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadGetReqState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadGetSlotMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadGetState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadInfoAct(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadInfoComb(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadInfoMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadInfoPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadInit2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadPortClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadPortOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadReqIntToStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadSetActAlign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadSetActDirect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadSetButtonInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadSetMainMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadSetReqState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadSetVrefParam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadSetWarningLevel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void scePadStateIntToStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

    static constexpr size_t kPadDebugPortCount = 2u;
    static constexpr size_t kPadDebugSlotCount = 1u;
    static constexpr size_t kPadDebugDataSize = 32u;

    struct PadDebugPortSnapshot
    {
        bool open = false;
        bool analogMode = false;
        bool pressureEnabled = false;
        bool lastUsedOverride = false;
        bool lastUsedBackend = false;
        bool lastReadOk = false;
        uint16_t buttonMask = 0xFFFFu;
        uint16_t lastButtons = 0xFFFFu;
        uint32_t dmaAddr = 0u;
        uint32_t reqState = 0u;
        uint32_t readCount = 0u;
        uint32_t lastReadDataAddr = 0u;
        uint8_t rx = 0x80u;
        uint8_t ry = 0x80u;
        uint8_t lx = 0x80u;
        uint8_t ly = 0x80u;
        uint8_t lastData[kPadDebugDataSize]{};
    };

    struct PadDebugSnapshot
    {
        bool overrideEnabled = false;
        uint16_t overrideButtons = 0xFFFFu;
        uint8_t overrideRx = 0x80u;
        uint8_t overrideRy = 0x80u;
        uint8_t overrideLx = 0x80u;
        uint8_t overrideLy = 0x80u;
        int readLogCount = 0;
        PadDebugPortSnapshot ports[kPadDebugPortCount][kPadDebugSlotCount]{};
    };

    struct PadRumbleState
    {
        uint8_t smallMotor = 0u;
        uint8_t largeMotor = 0u;
        uint8_t actAlign[6]{0u, 1u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    };

    PadDebugSnapshot getPadDebugSnapshot();
    void setPadOverrideState(uint16_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry);
    void clearPadOverrideState();

    void setPadRumbleEnabled(bool enabled);
    bool padRumbleEnabled();
    void stopPadRumble();
    PadRumbleState getPadRumbleState(int port = 0);

    void setPadDeadzone(float deadzone);
    float padDeadzone();
    void applyPadRadialDeadzone(float x, float y, float deadzone, uint8_t &outX, uint8_t &outY);

    enum class PadControlPreset : uint8_t
    {
        Classic = 0,
        ModernKbm = 1,
    };

    enum class PadAction : uint8_t
    {
        Up = 0,
        Down,
        Left,
        Right,
        Square,
        Cross,
        Circle,
        Triangle,
        L1,
        R1,
        L2,
        R2,
        Start,
        Select,
        L3,
        R3,
        LsUp,
        LsDown,
        LsLeft,
        LsRight,
        RsUp,
        RsDown,
        RsLeft,
        RsRight,
        Count,
    };

    struct PadHostBinding
    {
        enum class Kind : uint8_t
        {
            Key = 0,
            MouseButton = 1,
            WheelUp = 2,
            WheelDown = 3,
        };

        Kind kind = Kind::Key;
        int code = 0;

        bool operator==(const PadHostBinding &o) const noexcept
        {
            return kind == o.kind && code == o.code;
        }
    };

    bool parsePadActionName(const std::string &name, PadAction &outAction);
    const char *padActionName(PadAction action) noexcept;
    bool parsePadHostToken(const std::string &token, PadHostBinding &outBinding);
    std::string formatPadHostToken(const PadHostBinding &binding);
    std::vector<PadHostBinding> parsePadBindingList(const std::string &csv);

    void setPadControlPreset(PadControlPreset preset);
    PadControlPreset padControlPreset();
    void setPadCustomBindings(const std::map<std::string, std::string> &overrides);
    void clearPadCustomBindings();
    void setPadActionCustomBinding(PadAction action, const std::string &csv);
    void resetPadActionCustomBinding(PadAction action);
    std::map<std::string, std::string> getPadCustomBindings();
    std::vector<PadHostBinding> getEffectivePadBindings(PadAction action);
    std::string formatPadBindingsSummary(PadAction action);
    bool captureNextHostBinding(PadHostBinding &outBinding, bool &outCancelled);
    void feedPadHostMouseWheel(float wheelDelta);
    bool padIsHostWheelPulseActive(bool up);

    enum class PadControllerKind : uint8_t
    {
        None = 0,
        XInput = 1,
        DualShock4 = 2,
        DualSense = 3,
        DualSenseEdge = 4,
        GenericGamepad = 5,
    };

    enum class PadControllerTransport : uint8_t
    {
        None = 0,
        USB = 1,
        Bluetooth = 2,
    };

    struct PadControllerInfo
    {
        PadControllerKind kind = PadControllerKind::None;
        PadControllerTransport transport = PadControllerTransport::None;
        std::string name;
    };

    struct PadMenuNavState
    {
        bool up = false;
        bool down = false;
        bool left = false;
        bool right = false;
        bool confirm = false;
        bool cancel = false;
        bool tabPrev = false;
        bool tabNext = false;
        bool toggleMenu = false;
    };

    void pollHostPadInputs();
    PadControllerInfo getPadControllerInfo(int port = 0);
    bool isPlayStationController(int port = 0);
    bool isSonyHidControllerConnected();
    void pulsePadLightbar(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs);
    bool consumePadMenuToggleChord();
    PadMenuNavState pollPadMenuNav();
    void setPadTestHostGamepad(int port,
                               PadControllerKind kind,
                               PadControllerTransport transport,
                               const char *name,
                               uint16_t buttons,
                               uint8_t lx,
                               uint8_t ly,
                               uint8_t rx,
                               uint8_t ry,
                               uint8_t l2Pressure = 0u,
                               uint8_t r2Pressure = 0u,
                               bool guideOrPsButton = false);
    void clearPadTestHostState();

    void setPadMouseCameraOptions(bool enabled, float sensitivity, bool invertY);
    void setPadMouseCameraEnabled(bool enabled);
    bool padMouseCameraEnabled();
    float padMouseSensitivity();
    bool padMouseInvertY();
    void setPadUiCapturesInput(bool captured);
    bool padUiCapturesInput();
    void updatePadHostMouseCamera();

    void savePadRuntimeState(std::vector<uint8_t> &out);
    bool loadPadRuntimeState(const uint8_t *data, size_t size, size_t &offset);
}
