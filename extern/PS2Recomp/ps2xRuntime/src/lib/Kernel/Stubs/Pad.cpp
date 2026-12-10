#include "Common.h"
#include "Pad.h"
#include "SonyHidWin32.h"

#include <chrono>

#if defined(_WIN32)
extern "C" __declspec(dllimport) void *__stdcall LoadLibraryA(const char *lpLibFileName);
extern "C" __declspec(dllimport) void *__stdcall GetProcAddress(void *hModule, const char *lpProcName);
#endif

namespace ps2_stubs
{
    namespace
    {
        constexpr uint8_t kPadModeDigital = 0x41;
        constexpr uint8_t kPadModeDualShock = 0x73;
        constexpr uint8_t kPadAnalogCenter = 0x80;
        constexpr int32_t kPadTypeDigital = 4;
        constexpr int32_t kPadTypeDualShock = 7;
        constexpr int32_t kPadStateDisconnected = 0;
        constexpr int32_t kPadStateExecCmd = 5;
        constexpr int32_t kPadStateStable = 6;
        constexpr size_t kPadPortCount = 2;
        constexpr size_t kPadSlotCount = 1;

        constexpr uint16_t kPadBtnSelect = 1u << 0;
        constexpr uint16_t kPadBtnL3 = 1u << 1;
        constexpr uint16_t kPadBtnR3 = 1u << 2;
        constexpr uint16_t kPadBtnStart = 1u << 3;
        constexpr uint16_t kPadBtnUp = 1u << 4;
        constexpr uint16_t kPadBtnRight = 1u << 5;
        constexpr uint16_t kPadBtnDown = 1u << 6;
        constexpr uint16_t kPadBtnLeft = 1u << 7;
        constexpr uint16_t kPadBtnL2 = 1u << 8;
        constexpr uint16_t kPadBtnR2 = 1u << 9;
        constexpr uint16_t kPadBtnL1 = 1u << 10;
        constexpr uint16_t kPadBtnR1 = 1u << 11;
        constexpr uint16_t kPadBtnTriangle = 1u << 12;
        constexpr uint16_t kPadBtnCircle = 1u << 13;
        constexpr uint16_t kPadBtnCross = 1u << 14;
        constexpr uint16_t kPadBtnSquare = 1u << 15;

        struct PadInputState
        {
            uint16_t buttons = 0xFFFF; // active-low
            uint8_t rx = kPadAnalogCenter;
            uint8_t ry = kPadAnalogCenter;
            uint8_t lx = kPadAnalogCenter;
            uint8_t ly = kPadAnalogCenter;
            uint8_t l2Pressure = 0u;
            uint8_t r2Pressure = 0u;
            bool hasAnalogTriggers = false;
        };

        struct PadPortState
        {
            bool open = false;
            bool analogMode = false;  // real pads power up DIGITAL (CURID=4, mode 0x41)
            bool pressureEnabled = false;
            bool lastUsedOverride = false;
            bool lastUsedBackend = false;
            bool lastReadOk = false;
            uint16_t buttonMask = 0xFFFFu;
            uint32_t dmaAddr = 0u;
            uint32_t reqState = 0u;
            uint32_t transientState = 0u;
            PadInputState lastInput{};
            uint8_t lastData[32]{};
            uint32_t readCount = 0u;
            uint32_t lastReadDataAddr = 0u;
            uint8_t actAlign[6]{0u, 1u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
            uint8_t rumbleSmall = 0u;
            uint8_t rumbleLarge = 0u;
            uint16_t lastSentLeft = 0u;
            uint16_t lastSentRight = 0u;
            bool hasSentVibration = false;
        };

        constexpr size_t kHostMaxKeys = 512u;
        constexpr size_t kHostMaxMouseButtons = 8u;

        struct HostGamepadSlotSnapshot
        {
            bool connected = false;
            PadControllerKind kind = PadControllerKind::None;
            PadControllerTransport transport = PadControllerTransport::None;
            std::string name;
            int sonySlot = -1;
            int xinputSlot = -1;
            int raylibSlot = -1;
            uint16_t buttons = 0xFFFFu;
            uint8_t lx = kPadAnalogCenter;
            uint8_t ly = kPadAnalogCenter;
            uint8_t rx = kPadAnalogCenter;
            uint8_t ry = kPadAnalogCenter;
            uint8_t l2Pressure = 0u;
            uint8_t r2Pressure = 0u;
            bool hasAnalogTriggers = false;
            bool guideOrPsButton = false;
        };

        struct HostInputSnapshot
        {
            bool polled = false;
            bool windowReady = false;
            bool windowFocused = false;
            std::array<uint8_t, kHostMaxKeys> keyDown{};
            std::array<uint8_t, kHostMaxMouseButtons> mouseButtonDown{};
            std::array<HostGamepadSlotSnapshot, kPadPortCount> gamepads{};
        };

        std::mutex g_padOverrideMutex;
        std::mutex g_padStateMutex;
        std::mutex g_hostInputMutex;
        bool g_padOverrideEnabled = false;
        PadInputState g_padOverrideState{};
        PadPortState g_padPorts[kPadPortCount]{};
        HostInputSnapshot g_hostInputSnapshot{};
        int g_padReadLogCount = 0;
        std::atomic<uint32_t> g_padFrameCount{0u};
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        std::atomic<bool> g_xinputRumbleActive[4]{};
        std::array<bool, 4u> g_xinputSlotConnected{};
#endif
        std::array<bool, 4u> g_raylibTriggerAxisInitialized{};
        bool g_lastPolledWindowFocused = false;
        bool g_menuToggleChordPrevDown = false;
        bool g_menuToggleChordPending = false;

        std::atomic<bool> g_padRumbleEnabled{true};
        std::atomic<float> g_padDeadzone{0.12f};
        std::atomic<bool> g_padMouseCameraEnabled{false};
        std::atomic<float> g_padMouseSensitivity{1.0f};
        std::atomic<bool> g_padMouseInvertY{false};
        std::atomic<bool> g_padUiCapturesInput{false};
        std::atomic<uint32_t> g_mouseStickPacked{0x00008080u};
        std::atomic<uint8_t> g_padControlPreset{static_cast<uint8_t>(PadControlPreset::Classic)};
        std::atomic<int64_t> g_wheelUpUntilMs{0};
        std::atomic<int64_t> g_wheelDownUntilMs{0};
        std::mutex g_padBindingsMutex;
        std::array<std::vector<PadHostBinding>, static_cast<size_t>(PadAction::Count)> g_customPadBindings{};
        std::array<bool, static_cast<size_t>(PadAction::Count)> g_hasCustomPadBinding{};
        bool g_cursorCaptured = false;
        float g_mouseSmoothX = 0.0f;
        float g_mouseSmoothY = 0.0f;

        int64_t steadyNowMs() noexcept
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        std::string normalizeTokenAscii(const std::string &raw)
        {
            std::string out;
            out.reserve(raw.size());
            for (unsigned char c : raw)
            {
                if (std::isspace(c) || c == '_' || c == '-')
                    continue;
                out.push_back(static_cast<char>(std::tolower(c)));
            }
            return out;
        }

        std::vector<PadHostBinding> presetBindingsForAction(PadControlPreset preset, PadAction action)
        {
            using B = PadHostBinding;
            using K = B::Kind;
            if (preset == PadControlPreset::ModernKbm)
            {
                switch (action)
                {
                case PadAction::Up:       return {{K::Key, KEY_UP}};
                case PadAction::Down:     return {{K::Key, KEY_DOWN}};
                case PadAction::Left:     return {{K::Key, KEY_LEFT}};
                case PadAction::Right:    return {{K::Key, KEY_RIGHT}};
                case PadAction::Square:   return {{K::Key, KEY_E}, {K::MouseButton, MOUSE_BUTTON_SIDE}, {K::Key, KEY_Z}};
                case PadAction::Cross:    return {{K::MouseButton, MOUSE_BUTTON_LEFT}, {K::Key, KEY_SPACE}, {K::Key, KEY_X}};
                case PadAction::Circle:   return {{K::Key, KEY_F}, {K::Key, KEY_BACKSPACE}, {K::Key, KEY_C}};
                case PadAction::Triangle: return {{K::Key, KEY_Q}, {K::MouseButton, MOUSE_BUTTON_MIDDLE}, {K::Key, KEY_V}};
                case PadAction::L1:       return {{K::WheelUp, 0}, {K::Key, KEY_LEFT_SHIFT}};
                case PadAction::R1:       return {{K::WheelDown, 0}, {K::Key, KEY_R}};
                case PadAction::L2:       return {{K::Key, KEY_ONE}};
                case PadAction::R2:       return {{K::Key, KEY_THREE}};
                case PadAction::Start:    return {{K::Key, KEY_ENTER}, {K::Key, KEY_M}};
                case PadAction::Select:   return {{K::Key, KEY_TAB}, {K::Key, KEY_RIGHT_SHIFT}};
                case PadAction::L3:       return {{K::Key, KEY_LEFT_CONTROL}};
                case PadAction::R3:       return {{K::Key, KEY_RIGHT_CONTROL}};
                case PadAction::LsUp:     return {{K::Key, KEY_W}};
                case PadAction::LsDown:   return {{K::Key, KEY_S}};
                case PadAction::LsLeft:   return {{K::Key, KEY_A}};
                case PadAction::LsRight:  return {{K::Key, KEY_D}};
                case PadAction::RsUp:     return {{K::Key, KEY_I}};
                case PadAction::RsDown:   return {{K::Key, KEY_K}};
                case PadAction::RsLeft:   return {{K::Key, KEY_J}};
                case PadAction::RsRight:  return {{K::Key, KEY_L}};
                default:                  return {};
                }
            }

            // Classic preset (original default keyboard layout)
            switch (action)
            {
            case PadAction::Up:       return {{K::Key, KEY_UP}};
            case PadAction::Down:     return {{K::Key, KEY_DOWN}};
            case PadAction::Left:     return {{K::Key, KEY_LEFT}};
            case PadAction::Right:    return {{K::Key, KEY_RIGHT}};
            case PadAction::Square:   return {{K::Key, KEY_Z}};
            case PadAction::Cross:    return {{K::Key, KEY_X}, {K::Key, KEY_SPACE}};
            case PadAction::Circle:   return {{K::Key, KEY_C}};
            case PadAction::Triangle: return {{K::Key, KEY_V}};
            case PadAction::L1:       return {{K::Key, KEY_Q}};
            case PadAction::R1:       return {{K::Key, KEY_E}};
            case PadAction::L2:       return {{K::Key, KEY_ONE}};
            case PadAction::R2:       return {{K::Key, KEY_THREE}};
            case PadAction::Start:    return {{K::Key, KEY_ENTER}};
            case PadAction::Select:   return {{K::Key, KEY_RIGHT_SHIFT}};
            case PadAction::L3:       return {{K::Key, KEY_LEFT_CONTROL}};
            case PadAction::R3:       return {{K::Key, KEY_RIGHT_CONTROL}};
            case PadAction::LsUp:     return {{K::Key, KEY_W}};
            case PadAction::LsDown:   return {{K::Key, KEY_S}};
            case PadAction::LsLeft:   return {{K::Key, KEY_A}};
            case PadAction::LsRight:  return {{K::Key, KEY_D}};
            case PadAction::RsUp:     return {{K::Key, KEY_I}};
            case PadAction::RsDown:   return {{K::Key, KEY_K}};
            case PadAction::RsLeft:   return {{K::Key, KEY_J}};
            case PadAction::RsRight:  return {{K::Key, KEY_L}};
            default:                  return {};
            }
        }

        std::string toLowerAscii(const std::string &raw)
        {
            std::string out;
            out.reserve(raw.size());
            for (unsigned char c : raw)
            {
                out.push_back(static_cast<char>(std::tolower(c)));
            }
            return out;
        }

        bool isSonyRaylibGamepadName(const std::string &name)
        {
            const std::string lower = toLowerAscii(name);
            return lower.find("dualshock") != std::string::npos ||
                   lower.find("dualsense") != std::string::npos ||
                   lower.find("ps4") != std::string::npos ||
                   lower.find("ps5") != std::string::npos ||
                   lower.find("playstation") != std::string::npos ||
                   lower.find("sony") != std::string::npos ||
                   lower.find("wireless controller") != std::string::npos;
        }

        bool isXInputRaylibGamepadName(const std::string &name)
        {
            const std::string lower = toLowerAscii(name);
            return lower.find("xbox") != std::string::npos ||
                   lower.find("xinput") != std::string::npos;
        }

        PadControllerKind classifyRaylibGamepadKind(const std::string &name)
        {
            const std::string lower = toLowerAscii(name);
            if (lower.find("dualsense edge") != std::string::npos)
                return PadControllerKind::DualSenseEdge;
            if (lower.find("dualsense") != std::string::npos || lower.find("ps5") != std::string::npos)
                return PadControllerKind::DualSense;
            if (lower.find("dualshock") != std::string::npos || lower.find("ps4") != std::string::npos)
                return PadControllerKind::DualShock4;
            if (isXInputRaylibGamepadName(name))
                return PadControllerKind::XInput;
            return PadControllerKind::GenericGamepad;
        }

        PadControllerKind mapSonyModelToControllerKind(SonyControllerModel model) noexcept
        {
            switch (model)
            {
            case SonyControllerModel::DualShock4:
                return PadControllerKind::DualShock4;
            case SonyControllerModel::DualSense:
                return PadControllerKind::DualSense;
            case SonyControllerModel::DualSenseEdge:
                return PadControllerKind::DualSenseEdge;
            default:
                return PadControllerKind::None;
            }
        }

        float byteToNormalizedAxis(uint8_t value) noexcept
        {
            if (value == kPadAnalogCenter)
            {
                return 0.0f;
            }
            return std::clamp((static_cast<float>(value) - 128.0f) / 127.0f, -1.0f, 1.0f);
        }

        bool isHostBindingActiveSnapshot(const PadHostBinding &b, const HostInputSnapshot &snap, int64_t nowMs) noexcept
        {
            switch (b.kind)
            {
            case PadHostBinding::Kind::Key:
                return b.code > 0 &&
                       static_cast<size_t>(b.code) < snap.keyDown.size() &&
                       snap.keyDown[static_cast<size_t>(b.code)] != 0u;
            case PadHostBinding::Kind::MouseButton:
                return snap.windowFocused &&
                       b.code >= 0 &&
                       static_cast<size_t>(b.code) < snap.mouseButtonDown.size() &&
                       snap.mouseButtonDown[static_cast<size_t>(b.code)] != 0u;
            case PadHostBinding::Kind::WheelUp:
                return snap.windowFocused && nowMs <= g_wheelUpUntilMs.load(std::memory_order_acquire);
            case PadHostBinding::Kind::WheelDown:
                return snap.windowFocused && nowMs <= g_wheelDownUntilMs.load(std::memory_order_acquire);
            default:
                return false;
            }
        }

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        struct XInputGamepadCompat
        {
            uint16_t wButtons;
            uint8_t bLeftTrigger;
            uint8_t bRightTrigger;
            int16_t sThumbLX;
            int16_t sThumbLY;
            int16_t sThumbRX;
            int16_t sThumbRY;
        };
        static_assert(sizeof(XInputGamepadCompat) == 12u, "XINPUT_GAMEPAD size mismatch");

        struct XInputStateCompat
        {
            uint32_t dwPacketNumber;
            XInputGamepadCompat Gamepad;
        };
        static_assert(sizeof(XInputStateCompat) == 16u, "XINPUT_STATE size mismatch");

        struct XInputVibrationCompat
        {
            uint16_t wLeftMotorSpeed;
            uint16_t wRightMotorSpeed;
        };
        static_assert(sizeof(XInputVibrationCompat) == 4u, "XINPUT_VIBRATION size mismatch");

        struct XInputCapabilitiesCompat
        {
            uint8_t Type;
            uint8_t SubType;
            uint16_t Flags;
            XInputGamepadCompat Gamepad;
            XInputVibrationCompat Vibration;
        };
        static_assert(sizeof(XInputCapabilitiesCompat) == 20u, "XINPUT_CAPABILITIES size mismatch");

        using PfnXInputGetState = unsigned long(__stdcall *)(unsigned long, XInputStateCompat *);
        using PfnXInputSetState = unsigned long(__stdcall *)(unsigned long, XInputVibrationCompat *);
        using PfnXInputGetCapabilities = unsigned long(__stdcall *)(unsigned long, unsigned long, XInputCapabilitiesCompat *);

        struct XInputApi
        {
            PfnXInputGetState getState = nullptr;
            PfnXInputGetState getStateEx = nullptr; // Ordinal 100: exposes XINPUT_GAMEPAD_GUIDE (0x0400)
            PfnXInputSetState setState = nullptr;
            PfnXInputGetCapabilities getCapabilities = nullptr;
        };

        const XInputApi &getXInputApi()
        {
            static XInputApi s_api{};
            static std::once_flag s_once;
            std::call_once(s_once, []()
            {
                const char *dlls[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
                for (const char *dll : dlls)
                {
                    if (void *mod = LoadLibraryA(dll))
                    {
                        const PfnXInputGetState getFn = reinterpret_cast<PfnXInputGetState>(GetProcAddress(mod, "XInputGetState"));
                        const PfnXInputSetState setFn = reinterpret_cast<PfnXInputSetState>(GetProcAddress(mod, "XInputSetState"));
                        if (getFn && setFn)
                        {
                            s_api.getState = getFn;
                            s_api.getStateEx = reinterpret_cast<PfnXInputGetState>(
                                GetProcAddress(mod, reinterpret_cast<const char *>(static_cast<uintptr_t>(100u))));
                            s_api.setState = setFn;
                            s_api.getCapabilities = reinterpret_cast<PfnXInputGetCapabilities>(
                                GetProcAddress(mod, "XInputGetCapabilities"));
                            break;
                        }
                    }
                }
            });
            return s_api;
        }

        void writeXInputVibration(int xinputSlot, uint16_t leftLowFreq, uint16_t rightHighFreq)
        {
            if (xinputSlot < 0 || xinputSlot >= 4)
            {
                return;
            }
            const XInputApi &api = getXInputApi();
            if (!api.setState)
            {
                return;
            }
            XInputVibrationCompat vib{};
            vib.wLeftMotorSpeed = leftLowFreq;
            vib.wRightMotorSpeed = rightHighFreq;
            const unsigned long res = api.setState(static_cast<unsigned long>(xinputSlot), &vib);
            g_xinputRumbleActive[static_cast<size_t>(xinputSlot)].store(
                res == 0u && (leftLowFreq != 0u || rightHighFreq != 0u), std::memory_order_release);
        }
#endif

        void sendHostRumble(int port, uint8_t smallMotor, uint8_t largeMotor)
        {
            if (port < 0 || port >= static_cast<int>(kPadPortCount))
            {
                return;
            }

            int sonySlot = -1;
            int xinputSlot = -1;
            {
                std::lock_guard<std::mutex> lock(g_hostInputMutex);
                if (g_hostInputSnapshot.polled && g_hostInputSnapshot.gamepads[static_cast<size_t>(port)].connected)
                {
                    sonySlot = g_hostInputSnapshot.gamepads[static_cast<size_t>(port)].sonySlot;
                    xinputSlot = g_hostInputSnapshot.gamepads[static_cast<size_t>(port)].xinputSlot;
                }
            }

            if (sonySlot >= 0)
            {
                sonyHidSetRumble(static_cast<size_t>(sonySlot), smallMotor, largeMotor);
                return;
            }

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            if (xinputSlot >= 0)
            {
                const uint16_t left = static_cast<uint16_t>(static_cast<uint32_t>(largeMotor) * 257u);
                const uint16_t right = static_cast<uint16_t>(static_cast<uint32_t>(smallMotor) * 257u);
                writeXInputVibration(xinputSlot, left, right);
            }
#else
            (void)xinputSlot;
            (void)smallMotor;
            (void)largeMotor;
#endif
        }

        void applyPortVibrationLocked(int port, PadPortState &portState, bool forceSend = false)
        {
            const bool enabled = g_padRumbleEnabled.load(std::memory_order_acquire);
            const uint8_t largeByte = enabled ? portState.rumbleLarge : 0u;
            const uint8_t smallByte = enabled ? portState.rumbleSmall : 0u;
            const uint16_t left = static_cast<uint16_t>(static_cast<uint32_t>(largeByte) * 257u);
            const uint16_t right = static_cast<uint16_t>(static_cast<uint32_t>(smallByte) * 257u);
            if (!forceSend && portState.hasSentVibration &&
                portState.lastSentLeft == left && portState.lastSentRight == right)
            {
                return;
            }
            if (!forceSend && !portState.hasSentVibration && left == 0u && right == 0u)
            {
                return;
            }
            portState.lastSentLeft = left;
            portState.lastSentRight = right;
            portState.hasSentVibration = true;
            sendHostRumble(port, smallByte, largeByte);
        }

        void stopAllRumbleLocked()
        {
            for (size_t i = 0; i < kPadPortCount; ++i)
            {
                g_padPorts[i].rumbleSmall = 0u;
                g_padPorts[i].rumbleLarge = 0u;
                if (g_padPorts[i].hasSentVibration &&
                    (g_padPorts[i].lastSentLeft != 0u || g_padPorts[i].lastSentRight != 0u))
                {
                    g_padPorts[i].lastSentLeft = 0u;
                    g_padPorts[i].lastSentRight = 0u;
                    sendHostRumble(static_cast<int>(i), 0u, 0u);
                }
            }

            // Ensure any Sony HID or XInput slot that was ever vibrated receives an explicit zero packet.
            sonyHidStopAllRumble();
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            for (size_t xi = 0u; xi < std::size(g_xinputRumbleActive); ++xi)
            {
                if (g_xinputRumbleActive[xi].exchange(false, std::memory_order_acq_rel))
                {
                    writeXInputVibration(static_cast<int>(xi), 0u, 0u);
                }
            }
#endif
        }

        uint8_t axisToByte(float axis)
        {
            axis = std::clamp(axis, -1.0f, 1.0f);
            const float mapped = (axis + 1.0f) * 127.5f;
            return static_cast<uint8_t>(std::lround(mapped));
        }

        void setButton(PadInputState &state, uint16_t mask, bool pressed)
        {
            if (pressed)
            {
                state.buttons = static_cast<uint16_t>(state.buttons & ~mask);
            }
        }

        void applySnapshotGamepadState(PadInputState &state, int port, const HostInputSnapshot &snap)
        {
            if (!snap.polled || !snap.windowReady || !snap.windowFocused)
            {
                return;
            }
            if (port < 0 || port >= static_cast<int>(kPadPortCount))
            {
                return;
            }
            const HostGamepadSlotSnapshot &gp = snap.gamepads[static_cast<size_t>(port)];
            if (!gp.connected)
            {
                return;
            }

            uint16_t gpButtons = gp.buttons;
            if (((gpButtons & kPadBtnSelect) == 0u) && ((gpButtons & kPadBtnR3) == 0u))
            {
                // Suppress forwarding R3 to the guest while the couch F2 chord (Select + R3) is held.
                gpButtons = static_cast<uint16_t>(gpButtons | kPadBtnR3);
            }
            state.buttons = static_cast<uint16_t>(state.buttons & gpButtons);
            state.lx = gp.lx;
            state.ly = gp.ly;
            state.rx = gp.rx;
            state.ry = gp.ry;
            if (gp.hasAnalogTriggers)
            {
                state.l2Pressure = gp.l2Pressure;
                state.r2Pressure = gp.r2Pressure;
                state.hasAnalogTriggers = true;
            }
        }

        void applySnapshotKeyboardState(PadInputState &state, int port, bool allowAnalog, const HostInputSnapshot &snap)
        {
            if (port != 0 || !snap.polled || !snap.windowReady || !snap.windowFocused ||
                g_padUiCapturesInput.load(std::memory_order_acquire))
            {
                return;
            }

            const int64_t nowMs = steadyNowMs();
            const PadControlPreset preset = static_cast<PadControlPreset>(g_padControlPreset.load(std::memory_order_acquire));

            std::array<std::vector<PadHostBinding>, static_cast<size_t>(PadAction::Count)> activeBindings;
            {
                std::lock_guard<std::mutex> lock(g_padBindingsMutex);
                for (size_t i = 0; i < static_cast<size_t>(PadAction::Count); ++i)
                {
                    if (g_hasCustomPadBinding[i])
                        activeBindings[i] = g_customPadBindings[i];
                    else
                        activeBindings[i] = presetBindingsForAction(preset, static_cast<PadAction>(i));
                }
            }

            auto actionDown = [&](PadAction action) -> bool
            {
                const auto &list = activeBindings[static_cast<size_t>(action)];
                for (const PadHostBinding &b : list)
                {
                    if (isHostBindingActiveSnapshot(b, snap, nowMs))
                        return true;
                }
                return false;
            };

            setButton(state, kPadBtnUp, actionDown(PadAction::Up));
            setButton(state, kPadBtnDown, actionDown(PadAction::Down));
            setButton(state, kPadBtnLeft, actionDown(PadAction::Left));
            setButton(state, kPadBtnRight, actionDown(PadAction::Right));

            setButton(state, kPadBtnSquare, actionDown(PadAction::Square));
            setButton(state, kPadBtnCross, actionDown(PadAction::Cross));
            setButton(state, kPadBtnCircle, actionDown(PadAction::Circle));
            setButton(state, kPadBtnTriangle, actionDown(PadAction::Triangle));

            setButton(state, kPadBtnL1, actionDown(PadAction::L1));
            setButton(state, kPadBtnR1, actionDown(PadAction::R1));
            setButton(state, kPadBtnL2, actionDown(PadAction::L2));
            setButton(state, kPadBtnR2, actionDown(PadAction::R2));

            setButton(state, kPadBtnStart, actionDown(PadAction::Start));
            setButton(state, kPadBtnSelect, actionDown(PadAction::Select));
            setButton(state, kPadBtnL3, actionDown(PadAction::L3));
            setButton(state, kPadBtnR3, actionDown(PadAction::R3));

            if (!allowAnalog)
            {
                return;
            }

            float ax = 0.0f;
            float ay = 0.0f;
            if (actionDown(PadAction::LsRight))
                ax += 1.0f;
            if (actionDown(PadAction::LsLeft))
                ax -= 1.0f;
            if (actionDown(PadAction::LsDown))
                ay += 1.0f;
            if (actionDown(PadAction::LsUp))
                ay -= 1.0f;

            if (ax != 0.0f || ay != 0.0f)
            {
                const float mag = std::hypot(ax, ay);
                if (mag > 1.0f)
                {
                    ax /= mag;
                    ay /= mag;
                }
                state.lx = axisToByte(ax);
                state.ly = axisToByte(ay);
            }

            float rax = 0.0f;
            float ray = 0.0f;
            if (actionDown(PadAction::RsRight))
                rax += 1.0f;
            if (actionDown(PadAction::RsLeft))
                rax -= 1.0f;
            if (actionDown(PadAction::RsDown))
                ray += 1.0f;
            if (actionDown(PadAction::RsUp))
                ray -= 1.0f;
            if (rax != 0.0f || ray != 0.0f)
            {
                const float mag = std::hypot(rax, ray);
                if (mag > 1.0f)
                {
                    rax /= mag;
                    ray /= mag;
                }
                state.rx = axisToByte(rax);
                state.ry = axisToByte(ray);
            }
        }

        void applyMouseCameraState(PadInputState &state, bool allowAnalog)
        {
            if (!allowAnalog || g_padUiCapturesInput.load(std::memory_order_acquire))
            {
                return;
            }
            const uint32_t packed = g_mouseStickPacked.load(std::memory_order_acquire);
            if ((packed & 0x10000u) != 0u && state.rx == kPadAnalogCenter && state.ry == kPadAnalogCenter)
            {
                state.rx = static_cast<uint8_t>(packed & 0xFFu);
                state.ry = static_cast<uint8_t>((packed >> 8) & 0xFFu);
            }
        }

        void resetPadStateLocked()
        {
            stopAllRumbleLocked();
            for (PadPortState &portState : g_padPorts)
            {
                portState = PadPortState{};
            }
        }

        PadPortState *lookupPadPortStateLocked(int port, int slot)
        {
            if (port < 0 || port >= static_cast<int>(kPadPortCount))
            {
                return nullptr;
            }
            if (slot < 0 || slot >= static_cast<int>(kPadSlotCount))
            {
                return nullptr;
            }
            return &g_padPorts[port];
        }

        void initializePadPortLocked(PadPortState &portState, uint32_t dmaAddr)
        {
            portState.open = true;
            portState.analogMode = false;  // real pads open DIGITAL
            portState.pressureEnabled = false;
            portState.buttonMask = 0xFFFFu;
            portState.dmaAddr = dmaAddr;
            portState.reqState = 0u;
            portState.transientState = 0u;
        }

        void queueExecCmdStateLocked(PadPortState &portState)
        {
            portState.transientState = static_cast<uint32_t>(kPadStateExecCmd);
        }

        uint8_t pressureValue(const PadInputState &state, const PadPortState &portState, uint16_t mask)
        {
            if (!portState.pressureEnabled)
            {
                return 0u;
            }
            if ((portState.buttonMask & mask) == 0u)
            {
                return 0u;
            }
            return ((state.buttons & mask) == 0u) ? 0xFFu : 0u;
        }

        uint8_t triggerPressureValue(const PadInputState &state,
                                     const PadPortState &portState,
                                     uint16_t mask,
                                     uint8_t analogPressure)
        {
            if (!portState.pressureEnabled || (portState.buttonMask & mask) == 0u)
            {
                return 0u;
            }
            const uint8_t digitalVal = ((state.buttons & mask) == 0u) ? 0xFFu : 0u;
            if (!state.hasAnalogTriggers)
            {
                return digitalVal;
            }
            return (analogPressure > 0u) ? analogPressure : digitalVal;
        }

        void fillPadStatus(uint8_t *data, const PadInputState &state, const PadPortState &portState)
        {
            std::memset(data, 0, 32);
            data[1] = portState.analogMode ? (portState.pressureEnabled ? static_cast<uint8_t>(0x79u) : kPadModeDualShock) : kPadModeDigital;
            data[2] = static_cast<uint8_t>(state.buttons & 0xFFu);
            data[3] = static_cast<uint8_t>((state.buttons >> 8) & 0xFFu);
            data[4] = state.rx;
            data[5] = state.ry;
            data[6] = state.lx;
            data[7] = state.ly;
            data[8] = pressureValue(state, portState, kPadBtnRight);
            data[9] = pressureValue(state, portState, kPadBtnLeft);
            data[10] = pressureValue(state, portState, kPadBtnUp);
            data[11] = pressureValue(state, portState, kPadBtnDown);
            data[12] = pressureValue(state, portState, kPadBtnTriangle);
            data[13] = pressureValue(state, portState, kPadBtnCircle);
            data[14] = pressureValue(state, portState, kPadBtnCross);
            data[15] = pressureValue(state, portState, kPadBtnSquare);
            data[16] = pressureValue(state, portState, kPadBtnL1);
            data[17] = triggerPressureValue(state, portState, kPadBtnL2, state.l2Pressure);
            data[18] = pressureValue(state, portState, kPadBtnR1);
            data[19] = triggerPressureValue(state, portState, kPadBtnR2, state.r2Pressure);
        }

        bool readPadPortData(int port, int slot, PS2Runtime *runtime, uint8_t *outData, uint32_t dataAddr)
        {
            if (!outData)
            {
                return false;
            }

            PadPortState portState;
            {
                std::lock_guard<std::mutex> lock(g_padStateMutex);
                const PadPortState *sharedPortState = lookupPadPortStateLocked(port, slot);
                if (!sharedPortState || !sharedPortState->open)
                {
                    return false;
                }
                portState = *sharedPortState;
            }

            PadInputState state;
            bool useOverride = false;
            {
                std::lock_guard<std::mutex> lock(g_padOverrideMutex);
                if (g_padOverrideEnabled)
                {
                    state = g_padOverrideState;
                    useOverride = true;
                }
            }

            bool usedBackend = false;
            if (!useOverride && !g_padUiCapturesInput.load(std::memory_order_acquire))
            {
                uint8_t backendData[32]{};
                if (runtime && runtime->padBackend().readState(port, slot, backendData, sizeof(backendData)))
                {
                    state.buttons = static_cast<uint16_t>(backendData[2] | (backendData[3] << 8));
                    state.rx = backendData[4];
                    state.ry = backendData[5];
                    state.lx = backendData[6];
                    state.ly = backendData[7];
                    usedBackend = true;
                }
                else
                {
                    HostInputSnapshot snap{};
                    {
                        std::lock_guard<std::mutex> lock(g_hostInputMutex);
                        snap = g_hostInputSnapshot;
                    }
                    if (snap.polled)
                    {
                        applySnapshotGamepadState(state, port, snap);
                        applySnapshotKeyboardState(state, port, portState.analogMode, snap);
                        if (port == 0)
                        {
                            applyMouseCameraState(state, portState.analogMode);
                        }
                    }
                }
            }

            fillPadStatus(outData, state, portState);

            {
                std::lock_guard<std::mutex> lock(g_padStateMutex);
                if (PadPortState *sharedPortState = lookupPadPortStateLocked(port, slot))
                {
                    sharedPortState->lastInput = state;
                    std::memcpy(sharedPortState->lastData, outData, sizeof(sharedPortState->lastData));
                    sharedPortState->lastUsedOverride = useOverride;
                    sharedPortState->lastUsedBackend = usedBackend;
                    sharedPortState->lastReadOk = true;
                    sharedPortState->lastReadDataAddr = dataAddr;
                    ++sharedPortState->readCount;
                }
            }

            return true;
        }

        template <typename T>
        void appendPodLe(std::vector<uint8_t> &out, T value)
        {
            const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&value);
            out.insert(out.end(), bytes, bytes + sizeof(T));
        }

        template <typename T>
        bool readPodLe(const uint8_t *data, size_t size, size_t &cursor, T &out)
        {
            if (!data || cursor > size || (size - cursor) < sizeof(T))
            {
                return false;
            }
            std::memcpy(&out, data + cursor, sizeof(T));
            cursor += sizeof(T);
            return true;
        }
    }

    void PadSyncCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void scePadEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            resetPadStateLocked();
        }
        setReturnS32(ctx, 1);
    }

    void scePadEnterPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->pressureEnabled = true;
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadExitPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->pressureEnabled = false;
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadGetButtonMask(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        const uint16_t mask = portState ? portState->buttonMask : 0xFFFFu;
        setReturnS32(ctx, static_cast<int32_t>(mask));
    }

    void scePadGetDmaStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        const uint32_t dmaAddr = portState ? portState->dmaAddr : getRegU32(ctx, 6);
        setReturnU32(ctx, dmaAddr);
    }

    void scePadGetFrameCount(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnU32(ctx, g_padFrameCount.fetch_add(1u, std::memory_order_acq_rel));
    }

    void scePadGetModVersion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // Arbitrary non-zero module version.
        setReturnS32(ctx, 0x0200);
    }

    void scePadGetPortMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 2);
    }

    void scePadGetReqState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        setReturnS32(ctx, static_cast<int32_t>(portState ? portState->reqState : 0u));
    }

    void scePadGetSlotMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // Most games use one slot unless multitap is active.
        setReturnS32(ctx, 1);
    }

    void scePadGetState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        int32_t state = kPadStateDisconnected;
        if (portState && portState->open)
        {
            if (portState->transientState != 0u)
            {
                state = static_cast<int32_t>(portState->transientState);
                portState->transientState = 0u;
            }
            else
            {
                state = kPadStateStable;
            }
        }
        setReturnS32(ctx, state);
    }

    void scePadInfoAct(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t act = static_cast<int32_t>(getRegU32(ctx, 6));
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        if (act < 0)
        {
            setReturnS32(ctx, 2); // small + large motors
            return;
        }
        setReturnS32(ctx, (act < 2) ? 1 : 0);
    }

    void scePadInfoComb(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // No combined modes reported.
        setReturnS32(ctx, 0);
    }

    void scePadInfoMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;

        const int32_t infoMode = static_cast<int32_t>(getRegU32(ctx, 6)); // a2
        const int32_t index = static_cast<int32_t>(getRegU32(ctx, 7));    // a3
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        const int32_t currentId = portState->analogMode ? kPadTypeDualShock : kPadTypeDigital;
        switch (infoMode)
        {
        case 1: // PAD_MODECURID
            setReturnS32(ctx, currentId);
            return;
        case 2: // PAD_MODECUREXID
            setReturnS32(ctx, kPadTypeDualShock);
            return;
        case 3: // PAD_MODECUROFFS
            setReturnS32(ctx, portState->analogMode ? 1 : 0);
            return;
        case 4: // PAD_MODETABLE
            if (index == -1)
            {
                setReturnS32(ctx, 2); // Digital (4) + DualShock (7)
            }
            else if (index == 0)
            {
                setReturnS32(ctx, kPadTypeDigital);
            }
            else if (index == 1)
            {
                setReturnS32(ctx, kPadTypeDualShock);
            }
            else
            {
                setReturnS32(ctx, 0);
            }
            return;
        default:
            setReturnS32(ctx, 0);
            return;
        }
    }

    void scePadInfoPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        setReturnS32(ctx, (portState && portState->open) ? 1 : 0);
    }

    void scePadInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            resetPadStateLocked();
        }
        setReturnS32(ctx, 1);
    }

    void scePadInit2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        scePadInit(rdram, ctx, runtime);
    }

    void scePadPortClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        PadPortState *portState = lookupPadPortStateLocked(port, slot);
        if (!portState)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->open = false;
        portState->pressureEnabled = false;
        portState->reqState = 0u;
        portState->transientState = 0u;
        portState->rumbleSmall = 0u;
        portState->rumbleLarge = 0u;
        applyPortVibrationLocked(port, *portState);
        setReturnS32(ctx, 1);
    }

    void scePadPortOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t dmaAddr = getRegU32(ctx, 6);
        uint8_t *dmaStr = getMemPtr(rdram, dmaAddr);
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || (dmaAddr != 0u && !dmaStr))
        {
            setReturnS32(ctx, 0);
            return;
        }

        initializePadPortLocked(*portState, dmaAddr);
        if (dmaStr)
        {
            ps2TraceGuestRangeWrite(rdram, dmaAddr, 32u, "scePadPortOpen", ctx);
            std::memset(dmaStr, 0, 32);
        }
        setReturnS32(ctx, 1);
    }

    void scePadRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        const uint32_t dataAddr = getRegU32(ctx, 6);
        uint8_t *data = getMemPtr(rdram, dataAddr);
        if (!data)
        {
            setReturnS32(ctx, 0);
            return;
        }

        ps2TraceGuestRangeWrite(rdram, dataAddr, 32u, "scePadRead", ctx);
        if (!readPadPortData(port, slot, runtime, data, dataAddr))
        {
            setReturnS32(ctx, 0);
            return;
        }

        PS2_IF_AGRESSIVE_LOGS({
            if (g_padReadLogCount < 48)
            {
                bool enterDown = false;
                bool gamepadStartPressed = false;
                {
                    std::lock_guard<std::mutex> lock(g_hostInputMutex);
                    if (g_hostInputSnapshot.polled)
                    {
                        enterDown = (g_hostInputSnapshot.keyDown[static_cast<size_t>(KEY_ENTER)] != 0u);
                        gamepadStartPressed = g_hostInputSnapshot.gamepads[0].connected &&
                                              ((g_hostInputSnapshot.gamepads[0].buttons & kPadBtnStart) == 0u);
                    }
                }
                const bool startPressed = (data[2] != 0xFFu || data[3] != 0xFFu ||
                                           enterDown || gamepadStartPressed);
                if (startPressed)
                {
                    const uint32_t guestButtons =
                        (static_cast<uint32_t>(static_cast<uint8_t>(data[2] ^ 0xFFu)) << 8) |
                        static_cast<uint32_t>(static_cast<uint8_t>(data[3] ^ 0xFFu));
                    std::printf("[padread] port=%d slot=%d data2=0x%02x data3=0x%02x guestButtons=0x%04x enter=%d gamepadStart=%d\n",
                                port, slot, data[2], data[3], guestButtons,
                                enterDown ? 1 : 0, gamepadStartPressed ? 1 : 0);
                    ++g_padReadLogCount;
                }
            }
        });

        setReturnS32(ctx, 1);
    }

    void scePadReqIntToStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t state = getRegU32(ctx, 4);
        const uint32_t strAddr = getRegU32(ctx, 5);
        char *buf = reinterpret_cast<char *>(getMemPtr(rdram, strAddr));
        if (!buf)
        {
            setReturnS32(ctx, -1);
            return;
        }

        const char *text = (state == 0) ? "COMPLETE" : "BUSY";
        std::strncpy(buf, text, 31);
        buf[31] = '\0';
        setReturnS32(ctx, 0);
    }

    void scePadSetActAlign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        const uint32_t dataAddr = getRegU32(ctx, 6);
        const uint8_t *alignBuf = getConstMemPtr(rdram, dataAddr);

        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(port, slot);
        if (!portState || !portState->open || !alignBuf)
        {
            setReturnS32(ctx, 0);
            return;
        }

        std::memcpy(portState->actAlign, alignBuf, sizeof(portState->actAlign));
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadSetActDirect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        const uint32_t dataAddr = getRegU32(ctx, 6);
        const uint8_t *actBuf = getConstMemPtr(rdram, dataAddr);

        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(port, slot);
        if (!portState || !portState->open || !actBuf)
        {
            setReturnS32(ctx, 0);
            return;
        }

        uint8_t smallVal = 0u;
        uint8_t largeVal = 0u;
        for (size_t i = 0; i < sizeof(portState->actAlign); ++i)
        {
            const uint8_t motorId = portState->actAlign[i];
            if (motorId == 0u)
            {
                // DualShock 2 small motor is binary (0 or 1); also tolerate 2..255 intensities.
                smallVal = (actBuf[i] == 1u) ? 255u : actBuf[i];
            }
            else if (motorId == 1u)
            {
                largeVal = actBuf[i];
            }
        }
        portState->rumbleSmall = smallVal;
        portState->rumbleLarge = largeVal;
        applyPortVibrationLocked(port, *portState);
        setReturnS32(ctx, 1);
    }

    void scePadSetButtonInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (portState && portState->open)
        {
            portState->buttonMask = static_cast<uint16_t>(getRegU32(ctx, 6));
            portState->reqState = 0u;
            queueExecCmdStateLocked(*portState);
        }
        setReturnS32(ctx, 1);
    }

    void scePadSetMainMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->analogMode = (getRegU32(ctx, 6) != 0u);
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadSetReqState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (portState && portState->open)
        {
            portState->reqState = static_cast<uint32_t>(getRegU32(ctx, 6) ? 1u : 0u);
            queueExecCmdStateLocked(*portState);
        }
        setReturnS32(ctx, 1);
    }

    void scePadSetVrefParam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 1);
    }

    void scePadSetWarningLevel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 0);
    }

    void scePadStateIntToStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t state = getRegU32(ctx, 4);
        const uint32_t strAddr = getRegU32(ctx, 5);
        char *buf = reinterpret_cast<char *>(getMemPtr(rdram, strAddr));
        if (!buf)
        {
            setReturnS32(ctx, -1);
            return;
        }

        const char *text = "UNKNOWN";
        if (state == 6)
        {
            text = "STABLE";
        }
        else if (state == 1)
        {
            text = "FINDPAD";
        }
        else if (state == 5)
        {
            text = "EXECCMD";
        }
        else if (state == 0)
        {
            text = "DISCONNECTED";
        }

        std::strncpy(buf, text, 31);
        buf[31] = '\0';
        setReturnS32(ctx, 0);
    }

    PadDebugSnapshot getPadDebugSnapshot()
    {
        PadDebugSnapshot snapshot{};
        {
            std::lock_guard<std::mutex> lock(g_padOverrideMutex);
            snapshot.overrideEnabled = g_padOverrideEnabled;
            snapshot.overrideButtons = g_padOverrideState.buttons;
            snapshot.overrideRx = g_padOverrideState.rx;
            snapshot.overrideRy = g_padOverrideState.ry;
            snapshot.overrideLx = g_padOverrideState.lx;
            snapshot.overrideLy = g_padOverrideState.ly;
        }

        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            snapshot.readLogCount = g_padReadLogCount;
            for (size_t port = 0; port < kPadDebugPortCount; ++port)
            {
                for (size_t slot = 0; slot < kPadDebugSlotCount; ++slot)
                {
                    const PadPortState &src = g_padPorts[port];
                    PadDebugPortSnapshot &dst = snapshot.ports[port][slot];
                    dst.open = src.open;
                    dst.analogMode = src.analogMode;
                    dst.pressureEnabled = src.pressureEnabled;
                    dst.lastUsedOverride = src.lastUsedOverride;
                    dst.lastUsedBackend = src.lastUsedBackend;
                    dst.lastReadOk = src.lastReadOk;
                    dst.buttonMask = src.buttonMask;
                    dst.lastButtons = src.lastInput.buttons;
                    dst.dmaAddr = src.dmaAddr;
                    dst.reqState = src.reqState;
                    dst.readCount = src.readCount;
                    dst.lastReadDataAddr = src.lastReadDataAddr;
                    dst.rx = src.lastInput.rx;
                    dst.ry = src.lastInput.ry;
                    dst.lx = src.lastInput.lx;
                    dst.ly = src.lastInput.ly;
                    std::memcpy(dst.lastData, src.lastData, sizeof(dst.lastData));
                }
            }
        }
        return snapshot;
    }

    void setPadOverrideState(uint16_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry)
    {
        std::lock_guard<std::mutex> lock(g_padOverrideMutex);
        g_padOverrideEnabled = true;
        g_padOverrideState.buttons = buttons;
        g_padOverrideState.lx = lx;
        g_padOverrideState.ly = ly;
        g_padOverrideState.rx = rx;
        g_padOverrideState.ry = ry;
    }

    void clearPadOverrideState()
    {
        std::lock_guard<std::mutex> lock(g_padOverrideMutex);
        g_padOverrideEnabled = false;
        g_padOverrideState = PadInputState{};
    }

    void setPadRumbleEnabled(bool enabled)
    {
        g_padRumbleEnabled.store(enabled, std::memory_order_release);
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        for (size_t i = 0; i < kPadPortCount; ++i)
        {
            applyPortVibrationLocked(static_cast<int>(i), g_padPorts[i], !enabled);
        }
    }

    bool padRumbleEnabled()
    {
        return g_padRumbleEnabled.load(std::memory_order_acquire);
    }

    void stopPadRumble()
    {
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        stopAllRumbleLocked();
    }

    PadRumbleState getPadRumbleState(int port)
    {
        PadRumbleState out{};
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        if (const PadPortState *portState = lookupPadPortStateLocked(port, 0))
        {
            out.smallMotor = portState->rumbleSmall;
            out.largeMotor = portState->rumbleLarge;
            std::memcpy(out.actAlign, portState->actAlign, sizeof(out.actAlign));
        }
        return out;
    }

    void setPadDeadzone(float deadzone)
    {
        const float clamped = std::isfinite(deadzone) ? std::clamp(deadzone, 0.0f, 0.50f) : 0.12f;
        g_padDeadzone.store(clamped, std::memory_order_release);
    }

    float padDeadzone()
    {
        return g_padDeadzone.load(std::memory_order_acquire);
    }

    void applyPadRadialDeadzone(float x, float y, float deadzone, uint8_t &outX, uint8_t &outY)
    {
        if (!std::isfinite(x) || !std::isfinite(y))
        {
            outX = kPadAnalogCenter;
            outY = kPadAnalogCenter;
            return;
        }
        const float dz = std::isfinite(deadzone) ? std::clamp(deadzone, 0.0f, 0.50f) : 0.12f;
        const float mag = std::hypot(x, y);
        if (mag <= dz || mag <= 1e-6f)
        {
            outX = kPadAnalogCenter;
            outY = kPadAnalogCenter;
            return;
        }
        const float denom = std::max(1.0f - dz, 1e-4f);
        const float scaledMag = std::clamp((mag - dz) / denom, 0.0f, 1.0f);
        const float invMag = 1.0f / mag;
        outX = axisToByte(x * invMag * scaledMag);
        outY = axisToByte(y * invMag * scaledMag);
    }

    bool parsePadActionName(const std::string &name, PadAction &outAction)
    {
        const std::string n = normalizeTokenAscii(name);
        if (n == "up" || n == "dpadup") { outAction = PadAction::Up; return true; }
        if (n == "down" || n == "dpaddown") { outAction = PadAction::Down; return true; }
        if (n == "left" || n == "dpadleft") { outAction = PadAction::Left; return true; }
        if (n == "right" || n == "dpadright") { outAction = PadAction::Right; return true; }
        if (n == "square") { outAction = PadAction::Square; return true; }
        if (n == "cross" || n == "x") { outAction = PadAction::Cross; return true; }
        if (n == "circle" || n == "o") { outAction = PadAction::Circle; return true; }
        if (n == "triangle") { outAction = PadAction::Triangle; return true; }
        if (n == "l1") { outAction = PadAction::L1; return true; }
        if (n == "r1") { outAction = PadAction::R1; return true; }
        if (n == "l2") { outAction = PadAction::L2; return true; }
        if (n == "r2") { outAction = PadAction::R2; return true; }
        if (n == "start") { outAction = PadAction::Start; return true; }
        if (n == "select") { outAction = PadAction::Select; return true; }
        if (n == "l3") { outAction = PadAction::L3; return true; }
        if (n == "r3") { outAction = PadAction::R3; return true; }
        if (n == "lsup" || n == "leftstickup" || n == "moveup") { outAction = PadAction::LsUp; return true; }
        if (n == "lsdown" || n == "leftstickdown" || n == "movedown") { outAction = PadAction::LsDown; return true; }
        if (n == "lsleft" || n == "leftstickleft" || n == "moveleft") { outAction = PadAction::LsLeft; return true; }
        if (n == "lsright" || n == "leftstickright" || n == "moveright") { outAction = PadAction::LsRight; return true; }
        if (n == "rsup" || n == "rightstickup" || n == "camup") { outAction = PadAction::RsUp; return true; }
        if (n == "rsdown" || n == "rightstickdown" || n == "camdown") { outAction = PadAction::RsDown; return true; }
        if (n == "rsleft" || n == "rightstickleft" || n == "camleft") { outAction = PadAction::RsLeft; return true; }
        if (n == "rsright" || n == "rightstickright" || n == "camright") { outAction = PadAction::RsRight; return true; }
        return false;
    }

    const char *padActionName(PadAction action) noexcept
    {
        switch (action)
        {
        case PadAction::Up:       return "up";
        case PadAction::Down:     return "down";
        case PadAction::Left:     return "left";
        case PadAction::Right:    return "right";
        case PadAction::Square:   return "square";
        case PadAction::Cross:    return "cross";
        case PadAction::Circle:   return "circle";
        case PadAction::Triangle: return "triangle";
        case PadAction::L1:       return "l1";
        case PadAction::R1:       return "r1";
        case PadAction::L2:       return "l2";
        case PadAction::R2:       return "r2";
        case PadAction::Start:    return "start";
        case PadAction::Select:   return "select";
        case PadAction::L3:       return "l3";
        case PadAction::R3:       return "r3";
        case PadAction::LsUp:     return "ls_up";
        case PadAction::LsDown:   return "ls_down";
        case PadAction::LsLeft:   return "ls_left";
        case PadAction::LsRight:  return "ls_right";
        case PadAction::RsUp:     return "rs_up";
        case PadAction::RsDown:   return "rs_down";
        case PadAction::RsLeft:   return "rs_left";
        case PadAction::RsRight:  return "rs_right";
        default:                  return "";
        }
    }

    bool parsePadHostToken(const std::string &token, PadHostBinding &outBinding)
    {
        const std::string n = normalizeTokenAscii(token);
        if (n.empty())
            return false;

        if (n == "mouseleft" || n == "lmb" || n == "mouse1") { outBinding = {PadHostBinding::Kind::MouseButton, MOUSE_BUTTON_LEFT}; return true; }
        if (n == "mouseright" || n == "rmb" || n == "mouse2") { outBinding = {PadHostBinding::Kind::MouseButton, MOUSE_BUTTON_RIGHT}; return true; }
        if (n == "mousemiddle" || n == "mmb" || n == "mouse3") { outBinding = {PadHostBinding::Kind::MouseButton, MOUSE_BUTTON_MIDDLE}; return true; }
        if (n == "mouseside" || n == "mb4" || n == "mouse4") { outBinding = {PadHostBinding::Kind::MouseButton, MOUSE_BUTTON_SIDE}; return true; }
        if (n == "mouseextra" || n == "mb5" || n == "mouse5") { outBinding = {PadHostBinding::Kind::MouseButton, MOUSE_BUTTON_EXTRA}; return true; }
        if (n == "wheelup" || n == "mousewheelup" || n == "scrollup") { outBinding = {PadHostBinding::Kind::WheelUp, 0}; return true; }
        if (n == "wheeldown" || n == "mousewheeldown" || n == "scrolldown") { outBinding = {PadHostBinding::Kind::WheelDown, 0}; return true; }

        if (n.size() == 1u && n[0] >= 'a' && n[0] <= 'z')
        {
            outBinding = {PadHostBinding::Kind::Key, KEY_A + (n[0] - 'a')};
            return true;
        }
        if (n.size() == 1u && n[0] >= '0' && n[0] <= '9')
        {
            outBinding = {PadHostBinding::Kind::Key, KEY_ZERO + (n[0] - '0')};
            return true;
        }

        struct NamedKey { const char *name; int code; };
        static constexpr NamedKey kNamedKeys[] = {
            {"space", KEY_SPACE}, {"spacebar", KEY_SPACE},
            {"enter", KEY_ENTER}, {"return", KEY_ENTER},
            {"tab", KEY_TAB},
            {"backspace", KEY_BACKSPACE}, {"bs", KEY_BACKSPACE},
            {"escape", KEY_ESCAPE}, {"esc", KEY_ESCAPE},
            {"up", KEY_UP}, {"arrowup", KEY_UP},
            {"down", KEY_DOWN}, {"arrowdown", KEY_DOWN},
            {"left", KEY_LEFT}, {"arrowleft", KEY_LEFT},
            {"right", KEY_RIGHT}, {"arrowright", KEY_RIGHT},
            {"leftshift", KEY_LEFT_SHIFT}, {"lshift", KEY_LEFT_SHIFT},
            {"rightshift", KEY_RIGHT_SHIFT}, {"rshift", KEY_RIGHT_SHIFT},
            {"leftctrl", KEY_LEFT_CONTROL}, {"leftcontrol", KEY_LEFT_CONTROL}, {"lctrl", KEY_LEFT_CONTROL},
            {"rightctrl", KEY_RIGHT_CONTROL}, {"rightcontrol", KEY_RIGHT_CONTROL}, {"rctrl", KEY_RIGHT_CONTROL},
            {"leftalt", KEY_LEFT_ALT}, {"lalt", KEY_LEFT_ALT},
            {"rightalt", KEY_RIGHT_ALT}, {"ralt", KEY_RIGHT_ALT},
            {"insert", KEY_INSERT}, {"delete", KEY_DELETE}, {"del", KEY_DELETE},
            {"home", KEY_HOME}, {"end", KEY_END},
            {"pageup", KEY_PAGE_UP}, {"pgup", KEY_PAGE_UP},
            {"pagedown", KEY_PAGE_DOWN}, {"pgdn", KEY_PAGE_DOWN},
            {"minus", KEY_MINUS}, {"equal", KEY_EQUAL},
            {"comma", KEY_COMMA}, {"period", KEY_PERIOD},
            {"slash", KEY_SLASH}, {"semicolon", KEY_SEMICOLON},
            {"apostrophe", KEY_APOSTROPHE}, {"grave", KEY_GRAVE},
            {"leftbracket", KEY_LEFT_BRACKET}, {"rightbracket", KEY_RIGHT_BRACKET},
            {"backslash", KEY_BACKSLASH},
            {"kp0", KEY_KP_0}, {"kp1", KEY_KP_1}, {"kp2", KEY_KP_2}, {"kp3", KEY_KP_3}, {"kp4", KEY_KP_4},
            {"kp5", KEY_KP_5}, {"kp6", KEY_KP_6}, {"kp7", KEY_KP_7}, {"kp8", KEY_KP_8}, {"kp9", KEY_KP_9},
            {"kpenter", KEY_KP_ENTER},
            {"f1", KEY_F1}, {"f2", KEY_F2}, {"f3", KEY_F3}, {"f4", KEY_F4},
            {"f5", KEY_F5}, {"f6", KEY_F6}, {"f7", KEY_F7}, {"f8", KEY_F8},
            {"f9", KEY_F9}, {"f10", KEY_F10}, {"f11", KEY_F11}, {"f12", KEY_F12},
        };
        for (const NamedKey &nk : kNamedKeys)
        {
            if (n == nk.name)
            {
                outBinding = {PadHostBinding::Kind::Key, nk.code};
                return true;
            }
        }
        return false;
    }

    std::string formatPadHostToken(const PadHostBinding &binding)
    {
        if (binding.kind == PadHostBinding::Kind::WheelUp)
            return "WheelUp";
        if (binding.kind == PadHostBinding::Kind::WheelDown)
            return "WheelDown";
        if (binding.kind == PadHostBinding::Kind::MouseButton)
        {
            switch (binding.code)
            {
            case MOUSE_BUTTON_LEFT:   return "MouseLeft";
            case MOUSE_BUTTON_RIGHT:  return "MouseRight";
            case MOUSE_BUTTON_MIDDLE: return "MouseMiddle";
            case MOUSE_BUTTON_SIDE:   return "MouseSide";
            case MOUSE_BUTTON_EXTRA:  return "MouseExtra";
            default:                  return "";
            }
        }
        if (binding.code >= KEY_A && binding.code <= KEY_Z)
            return std::string(1u, static_cast<char>('A' + (binding.code - KEY_A)));
        if (binding.code >= KEY_ZERO && binding.code <= KEY_NINE)
            return std::string(1u, static_cast<char>('0' + (binding.code - KEY_ZERO)));
        if (binding.code >= KEY_KP_0 && binding.code <= KEY_KP_9)
            return std::string("KP") + static_cast<char>('0' + (binding.code - KEY_KP_0));
        switch (binding.code)
        {
        case KEY_SPACE:         return "Space";
        case KEY_ENTER:         return "Enter";
        case KEY_KP_ENTER:      return "KPEnter";
        case KEY_TAB:           return "Tab";
        case KEY_BACKSPACE:     return "Backspace";
        case KEY_ESCAPE:        return "Escape";
        case KEY_UP:            return "Up";
        case KEY_DOWN:          return "Down";
        case KEY_LEFT:          return "Left";
        case KEY_RIGHT:         return "Right";
        case KEY_LEFT_SHIFT:    return "LeftShift";
        case KEY_RIGHT_SHIFT:   return "RightShift";
        case KEY_LEFT_CONTROL:  return "LeftCtrl";
        case KEY_RIGHT_CONTROL: return "RightCtrl";
        case KEY_LEFT_ALT:      return "LeftAlt";
        case KEY_RIGHT_ALT:     return "RightAlt";
        case KEY_INSERT:        return "Insert";
        case KEY_DELETE:        return "Delete";
        case KEY_HOME:          return "Home";
        case KEY_END:           return "End";
        case KEY_PAGE_UP:       return "PageUp";
        case KEY_PAGE_DOWN:     return "PageDown";
        case KEY_MINUS:         return "Minus";
        case KEY_EQUAL:         return "Equal";
        case KEY_COMMA:         return "Comma";
        case KEY_PERIOD:        return "Period";
        case KEY_SLASH:         return "Slash";
        case KEY_SEMICOLON:     return "Semicolon";
        case KEY_APOSTROPHE:    return "Apostrophe";
        case KEY_GRAVE:         return "Grave";
        case KEY_LEFT_BRACKET:  return "LeftBracket";
        case KEY_RIGHT_BRACKET: return "RightBracket";
        case KEY_BACKSLASH:     return "Backslash";
        default:                return "";
        }
    }

    std::vector<PadHostBinding> parsePadBindingList(const std::string &csv)
    {
        std::vector<PadHostBinding> out;
        size_t start = 0u;
        while (start <= csv.size())
        {
            const size_t comma = csv.find(',', start);
            const std::string part = (comma == std::string::npos)
                                         ? csv.substr(start)
                                         : csv.substr(start, comma - start);
            PadHostBinding b{};
            if (parsePadHostToken(part, b))
            {
                if (std::find(out.begin(), out.end(), b) == out.end())
                    out.push_back(b);
            }
            if (comma == std::string::npos)
                break;
            start = comma + 1u;
        }
        return out;
    }

    void setPadControlPreset(PadControlPreset preset)
    {
        g_padControlPreset.store(static_cast<uint8_t>(preset), std::memory_order_release);
    }

    PadControlPreset padControlPreset()
    {
        return static_cast<PadControlPreset>(g_padControlPreset.load(std::memory_order_acquire));
    }

    void setPadCustomBindings(const std::map<std::string, std::string> &overrides)
    {
        std::lock_guard<std::mutex> lock(g_padBindingsMutex);
        g_hasCustomPadBinding.fill(false);
        for (auto &v : g_customPadBindings)
            v.clear();

        for (const auto &[k, v] : overrides)
        {
            PadAction act = PadAction::Count;
            if (!parsePadActionName(k, act) || act >= PadAction::Count)
                continue;
            auto parsed = parsePadBindingList(v);
            if (!parsed.empty())
            {
                g_customPadBindings[static_cast<size_t>(act)] = std::move(parsed);
                g_hasCustomPadBinding[static_cast<size_t>(act)] = true;
            }
        }
    }

    void clearPadCustomBindings()
    {
        std::lock_guard<std::mutex> lock(g_padBindingsMutex);
        g_hasCustomPadBinding.fill(false);
        for (auto &v : g_customPadBindings)
            v.clear();
    }

    void setPadActionCustomBinding(PadAction action, const std::string &csv)
    {
        if (action >= PadAction::Count)
        {
            return;
        }
        auto parsed = parsePadBindingList(csv);
        std::lock_guard<std::mutex> lock(g_padBindingsMutex);
        const size_t idx = static_cast<size_t>(action);
        if (parsed.empty())
        {
            g_hasCustomPadBinding[idx] = false;
            g_customPadBindings[idx].clear();
        }
        else
        {
            g_customPadBindings[idx] = std::move(parsed);
            g_hasCustomPadBinding[idx] = true;
        }
    }

    void resetPadActionCustomBinding(PadAction action)
    {
        if (action >= PadAction::Count)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(g_padBindingsMutex);
        const size_t idx = static_cast<size_t>(action);
        g_hasCustomPadBinding[idx] = false;
        g_customPadBindings[idx].clear();
    }

    std::map<std::string, std::string> getPadCustomBindings()
    {
        std::map<std::string, std::string> out;
        std::lock_guard<std::mutex> lock(g_padBindingsMutex);
        for (size_t i = 0u; i < static_cast<size_t>(PadAction::Count); ++i)
        {
            if (!g_hasCustomPadBinding[i] || g_customPadBindings[i].empty())
            {
                continue;
            }
            std::string csv;
            for (const PadHostBinding &b : g_customPadBindings[i])
            {
                const std::string tok = formatPadHostToken(b);
                if (tok.empty())
                {
                    continue;
                }
                if (!csv.empty())
                {
                    csv.push_back(',');
                }
                csv += tok;
            }
            if (!csv.empty())
            {
                out[padActionName(static_cast<PadAction>(i))] = std::move(csv);
            }
        }
        return out;
    }

    std::vector<PadHostBinding> getEffectivePadBindings(PadAction action)
    {
        if (action >= PadAction::Count)
            return {};
        const PadControlPreset preset = static_cast<PadControlPreset>(g_padControlPreset.load(std::memory_order_acquire));
        std::lock_guard<std::mutex> lock(g_padBindingsMutex);
        if (g_hasCustomPadBinding[static_cast<size_t>(action)])
            return g_customPadBindings[static_cast<size_t>(action)];
        return presetBindingsForAction(preset, action);
    }

    std::string formatPadBindingsSummary(PadAction action)
    {
        const auto bindings = getEffectivePadBindings(action);
        std::string out;
        for (const PadHostBinding &b : bindings)
        {
            const std::string tok = formatPadHostToken(b);
            if (tok.empty())
            {
                continue;
            }
            if (!out.empty())
            {
                out += ", ";
            }
            out += tok;
        }
        return out;
    }

    bool captureNextHostBinding(PadHostBinding &outBinding, bool &outCancelled)
    {
        outCancelled = false;
#if defined(PLATFORM_VITA) || defined(__ANDROID__)
        (void)outBinding;
        return false;
#else
        if (!IsWindowReady() || !IsWindowFocused())
        {
            return false;
        }

        if (IsKeyPressed(KEY_ESCAPE))
        {
            outCancelled = true;
            return false;
        }

        for (int k = 1; k < static_cast<int>(kHostMaxKeys); ++k)
        {
            if (k == KEY_ESCAPE || (k >= KEY_F1 && k <= KEY_F12))
            {
                continue;
            }
            if (IsKeyPressed(k))
            {
                const PadHostBinding candidate{PadHostBinding::Kind::Key, k};
                if (!formatPadHostToken(candidate).empty())
                {
                    outBinding = candidate;
                    return true;
                }
            }
        }

        static constexpr int kBindableMouseButtons[] = {
            MOUSE_BUTTON_LEFT,
            MOUSE_BUTTON_RIGHT,
            MOUSE_BUTTON_MIDDLE,
            MOUSE_BUTTON_SIDE,
            MOUSE_BUTTON_EXTRA,
        };
        for (int btn : kBindableMouseButtons)
        {
            if (IsMouseButtonPressed(btn))
            {
                outBinding = {PadHostBinding::Kind::MouseButton, btn};
                return true;
            }
        }

        const float wheel = GetMouseWheelMove();
        if (std::isfinite(wheel))
        {
            if (wheel > 0.05f)
            {
                outBinding = {PadHostBinding::Kind::WheelUp, 0};
                return true;
            }
            if (wheel < -0.05f)
            {
                outBinding = {PadHostBinding::Kind::WheelDown, 0};
                return true;
            }
        }

        return false;
#endif
    }

    void feedPadHostMouseWheel(float wheelDelta)
    {
        if (!std::isfinite(wheelDelta))
            return;
        constexpr int64_t kWheelPulseMs = 85;
        const int64_t nowMs = steadyNowMs();
        if (wheelDelta > 0.05f)
            g_wheelUpUntilMs.store(nowMs + kWheelPulseMs, std::memory_order_release);
        else if (wheelDelta < -0.05f)
            g_wheelDownUntilMs.store(nowMs + kWheelPulseMs, std::memory_order_release);
    }

    bool padIsHostWheelPulseActive(bool up)
    {
        const int64_t nowMs = steadyNowMs();
        return up ? (nowMs <= g_wheelUpUntilMs.load(std::memory_order_acquire))
                  : (nowMs <= g_wheelDownUntilMs.load(std::memory_order_acquire));
    }

    namespace
    {
        struct RepeatDirState
        {
            bool prev = false;
            int64_t nextRepeatMs = 0;
        };

        struct MenuNavTracker
        {
            std::mutex mutex;
            RepeatDirState up{};
            RepeatDirState down{};
            RepeatDirState left{};
            RepeatDirState right{};
            bool prevConfirm = false;
            bool prevCancel = false;
            bool prevTabPrev = false;
            bool prevTabNext = false;
            bool prevToggle = false;
        };

        MenuNavTracker &menuNavTracker()
        {
            static MenuNavTracker s_tracker;
            return s_tracker;
        }

        void resetMenuNavTracker()
        {
            MenuNavTracker &tracker = menuNavTracker();
            std::lock_guard<std::mutex> lock(tracker.mutex);
            tracker.up = RepeatDirState{};
            tracker.down = RepeatDirState{};
            tracker.left = RepeatDirState{};
            tracker.right = RepeatDirState{};
            tracker.prevConfirm = false;
            tracker.prevCancel = false;
            tracker.prevTabPrev = false;
            tracker.prevTabNext = false;
            tracker.prevToggle = false;
        }

        bool isMenuToggleChordDown(const HostInputSnapshot &snap) noexcept
        {
            if (!snap.polled || !snap.windowReady || !snap.windowFocused)
            {
                return false;
            }
            for (const HostGamepadSlotSnapshot &gp : snap.gamepads)
            {
                if (!gp.connected)
                {
                    continue;
                }
                const bool psOrGuide = gp.guideOrPsButton;
                const bool selectAndR3 = ((gp.buttons & kPadBtnSelect) == 0u) && ((gp.buttons & kPadBtnR3) == 0u);
                if (psOrGuide || selectAndR3)
                {
                    return true;
                }
            }
            return false;
        }

        void updateMenuToggleChordLocked(const HostInputSnapshot &snap) noexcept
        {
            const bool curDown = isMenuToggleChordDown(snap);
            g_menuToggleChordPending = (curDown && !g_menuToggleChordPrevDown);
            g_menuToggleChordPrevDown = curDown;
        }

        void clearDisconnectedPortState(const std::array<bool, kPadPortCount> &portChangedOrDisconnected)
        {
            bool anyReset = false;
            for (bool changed : portChangedOrDisconnected)
            {
                if (changed)
                {
                    anyReset = true;
                    break;
                }
            }
            if (!anyReset)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            for (size_t i = 0u; i < kPadPortCount; ++i)
            {
                if (!portChangedOrDisconnected[i])
                {
                    continue;
                }
                PadPortState &ps = g_padPorts[i];
                ps.lastInput = PadInputState{};
                ps.rumbleSmall = 0u;
                ps.rumbleLarge = 0u;
                ps.lastSentLeft = 0u;
                ps.lastSentRight = 0u;
                ps.hasSentVibration = false;
            }
        }
    }

    void pollHostPadInputs()
    {
        HostInputSnapshot snap{};
        snap.polled = true;
        const bool winReady = IsWindowReady();
        const bool winFocused = winReady && IsWindowFocused();
        snap.windowReady = winReady;
        snap.windowFocused = winFocused;

        if (winReady)
        {
            sonyHidStart();
            for (int k = 1; k < static_cast<int>(kHostMaxKeys); ++k)
            {
                snap.keyDown[static_cast<size_t>(k)] = IsKeyDown(k) ? 1u : 0u;
            }
            for (int b = 0; b < static_cast<int>(kHostMaxMouseButtons); ++b)
            {
                snap.mouseButtonDown[static_cast<size_t>(b)] = IsMouseButtonDown(b) ? 1u : 0u;
            }
        }

        const float dz = g_padDeadzone.load(std::memory_order_acquire);
        size_t outPort = 0u;

        // 1. Native Windows Sony HID (DualShock 4 / DualSense / DualSense Edge USB + Bluetooth).
        size_t sonyConnected = 0u;
        for (size_t s = 0u; s < kSonyHidMaxDevices; ++s)
        {
            SonyHidDeviceSnapshot dev{};
            if (!sonyHidGetDeviceSnapshot(s, dev) || !dev.connected)
            {
                continue;
            }
            ++sonyConnected;
            if (outPort >= kPadPortCount)
            {
                continue;
            }
            HostGamepadSlotSnapshot &slot = snap.gamepads[outPort++];
            slot.connected = true;
            slot.kind = mapSonyModelToControllerKind(dev.model);
            slot.transport = (dev.transport == SonyHidTransport::Bluetooth)
                                 ? PadControllerTransport::Bluetooth
                                 : PadControllerTransport::USB;
            slot.name = dev.name;
            slot.sonySlot = static_cast<int>(s);
            slot.buttons = dev.state.buttons;
            applyPadRadialDeadzone(byteToNormalizedAxis(dev.state.lx),
                                   byteToNormalizedAxis(dev.state.ly),
                                   dz, slot.lx, slot.ly);
            applyPadRadialDeadzone(byteToNormalizedAxis(dev.state.rx),
                                   byteToNormalizedAxis(dev.state.ry),
                                   dz, slot.rx, slot.ry);
            slot.l2Pressure = dev.state.l2Pressure;
            slot.r2Pressure = dev.state.r2Pressure;
            slot.hasAnalogTriggers = true;
            slot.guideOrPsButton = dev.state.psButton;
        }

        // 2. Native Windows XInput (dynamically loaded XInputGetStateEx ordinal 100 w/ fallback to XInputGetState).
        size_t xinputConnected = 0u;
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        if (winReady)
        {
            const XInputApi &xapi = getXInputApi();
            const PfnXInputGetState stateFn = xapi.getStateEx ? xapi.getStateEx : xapi.getState;
            if (stateFn)
            {
                for (unsigned long xi = 0u; xi < 4u; ++xi)
                {
                    XInputStateCompat xstate{};
                    if (stateFn(xi, &xstate) != 0u)
                    {
                        // ERROR_DEVICE_NOT_CONNECTED or error: clear stale rumble/connection state immediately.
                        g_xinputRumbleActive[static_cast<size_t>(xi)].store(false, std::memory_order_release);
                        g_xinputSlotConnected[static_cast<size_t>(xi)] = false;
                        continue;
                    }
                    const bool justReconnected = !g_xinputSlotConnected[static_cast<size_t>(xi)];
                    g_xinputSlotConnected[static_cast<size_t>(xi)] = true;
                    if (justReconnected)
                    {
                        writeXInputVibration(static_cast<int>(xi), 0u, 0u);
                    }
                    ++xinputConnected;
                    if (outPort >= kPadPortCount)
                    {
                        continue;
                    }
                    HostGamepadSlotSnapshot &slot = snap.gamepads[outPort++];
                    slot.connected = true;
                    slot.kind = PadControllerKind::XInput;
                    slot.transport = PadControllerTransport::USB;
                    slot.name = "Xbox Controller";
                    if (xapi.getCapabilities)
                    {
                        XInputCapabilitiesCompat caps{};
                        if (xapi.getCapabilities(xi, 1u, &caps) == 0u && (caps.Flags & 0x0002u) != 0u)
                        {
                            slot.transport = PadControllerTransport::Bluetooth;
                            slot.name = "Wireless Xbox Controller";
                        }
                    }
                    slot.xinputSlot = static_cast<int>(xi);

                    const XInputGamepadCompat &g = xstate.Gamepad;
                    uint16_t btns = 0xFFFFu;
                    auto press = [&btns](uint16_t mask, bool down) noexcept
                    {
                        if (down)
                            btns = static_cast<uint16_t>(btns & ~mask);
                    };
                    press(kPadBtnUp, (g.wButtons & 0x0001u) != 0u);
                    press(kPadBtnDown, (g.wButtons & 0x0002u) != 0u);
                    press(kPadBtnLeft, (g.wButtons & 0x0004u) != 0u);
                    press(kPadBtnRight, (g.wButtons & 0x0008u) != 0u);
                    press(kPadBtnStart, (g.wButtons & 0x0010u) != 0u);
                    press(kPadBtnSelect, (g.wButtons & 0x0020u) != 0u);
                    press(kPadBtnL3, (g.wButtons & 0x0040u) != 0u);
                    press(kPadBtnR3, (g.wButtons & 0x0080u) != 0u);
                    press(kPadBtnL1, (g.wButtons & 0x0100u) != 0u);
                    press(kPadBtnR1, (g.wButtons & 0x0200u) != 0u);
                    press(kPadBtnCross, (g.wButtons & 0x1000u) != 0u);
                    press(kPadBtnCircle, (g.wButtons & 0x2000u) != 0u);
                    press(kPadBtnSquare, (g.wButtons & 0x4000u) != 0u);
                    press(kPadBtnTriangle, (g.wButtons & 0x8000u) != 0u);
                    press(kPadBtnL2, g.bLeftTrigger >= 64u);
                    press(kPadBtnR2, g.bRightTrigger >= 64u);

                    slot.buttons = btns;
                    slot.l2Pressure = g.bLeftTrigger;
                    slot.r2Pressure = g.bRightTrigger;
                    slot.hasAnalogTriggers = true;
                    slot.guideOrPsButton = (g.wButtons & 0x0400u) != 0u; // XINPUT_GAMEPAD_GUIDE

                    const float lx = std::clamp(static_cast<float>(g.sThumbLX) / 32767.0f, -1.0f, 1.0f);
                    const float ly = std::clamp(-static_cast<float>(g.sThumbLY) / 32767.0f, -1.0f, 1.0f);
                    const float rx = std::clamp(static_cast<float>(g.sThumbRX) / 32767.0f, -1.0f, 1.0f);
                    const float ry = std::clamp(-static_cast<float>(g.sThumbRY) / 32767.0f, -1.0f, 1.0f);
                    applyPadRadialDeadzone(lx, ly, dz, slot.lx, slot.ly);
                    applyPadRadialDeadzone(rx, ry, dz, slot.rx, slot.ry);
                }
            }
        }
#endif

        // 3. Remaining non-Sony, non-XInput Raylib/GLFW gamepads.
        if (winReady)
        {
            for (int gp = 0; gp < 4; ++gp)
            {
                if (!IsGamepadAvailable(gp))
                {
                    g_raylibTriggerAxisInitialized[static_cast<size_t>(gp)] = false;
                    continue;
                }
                if (outPort >= kPadPortCount)
                {
                    continue;
                }

                const char *rawName = GetGamepadName(gp);
                const std::string nameStr = (rawName && rawName[0] != '\0') ? std::string(rawName) : std::string("Generic Gamepad");
                if (sonyConnected > 0u && isSonyRaylibGamepadName(nameStr))
                {
                    continue;
                }
                if (xinputConnected > 0u && isXInputRaylibGamepadName(nameStr))
                {
                    continue;
                }

                HostGamepadSlotSnapshot &slot = snap.gamepads[outPort++];
                slot.connected = true;
                slot.kind = classifyRaylibGamepadKind(nameStr);
                slot.transport = PadControllerTransport::None;
                slot.name = nameStr;
                slot.raylibSlot = gp;

                applyPadRadialDeadzone(GetGamepadAxisMovement(gp, GAMEPAD_AXIS_LEFT_X),
                                       GetGamepadAxisMovement(gp, GAMEPAD_AXIS_LEFT_Y),
                                       dz, slot.lx, slot.ly);
                applyPadRadialDeadzone(GetGamepadAxisMovement(gp, GAMEPAD_AXIS_RIGHT_X),
                                       GetGamepadAxisMovement(gp, GAMEPAD_AXIS_RIGHT_Y),
                                       dz, slot.rx, slot.ry);

                const float ltAxis = GetGamepadAxisMovement(gp, GAMEPAD_AXIS_LEFT_TRIGGER);
                const float rtAxis = GetGamepadAxisMovement(gp, GAMEPAD_AXIS_RIGHT_TRIGGER);
                bool &trigInit = g_raylibTriggerAxisInitialized[static_cast<size_t>(gp)];
                if (!trigInit && (ltAxis < -0.1f || ltAxis > 0.1f || rtAxis < -0.1f || rtAxis > 0.1f))
                {
                    trigInit = true;
                }
                const bool l2Down = IsGamepadButtonDown(gp, GAMEPAD_BUTTON_LEFT_TRIGGER_2) ||
                                    (trigInit && ltAxis > -0.5f);
                const bool r2Down = IsGamepadButtonDown(gp, GAMEPAD_BUTTON_RIGHT_TRIGGER_2) ||
                                    (trigInit && rtAxis > -0.5f);

                uint16_t btns = 0xFFFFu;
                auto press = [&btns](uint16_t mask, bool down) noexcept
                {
                    if (down)
                        btns = static_cast<uint16_t>(btns & ~mask);
                };
                press(kPadBtnUp, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_LEFT_FACE_UP));
                press(kPadBtnDown, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_LEFT_FACE_DOWN));
                press(kPadBtnLeft, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_LEFT_FACE_LEFT));
                press(kPadBtnRight, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_LEFT_FACE_RIGHT));
                press(kPadBtnCross, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_RIGHT_FACE_DOWN));
                press(kPadBtnCircle, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT));
                press(kPadBtnSquare, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_RIGHT_FACE_LEFT));
                press(kPadBtnTriangle, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_RIGHT_FACE_UP));
                press(kPadBtnL1, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_LEFT_TRIGGER_1));
                press(kPadBtnR1, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_RIGHT_TRIGGER_1));
                press(kPadBtnL2, l2Down);
                press(kPadBtnR2, r2Down);
                press(kPadBtnL3, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_LEFT_THUMB));
                press(kPadBtnR3, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_RIGHT_THUMB));
                press(kPadBtnSelect, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_MIDDLE_LEFT));
                press(kPadBtnStart, IsGamepadButtonDown(gp, GAMEPAD_BUTTON_MIDDLE_RIGHT));

                slot.buttons = btns;
                if (trigInit)
                {
                    slot.l2Pressure = static_cast<uint8_t>(std::lround(std::clamp((ltAxis + 1.0f) * 0.5f, 0.0f, 1.0f) * 255.0f));
                    slot.r2Pressure = static_cast<uint8_t>(std::lround(std::clamp((rtAxis + 1.0f) * 0.5f, 0.0f, 1.0f) * 255.0f));
                    slot.hasAnalogTriggers = true;
                }
                slot.guideOrPsButton = IsGamepadButtonDown(gp, GAMEPAD_BUTTON_MIDDLE);
            }
        }

        std::array<bool, kPadPortCount> portDisconnectedOrSwitched{};
        bool port0Disconnected = false;
        {
            std::lock_guard<std::mutex> lock(g_hostInputMutex);
            if (g_hostInputSnapshot.polled)
            {
                for (size_t i = 0u; i < kPadPortCount; ++i)
                {
                    const HostGamepadSlotSnapshot &prev = g_hostInputSnapshot.gamepads[i];
                    const HostGamepadSlotSnapshot &cur = snap.gamepads[i];
                    const bool disconnected = prev.connected && !cur.connected;
                    const bool switched = prev.connected && cur.connected &&
                                          (prev.kind != cur.kind ||
                                           prev.sonySlot != cur.sonySlot ||
                                           prev.xinputSlot != cur.xinputSlot ||
                                           prev.raylibSlot != cur.raylibSlot);
                    const bool reconnected = !prev.connected && cur.connected;
                    if (disconnected || switched || reconnected)
                    {
                        portDisconnectedOrSwitched[i] = true;
                    }
                    if (i == 0u && disconnected)
                    {
                        port0Disconnected = true;
                    }
                }
            }
            g_hostInputSnapshot = std::move(snap);
            updateMenuToggleChordLocked(g_hostInputSnapshot);
        }

        clearDisconnectedPortState(portDisconnectedOrSwitched);
        if (port0Disconnected)
        {
            resetMenuNavTracker();
        }

        if (!winFocused && g_lastPolledWindowFocused)
        {
            stopPadRumble();
        }
        g_lastPolledWindowFocused = winFocused;
    }

    PadControllerInfo getPadControllerInfo(int port)
    {
        PadControllerInfo info{};
        if (port < 0 || port >= static_cast<int>(kPadPortCount))
        {
            return info;
        }
        std::lock_guard<std::mutex> lock(g_hostInputMutex);
        if (g_hostInputSnapshot.polled)
        {
            const HostGamepadSlotSnapshot &gp = g_hostInputSnapshot.gamepads[static_cast<size_t>(port)];
            if (gp.connected)
            {
                info.kind = gp.kind;
                info.transport = gp.transport;
                info.name = gp.name;
            }
        }
        return info;
    }

    bool isPlayStationController(int port)
    {
        const PadControllerInfo info = getPadControllerInfo(port);
        return info.kind == PadControllerKind::DualShock4 ||
               info.kind == PadControllerKind::DualSense ||
               info.kind == PadControllerKind::DualSenseEdge;
    }

    bool isSonyHidControllerConnected()
    {
        if (sonyHidConnectedCount() > 0u)
        {
            return true;
        }
        std::lock_guard<std::mutex> lock(g_hostInputMutex);
        if (g_hostInputSnapshot.polled)
        {
            for (const HostGamepadSlotSnapshot &gp : g_hostInputSnapshot.gamepads)
            {
                if (gp.connected && gp.sonySlot >= 0)
                {
                    return true;
                }
            }
        }
        return false;
    }

    void pulsePadLightbar(uint8_t r, uint8_t g, uint8_t b, uint32_t durationMs)
    {
        sonyHidPulseLightbar(r, g, b, durationMs);
    }

    bool consumePadMenuToggleChord()
    {
        std::lock_guard<std::mutex> lock(g_hostInputMutex);
        const bool triggered = g_menuToggleChordPending;
        g_menuToggleChordPending = false;
        return triggered;
    }

    PadMenuNavState pollPadMenuNav()
    {
        PadMenuNavState nav{};
        HostInputSnapshot snap{};
        {
            std::lock_guard<std::mutex> lock(g_hostInputMutex);
            snap = g_hostInputSnapshot;
        }

        const bool active = snap.polled && snap.windowReady && snap.windowFocused && snap.gamepads[0].connected;
        const HostGamepadSlotSnapshot &gp = snap.gamepads[0];

        auto btnDown = [&](uint16_t mask) -> bool
        {
            return active && ((gp.buttons & mask) == 0u);
        };

        const bool curUp = btnDown(kPadBtnUp) || (active && gp.ly < 0x40u);
        const bool curDown = btnDown(kPadBtnDown) || (active && gp.ly > 0xC0u);
        const bool curLeft = btnDown(kPadBtnLeft) || (active && gp.lx < 0x40u);
        const bool curRight = btnDown(kPadBtnRight) || (active && gp.lx > 0xC0u);
        const bool curConfirm = btnDown(kPadBtnCross);
        const bool curCancel = btnDown(kPadBtnCircle);
        const bool curTabPrev = btnDown(kPadBtnL1);
        const bool curTabNext = btnDown(kPadBtnR1);
        const bool curToggle = (active && gp.guideOrPsButton) ||
                               (btnDown(kPadBtnSelect) && btnDown(kPadBtnR3)) ||
                               (btnDown(kPadBtnL3) && btnDown(kPadBtnR3));

        const int64_t nowMs = steadyNowMs();
        constexpr int64_t kRepeatInitialMs = 350;
        constexpr int64_t kRepeatIntervalMs = 110;

        MenuNavTracker &tracker = menuNavTracker();
        std::lock_guard<std::mutex> lock(tracker.mutex);

        auto evalRepeat = [&](RepeatDirState &st, bool cur) -> bool
        {
            bool fire = false;
            if (cur)
            {
                if (!st.prev)
                {
                    fire = true;
                    st.nextRepeatMs = nowMs + kRepeatInitialMs;
                }
                else if (nowMs >= st.nextRepeatMs)
                {
                    fire = true;
                    st.nextRepeatMs = nowMs + kRepeatIntervalMs;
                }
            }
            st.prev = cur;
            return fire;
        };

        auto evalEdge = [](bool &prev, bool cur) -> bool
        {
            const bool fire = cur && !prev;
            prev = cur;
            return fire;
        };

        nav.up = evalRepeat(tracker.up, curUp);
        nav.down = evalRepeat(tracker.down, curDown);
        nav.left = evalRepeat(tracker.left, curLeft);
        nav.right = evalRepeat(tracker.right, curRight);
        nav.confirm = evalEdge(tracker.prevConfirm, curConfirm);
        nav.cancel = evalEdge(tracker.prevCancel, curCancel);
        nav.tabPrev = evalEdge(tracker.prevTabPrev, curTabPrev);
        nav.tabNext = evalEdge(tracker.prevTabNext, curTabNext);
        nav.toggleMenu = evalEdge(tracker.prevToggle, curToggle);
        return nav;
    }

    void setPadTestHostGamepad(int port,
                               PadControllerKind kind,
                               PadControllerTransport transport,
                               const char *name,
                               uint16_t buttons,
                               uint8_t lx,
                               uint8_t ly,
                               uint8_t rx,
                               uint8_t ry,
                               uint8_t l2Pressure,
                               uint8_t r2Pressure,
                               bool guideOrPsButton)
    {
        if (port < 0 || port >= static_cast<int>(kPadPortCount))
        {
            return;
        }
        std::array<bool, kPadPortCount> disconnected{};
        {
            std::lock_guard<std::mutex> lock(g_hostInputMutex);
            const bool wasConnected = g_hostInputSnapshot.gamepads[static_cast<size_t>(port)].connected;
            g_hostInputSnapshot.polled = true;
            g_hostInputSnapshot.windowReady = true;
            g_hostInputSnapshot.windowFocused = true;
            HostGamepadSlotSnapshot &slot = g_hostInputSnapshot.gamepads[static_cast<size_t>(port)];
            slot = HostGamepadSlotSnapshot{};
            slot.connected = (kind != PadControllerKind::None);
            slot.kind = kind;
            slot.transport = transport;
            slot.name = name ? std::string(name) : std::string();
            slot.buttons = buttons;
            slot.lx = lx;
            slot.ly = ly;
            slot.rx = rx;
            slot.ry = ry;
            slot.l2Pressure = l2Pressure;
            slot.r2Pressure = r2Pressure;
            slot.hasAnalogTriggers = (l2Pressure != 0u || r2Pressure != 0u);
            slot.guideOrPsButton = guideOrPsButton;
            if (wasConnected && !slot.connected)
            {
                disconnected[static_cast<size_t>(port)] = true;
            }
            updateMenuToggleChordLocked(g_hostInputSnapshot);
        }
        clearDisconnectedPortState(disconnected);
    }

    void clearPadTestHostState()
    {
        {
            std::lock_guard<std::mutex> lock(g_hostInputMutex);
            g_hostInputSnapshot = HostInputSnapshot{};
            g_menuToggleChordPrevDown = false;
            g_menuToggleChordPending = false;
        }
        resetMenuNavTracker();
    }

    void setPadMouseCameraOptions(bool enabled, float sensitivity, bool invertY)
    {
        g_padMouseCameraEnabled.store(enabled, std::memory_order_release);
        const float clampedSens = std::isfinite(sensitivity) ? std::clamp(sensitivity, 0.1f, 5.0f) : 1.0f;
        g_padMouseSensitivity.store(clampedSens, std::memory_order_release);
        g_padMouseInvertY.store(invertY, std::memory_order_release);
    }

    void setPadMouseCameraEnabled(bool enabled)
    {
        g_padMouseCameraEnabled.store(enabled, std::memory_order_release);
    }

    bool padMouseCameraEnabled()
    {
        return g_padMouseCameraEnabled.load(std::memory_order_acquire);
    }

    float padMouseSensitivity()
    {
        return g_padMouseSensitivity.load(std::memory_order_acquire);
    }

    bool padMouseInvertY()
    {
        return g_padMouseInvertY.load(std::memory_order_acquire);
    }

    void setPadUiCapturesInput(bool captured)
    {
        g_padUiCapturesInput.store(captured, std::memory_order_release);
    }

    bool padUiCapturesInput()
    {
        return g_padUiCapturesInput.load(std::memory_order_acquire);
    }

    void updatePadHostMouseCamera()
    {
#if defined(PLATFORM_VITA) || defined(__ANDROID__)
        return;
#else
        if (!IsWindowReady())
        {
            g_mouseStickPacked.store(0x00008080u, std::memory_order_release);
            return;
        }

        const bool focused = IsWindowFocused();
        const bool uiCaptured = g_padUiCapturesInput.load(std::memory_order_acquire);
        const bool captureEnabled = g_padMouseCameraEnabled.load(std::memory_order_acquire);

        if (!focused)
        {
            stopPadRumble();
            g_wheelUpUntilMs.store(0, std::memory_order_release);
            g_wheelDownUntilMs.store(0, std::memory_order_release);
        }
        else if (!uiCaptured)
        {
            feedPadHostMouseWheel(GetMouseWheelMove());
        }

        const bool wantCapture = focused && !uiCaptured && captureEnabled;
        bool justCaptured = false;
        if (wantCapture != g_cursorCaptured)
        {
            if (wantCapture)
            {
                DisableCursor();
                justCaptured = true;
            }
            else
            {
                EnableCursor();
            }
            g_cursorCaptured = wantCapture;
        }

        const bool rmbHeld = focused && !uiCaptured && !captureEnabled && IsMouseButtonDown(MOUSE_BUTTON_RIGHT);
        if ((wantCapture && !justCaptured) || rmbHeld)
        {
            const Vector2 delta = GetMouseDelta();
            const float sens = g_padMouseSensitivity.load(std::memory_order_acquire);
            const bool invertY = g_padMouseInvertY.load(std::memory_order_acquire);
            const float scale = 0.045f * sens;
            const float targetX = std::clamp(delta.x * scale, -1.0f, 1.0f);
            const float targetY = std::clamp((invertY ? -delta.y : delta.y) * scale, -1.0f, 1.0f);
            g_mouseSmoothX = 0.65f * targetX + 0.35f * g_mouseSmoothX;
            g_mouseSmoothY = 0.65f * targetY + 0.35f * g_mouseSmoothY;
            if (std::fabs(g_mouseSmoothX) < 0.015f)
                g_mouseSmoothX = 0.0f;
            if (std::fabs(g_mouseSmoothY) < 0.015f)
                g_mouseSmoothY = 0.0f;
            const uint8_t rx = axisToByte(g_mouseSmoothX);
            const uint8_t ry = axisToByte(g_mouseSmoothY);
            const uint32_t activeBit = (rx != kPadAnalogCenter || ry != kPadAnalogCenter) ? 0x10000u : 0u;
            const uint32_t packed = activeBit | (static_cast<uint32_t>(ry) << 8) | static_cast<uint32_t>(rx);
            g_mouseStickPacked.store(packed, std::memory_order_release);
        }
        else
        {
            g_mouseSmoothX = 0.0f;
            g_mouseSmoothY = 0.0f;
            g_mouseStickPacked.store(0x00008080u, std::memory_order_release);
        }
#endif
    }

    void savePadRuntimeState(std::vector<uint8_t> &out)
    {
        constexpr uint32_t kPadStateMagic = 0x31444150u; // "PAD1"
        constexpr uint32_t kPadStateVersion = 1u;

        std::lock_guard<std::mutex> lock(g_padStateMutex);
        appendPodLe<uint32_t>(out, kPadStateMagic);
        appendPodLe<uint32_t>(out, kPadStateVersion);
        appendPodLe<uint32_t>(out, g_padFrameCount.load(std::memory_order_acquire));
        appendPodLe<uint32_t>(out, static_cast<uint32_t>(kPadPortCount));

        for (size_t i = 0u; i < kPadPortCount; ++i)
        {
            const PadPortState &p = g_padPorts[i];
            appendPodLe<uint8_t>(out, p.open ? 1u : 0u);
            appendPodLe<uint8_t>(out, p.analogMode ? 1u : 0u);
            appendPodLe<uint8_t>(out, p.pressureEnabled ? 1u : 0u);
            appendPodLe<uint8_t>(out, p.lastReadOk ? 1u : 0u);
            appendPodLe<uint16_t>(out, p.buttonMask);
            appendPodLe<uint32_t>(out, p.dmaAddr);
            appendPodLe<uint32_t>(out, p.reqState);
            appendPodLe<uint32_t>(out, p.transientState);
            appendPodLe<uint32_t>(out, p.readCount);
            appendPodLe<uint32_t>(out, p.lastReadDataAddr);
            appendPodLe<uint16_t>(out, p.lastInput.buttons);
            appendPodLe<uint8_t>(out, p.lastInput.rx);
            appendPodLe<uint8_t>(out, p.lastInput.ry);
            appendPodLe<uint8_t>(out, p.lastInput.lx);
            appendPodLe<uint8_t>(out, p.lastInput.ly);
            out.insert(out.end(), p.lastData, p.lastData + sizeof(p.lastData));
            out.insert(out.end(), p.actAlign, p.actAlign + sizeof(p.actAlign));
            appendPodLe<uint8_t>(out, p.rumbleSmall);
            appendPodLe<uint8_t>(out, p.rumbleLarge);
        }
    }

    bool loadPadRuntimeState(const uint8_t *data, size_t size, size_t &offset)
    {
        constexpr uint32_t kPadStateMagic = 0x31444150u;
        constexpr uint32_t kPadStateVersion = 1u;

        size_t cursor = offset;
        uint32_t magic = 0u;
        uint32_t version = 0u;
        uint32_t savedFrameCount = 0u;
        uint32_t portCount = 0u;
        if (!readPodLe(data, size, cursor, magic) || magic != kPadStateMagic ||
            !readPodLe(data, size, cursor, version) || version != kPadStateVersion ||
            !readPodLe(data, size, cursor, savedFrameCount) ||
            !readPodLe(data, size, cursor, portCount) || portCount != kPadPortCount)
        {
            return false;
        }

        std::array<PadPortState, kPadPortCount> restoredPorts{};
        for (size_t i = 0u; i < kPadPortCount; ++i)
        {
            PadPortState &p = restoredPorts[i];
            uint8_t open = 0u, analogMode = 0u, pressureEnabled = 0u, lastReadOk = 0u;
            uint8_t savedRumbleSmall = 0u, savedRumbleLarge = 0u;
            if (!readPodLe(data, size, cursor, open) ||
                !readPodLe(data, size, cursor, analogMode) ||
                !readPodLe(data, size, cursor, pressureEnabled) ||
                !readPodLe(data, size, cursor, lastReadOk) ||
                !readPodLe(data, size, cursor, p.buttonMask) ||
                !readPodLe(data, size, cursor, p.dmaAddr) ||
                !readPodLe(data, size, cursor, p.reqState) ||
                !readPodLe(data, size, cursor, p.transientState) ||
                !readPodLe(data, size, cursor, p.readCount) ||
                !readPodLe(data, size, cursor, p.lastReadDataAddr) ||
                !readPodLe(data, size, cursor, p.lastInput.buttons) ||
                !readPodLe(data, size, cursor, p.lastInput.rx) ||
                !readPodLe(data, size, cursor, p.lastInput.ry) ||
                !readPodLe(data, size, cursor, p.lastInput.lx) ||
                !readPodLe(data, size, cursor, p.lastInput.ly))
            {
                return false;
            }
            if (!data || cursor > size || (size - cursor) < sizeof(p.lastData) + sizeof(p.actAlign))
            {
                return false;
            }
            std::memcpy(p.lastData, data + cursor, sizeof(p.lastData));
            cursor += sizeof(p.lastData);
            std::memcpy(p.actAlign, data + cursor, sizeof(p.actAlign));
            cursor += sizeof(p.actAlign);

            if (!readPodLe(data, size, cursor, savedRumbleSmall) ||
                !readPodLe(data, size, cursor, savedRumbleLarge))
            {
                return false;
            }
            (void)savedRumbleSmall;
            (void)savedRumbleLarge;

            p.open = (open != 0u);
            p.analogMode = (analogMode != 0u);
            p.pressureEnabled = (pressureEnabled != 0u);
            p.lastReadOk = (lastReadOk != 0u);
            p.rumbleSmall = 0u;
            p.rumbleLarge = 0u;
            p.lastSentLeft = 0u;
            p.lastSentRight = 0u;
            p.hasSentVibration = false;
        }

        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            stopAllRumbleLocked();
            for (size_t i = 0u; i < kPadPortCount; ++i)
            {
                g_padPorts[i] = restoredPorts[i];
            }
            g_padFrameCount.store(savedFrameCount, std::memory_order_release);
        }

        offset = cursor;
        return true;
    }
}
