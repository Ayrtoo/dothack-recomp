#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned int __stdcall timeBeginPeriod(unsigned int uPeriod);
extern "C" __declspec(dllimport) unsigned int __stdcall timeEndPeriod(unsigned int uPeriod);
extern "C" __declspec(dllimport) void *__stdcall GetModuleHandleW(const wchar_t *lpModuleName);
extern "C" __declspec(dllimport) void *__stdcall GetProcAddress(void *hModule, const char *lpProcName);
extern "C" __declspec(dllimport) void *__stdcall GetCurrentProcess(void);
#endif
#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_vulkan_backend.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_frame_interp.h"
#include "runtime/ps2_save_state.h"
#include "runtime/ps2_settings.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "Kernel/Stubs/Pad.h"
#include "ps2_host_backend.h"
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
#include "rlgl.h"
#endif
#include "ps2x/iop/iop_subsystem.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cctype>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <chrono>

extern std::atomic<uint64_t> g_profDrawTriUs;
extern std::atomic<uint64_t> g_profDrawTriCalls;
extern std::atomic<uint64_t> g_profTriFastUs;
extern std::atomic<uint64_t> g_profTriFastCalls;
extern std::atomic<uint64_t> g_profTriSlowUs;
extern std::atomic<uint64_t> g_profTriSlowCalls;
extern std::atomic<uint64_t> g_profTriOmpCalls;
extern std::atomic<uint64_t> g_profTriPx;
extern std::atomic<uint64_t> g_profDrawSprUs;
extern std::atomic<uint64_t> g_profDrawSprCalls;
extern std::atomic<uint64_t> g_profSprOmpCalls;
extern std::atomic<uint64_t> g_profSprPx;
extern std::atomic<uint64_t> g_profClearUs;
extern std::atomic<uint64_t> g_profClearCalls;
extern std::atomic<uint64_t> g_profUploadUs;
extern std::atomic<uint64_t> g_profUploadCalls;
extern std::atomic<uint64_t> g_profUploadBytes;
extern std::atomic<uint64_t> g_profCopyHostUs;
extern std::atomic<uint64_t> g_profCopyHostCalls;
extern std::atomic<uint64_t> g_profGifPktUs;
extern std::atomic<uint64_t> g_profGifPktCalls;
extern std::atomic<uint64_t> g_profVif1Us;
extern std::atomic<uint64_t> g_profVif1Calls;
extern std::atomic<uint64_t> g_profDmaUs;
extern std::atomic<uint64_t> g_profEeGuestUs;
std::atomic<uint64_t> g_profIopUs{0};
extern std::atomic<uint64_t> g_profTexDecUs;
extern std::atomic<uint64_t> g_profTexHits;
extern std::atomic<uint64_t> g_profTexMisses;
extern std::atomic<uint64_t> g_profTriAteFail;
extern std::atomic<uint64_t> g_profTriZTestLt2;
extern std::atomic<uint64_t> g_profTriDate;
extern std::atomic<uint64_t> g_profTriFge;
extern std::atomic<uint64_t> g_profTriPabe;
extern std::atomic<uint64_t> g_profTriFba;
extern std::atomic<uint64_t> g_profTriFbmsk;
extern std::atomic<uint64_t> g_profTriNotFb32;
extern std::atomic<uint64_t> g_profTriNotZ32;
extern std::atomic<uint64_t> g_profTriZmsk;
extern std::atomic<uint64_t> g_profTriNoCachedTex;
extern std::atomic<uint64_t> g_profTriTexEqFb;
extern std::atomic<uint64_t> g_profTriAbe;
extern std::atomic<uint64_t> g_profTriIip;
extern std::atomic<uint64_t> g_profTriSmall;
extern std::atomic<uint64_t> g_profTriMed;
extern std::atomic<uint64_t> g_profTriLarge;
extern std::atomic<uint64_t> g_profUpCt32;
extern std::atomic<uint64_t> g_profUpCt16;
extern std::atomic<uint64_t> g_profUpT8;
extern std::atomic<uint64_t> g_profUpT4;
extern std::atomic<uint64_t> g_profUpOther;
extern std::atomic<uint64_t> g_profClrCt32;
extern std::atomic<uint64_t> g_profClrCt16;
extern std::atomic<uint64_t> g_profClrMasked;
extern std::atomic<uint64_t> g_profClrPx;
extern std::atomic<uint64_t> g_profTexMissT8;
extern std::atomic<uint64_t> g_profTexMissT4;
extern std::atomic<uint64_t> g_profTexMissCt32;
extern std::atomic<uint64_t> g_profTexMissCt16;
extern std::atomic<uint64_t> g_profTexMissOther;
extern std::atomic<uint64_t> g_profTexDecPx;
extern std::atomic<uint64_t> g_profVkSubmitUs;
extern std::atomic<uint64_t> g_profVkSubmitCalls;
extern std::atomic<uint64_t> g_profVkBeginTxUs;
extern std::atomic<uint64_t> g_profVkBeginTxCalls;
extern std::atomic<uint64_t> g_profVkUploadImgUs;
extern std::atomic<uint64_t> g_profVkUploadImgCalls;
extern std::atomic<uint64_t> g_profVkFlushSyncUs;
extern std::atomic<uint64_t> g_profVkFlushSyncCalls;
extern std::atomic<uint64_t> g_profVkRecordDrawsUs;
extern std::atomic<uint64_t> g_profVkRecordDrawsCalls;
extern std::atomic<uint64_t> g_profVkReadbackUs;
extern std::atomic<uint64_t> g_profVkReadbackCalls;
extern std::atomic<uint64_t> g_profVkTexUpUs;
extern std::atomic<uint64_t> g_profVkTexCreateUs;
extern std::atomic<uint64_t> g_profVkTexCreateCalls;
extern std::atomic<uint64_t> g_profVkSnapUs;
extern std::atomic<uint64_t> g_profVkSnapCalls;
extern std::atomic<uint64_t> g_profVkWaitFenceUs;
extern std::atomic<uint64_t> g_profVkWaitFenceCalls;
extern std::atomic<uint64_t> g_profSprCached;
extern std::atomic<uint64_t> g_profSprDirect32;
extern std::atomic<uint64_t> g_profSprDirect16;
extern std::atomic<uint64_t> g_profSprFallback;
extern std::atomic<uint64_t> g_profSprNonTex;
std::atomic<uint64_t> g_profVu1Us{0};
std::atomic<uint64_t> g_profShotUs{0};
std::atomic<uint64_t> g_profVu0Calls{0};
std::atomic<uint64_t> g_profVu0Vi1Zero{0};
std::atomic<uint64_t> g_profVu0Vi1NonZero{0};
extern std::atomic<uint64_t> g_profVu1Cycles;
extern std::atomic<uint64_t> g_profVu1MaxHits;
namespace
{
    std::atomic<uint64_t> g_dispatchCacheGen{1u};
    std::atomic<uint32_t> g_eeSyscallOverrideCount{0u};
}

namespace
{
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    extern "C"
    {
        struct GLFWmonitor;
        int glfwInit(void);
        void glfwTerminate(void);
        GLFWmonitor **glfwGetMonitors(int *count);
    }

    bool hasAvailableDisplayMonitor()
    {
        if (!glfwInit())
        {
            return false;
        }
        int monitorCount = 0;
        GLFWmonitor **monitors = glfwGetMonitors(&monitorCount);
        const bool hasMonitor = (monitors != nullptr && monitorCount > 0);
        glfwTerminate();
        return hasMonitor;
    }
#endif

    void ensureWindowsHighResTimer()
    {
#ifdef _WIN32
        static std::once_flag s_timerOnce;
        std::call_once(s_timerOnce, []()
        {
            timeBeginPeriod(1u);
            std::atexit([]() { timeEndPeriod(1u); });

            struct ProcessPowerThrottlingStateCompat
            {
                unsigned long Version;
                unsigned long ControlMask;
                unsigned long StateMask;
            };
            using SetProcessInformationFn = int(__stdcall *)(void *hProcess,
                                                             int processInformationClass,
                                                             void *processInformation,
                                                             unsigned long processInformationSize);
            if (void *kernel32 = GetModuleHandleW(L"kernel32.dll"))
            {
                auto setProcessInformation = reinterpret_cast<SetProcessInformationFn>(
                    GetProcAddress(kernel32, "SetProcessInformation"));
                if (setProcessInformation)
                {
                    ProcessPowerThrottlingStateCompat powerState{};
                    powerState.Version = 1ul;
                    // Opt out of timer-resolution coalescing (0x4) and execution-speed throttling (0x1).
                    powerState.ControlMask = 0x4ul | 0x1ul;
                    powerState.StateMask = 0ul;
                    setProcessInformation(GetCurrentProcess(),
                                          4 /*ProcessPowerThrottling*/,
                                          &powerState,
                                          static_cast<unsigned long>(sizeof(powerState)));
                }
            }
        });
#endif
    }

    bool isEnvFlagEnabled(const char *name)
    {
        const char *v = std::getenv(name);
        return v && v[0] != '\0' && v[0] != '0';
    }

    bool isProfileEnabled()
    {
        return isEnvFlagEnabled("DOTHACK_PROFILE");
    }

    bool isVerboseOrProfiled()
    {
#if PS2_RUNTIME_LOGS || AGRESSIVE_LOGS
        return true;
#else
        return isProfileEnabled() || isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");
#endif
    }

    int configuredMaxFps()
    {
        if (const char *envFps = std::getenv("DOTHACK_MAX_FPS"); envFps && envFps[0] != '\0')
        {
            bool allDigits = true;
            for (const unsigned char *p = reinterpret_cast<const unsigned char *>(envFps); *p != '\0'; ++p)
            {
                if (!std::isdigit(*p))
                {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits)
            {
                char *end = nullptr;
                errno = 0;
                const long val = std::strtol(envFps, &end, 10);
                if (errno == 0 && end != envFps && *end == '\0' && val >= 0)
                {
                    if (val == 0)
                        return 0;
                    return static_cast<int>(std::clamp(val, 15L, 1000L));
                }
            }
        }
        return 60;
    }

    bool isVsyncHintRequested()
    {
        const char *v = std::getenv("DOTHACK_VSYNC");
        if (!v || v[0] == '\0')
            return true;
        if (v[0] == '0' || v[0] == 'f' || v[0] == 'F' || v[0] == 'n' || v[0] == 'N')
            return false;
        if ((v[0] == 'o' || v[0] == 'O') && (v[1] == 'f' || v[1] == 'F'))
            return false;
        return true;
    }

    enum class HostDisplayFilterMode : uint32_t
    {
        Sharp = 0,
        Bilinear = 1,
        Nearest = 2,
    };

    HostDisplayFilterMode parseRequestedFilterMode()
    {
        const char *v = std::getenv("DOTHACK_DISPLAY_FILTER");
        if (!v || v[0] == '\0')
            return HostDisplayFilterMode::Sharp;
        std::string mode;
        for (const char *p = v; *p != '\0'; ++p)
            mode.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
        if (mode == "nearest" || mode == "point" || mode == "0")
            return HostDisplayFilterMode::Nearest;
        if (mode == "bilinear" || mode == "linear" || mode == "1")
            return HostDisplayFilterMode::Bilinear;
        return HostDisplayFilterMode::Sharp;
    }

    const char *filterModeLabel(HostDisplayFilterMode mode, bool shaderReady) noexcept
    {
        switch (mode)
        {
        case HostDisplayFilterMode::Nearest:
            return "Nearest";
        case HostDisplayFilterMode::Bilinear:
            return "Bilinear";
        case HostDisplayFilterMode::Sharp:
        default:
            return shaderReady ? "Sharp" : "Bilinear";
        }
    }

    constexpr float kAspect4x3 = 4.0f / 3.0f;
    constexpr float kAspect16x10 = 16.0f / 10.0f;
    constexpr float kAspect16x9 = 16.0f / 9.0f;
    constexpr float kAspect21x9 = 3440.0f / 1440.0f;

    PS2Runtime::DisplayAspectMode parseRequestedAspectMode()
    {
        const char *v = std::getenv("DOTHACK_ASPECT");
        if (!v || v[0] == '\0')
            return PS2Runtime::DisplayAspectMode::Native4x3;
        std::string mode;
        for (const char *p = v; *p != '\0'; ++p)
            mode.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
        if (mode == "16:10" || mode == "16x10")
            return PS2Runtime::DisplayAspectMode::Wide16x10;
        if (mode == "16:9" || mode == "16x9" || mode == "wide")
            return PS2Runtime::DisplayAspectMode::Wide16x9;
        if (mode == "21:9" || mode == "21x9" || mode == "ultrawide" || mode == "3440x1440" || mode == "3440:1440")
            return PS2Runtime::DisplayAspectMode::Ultrawide21x9;
        if (mode == "auto" || mode == "fill")
            return PS2Runtime::DisplayAspectMode::Auto;
        return PS2Runtime::DisplayAspectMode::Native4x3;
    }

    const char *aspectModeLabel(PS2Runtime::DisplayAspectMode mode) noexcept
    {
        switch (mode)
        {
        case PS2Runtime::DisplayAspectMode::Wide16x10:
            return "16:10";
        case PS2Runtime::DisplayAspectMode::Wide16x9:
            return "16:9";
        case PS2Runtime::DisplayAspectMode::Ultrawide21x9:
            return "21:9";
        case PS2Runtime::DisplayAspectMode::Auto:
            return "Auto";
        case PS2Runtime::DisplayAspectMode::Native4x3:
        default:
            return "4:3";
        }
    }

    bool parseRequestedHudAspectCorrection()
    {
        const char *v = std::getenv("DOTHACK_HUD_ASPECT");
        if (!v || v[0] == '\0')
            return true;
        std::string mode;
        for (const char *p = v; *p != '\0'; ++p)
            mode.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
        if (mode == "stretch" || mode == "fill" || mode == "0" || mode == "off" || mode == "false")
            return false;
        return true;
    }

    float parseRequestedAnalogDeadzone()
    {
        const char *v = std::getenv("DOTHACK_DEADZONE");
        if (!v || v[0] == '\0')
            return 0.12f;
        char *end = nullptr;
        errno = 0;
        const float val = std::strtof(v, &end);
        if (errno != 0 || end == v || !std::isfinite(val))
            return 0.12f;
        return std::clamp(val, 0.0f, 0.50f);
    }

    bool parseRequestedVulkanMipmaps()
    {
        const char *v = std::getenv("DOTHACK_VK_MIPMAPS");
        if (!v || v[0] == '\0')
            return true;
        std::string mode;
        for (const char *p = v; *p != '\0'; ++p)
            mode.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
        if (mode == "0" || mode == "off" || mode == "false" || mode == "no")
            return false;
        return true;
    }

    bool parseRequestedRumble()
    {
        const char *v = std::getenv("DOTHACK_RUMBLE");
        if (!v || v[0] == '\0')
            return true;
        return ps2_settings::parseBoolValue(v, true);
    }

    bool parseRequestedMouseCamera()
    {
        const char *v = std::getenv("DOTHACK_MOUSE_CAMERA");
        if (!v || v[0] == '\0')
            return false;
        return ps2_settings::parseBoolValue(v, false);
    }

    float parseRequestedMouseSensitivity()
    {
        const char *v = std::getenv("DOTHACK_MOUSE_SENSITIVITY");
        if (!v || v[0] == '\0')
            return 1.0f;
        float out = 1.0f;
        ps2_settings::parseFloatValue(v, 0.1f, 5.0f, out);
        return out;
    }

    bool parseRequestedMouseInvertY()
    {
        const char *v = std::getenv("DOTHACK_MOUSE_INVERT_Y");
        if (!v || v[0] == '\0')
            return false;
        return ps2_settings::parseBoolValue(v, false);
    }

    int parseRequestedVolumePct()
    {
        const char *v = std::getenv("DOTHACK_VOLUME");
        if (!v || v[0] == '\0')
            return 100;
        int out = 100;
        if (!ps2_settings::parseIntValue(v, 0, 100, out))
            return 100;
        return out;
    }

    bool parseRequestedMuted()
    {
        const char *v = std::getenv("DOTHACK_MUTE");
        if (!v || v[0] == '\0')
            return false;
        return ps2_settings::parseBoolValue(v, false);
    }

    bool parseRequestedMuteUnfocused()
    {
        const char *v = std::getenv("DOTHACK_MUTE_UNFOCUSED");
        if (!v || v[0] == '\0')
            return false;
        return ps2_settings::parseBoolValue(v, false);
    }

    ps2_stubs::PadControlPreset parseRequestedControlPreset()
    {
        const char *v = std::getenv("DOTHACK_CONTROL_PRESET");
        if (!v || v[0] == '\0')
            return ps2_stubs::PadControlPreset::Classic;
        const std::string lo = ps2_settings::toLowerAscii(v);
        if (lo == "kbm" || lo == "modern" || lo == "modern_kbm")
            return ps2_stubs::PadControlPreset::ModernKbm;
        return ps2_stubs::PadControlPreset::Classic;
    }

    ps2_present::FrameInterpMode parseRequestedFrameInterp()
    {
        const char *v = std::getenv("DOTHACK_FRAME_INTERP");
        if (!v || v[0] == '\0')
            return ps2_present::FrameInterpMode::Off;
        return ps2_present::parseFrameInterpMode(v);
    }

    int parseRequestedSharpness()
    {
        const char *v = std::getenv("DOTHACK_SHARPNESS");
        if (!v || v[0] == '\0')
            return 28;
        int out = 28;
        if (!ps2_settings::parseIntValue(v, 0, 100, out))
            return 28;
        return out;
    }

    bool parseRequestedDither()
    {
        const char *v = std::getenv("DOTHACK_DITHER");
        if (!v || v[0] == '\0')
            return true;
        return ps2_settings::parseBoolValue(v, true);
    }

    float parseRequestedGamma()
    {
        const char *v = std::getenv("DOTHACK_GAMMA");
        if (!v || v[0] == '\0')
            return 1.00f;
        float out = 1.00f;
        if (!ps2_settings::parseFloatValue(v, 0.80f, 1.30f, out))
            return 1.00f;
        return out;
    }

    ps2_present::PostFxMode parseRequestedPostFx()
    {
        const char *v = std::getenv("DOTHACK_POST_FX");
        if (!v || v[0] == '\0')
            return ps2_present::PostFxMode::Off;
        return ps2_present::parsePostFxMode(v);
    }

    bool parseRequestedPauseUnfocused()
    {
        const char *v = std::getenv("DOTHACK_PAUSE_UNFOCUSED");
        if (!v || v[0] == '\0')
            return false;
        return ps2_settings::parseBoolValue(v, false);
    }

    int parseRequestedFastForwardSpeed()
    {
        const char *v = std::getenv("DOTHACK_FAST_FORWARD_SPEED");
        if (!v || v[0] == '\0')
            return 2;
        int out = 2;
        if (!ps2_settings::parseIntValue(v, 2, 3, out))
            return 2;
        return (out == 3) ? 3 : 2;
    }

    std::filesystem::path dothackUserDataDir()
    {
        if (const char *data = std::getenv("RECOMPLAUNCHER_DATA"); data && data[0] != '\0')
        {
            return std::filesystem::path(data);
        }
#if defined(_WIN32)
        if (const char *localAppData = std::getenv("LOCALAPPDATA"); localAppData && localAppData[0] != '\0')
        {
            return std::filesystem::path(localAppData) / "dothack-recomp";
        }
        return std::filesystem::path(".");
#else
        if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0] != '\0')
        {
            return std::filesystem::path(xdg) / "dothack-recomp";
        }
        if (const char *home = std::getenv("HOME"); home && home[0] != '\0')
        {
            return std::filesystem::path(home) / ".config" / "dothack-recomp";
        }
        return std::filesystem::path(".");
#endif
    }

    std::string sanitizeGameIdForPath(std::string_view raw)
    {
        std::string out;
        out.reserve(raw.size());
        for (char c : raw)
        {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (std::isalnum(uc) || c == '_' || c == '-')
            {
                out.push_back(c);
            }
            else if (c == '.')
            {
                out.push_back('_');
            }
        }
        if (out.empty())
        {
            out = "ps2game";
        }
        return out;
    }

    std::string makeScreenshotTimestampFilename(std::string_view gameTag)
    {
        const auto now = std::chrono::system_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
        const std::time_t nowT = std::chrono::system_clock::to_time_t(now);
        std::tm localTm{};
#if defined(_WIN32)
        localtime_s(&localTm, &nowT);
#else
        localtime_r(&nowT, &localTm);
#endif
        char buf[96];
        std::snprintf(buf,
                      sizeof(buf),
                      "%s_%04d%02d%02d_%02d%02d%02d_%03d.png",
                      sanitizeGameIdForPath(gameTag).c_str(),
                      localTm.tm_year + 1900,
                      localTm.tm_mon + 1,
                      localTm.tm_mday,
                      localTm.tm_hour,
                      localTm.tm_min,
                      localTm.tm_sec,
                      static_cast<int>(ms < 0 ? 0 : ms));
        return std::string(buf);
    }

    std::string formatSaveStateTimestamp(uint64_t timestampUtc, bool compact = false)
    {
        if (timestampUtc == 0u)
            return "Unknown time";
        const std::time_t rawTime = static_cast<std::time_t>(timestampUtc);
        std::tm localTm{};
#if defined(_WIN32)
        if (localtime_s(&localTm, &rawTime) != 0)
            return "Unknown time";
#else
        if (localtime_r(&rawTime, &localTm) == nullptr)
            return "Unknown time";
#endif
        char buf[32]{};
        if (compact)
        {
            std::snprintf(buf,
                          sizeof(buf),
                          "%04d-%02d-%02d %02d:%02d",
                          localTm.tm_year + 1900,
                          localTm.tm_mon + 1,
                          localTm.tm_mday,
                          localTm.tm_hour,
                          localTm.tm_min);
        }
        else
        {
            std::snprintf(buf,
                          sizeof(buf),
                          "%04d-%02d-%02d %02d:%02d:%02d",
                          localTm.tm_year + 1900,
                          localTm.tm_mon + 1,
                          localTm.tm_mday,
                          localTm.tm_hour,
                          localTm.tm_min,
                          localTm.tm_sec);
        }
        return std::string(buf);
    }

    std::string formatSaveStateFileSize(uint64_t bytes)
    {
        char buf[32]{};
        if (bytes >= 1024ull * 1024ull)
        {
            const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
            std::snprintf(buf, sizeof(buf), "%.1f MB", mb);
        }
        else if (bytes >= 1024ull)
        {
            const double kb = static_cast<double>(bytes) / 1024.0;
            std::snprintf(buf, sizeof(buf), "%.1f KB", kb);
        }
        else
        {
            std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
        }
        return std::string(buf);
    }

    struct SaveStateSlotsUiCache
    {
        static constexpr int kSlotCount = 5;
        std::array<ps2_savestate::SaveStateSlotInfo, kSlotCount> info{};
        std::array<Texture2D, kSlotCount> thumbTex{};
        bool dirty = true;

        void unloadTextures()
        {
            for (Texture2D &tex : thumbTex)
            {
                if (tex.id != 0u)
                {
                    UnloadTexture(tex);
                    tex = Texture2D{};
                }
            }
        }

        void refresh(const PS2Runtime &rt)
        {
            unloadTextures();
            for (int i = 0; i < kSlotCount; ++i)
            {
                const size_t idx = static_cast<size_t>(i);
                const std::filesystem::path slotPath = rt.saveStateSlotPath(i + 1);
                info[idx] = ps2_savestate::inspectSaveStateFile(slotPath, true);
                const auto &th = info[idx].thumbnail;
                if (info[idx].valid &&
                    th.width > 0u && th.height > 0u &&
                    th.rgba.size() == static_cast<size_t>(th.width) * static_cast<size_t>(th.height) * 4u)
                {
                    std::vector<uint8_t> rgbaCopy = th.rgba;
                    for (size_t p = 3u; p < rgbaCopy.size(); p += 4u)
                    {
                        rgbaCopy[p] = 255u;
                    }
                    Image img{};
                    img.data = rgbaCopy.data();
                    img.width = static_cast<int>(th.width);
                    img.height = static_cast<int>(th.height);
                    img.mipmaps = 1;
                    img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                    Texture2D uploaded = LoadTextureFromImage(img);
                    if (uploaded.id != 0u)
                    {
                        SetTextureFilter(uploaded, TEXTURE_FILTER_BILINEAR);
                        SetTextureWrap(uploaded, TEXTURE_WRAP_CLAMP);
                        thumbTex[idx] = uploaded;
                    }
                }
            }
            dirty = false;
        }
    };

    ps2_present::DisplayFilterMode toPresentFilterMode(HostDisplayFilterMode mode) noexcept
    {
        switch (mode)
        {
        case HostDisplayFilterMode::Nearest:
            return ps2_present::DisplayFilterMode::Nearest;
        case HostDisplayFilterMode::Bilinear:
            return ps2_present::DisplayFilterMode::Bilinear;
        case HostDisplayFilterMode::Sharp:
        default:
            return ps2_present::DisplayFilterMode::Sharp;
        }
    }

    const char *aspectModeConfigValue(PS2Runtime::DisplayAspectMode mode) noexcept
    {
        switch (mode)
        {
        case PS2Runtime::DisplayAspectMode::Wide16x10:
            return "16:10";
        case PS2Runtime::DisplayAspectMode::Wide16x9:
            return "16:9";
        case PS2Runtime::DisplayAspectMode::Ultrawide21x9:
            return "21:9";
        case PS2Runtime::DisplayAspectMode::Auto:
            return "auto";
        case PS2Runtime::DisplayAspectMode::Native4x3:
        default:
            return "4:3";
        }
    }

    const char *filterModeConfigValue(HostDisplayFilterMode mode) noexcept
    {
        switch (mode)
        {
        case HostDisplayFilterMode::Nearest:
            return "nearest";
        case HostDisplayFilterMode::Bilinear:
            return "bilinear";
        case HostDisplayFilterMode::Sharp:
        default:
            return "sharp";
        }
    }

    bool parseConfiguredWindowSize(int &outW, int &outH)
    {
        const char *v = std::getenv("DOTHACK_WINDOW_SIZE");
        if (!v || v[0] == '\0')
            return false;
        return ps2_settings::parseResolutionString(v, outW, outH);
    }

    void chooseInitialWindowSize(PS2Runtime::DisplayAspectMode aspectMode, int &outW, int &outH)
    {
        if (parseConfiguredWindowSize(outW, outH))
            return;
        switch (aspectMode)
        {
        case PS2Runtime::DisplayAspectMode::Wide16x10:
            outW = 1280;
            outH = 800;
            return;
        case PS2Runtime::DisplayAspectMode::Wide16x9:
            outW = 1280;
            outH = 720;
            return;
        case PS2Runtime::DisplayAspectMode::Ultrawide21x9:
            outW = 1720;
            outH = 720;
            return;
        case PS2Runtime::DisplayAspectMode::Auto:
            outW = 1280;
            outH = 720;
            return;
        case PS2Runtime::DisplayAspectMode::Native4x3:
        default:
            return;
        }
    }

    void applyFrameTextureSampling(const Texture2D &tex, HostDisplayFilterMode filterMode)
    {
        if (tex.id == 0u)
            return;
        const bool bilinear = (filterMode != HostDisplayFilterMode::Nearest);
        SetTextureFilter(tex, bilinear ? TEXTURE_FILTER_BILINEAR : TEXTURE_FILTER_POINT);
        SetTextureWrap(tex, TEXTURE_WRAP_CLAMP);
    }

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    struct VkGlSharedPresentState
    {
        static constexpr uint32_t kRingSize = GSVulkanBackend::SharedGlFrameExport::kSharedGlRingSize;
        static constexpr unsigned int kGlNoError = 0u;
        static constexpr unsigned int kGlTexture2D = 0x0DE1u;
        static constexpr unsigned int kGlTexture0 = 0x84C0u;
        static constexpr unsigned int kGlRgba8 = 0x8058u;
        static constexpr unsigned int kGlTextureMagFilter = 0x2800u;
        static constexpr unsigned int kGlTextureMinFilter = 0x2801u;
        static constexpr unsigned int kGlTextureWrapS = 0x2802u;
        static constexpr unsigned int kGlTextureWrapT = 0x2803u;
        static constexpr int kGlNearest = 0x2600;
        static constexpr int kGlLinear = 0x2601;
        static constexpr int kGlClampToEdge = 0x812F;
        static constexpr unsigned int kGlExtensions = 0x1F03u;
        static constexpr unsigned int kGlNumExtensions = 0x821Du;
        static constexpr unsigned int kGlSyncGpuCommandsComplete = 0x9117u;
        static constexpr unsigned int kGlSyncFlushCommandsBit = 0x00000001u;
        static constexpr unsigned int kGlTextureTilingExt = 0x9580u;
        static constexpr unsigned int kGlDedicatedMemoryObjectExt = 0x9581u;
        static constexpr int kGlOptimalTilingExt = 0x9584;
        static constexpr unsigned int kGlHandleTypeOpaqueWin32Ext = 0x9587u;
        static constexpr unsigned int kGlLayoutShaderReadOnlyExt = 0x9591u;

        using GlSyncHandle = void *;
        using PfnWglGetProcAddress = void *(__stdcall *)(const char *);
        using PfnGlGetError = unsigned int(__stdcall *)();
        using PfnGlGetIntegerv = void(__stdcall *)(unsigned int, int *);
        using PfnGlGetStringi = const unsigned char *(__stdcall *)(unsigned int, unsigned int);
        using PfnGlGenTextures = void(__stdcall *)(int, unsigned int *);
        using PfnGlDeleteTextures = void(__stdcall *)(int, const unsigned int *);
        using PfnGlActiveTexture = void(__stdcall *)(unsigned int);
        using PfnGlBindTexture = void(__stdcall *)(unsigned int, unsigned int);
        using PfnGlTexParameteri = void(__stdcall *)(unsigned int, unsigned int, int);
        using PfnGlFlush = void(__stdcall *)();
        using PfnGlFinish = void(__stdcall *)();
        using PfnGlFenceSync = GlSyncHandle(__stdcall *)(unsigned int, unsigned int);
        using PfnGlClientWaitSync = unsigned int(__stdcall *)(GlSyncHandle, unsigned int, uint64_t);
        using PfnGlDeleteSync = void(__stdcall *)(GlSyncHandle);
        using PfnGlCreateMemoryObjectsEXT = void(__stdcall *)(int, unsigned int *);
        using PfnGlDeleteMemoryObjectsEXT = void(__stdcall *)(int, const unsigned int *);
        using PfnGlMemoryObjectParameterivEXT = void(__stdcall *)(unsigned int, unsigned int, const int *);
        using PfnGlImportMemoryWin32HandleEXT = void(__stdcall *)(unsigned int, uint64_t, unsigned int, void *);
        using PfnGlTexStorageMem2DEXT = void(__stdcall *)(unsigned int, int, unsigned int, int, int, unsigned int, uint64_t);
        using PfnGlGenSemaphoresEXT = void(__stdcall *)(int, unsigned int *);
        using PfnGlDeleteSemaphoresEXT = void(__stdcall *)(int, const unsigned int *);
        using PfnGlImportSemaphoreWin32HandleEXT = void(__stdcall *)(unsigned int, unsigned int, void *);
        using PfnGlWaitSemaphoreEXT = void(__stdcall *)(unsigned int, unsigned int, const unsigned int *, unsigned int, const unsigned int *, const unsigned int *);
        using PfnGlSignalSemaphoreEXT = void(__stdcall *)(unsigned int, unsigned int, const unsigned int *, unsigned int, const unsigned int *, const unsigned int *);

        PfnGlGetError pfnGetError = nullptr;
        PfnGlGenTextures pfnGenTextures = nullptr;
        PfnGlDeleteTextures pfnDeleteTextures = nullptr;
        PfnGlActiveTexture pfnActiveTexture = nullptr;
        PfnGlBindTexture pfnBindTexture = nullptr;
        PfnGlTexParameteri pfnTexParameteri = nullptr;
        PfnGlFlush pfnFlush = nullptr;
        PfnGlFinish pfnFinish = nullptr;
        PfnGlFenceSync pfnFenceSync = nullptr;
        PfnGlClientWaitSync pfnClientWaitSync = nullptr;
        PfnGlDeleteSync pfnDeleteSync = nullptr;
        PfnGlCreateMemoryObjectsEXT pfnCreateMemoryObjectsEXT = nullptr;
        PfnGlDeleteMemoryObjectsEXT pfnDeleteMemoryObjectsEXT = nullptr;
        PfnGlMemoryObjectParameterivEXT pfnMemoryObjectParameterivEXT = nullptr;
        PfnGlImportMemoryWin32HandleEXT pfnImportMemoryWin32HandleEXT = nullptr;
        PfnGlTexStorageMem2DEXT pfnTexStorageMem2DEXT = nullptr;
        PfnGlGenSemaphoresEXT pfnGenSemaphoresEXT = nullptr;
        PfnGlDeleteSemaphoresEXT pfnDeleteSemaphoresEXT = nullptr;
        PfnGlImportSemaphoreWin32HandleEXT pfnImportSemaphoreWin32HandleEXT = nullptr;
        PfnGlWaitSemaphoreEXT pfnWaitSemaphoreEXT = nullptr;
        PfnGlSignalSemaphoreEXT pfnSignalSemaphoreEXT = nullptr;

        bool attemptedInit = false;
        bool supported = false;
        bool failed = false;
        bool hasSharedFrame = false;
        bool forceRePresent = false;
        uint64_t lastSharedTick = std::numeric_limits<uint64_t>::max();
        uint64_t generation = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t activeSlot = 0u;
        uint32_t prevSlot = 0u;
        bool hasPrevSlot = false;
        unsigned int texId[kRingSize]{};
        unsigned int memObj[kRingSize]{};
        unsigned int guideTexId[kRingSize]{};
        unsigned int guideMemObj[kRingSize]{};
        int guideWidth = 0;
        int guideHeight = 0;
        bool hasGuide = false;
        unsigned int readySem[kRingSize]{};
        unsigned int doneSem[kRingSize]{};
        GlSyncHandle readFence[kRingSize]{};
        Texture2D raylibTex[kRingSize]{};

        bool init()
        {
            if (attemptedInit)
                return supported && !failed;
            attemptedInit = true;
            const char *noInterop = std::getenv("DOTHACK_VK_NO_GL_INTEROP");
            if (noInterop && noInterop[0] != '\0' && noInterop[0] != '0')
                return false;

            void *glMod = GetModuleHandleW(L"opengl32.dll");
            if (!glMod)
                return false;

            auto wglGetProc = reinterpret_cast<PfnWglGetProcAddress>(GetProcAddress(glMod, "wglGetProcAddress"));
            if (!wglGetProc)
                return false;

            auto loadExt = [&](const char *name) -> void *
            {
                void *p = wglGetProc(name);
                if (p == nullptr ||
                    p == reinterpret_cast<void *>(1) ||
                    p == reinterpret_cast<void *>(2) ||
                    p == reinterpret_cast<void *>(3) ||
                    p == reinterpret_cast<void *>(-1))
                {
                    p = GetProcAddress(glMod, name);
                }
                return p;
            };

            auto pfnGetIntegerv = reinterpret_cast<PfnGlGetIntegerv>(GetProcAddress(glMod, "glGetIntegerv"));
            auto pfnGetStringi = reinterpret_cast<PfnGlGetStringi>(loadExt("glGetStringi"));
            if (!pfnGetIntegerv || !pfnGetStringi)
                return false;

            int numExt = 0;
            pfnGetIntegerv(kGlNumExtensions, &numExt);
            bool hasMemWin32 = false;
            bool hasSemWin32 = false;
            for (int i = 0; i < numExt; ++i)
            {
                const char *ext = reinterpret_cast<const char *>(pfnGetStringi(kGlExtensions, static_cast<unsigned int>(i)));
                if (!ext)
                    continue;
                if (std::strcmp(ext, "GL_EXT_memory_object_win32") == 0)
                    hasMemWin32 = true;
                else if (std::strcmp(ext, "GL_EXT_semaphore_win32") == 0)
                    hasSemWin32 = true;
            }
            if (!hasMemWin32 || !hasSemWin32)
                return false;

            pfnGetError = reinterpret_cast<PfnGlGetError>(GetProcAddress(glMod, "glGetError"));
            pfnGenTextures = reinterpret_cast<PfnGlGenTextures>(GetProcAddress(glMod, "glGenTextures"));
            pfnDeleteTextures = reinterpret_cast<PfnGlDeleteTextures>(GetProcAddress(glMod, "glDeleteTextures"));
            pfnActiveTexture = reinterpret_cast<PfnGlActiveTexture>(loadExt("glActiveTexture"));
            pfnBindTexture = reinterpret_cast<PfnGlBindTexture>(GetProcAddress(glMod, "glBindTexture"));
            pfnTexParameteri = reinterpret_cast<PfnGlTexParameteri>(GetProcAddress(glMod, "glTexParameteri"));
            pfnFlush = reinterpret_cast<PfnGlFlush>(GetProcAddress(glMod, "glFlush"));
            pfnFinish = reinterpret_cast<PfnGlFinish>(GetProcAddress(glMod, "glFinish"));
            pfnFenceSync = reinterpret_cast<PfnGlFenceSync>(loadExt("glFenceSync"));
            pfnClientWaitSync = reinterpret_cast<PfnGlClientWaitSync>(loadExt("glClientWaitSync"));
            pfnDeleteSync = reinterpret_cast<PfnGlDeleteSync>(loadExt("glDeleteSync"));
            pfnCreateMemoryObjectsEXT = reinterpret_cast<PfnGlCreateMemoryObjectsEXT>(loadExt("glCreateMemoryObjectsEXT"));
            pfnDeleteMemoryObjectsEXT = reinterpret_cast<PfnGlDeleteMemoryObjectsEXT>(loadExt("glDeleteMemoryObjectsEXT"));
            pfnMemoryObjectParameterivEXT = reinterpret_cast<PfnGlMemoryObjectParameterivEXT>(loadExt("glMemoryObjectParameterivEXT"));
            pfnImportMemoryWin32HandleEXT = reinterpret_cast<PfnGlImportMemoryWin32HandleEXT>(loadExt("glImportMemoryWin32HandleEXT"));
            pfnTexStorageMem2DEXT = reinterpret_cast<PfnGlTexStorageMem2DEXT>(loadExt("glTexStorageMem2DEXT"));
            pfnGenSemaphoresEXT = reinterpret_cast<PfnGlGenSemaphoresEXT>(loadExt("glGenSemaphoresEXT"));
            pfnDeleteSemaphoresEXT = reinterpret_cast<PfnGlDeleteSemaphoresEXT>(loadExt("glDeleteSemaphoresEXT"));
            pfnImportSemaphoreWin32HandleEXT = reinterpret_cast<PfnGlImportSemaphoreWin32HandleEXT>(loadExt("glImportSemaphoreWin32HandleEXT"));
            pfnWaitSemaphoreEXT = reinterpret_cast<PfnGlWaitSemaphoreEXT>(loadExt("glWaitSemaphoreEXT"));
            pfnSignalSemaphoreEXT = reinterpret_cast<PfnGlSignalSemaphoreEXT>(loadExt("glSignalSemaphoreEXT"));

            supported = (pfnGetError && pfnGenTextures && pfnDeleteTextures && pfnBindTexture &&
                         pfnTexParameteri && pfnFlush && pfnFinish &&
                         pfnFenceSync && pfnClientWaitSync && pfnDeleteSync &&
                         pfnCreateMemoryObjectsEXT && pfnDeleteMemoryObjectsEXT &&
                         pfnMemoryObjectParameterivEXT && pfnImportMemoryWin32HandleEXT &&
                         pfnTexStorageMem2DEXT && pfnGenSemaphoresEXT && pfnDeleteSemaphoresEXT &&
                         pfnImportSemaphoreWin32HandleEXT && pfnWaitSemaphoreEXT && pfnSignalSemaphoreEXT);
            return supported;
        }

        bool canUse() const noexcept { return supported && !failed; }
        bool valid() const noexcept
        {
            if (!supported || failed)
                return false;
            for (uint32_t i = 0u; i < kRingSize; ++i)
            {
                if (texId[i] == 0u || readySem[i] == 0u || doneSem[i] == 0u)
                    return false;
            }
            return true;
        }

        void waitAndDeleteReadFence(uint32_t slot)
        {
            if (slot >= kRingSize || !readFence[slot])
                return;
            if (pfnClientWaitSync)
            {
                pfnClientWaitSync(readFence[slot], kGlSyncFlushCommandsBit, 500000000ull);
            }
            if (pfnDeleteSync)
            {
                pfnDeleteSync(readFence[slot]);
            }
            readFence[slot] = nullptr;
        }

        void recordReadFence(uint32_t slot)
        {
            if (slot >= kRingSize || !pfnFenceSync)
                return;
            if (readFence[slot] && pfnDeleteSync)
            {
                pfnDeleteSync(readFence[slot]);
                readFence[slot] = nullptr;
            }
            readFence[slot] = pfnFenceSync(kGlSyncGpuCommandsComplete, 0u);
        }

        void applyFilter(HostDisplayFilterMode mode)
        {
            if (!valid())
                return;
            if (pfnActiveTexture)
                pfnActiveTexture(kGlTexture0);
            const int glFilter = (mode == HostDisplayFilterMode::Nearest) ? kGlNearest : kGlLinear;
            for (uint32_t i = 0u; i < kRingSize; ++i)
            {
                pfnBindTexture(kGlTexture2D, texId[i]);
                pfnTexParameteri(kGlTexture2D, kGlTextureMinFilter, glFilter);
                pfnTexParameteri(kGlTexture2D, kGlTextureMagFilter, glFilter);
                pfnTexParameteri(kGlTexture2D, kGlTextureWrapS, kGlClampToEdge);
                pfnTexParameteri(kGlTexture2D, kGlTextureWrapT, kGlClampToEdge);
            }
            pfnBindTexture(kGlTexture2D, 0u);
        }

        void cleanupObjects()
        {
            bool hadAny = false;
            for (uint32_t i = 0u; i < kRingSize; ++i)
            {
                waitAndDeleteReadFence(i);
                if (texId[i] != 0u || memObj[i] != 0u ||
                    guideTexId[i] != 0u || guideMemObj[i] != 0u ||
                    readySem[i] != 0u || doneSem[i] != 0u)
                    hadAny = true;
            }
            if (hadAny && pfnFinish)
                pfnFinish();

            for (uint32_t i = 0u; i < kRingSize; ++i)
            {
                if (texId[i] != 0u && pfnDeleteTextures)
                {
                    pfnDeleteTextures(1, &texId[i]);
                    texId[i] = 0u;
                }
                if (memObj[i] != 0u && pfnDeleteMemoryObjectsEXT)
                {
                    pfnDeleteMemoryObjectsEXT(1, &memObj[i]);
                    memObj[i] = 0u;
                }
                if (guideTexId[i] != 0u && pfnDeleteTextures)
                {
                    pfnDeleteTextures(1, &guideTexId[i]);
                    guideTexId[i] = 0u;
                }
                if (guideMemObj[i] != 0u && pfnDeleteMemoryObjectsEXT)
                {
                    pfnDeleteMemoryObjectsEXT(1, &guideMemObj[i]);
                    guideMemObj[i] = 0u;
                }
                if (readySem[i] != 0u && pfnDeleteSemaphoresEXT)
                {
                    pfnDeleteSemaphoresEXT(1, &readySem[i]);
                    readySem[i] = 0u;
                }
                if (doneSem[i] != 0u && pfnDeleteSemaphoresEXT)
                {
                    pfnDeleteSemaphoresEXT(1, &doneSem[i]);
                    doneSem[i] = 0u;
                }
                raylibTex[i] = {};
            }
            generation = 0u;
            width = 0u;
            height = 0u;
            guideWidth = 0;
            guideHeight = 0;
            hasGuide = false;
            activeSlot = 0u;
            prevSlot = 0u;
            hasPrevSlot = false;
            hasSharedFrame = false;
            lastSharedTick = std::numeric_limits<uint64_t>::max();
        }

        bool importGeneration(const GSVulkanBackend::SharedGlFrameExport &exp, HostDisplayFilterMode filterMode)
        {
            if (!canUse() || !exp.valid || exp.width == 0u || exp.height == 0u)
                return false;
            for (uint32_t i = 0u; i < kRingSize; ++i)
            {
                if (!exp.memHandles[i] || exp.memSizes[i] == 0u ||
                    !exp.vkReadySemHandles[i] || !exp.glDoneSemHandles[i])
                {
                    return false;
                }
            }
            bool wantGuide = exp.hasFlowGuide && exp.flowGuideWidth > 0u && exp.flowGuideHeight > 0u;
            if (wantGuide)
            {
                for (uint32_t i = 0u; i < kRingSize; ++i)
                {
                    if (!exp.flowGuideMemHandles[i] || exp.flowGuideMemSizes[i] == 0u)
                    {
                        wantGuide = false;
                        break;
                    }
                }
            }

            cleanupObjects();
            while (pfnGetError() != kGlNoError) {}

            const int glFilter = (filterMode == HostDisplayFilterMode::Nearest) ? kGlNearest : kGlLinear;
            for (uint32_t i = 0u; i < kRingSize; ++i)
            {
                pfnCreateMemoryObjectsEXT(1, &memObj[i]);
                if (memObj[i] == 0u)
                {
                    failed = true;
                    cleanupObjects();
                    return false;
                }
                if (exp.dedicatedMemory)
                {
                    const int ded = 1;
                    pfnMemoryObjectParameterivEXT(memObj[i], kGlDedicatedMemoryObjectExt, &ded);
                }
                pfnImportMemoryWin32HandleEXT(memObj[i], exp.memSizes[i], kGlHandleTypeOpaqueWin32Ext, exp.memHandles[i]);

                if (pfnActiveTexture)
                    pfnActiveTexture(kGlTexture0);
                pfnGenTextures(1, &texId[i]);
                pfnBindTexture(kGlTexture2D, texId[i]);
                pfnTexParameteri(kGlTexture2D, kGlTextureTilingExt, kGlOptimalTilingExt);
                pfnTexStorageMem2DEXT(kGlTexture2D, 1, kGlRgba8,
                                      static_cast<int>(exp.width), static_cast<int>(exp.height),
                                      memObj[i], 0u);
                pfnTexParameteri(kGlTexture2D, kGlTextureMinFilter, glFilter);
                pfnTexParameteri(kGlTexture2D, kGlTextureMagFilter, glFilter);
                pfnTexParameteri(kGlTexture2D, kGlTextureWrapS, kGlClampToEdge);
                pfnTexParameteri(kGlTexture2D, kGlTextureWrapT, kGlClampToEdge);
                pfnBindTexture(kGlTexture2D, 0u);

                if (wantGuide)
                {
                    pfnCreateMemoryObjectsEXT(1, &guideMemObj[i]);
                    if (guideMemObj[i] == 0u)
                    {
                        failed = true;
                        cleanupObjects();
                        return false;
                    }
                    if (exp.dedicatedMemory)
                    {
                        const int ded = 1;
                        pfnMemoryObjectParameterivEXT(guideMemObj[i], kGlDedicatedMemoryObjectExt, &ded);
                    }
                    pfnImportMemoryWin32HandleEXT(guideMemObj[i], exp.flowGuideMemSizes[i],
                                                  kGlHandleTypeOpaqueWin32Ext, exp.flowGuideMemHandles[i]);

                    if (pfnActiveTexture)
                        pfnActiveTexture(kGlTexture0);
                    pfnGenTextures(1, &guideTexId[i]);
                    pfnBindTexture(kGlTexture2D, guideTexId[i]);
                    pfnTexParameteri(kGlTexture2D, kGlTextureTilingExt, kGlOptimalTilingExt);
                    pfnTexStorageMem2DEXT(kGlTexture2D, 1, kGlRgba8,
                                          static_cast<int>(exp.flowGuideWidth),
                                          static_cast<int>(exp.flowGuideHeight),
                                          guideMemObj[i], 0u);
                    pfnTexParameteri(kGlTexture2D, kGlTextureMinFilter, kGlNearest);
                    pfnTexParameteri(kGlTexture2D, kGlTextureMagFilter, kGlNearest);
                    pfnTexParameteri(kGlTexture2D, kGlTextureWrapS, kGlClampToEdge);
                    pfnTexParameteri(kGlTexture2D, kGlTextureWrapT, kGlClampToEdge);
                    pfnBindTexture(kGlTexture2D, 0u);
                }

                pfnGenSemaphoresEXT(1, &readySem[i]);
                pfnImportSemaphoreWin32HandleEXT(readySem[i], kGlHandleTypeOpaqueWin32Ext, exp.vkReadySemHandles[i]);
                pfnGenSemaphoresEXT(1, &doneSem[i]);
                pfnImportSemaphoreWin32HandleEXT(doneSem[i], kGlHandleTypeOpaqueWin32Ext, exp.glDoneSemHandles[i]);

                if (pfnGetError() != kGlNoError || texId[i] == 0u || readySem[i] == 0u || doneSem[i] == 0u ||
                    (wantGuide && guideTexId[i] == 0u))
                {
                    failed = true;
                    cleanupObjects();
                    return false;
                }

                raylibTex[i].id = texId[i];
                raylibTex[i].width = static_cast<int>(exp.width);
                raylibTex[i].height = static_cast<int>(exp.height);
                raylibTex[i].mipmaps = 1;
                raylibTex[i].format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            }

            generation = (exp.importGeneration != 0u) ? exp.importGeneration : exp.generation;
            width = exp.width;
            height = exp.height;
            if (wantGuide)
            {
                guideWidth = static_cast<int>(exp.flowGuideWidth);
                guideHeight = static_cast<int>(exp.flowGuideHeight);
                hasGuide = true;
            }
            return true;
        }

        void waitVkReady(uint32_t slot)
        {
            if (!valid() || slot >= kRingSize)
                return;
            if (hasGuide && guideTexId[slot] != 0u)
            {
                const unsigned int texs[2] = {texId[slot], guideTexId[slot]};
                const unsigned int layouts[2] = {kGlLayoutShaderReadOnlyExt, kGlLayoutShaderReadOnlyExt};
                pfnWaitSemaphoreEXT(readySem[slot], 0u, nullptr, 2u, texs, layouts);
            }
            else
            {
                const unsigned int layout = kGlLayoutShaderReadOnlyExt;
                pfnWaitSemaphoreEXT(readySem[slot], 0u, nullptr, 1u, &texId[slot], &layout);
            }
        }

        void signalGlDoneAndFlush(uint32_t slot)
        {
            if (!valid() || slot >= kRingSize)
                return;
            if (hasGuide && guideTexId[slot] != 0u)
            {
                const unsigned int texs[2] = {texId[slot], guideTexId[slot]};
                const unsigned int layouts[2] = {kGlLayoutShaderReadOnlyExt, kGlLayoutShaderReadOnlyExt};
                pfnSignalSemaphoreEXT(doneSem[slot], 0u, nullptr, 2u, texs, layouts);
            }
            else
            {
                const unsigned int layout = kGlLayoutShaderReadOnlyExt;
                pfnSignalSemaphoreEXT(doneSem[slot], 0u, nullptr, 1u, &texId[slot], &layout);
            }
            pfnFlush();
        }
    };
#endif

    std::mutex s_vkBackendMutex;
    const PS2Runtime *s_activeVkOwner = nullptr;
    GSVulkanBackend *s_activeVkBackend = nullptr;
    uint32_t s_activeVkScale = 0u;
    uint32_t s_activeVkMsaa = 1u;

    struct GlobalFunctionRangeOverride
    {
        uint32_t startAddress = 0u;
        uint32_t endAddress = 0u;
        PS2Runtime::RecompiledFunction originalFn = nullptr;
        PS2Runtime::RecompiledFunction hookFn = nullptr;
    };

    struct GlobalOverlayFunctionOverride
    {
        std::string overlayName;
        PS2Runtime::RecompiledFunction originalFn = nullptr;
        PS2Runtime::RecompiledFunction hookFn = nullptr;
    };

    std::vector<std::pair<uint32_t, PS2Runtime::RecompiledFunction>> &globalFunctionOverrides();
    std::vector<GlobalFunctionRangeOverride> &globalFunctionRangeOverrides();
    std::vector<GlobalOverlayFunctionOverride> &globalOverlayOverrides();

    enum class GsBackendMode
    {
        Auto,
        Vulkan,
        Cpu,
    };

    GsBackendMode parseRequestedGsBackend()
    {
        const char *v = std::getenv("DOTHACK_GS_BACKEND");
        if (!v || v[0] == '\0')
            return GsBackendMode::Auto;
        std::string mode;
        for (const char *p = v; *p != '\0'; ++p)
            mode.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
        if (mode == "cpu" || mode == "sw" || mode == "software" || mode == "0")
            return GsBackendMode::Cpu;
        if (mode == "vulkan" || mode == "vk")
            return GsBackendMode::Vulkan;
        return GsBackendMode::Auto;
    }

    void applyHostVsyncSwapInterval(bool enable)
    {
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        if (!IsWindowReady())
            return;
        using PfnWglGetProcAddress = void *(__stdcall *)(const char *);
        using PfnWglSwapIntervalEXT = int(__stdcall *)(int);
        void *glMod = GetModuleHandleW(L"opengl32.dll");
        if (!glMod)
            return;
        auto wglGetProc = reinterpret_cast<PfnWglGetProcAddress>(GetProcAddress(glMod, "wglGetProcAddress"));
        if (!wglGetProc)
            return;
        void *p = wglGetProc("wglSwapIntervalEXT");
        if (p != nullptr &&
            p != reinterpret_cast<void *>(1) &&
            p != reinterpret_cast<void *>(2) &&
            p != reinterpret_cast<void *>(3) &&
            p != reinterpret_cast<void *>(-1))
        {
            auto pfnSwapInterval = reinterpret_cast<PfnWglSwapIntervalEXT>(p);
            pfnSwapInterval(enable ? 1 : 0);
        }
#else
        (void)enable;
#endif
    }

    bool applyHostPacingMode(int hostFpsCap, uint64_t guestVsyncHz, bool hostVsyncHint)
    {
#if defined(PLATFORM_VITA) || defined(__ANDROID__)
        SetTargetFPS(hostFpsCap);
        (void)guestVsyncHz;
        (void)hostVsyncHint;
        return false;
#else
        if (!IsWindowReady())
            return false;

        applyHostVsyncSwapInterval(hostVsyncHint);

        const bool useGuestSync =
            !hostVsyncHint &&
            hostFpsCap > 0 &&
            static_cast<uint64_t>(hostFpsCap) == guestVsyncHz;

        if (useGuestSync)
        {
            SetTargetFPS(0);
            return true;
        }

        if (hostVsyncHint)
        {
            // When VSync is active, let the swap interval pace presentation cleanly at
            // the monitor's refresh rate (e.g. 60/100/120/144 Hz) instead of stacking
            // Raylib's software SetTargetFPS(60) sleep on top of SwapBuffers(), which
            // misses VBlanks and drops to 50 FPS / stutters on 100 Hz+ monitors.
            // Guest EE simulation remains locked to guestVsyncHz (60 Hz), and duplicate
            // host refreshes reuse the already-latched shared texture with near-zero cost.
            const int monitorHz = GetMonitorRefreshRate(GetCurrentMonitor());
            if (hostFpsCap <= 0 || hostFpsCap >= 60 || (monitorHz > 0 && std::abs(monitorHz - hostFpsCap) <= 2))
            {
                SetTargetFPS(0);
            }
            else
            {
                SetTargetFPS(hostFpsCap);
            }
            return false;
        }

        SetTargetFPS(hostFpsCap);
        return false;
#endif
    }

    void updateRuntimeWindowTitle(const std::string &baseTitle,
                                  int fpsCap,
                                  HostDisplayFilterMode filterMode,
                                  bool sharpShaderReady,
                                  bool vsyncHint,
                                  PS2Runtime::DisplayAspectMode aspectMode)
    {
        if (!IsWindowReady())
            return;
        uint32_t vkScale = 0u;
        uint32_t vkMsaa = 1u;
        {
            std::lock_guard<std::mutex> lock(s_vkBackendMutex);
            if (s_activeVkBackend)
            {
                vkScale = s_activeVkScale;
                vkMsaa = s_activeVkMsaa;
            }
        }
        std::ostringstream oss;
        oss << baseTitle << " [";
        if (vkScale != 0u)
        {
            oss << "VK " << vkScale << "x";
            if (vkMsaa > 1u)
                oss << " " << vkMsaa << "xMSAA";
            oss << " | ";
        }
        else
        {
            oss << "CPU | ";
        }
        oss << aspectModeLabel(aspectMode) << " | ";
        if (fpsCap <= 0)
            oss << "Uncapped";
        else
            oss << fpsCap << " FPS";
        oss << " | " << filterModeLabel(filterMode, sharpShaderReady);
        if (vsyncHint)
            oss << " | VSync";
        oss << "]";
        SetWindowTitle(oss.str().c_str());
    }

    bool isHeadlessEnvRequested()
    {
        const char *v = std::getenv("DOTHACK_HEADLESS");
        return v && v[0] != '\0' && v[0] != '0';
    }

    struct ScriptedInputEntry
    {
        bool useVsync = false;
        uint64_t startFrame = 0;
        uint64_t endFrame = 0;
        uint16_t pressedMask = 0; // bits set = pressed (inverted into active-low)
        uint8_t lx = 0x80u;
        uint8_t ly = 0x80u;
        uint8_t rx = 0x80u;
        uint8_t ry = 0x80u;
    };

    uint16_t parsePadButtonToken(const std::string &tok)
    {
        if (tok == "SELECT") return 1u << 0;
        if (tok == "L3") return 1u << 1;
        if (tok == "R3") return 1u << 2;
        if (tok == "START") return 1u << 3;
        if (tok == "UP") return 1u << 4;
        if (tok == "RIGHT") return 1u << 5;
        if (tok == "DOWN") return 1u << 6;
        if (tok == "LEFT") return 1u << 7;
        if (tok == "L2") return 1u << 8;
        if (tok == "R2") return 1u << 9;
        if (tok == "L1") return 1u << 10;
        if (tok == "R1") return 1u << 11;
        if (tok == "TRIANGLE") return 1u << 12;
        if (tok == "CIRCLE") return 1u << 13;
        if (tok == "CROSS" || tok == "X") return 1u << 14;
        if (tok == "SQUARE") return 1u << 15;
        return 0u;
    }

    struct AutotestConfig
    {
        bool headless = false;
        std::string screenshotDir;
        uint64_t screenshotEvery = 60u;
        uint64_t screenshotVsyncEvery = 0u;
        uint64_t maxFrames = 0u;
        uint64_t maxVsyncs = 0u;
        uint64_t saveStateVsync = 0u;
        uint64_t loadStateVsync = 0u;
        std::string saveStateTestPath;
        int openF2Tab = -1;
        bool openF2Remap = false;
        std::string glShotPath;
        uint64_t glShotVsync = 0u;
        bool glShotInterpOnly = false;
        std::vector<ScriptedInputEntry> script;

        static AutotestConfig fromEnv()
        {
            AutotestConfig cfg;
            cfg.headless = isHeadlessEnvRequested();
            if (const char *dir = std::getenv("DOTHACK_SCREENSHOT_DIR"))
            {
                if (dir[0] != '\0')
                {
                    cfg.screenshotDir = dir;
                    std::error_code ec;
                    std::filesystem::create_directories(cfg.screenshotDir, ec);
                }
            }
            if (const char *ev = std::getenv("DOTHACK_SCREENSHOT_EVERY"))
            {
                const long long v = std::atoll(ev);
                if (v > 0) cfg.screenshotEvery = static_cast<uint64_t>(v);
            }
            if (const char *mf = std::getenv("DOTHACK_MAX_FRAMES"))
            {
                const long long v = std::atoll(mf);
                if (v > 0) cfg.maxFrames = static_cast<uint64_t>(v);
            }
            if (const char *mv = std::getenv("DOTHACK_MAX_VSYNCS"))
            {
                const long long v = std::atoll(mv);
                if (v > 0) cfg.maxVsyncs = static_cast<uint64_t>(v);
            }
            if (const char *sv = std::getenv("DOTHACK_SCREENSHOT_VSYNC_EVERY"))
            {
                const long long v = std::atoll(sv);
                if (v > 0) cfg.screenshotVsyncEvery = static_cast<uint64_t>(v);
            }
            if (const char *ssv = std::getenv("DOTHACK_AUTOTEST_SAVESTATE_VSYNC"))
            {
                const long long v = std::atoll(ssv);
                if (v > 0) cfg.saveStateVsync = static_cast<uint64_t>(v);
            }
            if (const char *lsv = std::getenv("DOTHACK_AUTOTEST_LOADSTATE_VSYNC"))
            {
                const long long v = std::atoll(lsv);
                if (v > 0) cfg.loadStateVsync = static_cast<uint64_t>(v);
            }
            if (const char *stp = std::getenv("DOTHACK_SAVESTATE_TEST_PATH"))
            {
                if (stp[0] != '\0')
                    cfg.saveStateTestPath = stp;
            }
            if (const char *f2t = std::getenv("DOTHACK_AUTOTEST_OPEN_F2_TAB"))
            {
                if (f2t[0] != '\0')
                {
                    char *endPtr = nullptr;
                    const long v = std::strtol(f2t, &endPtr, 10);
                    if (endPtr != f2t && v >= 0 && v <= 3)
                        cfg.openF2Tab = static_cast<int>(v);
                }
            }
            if (const char *f2r = std::getenv("DOTHACK_AUTOTEST_OPEN_F2_REMAP"))
            {
                cfg.openF2Remap = (f2r[0] == '1');
            }
            if (const char *gp = std::getenv("DOTHACK_AUTOTEST_GL_SHOT_PATH"))
            {
                if (gp[0] != '\0')
                    cfg.glShotPath = gp;
            }
            if (const char *gv = std::getenv("DOTHACK_AUTOTEST_GL_SHOT_VSYNC"))
            {
                const long long v = std::atoll(gv);
                if (v > 0) cfg.glShotVsync = static_cast<uint64_t>(v);
            }
            if (const char *gi = std::getenv("DOTHACK_AUTOTEST_GL_SHOT_INTERP_ONLY"))
            {
                cfg.glShotInterpOnly = (gi[0] == '1');
            }
            if (const char *sc = std::getenv("DOTHACK_INPUT_SCRIPT"))
            {
                std::stringstream ss(sc);
                std::string item;
                while (std::getline(ss, item, ','))
                {
                    const auto dash = item.find('-');
                    const auto colon = item.find(':');
                    if (dash == std::string::npos || colon == std::string::npos || dash >= colon)
                        continue;
                    ScriptedInputEntry e{};
                    std::string startTok = item.substr(0, dash);
                    if (!startTok.empty() && (startTok[0] == 'v' || startTok[0] == 'V'))
                    {
                        e.useVsync = true;
                        startTok = startTok.substr(1);
                    }
                    e.startFrame = static_cast<uint64_t>(std::strtoull(startTok.c_str(), nullptr, 10));
                    e.endFrame = static_cast<uint64_t>(std::strtoull(item.substr(dash + 1, colon - dash - 1).c_str(), nullptr, 10));
                    std::stringstream bss(item.substr(colon + 1));
                    std::string tok;
                    while (std::getline(bss, tok, '+'))
                    {
                        if (tok.rfind("LX=", 0) == 0) e.lx = static_cast<uint8_t>(std::atoi(tok.c_str() + 3));
                        else if (tok.rfind("LY=", 0) == 0) e.ly = static_cast<uint8_t>(std::atoi(tok.c_str() + 3));
                        else if (tok.rfind("RX=", 0) == 0) e.rx = static_cast<uint8_t>(std::atoi(tok.c_str() + 3));
                        else if (tok.rfind("RY=", 0) == 0) e.ry = static_cast<uint8_t>(std::atoi(tok.c_str() + 3));
                        else e.pressedMask |= parsePadButtonToken(tok);
                    }
                    cfg.script.push_back(e);
                }
            }
            return cfg;
        }

        void applyInputForFrame(uint64_t frame, uint64_t vsync) const
        {
            if (script.empty())
                return;
            uint16_t pressed = 0u;
            uint8_t lx = 0x80u, ly = 0x80u, rx = 0x80u, ry = 0x80u;
            for (const auto &e : script)
            {
                const uint64_t clock = e.useVsync ? vsync : frame;
                if (clock >= e.startFrame && clock <= e.endFrame)
                {
                    pressed |= e.pressedMask;
                    if (e.lx != 0x80u) lx = e.lx;
                    if (e.ly != 0x80u) ly = e.ly;
                    if (e.rx != 0x80u) rx = e.rx;
                    if (e.ry != 0x80u) ry = e.ry;
                }
            }
            ps2_stubs::setPadOverrideState(static_cast<uint16_t>(~pressed), lx, ly, rx, ry);
        }
    };

    struct AutotestProfState
    {
        std::chrono::steady_clock::time_point prevProfTime = std::chrono::steady_clock::now();
        uint64_t prevVsync = 0u;
    };

    void saveAutotestScreenshot(PS2Runtime *rt, uint64_t frame, const std::string &dir, AutotestProfState &profState, ps2x::iop::IopSubsystem *iopSub = nullptr)
    {
        if (!rt || dir.empty())
            return;
        const bool s_profShot = isProfileEnabled();
        const auto shotT0 = s_profShot ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        rt->gs().latchHostPresentationFrame();
        std::vector<uint8_t> rgba;
        uint32_t w = 0u, h = 0u, dispFbp = 0u, srcFbp = 0u;
        bool preferred = false;
        const bool ok = rt->gs().copyLatchedHostPresentationFrame(rgba, w, h, &dispFbp, &srcFbp, &preferred);
        if (!ok || rgba.empty() || w == 0u || h == 0u)
        {
            const auto snap = rt->eeScheduler().snapshot();
            const auto &gsRegs = rt->memory().gs();
            std::cerr << "[autotest] frame=" << frame
                      << " vsync=" << rt->eeScheduler().currentVSyncTick()
                      << " overlay='" << rt->activeOverlayName() << "'"
                      << " pmode=0x" << std::hex << gsRegs.pmode
                      << " dispfb1=0x" << gsRegs.dispfb1
                      << " display1=0x" << gsRegs.display1
                      << " threads=" << std::dec << snap.threads.size();
            for (const auto &t : snap.threads)
            {
                std::cerr << " [T" << t.id << " p=" << t.currentPriority
                          << " st=" << static_cast<int>(t.status)
                          << " wr=" << static_cast<int>(t.waitReason)
                          << " pc=0x" << std::hex << t.pc
                          << " ra=0x" << t.ra << std::dec << "]";
            }
            std::cerr << " NO_FRAME" << std::endl;
            if (s_profShot)
            {
                const auto shotT1 = std::chrono::steady_clock::now();
                g_profShotUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(shotT1 - shotT0).count()), std::memory_order_relaxed);
            }
            return;
        }
        uint64_t nonBlack = 0u;
        const uint64_t totalPx = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        for (size_t i = 0; i + 3 < rgba.size(); i += 4)
        {
            if (rgba[i] > 4u || rgba[i + 1] > 4u || rgba[i + 2] > 4u)
                ++nonBlack;
            rgba[i + 3] = 255u;
        }
        char fname[64];
        std::snprintf(fname, sizeof(fname), "frame_%06llu.png", static_cast<unsigned long long>(frame));
        const std::string outPath = (std::filesystem::path(dir) / fname).string();
        Image img{};
        img.data = rgba.data();
        img.width = static_cast<int>(w);
        img.height = static_cast<int>(h);
        img.mipmaps = 1;
        img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        ExportImage(img, outPath.c_str());
        if (s_profShot)
        {
            const auto shotT1 = std::chrono::steady_clock::now();
            g_profShotUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(shotT1 - shotT0).count()), std::memory_order_relaxed);
        }
        const double pct = totalPx ? (100.0 * static_cast<double>(nonBlack) / static_cast<double>(totalPx)) : 0.0;
        std::cerr << "[autotest] frame=" << frame
                  << " vsync=" << rt->eeScheduler().currentVSyncTick()
                  << " overlay='" << rt->activeOverlayName() << "'"
                  << " size=" << w << "x" << h
                  << " dispFbp=" << dispFbp
                  << " nonBlack=" << static_cast<int>(pct) << "%"
                  << " saved=" << fname;
        {
            const auto snap = rt->eeScheduler().snapshot();
            const uint8_t *mem = rt->memory().getRDRAM();
            for (const auto &t : snap.threads)
            {
                uint32_t callerRa = 0u;
                if (mem && t.sp + 0x24u <= PS2_RAM_SIZE)
                {
                    std::memcpy(&callerRa, mem + t.sp + 0x20u, 4u);
                }
                std::cerr << " [T" << t.id << " p=" << t.currentPriority
                          << " st=" << static_cast<int>(t.status)
                          << " pc=0x" << std::hex << t.pc
                          << " ra=0x" << t.ra
                          << " sp20=0x" << callerRa << std::dec << "]";
            }
        }
        std::cerr << std::endl;
        const bool s_profRuntime = isProfileEnabled();
        if (s_profRuntime)
        {
            const auto nowProfTime = std::chrono::steady_clock::now();
            const uint64_t wallUs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(nowProfTime - profState.prevProfTime).count());
            profState.prevProfTime = nowProfTime;
            const uint64_t curVsync = rt->eeScheduler().currentVSyncTick();
            const uint64_t dVsync = (curVsync >= profState.prevVsync) ? (curVsync - profState.prevVsync) : 0u;
            profState.prevVsync = curVsync;
            const uint64_t shotUs = g_profShotUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t netWallUs = (wallUs > shotUs) ? (wallUs - shotUs) : 0u;
            const double netMsPerVs = dVsync ? (static_cast<double>(netWallUs) / (1000.0 * static_cast<double>(dVsync))) : 0.0;
            const double vsPerSec = netWallUs ? (static_cast<double>(dVsync) * 1.0e6 / static_cast<double>(netWallUs)) : 0.0;

            const uint64_t triUs = g_profDrawTriUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t triN = g_profDrawTriCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t triFastUs = g_profTriFastUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t triFastN = g_profTriFastCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t triSlowUs = g_profTriSlowUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t triSlowN = g_profTriSlowCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t triOmpN = g_profTriOmpCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t triPx = g_profTriPx.exchange(0u, std::memory_order_relaxed);
            const uint64_t decUs = g_profTexDecUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t hits = g_profTexHits.exchange(0u, std::memory_order_relaxed);
            const uint64_t miss = g_profTexMisses.exchange(0u, std::memory_order_relaxed);
            const uint64_t vu1Us = g_profVu1Us.exchange(0u, std::memory_order_relaxed);
            const uint64_t sprUs = g_profDrawSprUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t sprN = g_profDrawSprCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t sprOmpN = g_profSprOmpCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t sprPx = g_profSprPx.exchange(0u, std::memory_order_relaxed);
            const uint64_t clrUs = g_profClearUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t clrN = g_profClearCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t upUs = g_profUploadUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t upN = g_profUploadCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t upBytes = g_profUploadBytes.exchange(0u, std::memory_order_relaxed);
            const uint64_t copyUs = g_profCopyHostUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t copyN = g_profCopyHostCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t gifUs = g_profGifPktUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t gifN = g_profGifPktCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t vif1Us = g_profVif1Us.exchange(0u, std::memory_order_relaxed);
            const uint64_t vif1N = g_profVif1Calls.exchange(0u, std::memory_order_relaxed);
            const uint64_t dmaUs = g_profDmaUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t eeUs = g_profEeGuestUs.exchange(0u, std::memory_order_relaxed);
            const uint64_t iopUs = g_profIopUs.exchange(0u, std::memory_order_relaxed);
            std::cerr << "[prof] netWall=" << (netWallUs / 1000.0) << "ms(dVs=" << dVsync
                      << ",ms/vs=" << netMsPerVs << ",fps=" << vsPerSec << ",shot=" << (shotUs / 1000.0) << "ms)"
                      << " ee=" << (eeUs / 1000.0) << "ms"
                      << " dma=" << (dmaUs / 1000.0) << "ms"
                      << " vif1=" << (vif1Us / 1000.0) << "ms(" << vif1N << ")"
                      << " gif=" << (gifUs / 1000.0) << "ms(" << gifN << ")"
                      << " tri=" << (triUs / 1000.0) << "ms(" << triN << ",fast=" << (triFastUs / 1000.0) << "ms/" << triFastN
                      << ",slow=" << (triSlowUs / 1000.0) << "ms/" << triSlowN << ",omp=" << triOmpN << ",Mpx=" << (triPx / 1.0e6) << ")"
                      << " spr=" << (sprUs / 1000.0) << "ms(" << sprN << ",omp=" << sprOmpN << ",Mpx=" << (sprPx / 1.0e6) << ")"
                      << " clr=" << (clrUs / 1000.0) << "ms(" << clrN << ")"
                      << " up=" << (upUs / 1000.0) << "ms(" << upN << "," << (upBytes / 1024.0) << "KB)"
                      << " copy=" << (copyUs / 1000.0) << "ms(" << copyN << ")"
                      << " texDec=" << (decUs / 1000.0) << "ms(hit=" << hits << ",miss=" << miss << ")"
                      << " vu1=" << (vu1Us / 1000.0) << "ms(cyc="
                      << g_profVu1Cycles.exchange(0u, std::memory_order_relaxed)
                      << ",cap=" << g_profVu1MaxHits.exchange(0u, std::memory_order_relaxed) << ")"
                      << " vu0=(" << g_profVu0Calls.exchange(0u, std::memory_order_relaxed)
                      << ",z=" << g_profVu0Vi1Zero.exchange(0u, std::memory_order_relaxed)
                      << ",nz=" << g_profVu0Vi1NonZero.exchange(0u, std::memory_order_relaxed) << ")"
                      << " iop=" << (iopUs / 1000.0) << "ms" << std::endl;
            std::cerr << "[prof-gs]"
                      << " triFail(ate=" << g_profTriAteFail.exchange(0u, std::memory_order_relaxed)
                      << ",z<2=" << g_profTriZTestLt2.exchange(0u, std::memory_order_relaxed)
                      << ",date=" << g_profTriDate.exchange(0u, std::memory_order_relaxed)
                      << ",fge=" << g_profTriFge.exchange(0u, std::memory_order_relaxed)
                      << ",pabe=" << g_profTriPabe.exchange(0u, std::memory_order_relaxed)
                      << ",fba=" << g_profTriFba.exchange(0u, std::memory_order_relaxed)
                      << ",fbmsk=" << g_profTriFbmsk.exchange(0u, std::memory_order_relaxed)
                      << ",!fb32=" << g_profTriNotFb32.exchange(0u, std::memory_order_relaxed)
                      << ",!z32=" << g_profTriNotZ32.exchange(0u, std::memory_order_relaxed)
                      << ",zmsk=" << g_profTriZmsk.exchange(0u, std::memory_order_relaxed)
                      << ",noTex=" << g_profTriNoCachedTex.exchange(0u, std::memory_order_relaxed)
                      << ",texEqFb=" << g_profTriTexEqFb.exchange(0u, std::memory_order_relaxed)
                      << ",abe=" << g_profTriAbe.exchange(0u, std::memory_order_relaxed)
                      << ",iip=" << g_profTriIip.exchange(0u, std::memory_order_relaxed)
                      << ",sz=" << g_profTriSmall.exchange(0u, std::memory_order_relaxed)
                      << "/" << g_profTriMed.exchange(0u, std::memory_order_relaxed)
                      << "/" << g_profTriLarge.exchange(0u, std::memory_order_relaxed) << ")"
                      << " up(32=" << g_profUpCt32.exchange(0u, std::memory_order_relaxed)
                      << ",16=" << g_profUpCt16.exchange(0u, std::memory_order_relaxed)
                      << ",t8=" << g_profUpT8.exchange(0u, std::memory_order_relaxed)
                      << ",t4=" << g_profUpT4.exchange(0u, std::memory_order_relaxed)
                      << ",oth=" << g_profUpOther.exchange(0u, std::memory_order_relaxed) << ")"
                      << " clr(32=" << g_profClrCt32.exchange(0u, std::memory_order_relaxed)
                      << ",16=" << g_profClrCt16.exchange(0u, std::memory_order_relaxed)
                      << ",msk=" << g_profClrMasked.exchange(0u, std::memory_order_relaxed)
                      << ",Mpx=" << (g_profClrPx.exchange(0u, std::memory_order_relaxed) / 1.0e6) << ")"
                      << " texMiss(t8=" << g_profTexMissT8.exchange(0u, std::memory_order_relaxed)
                      << ",t4=" << g_profTexMissT4.exchange(0u, std::memory_order_relaxed)
                      << ",32=" << g_profTexMissCt32.exchange(0u, std::memory_order_relaxed)
                      << ",16=" << g_profTexMissCt16.exchange(0u, std::memory_order_relaxed)
                      << ",oth=" << g_profTexMissOther.exchange(0u, std::memory_order_relaxed)
                      << ",Mpx=" << (g_profTexDecPx.exchange(0u, std::memory_order_relaxed) / 1.0e6) << ")"
                      << " spr(c=" << g_profSprCached.exchange(0u, std::memory_order_relaxed)
                      << ",d32=" << g_profSprDirect32.exchange(0u, std::memory_order_relaxed)
                      << ",d16=" << g_profSprDirect16.exchange(0u, std::memory_order_relaxed)
                      << ",fb=" << g_profSprFallback.exchange(0u, std::memory_order_relaxed)
                      << ",nt=" << g_profSprNonTex.exchange(0u, std::memory_order_relaxed) << ")" << std::endl;
            const uint64_t vkSubN = g_profVkSubmitCalls.exchange(0u, std::memory_order_relaxed);
            const uint64_t vkUpN = g_profVkUploadImgCalls.exchange(0u, std::memory_order_relaxed);
            if (vkSubN || vkUpN)
            {
                std::cerr << "[prof-vk]"
                          << " submit=" << (g_profVkSubmitUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << vkSubN << ")"
                          << " beginTx=" << (g_profVkBeginTxUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << g_profVkBeginTxCalls.exchange(0u, std::memory_order_relaxed) << ")"
                          << " upImg=" << (g_profVkUploadImgUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << vkUpN << ")"
                          << " flushSync=" << (g_profVkFlushSyncUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << g_profVkFlushSyncCalls.exchange(0u, std::memory_order_relaxed) << ")"
                          << " rec=" << (g_profVkRecordDrawsUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << g_profVkRecordDrawsCalls.exchange(0u, std::memory_order_relaxed) << ")"
                          << " rb=" << (g_profVkReadbackUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << g_profVkReadbackCalls.exchange(0u, std::memory_order_relaxed) << ")"
                          << " texUp=" << (g_profVkTexUpUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms"
                          << " texCreate=" << (g_profVkTexCreateUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << g_profVkTexCreateCalls.exchange(0u, std::memory_order_relaxed) << ")"
                          << " wait=" << (g_profVkWaitFenceUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << g_profVkWaitFenceCalls.exchange(0u, std::memory_order_relaxed) << ")"
                          << " snap=" << (g_profVkSnapUs.exchange(0u, std::memory_order_relaxed) / 1000.0) << "ms(" << g_profVkSnapCalls.exchange(0u, std::memory_order_relaxed) << ")"
                          << std::endl;
            }
            if (iopSub)
            {
                int16_t spuProbe[1600];
                iopSub->renderSpu2Audio(spuProbe, 800u);
                const auto st = iopSub->takeSpu2Stats();
                std::cerr << "[spu2] active=" << st.activeVoices
                          << " kon=" << st.keyOnCount
                          << " dma=" << st.dmaWriteBytes << "B"
                          << " adma=" << st.autoDmaBytes << "B"
                          << " peak=(" << st.peakL << "," << st.peakR << ")"
                          << " revMask=0x" << std::hex << static_cast<unsigned>(st.reverbActiveMask) << std::dec
                          << " revPeak=(" << st.reverbWetPeakL << "," << st.reverbWetPeakR << ")" << std::endl;
            }
        }
    }
}
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"

namespace ps2x_png
{
    bool loadPngRgba8(const char *path, uint32_t &outW, uint32_t &outH, std::vector<uint8_t> &outRgba)
    {
        outW = 0u;
        outH = 0u;
        outRgba.clear();
        if (!path || path[0] == '\0')
            return false;
        Image img = LoadImage(path);
        if (!img.data || img.width <= 0 || img.height <= 0)
        {
            if (img.data)
                UnloadImage(img);
            return false;
        }
        if (img.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
            ImageFormat(&img, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
        if (!img.data || img.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        {
            if (img.data)
                UnloadImage(img);
            return false;
        }
        outW = static_cast<uint32_t>(img.width);
        outH = static_cast<uint32_t>(img.height);
        const size_t bytes = static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u;
        outRgba.resize(bytes);
        std::memcpy(outRgba.data(), img.data, bytes);
        UnloadImage(img);
        return true;
    }

    bool savePngRgba8(const char *path, uint32_t w, uint32_t h, const uint8_t *rgba)
    {
        if (!path || path[0] == '\0' || !rgba || w == 0u || h == 0u)
            return false;
        Image img{};
        img.data = const_cast<uint8_t *>(rgba);
        img.width = static_cast<int>(w);
        img.height = static_cast<int>(h);
        img.mipmaps = 1;
        img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        return ExportImage(img, path);
    }
}

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <sstream>

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 720;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01FF8000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        uint32_t pcs[64];
        uint64_t next;
    };

    thread_local DispatchHistory g_dispatchHistory{};
    const bool g_verboseDispatchLogs = isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    inline void pushDispatchPc(uint32_t pc) noexcept
    {
        DispatchHistory &h = g_dispatchHistory;
        constexpr uint64_t kCap = static_cast<uint64_t>(sizeof(h.pcs) / sizeof(h.pcs[0]));
        static_assert((kCap & (kCap - 1ull)) == 0ull, "DispatchHistory::pcs size must be power of two");
        constexpr uint64_t kMask = kCap - 1ull;
        h.pcs[h.next++ & kMask] = pc;
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        constexpr uint64_t kCap = static_cast<uint64_t>(sizeof(h.pcs) / sizeof(h.pcs[0]));
        constexpr uint64_t kMask = kCap - 1ull;
        const uint64_t count = (h.next >= kCap) ? kCap : h.next;
        if (count == 0ull)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint64_t i = 0ull; i < count; ++i)
        {
            const uint64_t idx = (h.next - count + i) & kMask;
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        state.cycles = 0;
        state.ebit = false;
        state.haltAfterDelaySlot = false;
        state.stoppedByD = false;
        state.stoppedByT = false;
        state.top = 0;
        state.branchPending = false;
        state.branchTarget = 0;
        state.branchDelay = 0;

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

static uint64_t hashUploadedFrameSample(const uint8_t *pixels, uint32_t width, uint32_t height) noexcept
{
    const size_t totalBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (!pixels || totalBytes < 8u)
        return 0u;
    const size_t wordCount = totalBytes / 8u;
    const size_t stride = std::max<size_t>(1u, wordCount / 256u);
    uint64_t hash = 14695981039346656037ull ^ (static_cast<uint64_t>(width) << 32u) ^ static_cast<uint64_t>(height);
    for (size_t i = 0u; i < wordCount; i += stride)
    {
        uint64_t word = 0u;
        std::memcpy(&word, pixels + i * 8u, 8u);
        hash ^= word;
        hash *= 1099511628211ull;
    }
    return hash;
}

static void UploadFrame(Texture2D &tex,
                        PS2Runtime *rt,
                        uint32_t &outWidth,
                        uint32_t &outHeight,
                        HostDisplayFilterMode filterMode,
                        ps2_present::FrameInterpPresenter *presenter,
                        bool captureHistoryForInterp,
                        uint64_t &lastFrameHash,
                        bool &outIsNewFrame)
{
    outIsNewFrame = false;
    PS2Runtime::FrameUploadState &state = rt->frameUploadState();

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    const bool needsLatch = !state.hasLatchedInitialFrame || currentTick != state.lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        state.lastPresentationTick = currentTick;
        state.hasLatchedInitialFrame = true;
    }
    else if (state.hasUploadedFrame)
    {
        outWidth = (state.lastWidth != 0u) ? state.lastWidth : FB_WIDTH;
        outHeight = (state.lastHeight != 0u) ? state.lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    bool uploaded = false;
    rt->gs().withLatchedHostPresentationFrame(
        state.scratch,
        [&](const uint8_t *pixels,
            uint32_t width,
            uint32_t height,
            uint32_t displayFbp,
            uint32_t sourceFbp,
            bool usedPreferredDisplaySource)
        {
            if (!pixels || width == 0u || height == 0u || width > 8192u || height > 4096u)
                return;

            PS2_IF_AGRESSIVE_LOGS({
                if (state.uploadDebugCount < 128u ||
                    displayFbp != state.lastDisplayFbp ||
                    sourceFbp != state.lastSourceFbp ||
                    usedPreferredDisplaySource != state.lastPreferred ||
                    width != state.lastWidth ||
                    height != state.lastHeight)
                {
                    std::cout << "[frame:upload] idx=" << state.uploadDebugCount
                              << " tick=" << currentTick
                              << " displayFbp=" << displayFbp
                              << " sourceFbp=" << sourceFbp
                              << " size=" << width << "x" << height
                              << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                              << std::endl;
                }
                ++state.uploadDebugCount;
            });
            const uint64_t sampleHash = hashUploadedFrameSample(pixels, width, height);
            const bool frameChanged = !state.hasUploadedFrame ||
                                      width != state.lastWidth ||
                                      height != state.lastHeight ||
                                      sampleHash != lastFrameHash;
            state.lastDisplayFbp = displayFbp;
            state.lastSourceFbp = sourceFbp;
            state.lastPreferred = usedPreferredDisplaySource;
            state.lastWidth = width;
            state.lastHeight = height;

            if (tex.id == 0u || tex.width != static_cast<int>(width) || tex.height != static_cast<int>(height))
            {
                if (presenter)
                    presenter->invalidateHistory();
                if (tex.id != 0u)
                    UnloadTexture(tex);
                Image frameImg{};
                frameImg.data = const_cast<uint8_t *>(pixels);
                frameImg.width = static_cast<int>(width);
                frameImg.height = static_cast<int>(height);
                frameImg.mipmaps = 1;
                frameImg.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                tex = LoadTextureFromImage(frameImg);
                applyFrameTextureSampling(tex, filterMode);
            }
            else
            {
                if (frameChanged && captureHistoryForInterp && presenter)
                {
                    presenter->captureHistoryFrame(tex.id, tex.width, tex.height);
                }
                UpdateTexture(tex, pixels);
            }

            lastFrameHash = sampleHash;
            outIsNewFrame = frameChanged;
            outWidth = width;
            outHeight = height;
            state.hasUploadedFrame = true;
            uploaded = true;
        });

    if (!uploaded)
    {
        if (tex.id == 0u || tex.width != FB_WIDTH || tex.height != DEFAULT_DISPLAY_HEIGHT)
        {
            if (tex.id != 0u)
                UnloadTexture(tex);
            Image blank = GenImageColor(FB_WIDTH, DEFAULT_DISPLAY_HEIGHT, MAGENTA);
            tex = LoadTextureFromImage(blank);
            UnloadImage(blank);
            applyFrameTextureSampling(tex, filterMode);
        }
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        state.lastWidth = outWidth;
        state.lastHeight = outHeight;
        state.hasUploadedFrame = true;
    }
}

PS2Runtime::PS2Runtime()
{
    g_dispatchCacheGen.fetch_add(1u, std::memory_order_relaxed);
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        {
            std::lock_guard<std::mutex> lock(s_vkBackendMutex);
            if (s_activeVkOwner == this)
            {
                s_activeVkBackend = nullptr;
                s_activeVkOwner = nullptr;
                s_activeVkScale = 0u;
            }
        }
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
        {
            std::lock_guard lock(m_eeKernelStateMutex);
            const uint32_t owned = static_cast<uint32_t>(m_eeSyscallOverrides.size());
            if (owned != 0u)
            {
                g_eeSyscallOverrideCount.fetch_sub(owned, std::memory_order_release);
            }
        }
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    static const bool s_profIop = (isProfileEnabled() || isEnvFlagEnabled("DOTHACK_PROFILE_IOP"));
    const auto ti0 = s_profIop ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    m_iopSubsystem->runEeCycles(eeCycles);
    if (s_profIop)
        g_profIopUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - ti0).count()), std::memory_order_relaxed);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    const GsBackendMode gsMode = parseRequestedGsBackend();
    if (gsMode != GsBackendMode::Cpu)
    {
        auto vkBackend = std::make_unique<GSVulkanBackend>();
        if (vkBackend->isReady())
        {
            GSVulkanBackend *rawVk = vkBackend.get();
            const uint32_t sc = vkBackend->scaleFactor();
            const uint32_t msaa = vkBackend->msaaSamples();
            vkBackend->setDisplayAspectRatio(effectiveDisplayAspect());
            vkBackend->setMipmapsEnabled(m_vulkanMipmapsEnabled.load(std::memory_order_acquire));
            vkBackend->setFlowGuideEnabled(!isHeadlessEnvRequested() &&
                                           (parseRequestedFrameInterp() != ps2_present::FrameInterpMode::Off));
            if (isProfileEnabled() || isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS"))
            {
                std::cerr << "[gs] Vulkan backend enabled: " << vkBackend->deviceName()
                          << " (" << vkBackend->horizontalScaleFactor() << "x" << sc
                          << ", MSAA " << msaa << "x, AF " << vkBackend->anisotropyLevel() << "x";
                if (vkBackend->texturePackEntryCount() > 0u)
                    std::cerr << ", HD Pack " << vkBackend->texturePackEntryCount() << " pngs";
                if (!vkBackend->textureDumpDirectory().empty())
                    std::cerr << ", Dump->" << vkBackend->textureDumpDirectory();
                std::cerr << ")" << std::endl;
            }
            m_gs.setRasterBackend(std::move(vkBackend));
            std::lock_guard<std::mutex> lock(s_vkBackendMutex);
            s_activeVkOwner = this;
            s_activeVkBackend = rawVk;
            s_activeVkScale = sc;
            s_activeVkMsaa = msaa;
        }
        else if (gsMode == GsBackendMode::Vulkan)
        {
            std::cerr << "[gs] Vulkan backend requested (--gs vulkan), but Vulkan initialization failed." << std::endl;
            return false;
        }
        else if (isProfileEnabled() || isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS"))
        {
            std::cerr << "[gs] Vulkan unavailable; falling back to CPU GS rasterizer" << std::endl;
        }
    }
    auto gifProcessFn = [this](const uint8_t *data, uint32_t size)
    { m_gs.processGIFPacket(data, size); };
    m_memory.setGifPacketCallback(gifProcessFn);
    m_gifArbiter.setProcessPacketFn(std::move(gifProcessFn));
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     static const bool s_profVu1 = isProfileEnabled();
                                     const auto t0 = s_profVu1 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     if (s_profVu1)
                                     {
                                         const auto t1 = std::chrono::steady_clock::now();
                                         g_profVu1Us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
                                     }
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     static const bool s_profVu1 = isProfileEnabled();
                                     const auto t0 = s_profVu1 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     if (s_profVu1)
                                     {
                                         const auto t1 = std::chrono::steady_clock::now();
                                         g_profVu1Us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
                                     }
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        ensureWindowsHighResTimer();
        m_baseWindowTitle = (title && title[0] != '\0') ? title : "PS2-Recomp";
        setDisplayAspectMode(parseRequestedAspectMode());
        setHudAspectCorrection(parseRequestedHudAspectCorrection());
        setAnalogDeadzone(parseRequestedAnalogDeadzone());
        setVulkanMipmapsEnabled(parseRequestedVulkanMipmaps());
        ps2_stubs::setPadRumbleEnabled(parseRequestedRumble());
        ps2_stubs::setPadMouseCameraOptions(parseRequestedMouseCamera(),
                                            parseRequestedMouseSensitivity(),
                                            parseRequestedMouseInvertY());
        ps2_stubs::setPadControlPreset(parseRequestedControlPreset());
        {
            const bool hasExplicitSettings = (std::getenv("DOTHACK_SETTINGS_PATH") != nullptr &&
                                              std::getenv("DOTHACK_SETTINGS_PATH")[0] != '\0');
            if (!isHeadlessEnvRequested() || hasExplicitSettings)
            {
                ps2_settings::RuntimeSettings loadedCfg{};
                if (ps2_settings::loadSettingsFile(ps2_settings::settingsFilePath(), loadedCfg) &&
                    !loadedCfg.controlBindings.empty())
                {
                    ps2_stubs::setPadCustomBindings(loadedCfg.controlBindings);
                }
            }
        }

        // Apply any game-specific function overrides registered via static initializers
        for (const auto &ov : globalFunctionOverrides())
        {
            replaceFunction(ov.first, ov.second);
        }
        for (const auto &ov : globalFunctionRangeOverrides())
        {
            if (!ov.originalFn || !ov.hookFn || ov.endAddress <= ov.startAddress)
                continue;
            const uint32_t startAddr = std::max(ov.startAddress, g_ps2RecompiledFunctionTableBase);
            const uint32_t endAddr = std::min(ov.endAddress, g_ps2RecompiledFunctionTableEnd);
            bool replacedAny = false;
            for (uint32_t addr = startAddr; addr < endAddr; addr += 4u)
            {
                const uint32_t slot = (addr - g_ps2RecompiledFunctionTableBase) >> 2;
                if (slot < g_ps2RecompiledFunctionTableSlotCount &&
                    g_ps2RecompiledFunctionTable[slot] == ov.originalFn)
                {
                    g_ps2RecompiledFunctionTable[slot] = ov.hookFn;
                    replacedAny = true;
                }
            }
            if (replacedAny)
            {
                g_dispatchCacheGen.fetch_add(1u, std::memory_order_relaxed);
            }
        }

        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        if (!isVerboseOrProfiled())
        {
            SetTraceLogLevel(LOG_ERROR);
        }
        if (!isHeadlessEnvRequested())
        {
            const int initFpsCap = configuredMaxFps();
            const uint64_t initVsyncHz = m_eeScheduler ? m_eeScheduler->vblankHz() : 60u;
            const bool initVsyncHint = isVsyncHintRequested();
            const HostDisplayFilterMode initFilter = parseRequestedFilterMode();
            const DisplayAspectMode initAspect = displayAspectMode();
            const bool startFullscreen = isEnvFlagEnabled("DOTHACK_FULLSCREEN");
            int initWinW = HOST_WINDOW_WIDTH;
            int initWinH = HOST_WINDOW_HEIGHT;
            chooseInitialWindowSize(initAspect, initWinW, initWinH);
#if !defined(__ANDROID__)
            if (hasAvailableDisplayMonitor())
            {
                unsigned int cfgFlags = FLAG_WINDOW_RESIZABLE;
                if (initVsyncHint)
                    cfgFlags |= FLAG_VSYNC_HINT;
                SetConfigFlags(cfgFlags);
                InitWindow(initWinW, initWinH, title);
                if (IsWindowReady())
                {
                    SetExitKey(KEY_NULL);
                }
                if (startFullscreen && IsWindowReady())
                {
                    ToggleBorderlessWindowed();
                }
                else if (IsWindowReady() && GetMonitorCount() > 0)
                {
                    const int monIdx = GetCurrentMonitor();
                    const int monW = GetMonitorWidth(monIdx);
                    const int monH = GetMonitorHeight(monIdx);
                    const Vector2 monPos = GetMonitorPosition(monIdx);
                    if (monW > 0 && monH > 0)
                    {
                        const int clampedW = std::min(initWinW, monW);
                        const int clampedH = std::min(initWinH, monH);
                        if (clampedW != initWinW || clampedH != initWinH)
                            SetWindowSize(clampedW, clampedH);
                        const int posX = static_cast<int>(monPos.x) + std::max(0, (monW - clampedW) / 2);
                        const int posY = static_cast<int>(monPos.y) + std::max(28, (monH - clampedH) / 2);
                        SetWindowPosition(posX, posY);
                    }
                }
                if (IsWindowReady() && GetScreenHeight() > 0)
                {
                    m_autoWindowAspect.store(
                        std::clamp(static_cast<float>(GetScreenWidth()) / static_cast<float>(GetScreenHeight()),
                                   kAspect4x3, 32.0f / 9.0f),
                        std::memory_order_release);
                    syncVulkanDisplayAspect();
                }
                applyHostPacingMode(initFpsCap, initVsyncHz, initVsyncHint);
                updateRuntimeWindowTitle(m_baseWindowTitle, initFpsCap, initFilter, true, initVsyncHint, initAspect);
                InitAudioDevice();
                m_audioBackend.setAudioReady(IsAudioDeviceReady());
                if (IsAudioDeviceReady())
                {
                    const float initMasterVol = parseRequestedMuted()
                                                    ? 0.0f
                                                    : (static_cast<float>(parseRequestedVolumePct()) * 0.01f);
                    SetMasterVolume(initMasterVol);
                }
            }
            else
            {
                if (isVerboseOrProfiled())
                {
                    std::cerr << "[runtime] No display monitor detected; falling back to headless mode." << std::endl;
                }
                m_audioBackend.setAudioReady(false);
            }
#else
            unsigned int cfgFlags = FLAG_WINDOW_RESIZABLE;
            if (initVsyncHint)
                cfgFlags |= FLAG_VSYNC_HINT;
            SetConfigFlags(cfgFlags);
            InitWindow(initWinW, initWinH, title);
            applyHostPacingMode(initFpsCap, initVsyncHz, initVsyncHint);
            updateRuntimeWindowTitle(m_baseWindowTitle, initFpsCap, initFilter, false, initVsyncHint, initAspect);
            InitAudioDevice();
            m_audioBackend.setAudioReady(IsAudioDeviceReady());
#endif
            if (m_debugUiInitCallback && IsWindowReady())
            {
                m_debugUiInitCallback(*this, m_debugUiUserData);
                m_debugUiInitialized = true;
            }
        }
        else
        {
            if (isVerboseOrProfiled())
            {
                std::cerr << "[runtime] Running in headless mode (DOTHACK_HEADLESS=1)" << std::endl;
            }
            m_audioBackend.setAudioReady(false);
        }
#endif

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_elfEntryPoint = header.entry;
    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if ((ph.flags & 0x1u) && ph.filesz > 0u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;

        const std::filesystem::path parentDir = paths.elfDirectory.parent_path();
        const bool hasDistinctParent = !parentDir.empty() && parentDir != paths.elfDirectory;

        if (const char *envMc0 = std::getenv("DOTHACK_MC0_DIR"); envMc0 && envMc0[0] != '\0')
        {
            paths.mcRoot = std::filesystem::path(envMc0);
        }
        else
        {
            const std::filesystem::path sharedMc0 = hasDistinctParent ? (parentDir / "mc0") : std::filesystem::path{};
            std::error_code mcEc;
            if (!sharedMc0.empty() && std::filesystem::is_directory(sharedMc0, mcEc) && !mcEc)
            {
                paths.mcRoot = sharedMc0;
            }
            else
            {
                paths.mcRoot = paths.elfDirectory / "mc0";
            }
        }

        if (const char *envIso = std::getenv("DOTHACK_ISO_PATH"); envIso && envIso[0] != '\0')
        {
            std::error_code ec;
            if (std::filesystem::is_regular_file(envIso, ec) && !ec)
            {
                paths.cdImage = std::filesystem::path(envIso);
            }
        }
        if (paths.cdImage.empty())
        {
            const std::string dirName = paths.elfDirectory.filename().string();
            if (!dirName.empty())
            {
                const std::string isoName = dirName + ".iso";
                const std::filesystem::path candidates[] = {
                    paths.elfDirectory / isoName,
                    hasDistinctParent ? (parentDir / isoName) : std::filesystem::path{},
                };
                for (const auto &cand : candidates)
                {
                    std::error_code ec;
                    if (!cand.empty() && std::filesystem::is_regular_file(cand, ec) && !ec)
                    {
                        paths.cdImage = cand;
                        break;
                    }
                }
            }
        }
        if (isVerboseOrProfiled())
        {
            std::cerr << "[io] Configured MC0 root: " << normalizeAbsolutePath(paths.mcRoot).string() << std::endl;
            if (!paths.cdImage.empty())
            {
                std::cerr << "[io] Configured CD image: " << normalizeAbsolutePath(paths.cdImage).string() << std::endl;
            }
        }
    }

    setIoPaths(paths);
}

namespace
{
    std::vector<PS2Runtime::OverlayFunctionTable> &globalOverlayTables()
    {
        static std::vector<PS2Runtime::OverlayFunctionTable> s_tables;
        return s_tables;
    }

    std::vector<std::pair<uint32_t, PS2Runtime::RecompiledFunction>> &globalFunctionOverrides()
    {
        static std::vector<std::pair<uint32_t, PS2Runtime::RecompiledFunction>> s_overrides;
        return s_overrides;
    }

    std::vector<GlobalFunctionRangeOverride> &globalFunctionRangeOverrides()
    {
        static std::vector<GlobalFunctionRangeOverride> s_overrides;
        return s_overrides;
    }

    std::vector<GlobalOverlayFunctionOverride> &globalOverlayOverrides()
    {
        static std::vector<GlobalOverlayFunctionOverride> s_overrides;
        return s_overrides;
    }

    bool isPure2dOrFmvOverlayName(const std::string &normalizedName) noexcept
    {
        return normalizedName.empty() ||
               normalizedName == "demo.prg" ||
               normalizedName == "toppage.prg" ||
               normalizedName == "desktop.prg";
    }

    std::string normalizeOverlayName(std::string_view name)
    {
        std::string out;
        out.reserve(name.size());
        for (char c : name)
        {
            if (c == '\0')
                break;
            if (c >= 'A' && c <= 'Z')
                out.push_back(static_cast<char>(c - 'A' + 'a'));
            else
                out.push_back(c);
        }
        return out;
    }

    PS2Runtime::RecompiledFunction lookupOverlayTableSlot(const PS2Runtime::OverlayFunctionTable *overlay, uint32_t address)
    {
        if (!overlay || !overlay->table || (address & 3u) != 0u || overlay->slotCount == 0u)
            return nullptr;
        if (address < overlay->tableBase || address >= overlay->tableEnd)
            return nullptr;
        const uint32_t slot = (address - overlay->tableBase) >> 2;
        if (slot >= overlay->slotCount)
            return nullptr;
        PS2Runtime::RecompiledFunction fn = overlay->table[slot];
        if (fn != nullptr)
        {
            const auto &ovlOverrides = globalOverlayOverrides();
            for (const auto &ov : ovlOverrides)
            {
                if (ov.originalFn == fn && ov.overlayName == overlay->name)
                    return ov.hookFn;
            }
        }
        return fn;
    }

    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    g_dispatchCacheGen.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

void PS2Runtime::registerGlobalOverlayTable(const OverlayFunctionTable &overlay)
{
    OverlayFunctionTable normalized = overlay;
    normalized.name = normalizeOverlayName(overlay.name);
    auto &tables = globalOverlayTables();
    for (auto &existing : tables)
    {
        if (existing.name == normalized.name && existing.loadAddress == normalized.loadAddress)
        {
            existing = normalized;
            return;
        }
    }
    tables.push_back(std::move(normalized));
}

void PS2Runtime::registerGlobalFunctionOverride(uint32_t address, RecompiledFunction func)
{
    auto &overrides = globalFunctionOverrides();
    for (auto &existing : overrides)
    {
        if (existing.first == address)
        {
            existing.second = func;
            return;
        }
    }
    overrides.emplace_back(address, func);
}

void PS2Runtime::registerGlobalFunctionOverrideRange(uint32_t startAddress,
                                                     uint32_t endAddress,
                                                     RecompiledFunction originalFn,
                                                     RecompiledFunction hookFn)
{
    if (!originalFn || !hookFn || endAddress <= startAddress)
        return;
    auto &overrides = globalFunctionRangeOverrides();
    for (auto &existing : overrides)
    {
        if (existing.originalFn == originalFn &&
            existing.startAddress == startAddress &&
            existing.endAddress == endAddress)
        {
            existing.hookFn = hookFn;
            return;
        }
    }
    overrides.push_back({startAddress, endAddress, originalFn, hookFn});
}

void PS2Runtime::registerGlobalOverlayFunctionOverride(std::string_view overlayName,
                                                       RecompiledFunction originalFn,
                                                       RecompiledFunction hookFn)
{
    if (!originalFn || !hookFn)
        return;
    const std::string normalized = normalizeOverlayName(overlayName);
    auto &overrides = globalOverlayOverrides();
    for (auto &existing : overrides)
    {
        if (existing.overlayName == normalized && existing.originalFn == originalFn)
        {
            existing.hookFn = hookFn;
            g_dispatchCacheGen.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
    }
    overrides.push_back({normalized, originalFn, hookFn});
    g_dispatchCacheGen.fetch_add(1u, std::memory_order_relaxed);
}

void PS2Runtime::setDisplayAspectMode(DisplayAspectMode mode)
{
    m_displayAspectMode.store(static_cast<uint32_t>(mode), std::memory_order_release);
    syncVulkanDisplayAspect();
}

PS2Runtime::DisplayAspectMode PS2Runtime::displayAspectMode() const noexcept
{
    return static_cast<DisplayAspectMode>(m_displayAspectMode.load(std::memory_order_acquire));
}

void PS2Runtime::setHudAspectCorrection(bool enabled)
{
    m_hudAspectCorrection.store(enabled, std::memory_order_release);
}

bool PS2Runtime::hudAspectCorrection() const noexcept
{
    return m_hudAspectCorrection.load(std::memory_order_acquire);
}

void PS2Runtime::setAnalogDeadzone(float deadzone)
{
    const float clamped = std::isfinite(deadzone) ? std::clamp(deadzone, 0.0f, 0.50f) : 0.12f;
    m_analogDeadzone.store(clamped, std::memory_order_release);
    ps2_stubs::setPadDeadzone(clamped);
}

float PS2Runtime::analogDeadzone() const noexcept
{
    return m_analogDeadzone.load(std::memory_order_acquire);
}

void PS2Runtime::setVulkanMipmapsEnabled(bool enabled)
{
    m_vulkanMipmapsEnabled.store(enabled, std::memory_order_release);
    std::lock_guard<std::mutex> lock(s_vkBackendMutex);
    if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
    {
        s_activeVkBackend->setMipmapsEnabled(enabled);
    }
}

bool PS2Runtime::vulkanMipmapsEnabled() const noexcept
{
    return m_vulkanMipmapsEnabled.load(std::memory_order_acquire);
}

float PS2Runtime::effectiveDisplayAspect() const noexcept
{
    const DisplayAspectMode mode = displayAspectMode();
    if (mode == DisplayAspectMode::Native4x3)
        return kAspect4x3;
    // Keep pure 2D/FMV overlays (logos, title screen, desktop) cleanly pillarboxed in 4:3
    if (!globalOverlayTables().empty() && !m_is3dGameplayOverlay.load(std::memory_order_acquire))
        return kAspect4x3;
    switch (mode)
    {
    case DisplayAspectMode::Wide16x10:
        return kAspect16x10;
    case DisplayAspectMode::Wide16x9:
        return kAspect16x9;
    case DisplayAspectMode::Ultrawide21x9:
        return kAspect21x9;
    case DisplayAspectMode::Auto:
        return std::clamp(m_autoWindowAspect.load(std::memory_order_acquire), kAspect4x3, 32.0f / 9.0f);
    case DisplayAspectMode::Native4x3:
    default:
        return kAspect4x3;
    }
}

float PS2Runtime::widescreenHorizontalScale() const noexcept
{
    const float effAspect = effectiveDisplayAspect();
    if (effAspect <= kAspect4x3 + 0.01f)
        return 1.0f;
    return kAspect4x3 / effAspect;
}

void PS2Runtime::syncVulkanDisplayAspect()
{
    const float effAspect = effectiveDisplayAspect();
    std::lock_guard<std::mutex> lock(s_vkBackendMutex);
    if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
    {
        s_activeVkBackend->setDisplayAspectRatio(effAspect);
    }
}

bool PS2Runtime::activateOverlay(std::string_view name)
{
    const std::string target = normalizeOverlayName(name);
    const auto &tables = globalOverlayTables();
    for (const auto &entry : tables)
    {
        if (entry.name == target)
        {
            if (m_activeOverlay != &entry)
            {
                m_activeOverlay = &entry;
                m_is3dGameplayOverlay.store(!isPure2dOrFmvOverlayName(entry.name), std::memory_order_release);
                g_dispatchCacheGen.fetch_add(1u, std::memory_order_relaxed);
                syncVulkanDisplayAspect();
                if (isVerboseOrProfiled())
                {
                    std::cerr << "[overlay] Activated '" << entry.name
                              << "' load=0x" << std::hex << entry.loadAddress
                              << " table=[0x" << entry.tableBase << ", 0x" << entry.tableEnd
                              << ") slots=" << std::dec << entry.slotCount << std::endl;
                }
            }
            return true;
        }
    }
    return false;
}

bool PS2Runtime::syncOverlayFromGuestMemory(const uint8_t *rdram)
{
    if (!rdram)
        return false;
    const auto &tables = globalOverlayTables();
    if (tables.empty())
        return false;

    uint32_t checkedAddrs[8] = {};
    size_t checkedCount = 0u;

    for (const auto &entry : tables)
    {
        const uint32_t loadAddr = entry.loadAddress;
        if (loadAddr == 0u || loadAddr + 0x40u > PS2_RAM_SIZE)
            continue;

        bool alreadyChecked = false;
        for (size_t i = 0; i < checkedCount; ++i)
        {
            if (checkedAddrs[i] == loadAddr)
            {
                alreadyChecked = true;
                break;
            }
        }
        if (alreadyChecked)
            continue;
        if (checkedCount < 8u)
            checkedAddrs[checkedCount++] = loadAddr;

        const uint8_t *hdr = rdram + loadAddr;
        if (hdr[0] == 'M' && hdr[1] == 'W' && hdr[2] == 'o' && hdr[3] == '3')
        {
            char rawName[33] = {};
            std::memcpy(rawName, hdr + 0x20, 32u);
            rawName[32] = '\0';
            if (activateOverlay(rawName))
            {
                return true;
            }
        }
    }
    return false;
}

std::string PS2Runtime::activeOverlayName() const
{
    return m_activeOverlay ? m_activeOverlay->name : std::string();
}

namespace
{
    struct ThreadLastLookup
    {
        const PS2Runtime *rt = nullptr;
        uint32_t gen = 0u;
        uint32_t addr = 0u;
        PS2Runtime::RecompiledFunction fn = nullptr;
    };
    thread_local ThreadLastLookup t_lastLookup{};
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    const uint32_t gen = static_cast<uint32_t>(g_dispatchCacheGen.load(std::memory_order_relaxed));
    if (t_lastLookup.rt == this && t_lastLookup.gen == gen && t_lastLookup.addr == address && t_lastLookup.fn != nullptr)
        return true;

    if (RecompiledFunction ovlFn = lookupOverlayTableSlot(m_activeOverlay, address))
    {
        t_lastLookup = {this, gen, address, ovlFn};
        return true;
    }
    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        if (RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot])
        {
            t_lastLookup = {this, gen, address, fn};
            return true;
        }
    }
    return false;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    const uint32_t gen = static_cast<uint32_t>(g_dispatchCacheGen.load(std::memory_order_relaxed));
    if (t_lastLookup.rt == this && t_lastLookup.gen == gen && t_lastLookup.addr == address && t_lastLookup.fn != nullptr)
        return t_lastLookup.fn;

    if (RecompiledFunction ovlFn = lookupOverlayTableSlot(m_activeOverlay, address))
    {
        t_lastLookup = {this, gen, address, ovlFn};
        return ovlFn;
    }

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            t_lastLookup = {this, gen, address, fn};
            return fn;
        }
    }

    if (m_boundRdram && syncOverlayFromGuestMemory(m_boundRdram))
    {
        if (RecompiledFunction ovlFn = lookupOverlayTableSlot(m_activeOverlay, address))
        {
            return ovlFn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    const bool dothackBoot105SetDefDBuff =
        g_verboseDispatchLogs &&
        targetPc == 0x10E620u &&
        sourcePc == 0x10B200u &&
        fallthroughPc == 0x10B208u;

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    const bool dispatchCheckpointDue = eeCheckpointDue(EeScheduler::kGuestDispatchCycles);

    if (dothackBoot105SetDefDBuff)
    {
        std::cerr
            << "[dothack:boot105-dispatch]"
            << " stage=entry"
            << " checkpoint=" << (dispatchCheckpointDue ? 1 : 0)
            << " pc=0x" << std::hex << ctx->pc
            << " ra=0x" << getRegU32(ctx, 31)
            << " target=0x" << targetPc
            << " fallthrough=0x" << fallthroughPc
            << std::dec
            << std::endl;
    }

    if (dispatchCheckpointDue)
    {
        if (dothackBoot105SetDefDBuff)
        {
            std::cerr
                << "[dothack:boot105-dispatch]"
                << " stage=checkpoint-return-false"
                << " pc=0x" << std::hex << ctx->pc
                << std::dec
                << std::endl;
        }
        return false;
    }

    RecompiledFunction targetFn = nullptr;
    if ((targetPc & 3u) == 0u)
    {
        const uint32_t gen = static_cast<uint32_t>(g_dispatchCacheGen.load(std::memory_order_relaxed));
        DispatchCacheSlot &slot = m_dispatchCache[(targetPc >> 2) & 2047u];
        if (slot.pc == targetPc && slot.gen == gen) [[likely]]
        {
            targetFn = slot.fn;
        }
        else
        {
            targetFn = lookupOverlayTableSlot(m_activeOverlay, targetPc);
            if (!targetFn)
            {
                uint32_t tblSlot = 0u;
                if (generatedFunctionTableSlot(targetPc, tblSlot))
                    targetFn = g_ps2RecompiledFunctionTable[tblSlot];
            }
            if (targetFn)
                slot = {gen, targetPc, targetFn};
        }
    }

    if (!isCall)
    {
        if (!targetFn)
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    if (!targetFn)
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    pushDispatchPc(targetPc);
    const uint32_t entryPc = ctx->pc;
    targetFn(rdram, ctx, this);

    if (dothackBoot105SetDefDBuff)
    {
        std::cerr
            << "[dothack:boot105-dispatch]"
            << " stage=after-target"
            << " pc=0x" << std::hex << ctx->pc
            << " ra=0x" << getRegU32(ctx, 31)
            << " entry=0x" << entryPc
            << " fallthrough=0x" << fallthroughPc
            << std::dec
            << " stop=" << (isStopRequested() ? 1 : 0)
            << std::endl;
    }

    if (isStopRequested() || ctx->pc == 0u)
    {
        if (dothackBoot105SetDefDBuff)
        {
            std::cerr
                << "[dothack:boot105-dispatch]"
                << " stage=stop-return-false"
                << " pc=0x" << std::hex << ctx->pc
                << std::dec
                << std::endl;
        }
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;

        if (dothackBoot105SetDefDBuff)
        {
            std::cerr
                << "[dothack:boot105-dispatch]"
                << " stage=entrypc-fixup"
                << " pc=0x" << std::hex << ctx->pc
                << std::dec
                << std::endl;
        }
    }

    const bool dispatchResult =
        ctx->pc == fallthroughPc;

    if (dothackBoot105SetDefDBuff)
    {
        std::cerr
            << "[dothack:boot105-dispatch]"
            << " stage=return"
            << " result=" << (dispatchResult ? 1 : 0)
            << " pc=0x" << std::hex << ctx->pc
            << " expected=0x" << fallthroughPc
            << std::dec
            << std::endl;
    }

    return dispatchResult;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    static const bool s_profVu0 = isProfileEnabled();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
    if (s_profVu0)
    {
        g_profVu0Calls.fetch_add(1u, std::memory_order_relaxed);
        if (m_vu0.state().vi[1] == 0)
            g_profVu0Vi1Zero.fetch_add(1u, std::memory_order_relaxed);
        else
            g_profVu0Vi1NonZero.fetch_add(1u, std::memory_order_relaxed);
    }
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void drainDmacCausesSlow(PS2Memory &memory, PS2Runtime *runtime, uint8_t *rdram)
{
    for (uint32_t cause : memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, runtime, cause);
    }
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    if (!m_memory.hasCompletedDmacCauses()) [[likely]]
        return;
    drainDmacCausesSlow(m_memory, this, rdram);
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    uint8_t out = 0u;
    if (!m_memory.tryRead8(vaddr, out)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0u;
    }
    return out;
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    uint16_t out = 0u;
    if (!m_memory.tryRead16(vaddr, out)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0u;
    }
    return out;
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    uint32_t out = 0u;
    if (!m_memory.tryRead32(vaddr, out)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0u;
    }
    return out;
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    uint64_t out = 0ull;
    if (!m_memory.tryRead64(vaddr, out)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0ull;
    }
    return out;
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    __m128i out = _mm_setzero_si128();
    if (!m_memory.tryRead128(vaddr, out)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
    return out;
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    if (!m_memory.tryWrite8(vaddr, value)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    if (!m_memory.tryWrite16(vaddr, value)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    if (!m_memory.tryWrite32(vaddr, value)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
        return;
    }
    if (m_memory.hasCompletedDmacCauses()) [[unlikely]]
    {
        drainDmacCausesSlow(m_memory, this, rdram);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    if (!m_memory.tryWrite64(vaddr, value)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    if (!m_memory.tryWrite128(vaddr, value)) [[unlikely]]
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    setEeFastPending(true);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_acquire);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDueSlow(uint32_t step) noexcept
{
    return m_eeScheduler && m_eeScheduler->checkpointDue(step);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSyncAction(currentTick + waitTicks - 1u,
                                   0,
                                   EeCompletionAction::makeSetPc(resumePc));
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    if (g_eeSyscallOverrideCount.load(std::memory_order_acquire) == 0u)
    {
        return false;
    }
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        if (m_eeSyscallOverrides.erase(syscallNumber) > 0u)
        {
            g_eeSyscallOverrideCount.fetch_sub(1u, std::memory_order_release);
        }
    }
    else
    {
        auto [it, inserted] = m_eeSyscallOverrides.emplace(syscallNumber, handler);
        if (inserted)
        {
            g_eeSyscallOverrideCount.fetch_add(1u, std::memory_order_release);
        }
        else
        {
            it->second = handler;
        }
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

namespace
{
    constexpr uint32_t kChunkOverlayExt = ps2_savestate::makeFourCC('O', 'V', 'L', 'Y');

    std::mutex &saveStateExtensionMutex()
    {
        static std::mutex s_mutex;
        return s_mutex;
    }

    std::vector<PS2Runtime::SaveStateExtension> &saveStateExtensionList()
    {
        static std::vector<PS2Runtime::SaveStateExtension> s_list;
        return s_list;
    }

    std::vector<PS2Runtime::SaveStateExtension> snapshotSaveStateExtensions()
    {
        std::lock_guard<std::mutex> lock(saveStateExtensionMutex());
        return saveStateExtensionList();
    }

    std::string formatSaveSlotLabel(const std::filesystem::path &path)
    {
        const std::string stem = path.stem().string();
        if (stem.rfind("slot", 0) == 0 && stem.size() > 4u)
        {
            return "Slot " + stem.substr(4u);
        }
        return stem.empty() ? std::string("State") : stem;
    }
}

void PS2Runtime::registerSaveStateExtension(const SaveStateExtension &ext)
{
    if (ext.id.empty() || !ext.save || !ext.load)
        return;
    std::lock_guard<std::mutex> lock(saveStateExtensionMutex());
    auto &list = saveStateExtensionList();
    for (auto &existing : list)
    {
        if (existing.id == ext.id)
        {
            existing = ext;
            return;
        }
    }
    list.push_back(ext);
}

std::filesystem::path PS2Runtime::saveStateSlotPath(int slot) const
{
    const int clampedSlot = std::clamp(slot, 1, 99);
    std::string gameTag;
    if (!m_loadedModules.empty() && !m_loadedModules[0].name.empty())
    {
        gameTag = m_loadedModules[0].name;
    }
    else
    {
        gameTag = getIoPaths().elfPath.filename().string();
    }
    const std::string safeGame = sanitizeGameIdForPath(gameTag);
    std::filesystem::path baseDir;
    if (const char *overrideDir = std::getenv("DOTHACK_SAVESTATE_DIR"); overrideDir && overrideDir[0] != '\0')
    {
        baseDir = std::filesystem::path(overrideDir);
    }
    else
    {
        baseDir = dothackUserDataDir() / "savestates";
    }
    return baseDir / safeGame / ("slot" + std::to_string(clampedSlot) + ".ps2state");
}

void PS2Runtime::setHostPaused(bool paused)
{
    m_hostPaused.store(paused, std::memory_order_release);
    if (m_eeScheduler)
    {
        m_eeScheduler->setHostPaused(paused);
    }
    if (paused)
    {
        ps2_stubs::stopPadRumble();
    }
}

bool PS2Runtime::isHostPaused() const noexcept
{
    return m_hostPaused.load(std::memory_order_acquire);
}

void PS2Runtime::setHostFastForward(bool enabled, int speed)
{
    const int clampedSpeed = (speed >= 3) ? 3 : 2;
    m_hostFastForwardSpeed.store(clampedSpeed, std::memory_order_release);
    m_hostFastForward.store(enabled, std::memory_order_release);
    if (m_eeScheduler)
    {
        m_eeScheduler->setHostSpeedMultiplier(enabled ? static_cast<float>(clampedSpeed) : 1.0f);
    }
}

bool PS2Runtime::isHostFastForward() const noexcept
{
    return m_hostFastForward.load(std::memory_order_acquire);
}

int PS2Runtime::hostFastForwardSpeed() const noexcept
{
    return m_hostFastForwardSpeed.load(std::memory_order_acquire);
}

bool PS2Runtime::saveStateToFile(const std::filesystem::path &path, std::string *errOut)
{
    auto setErr = [errOut](std::string_view msg)
    {
        if (errOut)
            *errOut = std::string(msg);
    };

    if (!m_memory.getRDRAM() || !m_memory.getGSVRAM())
    {
        setErr("runtime memory is not initialized");
        return false;
    }

    struct ScopedQuiesce
    {
        PS2Runtime *rt = nullptr;
        explicit ScopedQuiesce(PS2Runtime *r) : rt(r)
        {
            if (!rt)
                return;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            if (rt->m_presentLoopActive.load(std::memory_order_acquire))
            {
                rt->m_presentPauseRequested.store(true, std::memory_order_release);
                while (rt->m_presentLoopActive.load(std::memory_order_acquire) &&
                       !rt->m_presentPausedAck.load(std::memory_order_acquire) &&
                       !rt->isStopRequested() &&
                       std::chrono::steady_clock::now() < deadline)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            if (rt->m_spu2AudioThreadActive.load(std::memory_order_acquire))
            {
                rt->m_spu2AudioPauseRequested.store(true, std::memory_order_release);
                while (rt->m_spu2AudioThreadActive.load(std::memory_order_acquire) &&
                       !rt->m_spu2AudioPausedAck.load(std::memory_order_acquire) &&
                       !rt->isStopRequested() &&
                       std::chrono::steady_clock::now() < deadline)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        }
        ~ScopedQuiesce()
        {
            if (!rt)
                return;
            rt->m_spu2AudioPauseRequested.store(false, std::memory_order_release);
            rt->m_presentPauseRequested.store(false, std::memory_order_release);
        }
    } quiesce(this);

    if (m_eeScheduler && !m_eeScheduler->canSaveStateSafely())
    {
        setErr("active interrupt/callback in progress");
        return false;
    }
    if (ps2_stubs::isMpegPlaybackActive())
    {
        setErr("disabled during FMV movie playback");
        return false;
    }
    if (ps2_stubs::hasOpenMcWriteFile() || m_vfs.hasOpenWriteFile())
    {
        setErr("Memory Card or file write in progress");
        return false;
    }

    const auto extensions = snapshotSaveStateExtensions();
    for (const auto &ext : extensions)
    {
        if (ext.canSave && !ext.canSave())
        {
            setErr("active hook transition (" + ext.id + ")");
            return false;
        }
    }

    m_memory.processPendingTransfers();

    ps2_savestate::SaveStateContainer container{};
    const std::string curElfName = !m_loadedModules.empty()
                                       ? m_loadedModules[0].name
                                       : getIoPaths().elfPath.filename().string();
    container.header.setElfName(curElfName);
    container.header.elfEntryPoint = m_elfEntryPoint;
    container.header.setActiveOverlay(activeOverlayName());
    container.header.timestampUtc = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());

    // IMPORTANT: GS::saveState flushes & syncs dirty Vulkan GPU targets back into 4 MB m_gsVRAM,
    // so serialize GS BEFORE PS2Memory so m_gsVRAM is 100% up-to-date.
    {
        std::vector<uint8_t> gsData;
        m_gs.saveState(gsData);
        container.setChunk(ps2_savestate::kChunkGs, 1u, std::move(gsData));
    }
    {
        std::vector<uint8_t> memData;
        memData.reserve(PS2_RAM_SIZE + PS2_GS_VRAM_SIZE + 512u * 1024u);
        m_memory.saveState(memData);
        container.setChunk(ps2_savestate::kChunkMemory, 1u, std::move(memData));
    }
    {
        std::vector<uint8_t> gifData;
        m_gifArbiter.saveState(gifData);
        container.setChunk(ps2_savestate::kChunkGif, 1u, std::move(gifData));
    }
    {
        std::vector<uint8_t> vu0Data;
        m_vu0.saveState(vu0Data);
        container.setChunk(ps2_savestate::kChunkVu0, 1u, std::move(vu0Data));
    }
    {
        std::vector<uint8_t> vu1Data;
        m_vu1.saveState(vu1Data);
        container.setChunk(ps2_savestate::kChunkVu1, 1u, std::move(vu1Data));
    }
    {
        std::vector<uint8_t> eescData;
        if (m_eeScheduler)
            m_eeScheduler->saveState(eescData);
        container.setChunk(ps2_savestate::kChunkEeScheduler, 1u, std::move(eescData));
    }
    {
        std::vector<uint8_t> iopData;
        if (m_iopSubsystem)
            m_iopSubsystem->saveState(iopData);
        container.setChunk(ps2_savestate::kChunkIop, 1u, std::move(iopData));
    }
    {
        std::vector<uint8_t> vfsData;
        m_vfs.saveState(vfsData);
        container.setChunk(ps2_savestate::kChunkVfs, 1u, std::move(vfsData));
    }
    {
        std::vector<uint8_t> kernData;
        ps2_savestate::saveKernelAndStubState(kernData);
        container.setChunk(ps2_savestate::kChunkKernel, 1u, std::move(kernData));
    }
    {
        std::vector<uint8_t> rtData;
        ps2_savestate::BinaryWriter w(rtData);
        w.writeU32(1u);
        w.writeU32(static_cast<uint32_t>(sizeof(R5900Context)));
        w.writeBytes(&m_cpuContext, sizeof(R5900Context));
        {
            std::lock_guard<std::mutex> lock(m_eeKernelStateMutex);
            w.writeU32(static_cast<uint32_t>(m_eeExitHandlers.size()));
            for (const auto &[tid, handlers] : m_eeExitHandlers)
            {
                w.writeI32(static_cast<int32_t>(tid));
                w.writeU32(static_cast<uint32_t>(handlers.size()));
                for (const auto &h : handlers)
                {
                    w.writeU32(h.function);
                    w.writeU32(h.argument);
                }
            }
            w.writeU32(static_cast<uint32_t>(m_eeSyscallOverrides.size()));
            for (const auto &[num, handler] : m_eeSyscallOverrides)
            {
                w.writeU32(num);
                w.writeU32(handler);
            }
            w.writeU32(static_cast<uint32_t>(m_eeSyscallMirrorAddresses.size()));
            for (const uint32_t addr : m_eeSyscallMirrorAddresses)
            {
                w.writeU32(addr);
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_guestHeapMutex);
            w.writeU32(m_guestHeapBase);
            w.writeU32(m_guestHeapEnd);
            w.writeU32(m_guestHeapLimit);
            w.writeU32(m_guestHeapSuggestedBase);
            w.writeBool(m_guestHeapConfigured);
            w.writeU32(static_cast<uint32_t>(m_guestHeapBlocks.size()));
            for (const auto &blk : m_guestHeapBlocks)
            {
                w.writeU32(blk.addr);
                w.writeU32(blk.size);
                w.writeBool(blk.free);
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
            w.writeU32(m_asyncCallbackStackFloor);
            w.writeU32(m_asyncCallbackStackTop);
        }
        w.writeString(activeOverlayName());
        w.writeU32(static_cast<uint32_t>(m_loadedModules.size()));
        for (const auto &mod : m_loadedModules)
        {
            w.writeString(mod.name);
            w.writeU32(mod.baseAddress);
            w.writeU64(static_cast<uint64_t>(mod.size));
            w.writeBool(mod.active);
        }
        container.setChunk(ps2_savestate::kChunkRuntime, 1u, std::move(rtData));
    }
    {
        std::vector<uint8_t> extData;
        ps2_savestate::BinaryWriter w(extData);
        w.writeU32(1u);
        w.writeU32(static_cast<uint32_t>(extensions.size()));
        for (const auto &ext : extensions)
        {
            std::vector<uint8_t> blob;
            if (ext.save)
                ext.save(blob);
            w.writeString(ext.id);
            w.writeByteVector(blob);
        }
        container.setChunk(kChunkOverlayExt, 1u, std::move(extData));
    }
    {
        // Capture a 240x120 RGBA thumbnail from the current display framebuffer
        // (works in Vulkan, CPU GS, and headless modes without needing OpenGL).
        m_gs.latchHostPresentationFrame();
        std::vector<uint8_t> thumbFrameRgba;
        uint32_t thumbSrcW = 0u;
        uint32_t thumbSrcH = 0u;
        if (m_gs.copyLatchedHostPresentationFrame(thumbFrameRgba, thumbSrcW, thumbSrcH) &&
            thumbSrcW > 0u && thumbSrcH > 0u &&
            thumbFrameRgba.size() >= static_cast<size_t>(thumbSrcW) * static_cast<size_t>(thumbSrcH) * 4u)
        {
            ps2_savestate::SaveStateThumbnail thumb =
                ps2_savestate::downsampleRgbaThumbnail(thumbFrameRgba.data(),
                                                       static_cast<int>(thumbSrcW),
                                                       static_cast<int>(thumbSrcH),
                                                       240,
                                                       120);
            for (size_t i = 3u; i < thumb.rgba.size(); i += 4u)
            {
                thumb.rgba[i] = 255u;
            }
            std::vector<uint8_t> thumbBytes = ps2_savestate::encodeThumbnailChunk(thumb);
            if (!thumbBytes.empty())
            {
                container.setChunk(ps2_savestate::kChunkThumb, 1u, std::move(thumbBytes));
            }
        }
    }

    const bool writeOk = ps2_savestate::writeSaveStateFile(path, container, errOut);
    if (writeOk)
    {
        m_saveStateChangeSeq.fetch_add(1u, std::memory_order_release);
    }
    return writeOk;
}

bool PS2Runtime::loadStateFromFile(const std::filesystem::path &path, std::string *errOut)
{
    auto setErr = [errOut](std::string_view msg)
    {
        if (errOut)
            *errOut = std::string(msg);
    };

    if (!m_memory.getRDRAM() || !m_memory.getGSVRAM())
    {
        setErr("runtime memory is not initialized");
        return false;
    }

    // Validate full container (magic, version, header CRC, decompression, payload hash, chunk CRCs)
    // BEFORE mutating any live state.
    ps2_savestate::SaveStateContainer container{};
    if (!ps2_savestate::readSaveStateFile(path, container, errOut))
    {
        return false;
    }

    const std::string curElfName = !m_loadedModules.empty()
                                       ? m_loadedModules[0].name
                                       : getIoPaths().elfPath.filename().string();
    const std::string savedElfName = container.header.elfNameString();
    if (!curElfName.empty() && !savedElfName.empty() && savedElfName != curElfName)
    {
        setErr("save state belongs to a different game (" + savedElfName + " != " + curElfName + ")");
        return false;
    }
    if (m_elfEntryPoint != 0u && container.header.elfEntryPoint != 0u &&
        container.header.elfEntryPoint != m_elfEntryPoint)
    {
        setErr("save state ELF entry point mismatch");
        return false;
    }

    const auto *memChunk = container.findChunk(ps2_savestate::kChunkMemory);
    const auto *gsChunk = container.findChunk(ps2_savestate::kChunkGs);
    const auto *gifChunk = container.findChunk(ps2_savestate::kChunkGif);
    const auto *vu0Chunk = container.findChunk(ps2_savestate::kChunkVu0);
    const auto *vu1Chunk = container.findChunk(ps2_savestate::kChunkVu1);
    const auto *eescChunk = container.findChunk(ps2_savestate::kChunkEeScheduler);
    const auto *iopChunk = container.findChunk(ps2_savestate::kChunkIop);
    const auto *vfsChunk = container.findChunk(ps2_savestate::kChunkVfs);
    const auto *kernChunk = container.findChunk(ps2_savestate::kChunkKernel);
    const auto *rtChunk = container.findChunk(ps2_savestate::kChunkRuntime);
    const auto *extChunk = container.findChunk(kChunkOverlayExt);

    if (!memChunk || !gsChunk || !gifChunk || !vu0Chunk || !vu1Chunk ||
        !eescChunk || !iopChunk || !vfsChunk || !kernChunk || !rtChunk)
    {
        setErr("save state is missing required subsystem chunks");
        return false;
    }

    // Pre-parse RT00 chunk into local temporaries before touching live state.
    R5900Context parsedCpu{};
    std::unordered_map<int, std::vector<EeExitHandlerRegistration>> parsedExitHandlers;
    std::unordered_map<uint32_t, uint32_t> parsedSyscallOverrides;
    std::unordered_set<uint32_t> parsedSyscallMirrors;
    uint32_t parsedHeapBase = 0u;
    uint32_t parsedHeapEnd = 0u;
    uint32_t parsedHeapLimit = 0u;
    uint32_t parsedHeapSuggestedBase = 0u;
    bool parsedHeapConfigured = false;
    std::vector<GuestHeapBlock> parsedHeapBlocks;
    uint32_t parsedAsyncFloor = 0u;
    uint32_t parsedAsyncTop = 0u;
    std::string parsedOverlayName;
    std::vector<LoadedModule> parsedModules;
    {
        ps2_savestate::BinaryReader r(rtChunk->data.data(), rtChunk->data.size(), 0u);
        uint32_t ver = 0u;
        uint32_t ctxSz = 0u;
        if (!r.readU32(ver) || ver != 1u ||
            !r.readU32(ctxSz) || ctxSz != static_cast<uint32_t>(sizeof(R5900Context)) ||
            !r.readBytes(&parsedCpu, sizeof(R5900Context)))
        {
            setErr("corrupt RT00 header in save state");
            return false;
        }
        uint32_t exitMapCount = 0u;
        if (!r.readU32(exitMapCount) || exitMapCount > 4096u)
        {
            setErr("corrupt RT00 exit handlers in save state");
            return false;
        }
        for (uint32_t i = 0u; i < exitMapCount; ++i)
        {
            int32_t tid = 0;
            uint32_t vecCount = 0u;
            if (!r.readI32(tid) || !r.readU32(vecCount) || vecCount > 4096u)
            {
                setErr("corrupt RT00 exit handler vector");
                return false;
            }
            auto &vec = parsedExitHandlers[static_cast<int>(tid)];
            vec.resize(vecCount);
            for (uint32_t j = 0u; j < vecCount; ++j)
            {
                if (!r.readU32(vec[j].function) || !r.readU32(vec[j].argument))
                {
                    setErr("corrupt RT00 exit handler entry");
                    return false;
                }
            }
        }
        uint32_t overrideCount = 0u;
        if (!r.readU32(overrideCount) || overrideCount > 4096u)
        {
            setErr("corrupt RT00 syscall overrides");
            return false;
        }
        for (uint32_t i = 0u; i < overrideCount; ++i)
        {
            uint32_t num = 0u;
            uint32_t handler = 0u;
            if (!r.readU32(num) || !r.readU32(handler))
            {
                setErr("corrupt RT00 syscall override entry");
                return false;
            }
            parsedSyscallOverrides.emplace(num, handler);
        }
        uint32_t mirrorCount = 0u;
        if (!r.readU32(mirrorCount) || mirrorCount > 4096u)
        {
            setErr("corrupt RT00 syscall mirrors");
            return false;
        }
        for (uint32_t i = 0u; i < mirrorCount; ++i)
        {
            uint32_t addr = 0u;
            if (!r.readU32(addr))
            {
                setErr("corrupt RT00 syscall mirror address");
                return false;
            }
            parsedSyscallMirrors.insert(addr);
        }
        uint32_t blockCount = 0u;
        if (!r.readU32(parsedHeapBase) ||
            !r.readU32(parsedHeapEnd) ||
            !r.readU32(parsedHeapLimit) ||
            !r.readU32(parsedHeapSuggestedBase) ||
            !r.readBool(parsedHeapConfigured) ||
            !r.readU32(blockCount) || blockCount > 65536u)
        {
            setErr("corrupt RT00 guest heap header");
            return false;
        }
        parsedHeapBlocks.resize(blockCount);
        for (uint32_t i = 0u; i < blockCount; ++i)
        {
            if (!r.readU32(parsedHeapBlocks[i].addr) ||
                !r.readU32(parsedHeapBlocks[i].size) ||
                !r.readBool(parsedHeapBlocks[i].free))
            {
                setErr("corrupt RT00 guest heap block");
                return false;
            }
        }
        uint32_t modCount = 0u;
        if (!r.readU32(parsedAsyncFloor) ||
            !r.readU32(parsedAsyncTop) ||
            !r.readString(parsedOverlayName, 256u) ||
            !r.readU32(modCount) || modCount > 1024u)
        {
            setErr("corrupt RT00 overlay/module table");
            return false;
        }
        parsedModules.resize(modCount);
        for (uint32_t i = 0u; i < modCount; ++i)
        {
            uint64_t modSize = 0u;
            if (!r.readString(parsedModules[i].name, 1024u) ||
                !r.readU32(parsedModules[i].baseAddress) ||
                !r.readU64(modSize) ||
                !r.readBool(parsedModules[i].active))
            {
                setErr("corrupt RT00 module entry");
                return false;
            }
            parsedModules[i].size = static_cast<size_t>(modSize);
        }
    }

    struct ScopedQuiesce
    {
        PS2Runtime *rt = nullptr;
        explicit ScopedQuiesce(PS2Runtime *r) : rt(r)
        {
            if (!rt)
                return;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
            if (rt->m_presentLoopActive.load(std::memory_order_acquire))
            {
                rt->m_presentPauseRequested.store(true, std::memory_order_release);
                while (rt->m_presentLoopActive.load(std::memory_order_acquire) &&
                       !rt->m_presentPausedAck.load(std::memory_order_acquire) &&
                       !rt->isStopRequested() &&
                       std::chrono::steady_clock::now() < deadline)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            if (rt->m_spu2AudioThreadActive.load(std::memory_order_acquire))
            {
                rt->m_spu2AudioPauseRequested.store(true, std::memory_order_release);
                while (rt->m_spu2AudioThreadActive.load(std::memory_order_acquire) &&
                       !rt->m_spu2AudioPausedAck.load(std::memory_order_acquire) &&
                       !rt->isStopRequested() &&
                       std::chrono::steady_clock::now() < deadline)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        }
        ~ScopedQuiesce()
        {
            if (!rt)
                return;
            rt->m_spu2AudioPauseRequested.store(false, std::memory_order_release);
            rt->m_presentPauseRequested.store(false, std::memory_order_release);
        }
    } quiesce(this);

    // Teardown live host transients cleanly before restoring state.
    ps2_stubs::resetMpegStubState();
    m_audioBackend.stopAll();
    ps2_stubs::stopPadRumble();

    // 1. Restore memory (RDRAM, scratchpad, 4 MB m_gsVRAM, VU code/data, EE timers, IO/GS regs) FIRST.
    {
        size_t off = 0u;
        if (!m_memory.loadState(memChunk->data.data(), memChunk->data.size(), off))
        {
            setErr("failed to restore PS2Memory state");
            return false;
        }
    }
    // 2. Restore GS state (re-invalidates Vulkan/CPU caches against restored m_gsVRAM).
    {
        size_t off = 0u;
        if (!m_gs.loadState(gsChunk->data.data(), gsChunk->data.size(), off))
        {
            setErr("failed to restore GS state");
            return false;
        }
    }
    // 3. Restore GIF arbiter, VU0, VU1.
    {
        size_t off = 0u;
        if (!m_gifArbiter.loadState(gifChunk->data.data(), gifChunk->data.size(), off))
        {
            setErr("failed to restore GIF arbiter state");
            return false;
        }
    }
    {
        size_t off = 0u;
        if (!m_vu0.loadState(vu0Chunk->data.data(), vu0Chunk->data.size(), off))
        {
            setErr("failed to restore VU0 state");
            return false;
        }
    }
    {
        size_t off = 0u;
        if (!m_vu1.loadState(vu1Chunk->data.data(), vu1Chunk->data.size(), off))
        {
            setErr("failed to restore VU1 state");
            return false;
        }
    }
    // 4. Restore IOP subsystem (including SPU2 + Reverb + ADMA).
    if (m_iopSubsystem)
    {
        size_t off = 0u;
        if (!m_iopSubsystem->loadState(iopChunk->data.data(), iopChunk->data.size(), off))
        {
            setErr("failed to restore IOP/SPU2 state");
            return false;
        }
    }
    // 5. Restore VFS descriptors.
    {
        const IoPaths &io = getIoPaths();
        PS2VfsMounts mounts{io.hostRoot, io.cdRoot, io.mcRoot};
        size_t off = 0u;
        if (!m_vfs.loadState(vfsChunk->data.data(), vfsChunk->data.size(), off, mounts, m_romDevice))
        {
            setErr("failed to restore VFS state");
            return false;
        }
    }
    // 6. Restore kernel syscalls and HLE stubs (SIF, CD, MC, DMA, GS, LibC, Audio, Pad).
    {
        size_t off = 0u;
        if (!ps2_savestate::loadKernelAndStubState(kernChunk->data.data(), kernChunk->data.size(), off))
        {
            setErr("failed to restore kernel/stub state");
            return false;
        }
    }
    // 7. Commit Runtime state (RT00).
    m_cpuContext = parsedCpu;
    {
        std::lock_guard<std::mutex> lock(m_eeKernelStateMutex);
        const uint32_t oldOwned = static_cast<uint32_t>(m_eeSyscallOverrides.size());
        const uint32_t newOwned = static_cast<uint32_t>(parsedSyscallOverrides.size());
        m_eeExitHandlers = std::move(parsedExitHandlers);
        m_eeSyscallOverrides = std::move(parsedSyscallOverrides);
        m_eeSyscallMirrorAddresses = std::move(parsedSyscallMirrors);
        if (newOwned > oldOwned)
            g_eeSyscallOverrideCount.fetch_add(newOwned - oldOwned, std::memory_order_release);
        else if (oldOwned > newOwned)
            g_eeSyscallOverrideCount.fetch_sub(oldOwned - newOwned, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        m_guestHeapBase = parsedHeapBase;
        m_guestHeapEnd = parsedHeapEnd;
        m_guestHeapLimit = parsedHeapLimit;
        m_guestHeapSuggestedBase = parsedHeapSuggestedBase;
        m_guestHeapConfigured = parsedHeapConfigured;
        m_guestHeapBlocks = std::move(parsedHeapBlocks);
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        m_asyncCallbackStackFloor = parsedAsyncFloor;
        m_asyncCallbackStackTop = parsedAsyncTop;
    }
    m_loadedModules = std::move(parsedModules);

    if (parsedOverlayName.empty() || !activateOverlay(parsedOverlayName))
    {
        m_activeOverlay = nullptr;
        m_is3dGameplayOverlay.store(false, std::memory_order_release);
        syncVulkanDisplayAspect();
    }
    g_dispatchCacheGen.fetch_add(1u, std::memory_order_relaxed);

    // 8. Restore registered SaveStateExtensions (OVLY).
    if (extChunk && !extChunk->data.empty())
    {
        const auto extensions = snapshotSaveStateExtensions();
        ps2_savestate::BinaryReader r(extChunk->data.data(), extChunk->data.size(), 0u);
        uint32_t extVer = 0u;
        uint32_t extCount = 0u;
        if (!r.readU32(extVer) || extVer != 1u || !r.readU32(extCount) || extCount > 256u)
        {
            setErr("corrupt OVLY extension chunk");
            return false;
        }
        for (uint32_t i = 0u; i < extCount; ++i)
        {
            std::string extId;
            std::vector<uint8_t> blob;
            if (!r.readString(extId, 256u) || !r.readByteVector(blob, 16u * 1024u * 1024u))
            {
                setErr("corrupt OVLY extension entry");
                return false;
            }
            for (const auto &ext : extensions)
            {
                if (ext.id == extId && ext.load)
                {
                    size_t extOff = 0u;
                    if (!ext.load(blob.data(), blob.size(), extOff))
                    {
                        setErr("failed to restore extension state (" + extId + ")");
                        return false;
                    }
                    break;
                }
            }
        }
    }

    // 9. Restore EeScheduler LAST (syncs vsyncTick, rebases host deadlines, copies main context).
    if (m_eeScheduler)
    {
        size_t off = 0u;
        if (!m_eeScheduler->loadState(eescChunk->data.data(), eescChunk->data.size(), off))
        {
            setErr("failed to restore EeScheduler state");
            return false;
        }
    }

    // 10. Post-load re-sync.
    m_eeFastSched.accum = 0u;
    m_eeFastSched.remaining = 0u;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(getRegU32(&m_cpuContext, 31), std::memory_order_relaxed);
    m_debugSp.store(getRegU32(&m_cpuContext, 29), std::memory_order_relaxed);
    m_debugGp.store(getRegU32(&m_cpuContext, 28), std::memory_order_relaxed);
    m_frameUploadState.reset();
    m_forceHostRePresent.store(true, std::memory_order_release);
    m_saveStateChangeSeq.fetch_add(1u, std::memory_order_release);
    return true;
}

void PS2Runtime::requestPendingSaveStateOp(int op, const std::filesystem::path &path)
{
    {
        std::lock_guard<std::mutex> lock(m_saveStateReqMutex);
        m_pendingSaveStateOp = op;
        m_pendingSaveStatePath = path;
        m_pendingSaveStateDeferCount = 0;
    }
    if (m_eeScheduler)
    {
        m_eeScheduler->requestSafePointWake();
    }
}

void PS2Runtime::processPendingSaveStateAtSafePoint()
{
    int op = 0;
    std::filesystem::path path;
    int deferCount = 0;
    {
        std::lock_guard<std::mutex> lock(m_saveStateReqMutex);
        op = m_pendingSaveStateOp;
        path = m_pendingSaveStatePath;
        deferCount = m_pendingSaveStateDeferCount;
    }
    if (op == 0)
        return;

    auto publishToast = [this](std::string msg, bool ok)
    {
        std::lock_guard<std::mutex> lock(m_saveStateToastMutex);
        m_lastSaveStateToast = std::move(msg);
        m_lastSaveStateOk = ok;
        ++m_saveStateToastSeq;
    };

    const std::string slotLabel = formatSaveSlotLabel(path);

    if (op == 1)
    {
        std::string busyReason;
        if (m_eeScheduler && !m_eeScheduler->canSaveStateSafely())
            busyReason = "busy (interrupt/callback)";
        else if (ps2_stubs::isMpegPlaybackActive())
            busyReason = "disabled during FMV";
        else if (ps2_stubs::hasOpenMcWriteFile() || m_vfs.hasOpenWriteFile())
            busyReason = "Memory Card write active";
        else
        {
            for (const auto &ext : snapshotSaveStateExtensions())
            {
                if (ext.canSave && !ext.canSave())
                {
                    busyReason = "hook transition (" + ext.id + ")";
                    break;
                }
            }
        }

        if (!busyReason.empty())
        {
            if (!isHostPaused() && !ps2_stubs::isMpegPlaybackActive() && deferCount < 64)
            {
                {
                    std::lock_guard<std::mutex> lock(m_saveStateReqMutex);
                    m_pendingSaveStateDeferCount = deferCount + 1;
                }
                if (m_eeScheduler)
                    m_eeScheduler->requestSafePointWake();
                return;
            }
            {
                std::lock_guard<std::mutex> lock(m_saveStateReqMutex);
                m_pendingSaveStateOp = 0;
                m_pendingSaveStateDeferCount = 0;
            }
            std::cerr << "[savestate] save blocked (" << slotLabel << "): " << busyReason << std::endl;
            ps2_stubs::pulsePadLightbar(0xE0u, 0x20u, 0x20u, 650u);
            publishToast("Save blocked: " + busyReason, false);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(m_saveStateReqMutex);
            m_pendingSaveStateOp = 0;
            m_pendingSaveStateDeferCount = 0;
        }
        std::string err;
        if (saveStateToFile(path, &err))
        {
            std::cerr << "[savestate] saved " << path.string()
                      << " vsync=" << (m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u)
                      << " overlay='" << activeOverlayName() << "'" << std::endl;
            ps2_stubs::pulsePadLightbar(0x10u, 0xD0u, 0x40u, 650u);
            publishToast("Saved State (" + slotLabel + ")", true);
        }
        else
        {
            std::cerr << "[savestate] save failed (" << path.string() << "): " << err << std::endl;
            ps2_stubs::pulsePadLightbar(0xE0u, 0x20u, 0x20u, 650u);
            publishToast("Save Failed: " + err, false);
        }
        return;
    }

    if (op == 2)
    {
        if (ps2_stubs::hasOpenMcWriteFile() || m_vfs.hasOpenWriteFile())
        {
            if (!isHostPaused() && deferCount < 64)
            {
                {
                    std::lock_guard<std::mutex> lock(m_saveStateReqMutex);
                    m_pendingSaveStateDeferCount = deferCount + 1;
                }
                if (m_eeScheduler)
                    m_eeScheduler->requestSafePointWake();
                return;
            }
            {
                std::lock_guard<std::mutex> lock(m_saveStateReqMutex);
                m_pendingSaveStateOp = 0;
                m_pendingSaveStateDeferCount = 0;
            }
            std::cerr << "[savestate] load blocked (" << slotLabel << "): Memory Card write active" << std::endl;
            ps2_stubs::pulsePadLightbar(0xE0u, 0x20u, 0x20u, 650u);
            publishToast("Load blocked: Memory Card write active", false);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(m_saveStateReqMutex);
            m_pendingSaveStateOp = 0;
            m_pendingSaveStateDeferCount = 0;
        }
        std::string err;
        if (loadStateFromFile(path, &err))
        {
            std::cerr << "[savestate] loaded " << path.string()
                      << " vsync=" << (m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u)
                      << " overlay='" << activeOverlayName() << "'" << std::endl;
            ps2_stubs::pulsePadLightbar(0x18u, 0xA0u, 0xF0u, 650u);
            publishToast("Loaded State (" + slotLabel + ")", true);
        }
        else
        {
            std::cerr << "[savestate] load failed (" << path.string() << "): " << err << std::endl;
            ps2_stubs::pulsePadLightbar(0xE0u, 0x20u, 0x20u, 650u);
            publishToast("Load Failed: " + err, false);
        }
    }
}

void PS2Runtime::run()
{
    ensureWindowsHighResTimer();
    m_stopRequested.store(false, std::memory_order_release);
    m_forceHostRePresent.store(false, std::memory_order_release);
    m_presentPauseRequested.store(false, std::memory_order_release);
    m_presentPausedAck.store(false, std::memory_order_release);
    m_spu2AudioPauseRequested.store(false, std::memory_order_release);
    m_spu2AudioPausedAck.store(false, std::memory_order_release);
    setHostPaused(false);
    int fastForwardSpeedSetting = parseRequestedFastForwardSpeed();
    setHostFastForward(false, fastForwardSpeedSetting);

    m_frameUploadState.reset();
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    const AutotestConfig autotest = AutotestConfig::fromEnv();
    const bool headless = autotest.headless || !IsWindowReady();
    int hostFpsCap = configuredMaxFps();
    HostDisplayFilterMode hostFilterMode = parseRequestedFilterMode();
    bool hostVsyncHint = isVsyncHintRequested();
    ps2_present::FrameInterpMode frameInterpMode = parseRequestedFrameInterp();
    auto syncVulkanFlowGuide = [&](bool enabled)
    {
        std::lock_guard<std::mutex> lock(s_vkBackendMutex);
        if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
        {
            s_activeVkBackend->setFlowGuideEnabled(enabled);
        }
    };
    syncVulkanFlowGuide(!headless && (frameInterpMode != ps2_present::FrameInterpMode::Off));
    int presentSharpness = parseRequestedSharpness();
    bool presentDither = parseRequestedDither();
    float presentGamma = parseRequestedGamma();
    ps2_present::PostFxMode presentPostFx = parseRequestedPostFx();
    bool pauseUnfocused = parseRequestedPauseUnfocused();
    const uint64_t guestVsyncHz = m_eeScheduler ? m_eeScheduler->vblankHz() : 60u;
    const bool fastHeadless = isEnvFlagEnabled("DOTHACK_FAST_HEADLESS");
    const bool turboMode = isEnvFlagEnabled("DOTHACK_TURBO");
    const bool profilePacing = isProfileEnabled();
    bool useGuestSync = false;
    Texture2D frameTex{};
    ps2_present::FrameInterpPresenter framePresenter{};
    bool sharpShaderReady = false;
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    VkGlSharedPresentState glInterop{};
#endif
    if (!headless)
    {
        Image blank = GenImageColor(FB_WIDTH, DEFAULT_DISPLAY_HEIGHT, BLANK);
        frameTex = LoadTextureFromImage(blank);
        UnloadImage(blank);
        applyFrameTextureSampling(frameTex, hostFilterMode);
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        glInterop.init();
#endif
        sharpShaderReady = framePresenter.init();
        useGuestSync = applyHostPacingMode(hostFpsCap, guestVsyncHz, hostVsyncHint);
        updateRuntimeWindowTitle(m_baseWindowTitle, hostFpsCap, hostFilterMode, sharpShaderReady, hostVsyncHint, displayAspectMode());
    }

    if (m_eeScheduler)
    {
        m_eeScheduler->setSafePointCallback([this]()
                                            { processPendingSaveStateAtSafePoint(); });
    }

    std::atomic<bool> gameThreadFinished{false};
    std::atomic<bool> spu2AudioStop{false};
    std::thread spu2AudioThread;
    if (!headless && IsAudioDeviceReady() && m_iopSubsystem)
    {
        spu2AudioThread = std::thread([this, &spu2AudioStop]()
        {
            ThreadNaming::SetCurrentThreadName("Spu2AudioThread");
            m_spu2AudioThreadActive.store(true, std::memory_order_release);
            constexpr uint32_t kSpu2ChunkFrames = 1024u;
            SetAudioStreamBufferSizeDefault(kSpu2ChunkFrames);
            AudioStream stream = LoadAudioStream(48000u, 16u, 2u);
            SetAudioStreamBufferSizeDefault(0);
            if (stream.buffer == nullptr)
            {
                m_spu2AudioPausedAck.store(false, std::memory_order_release);
                m_spu2AudioThreadActive.store(false, std::memory_order_release);
                return;
            }
            std::vector<int16_t> pcm(kSpu2ChunkFrames * 2u, 0);
            UpdateAudioStream(stream, pcm.data(), kSpu2ChunkFrames);
            PlayAudioStream(stream);
            while (!spu2AudioStop.load(std::memory_order_acquire) && !isStopRequested())
            {
                if (m_spu2AudioPauseRequested.load(std::memory_order_acquire))
                {
                    m_spu2AudioPausedAck.store(true, std::memory_order_release);
                    while (m_spu2AudioPauseRequested.load(std::memory_order_acquire) &&
                           !spu2AudioStop.load(std::memory_order_acquire) &&
                           !isStopRequested())
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    m_spu2AudioPausedAck.store(false, std::memory_order_release);
                    continue;
                }
                if (isHostPaused())
                {
                    if (IsAudioStreamProcessed(stream))
                    {
                        std::fill(pcm.begin(), pcm.end(), static_cast<int16_t>(0));
                        UpdateAudioStream(stream, pcm.data(), kSpu2ChunkFrames);
                    }
                    else
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(4));
                    }
                    continue;
                }
                if (IsAudioStreamProcessed(stream))
                {
                    m_iopSubsystem->renderSpu2Audio(pcm.data(), kSpu2ChunkFrames);
                    const size_t buffered = m_iopSubsystem->bufferedSpu2Frames();
                    const bool ffActive = isHostFastForward();
                    if (ffActive)
                    {
                        if (buffered > 2048u)
                        {
                            (void)m_iopSubsystem->dropOldestSpu2Frames(buffered - 1536u, 48u);
                        }
                    }
                    else if (buffered > 8192u)
                    {
                        (void)m_iopSubsystem->dropOldestSpu2Frames(buffered - 2048u, 48u);
                    }
                    UpdateAudioStream(stream, pcm.data(), kSpu2ChunkFrames);
                }
                else
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(4));
                }
            }
            StopAudioStream(stream);
            UnloadAudioStream(stream);
            m_spu2AudioPausedAck.store(false, std::memory_order_release);
            m_spu2AudioThreadActive.store(false, std::memory_order_release);
        });
    }

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    uint64_t hostFrame = 0;
    uint64_t nextVsyncShot = autotest.screenshotVsyncEvery;
    bool autotestDidSave = false;
    bool autotestDidLoad = false;
    AutotestProfState autotestProfState{};
    std::vector<double> pacingFrameMs;
    if (profilePacing)
        pacingFrameMs.reserve(128u);
    auto lastFrameTimestamp = std::chrono::steady_clock::now();
    auto pacingWindowStart = lastFrameTimestamp;
    uint64_t pacingWindowStartVsync = 0u;
    uint64_t pacingDupCount = 0u;
    uint64_t pacingSkipCount = 0u;
    uint64_t prevSampleVsync = 0u;
    bool hasPrevSampleVsync = false;
    auto recordPacingSample = [&](uint64_t curVsyncSample)
    {
        if (!profilePacing)
            return;
        const auto frameNow = std::chrono::steady_clock::now();
        const double dtMs = std::chrono::duration<double, std::milli>(frameNow - lastFrameTimestamp).count();
        lastFrameTimestamp = frameNow;
        pacingFrameMs.push_back(dtMs);
        if (hasPrevSampleVsync)
        {
            if (curVsyncSample == prevSampleVsync)
                ++pacingDupCount;
            else if (curVsyncSample > prevSampleVsync + 1u)
                pacingSkipCount += (curVsyncSample - prevSampleVsync - 1u);
        }
        prevSampleVsync = curVsyncSample;
        hasPrevSampleVsync = true;

        const double windowElapsedSec = std::chrono::duration<double>(frameNow - pacingWindowStart).count();
        if (pacingFrameMs.size() >= 60u || windowElapsedSec >= 1.0)
        {
            std::sort(pacingFrameMs.begin(), pacingFrameMs.end());
            double sumMs = 0.0;
            for (double v : pacingFrameMs)
                sumMs += v;
            const size_t n = pacingFrameMs.size();
            const double avgMs = n ? (sumMs / static_cast<double>(n)) : 0.0;
            const double minMs = n ? pacingFrameMs.front() : 0.0;
            const double maxMs = n ? pacingFrameMs.back() : 0.0;
            const auto pctAt = [&](double q) -> double
            {
                if (n == 0u)
                    return 0.0;
                const size_t idx = std::min<size_t>(n - 1u, static_cast<size_t>(q * static_cast<double>(n - 1u)));
                return pacingFrameMs[idx];
            };
            const double p95Ms = pctAt(0.95);
            const double p99Ms = pctAt(0.99);
            const double hostFps = (windowElapsedSec > 0.0) ? (static_cast<double>(n) / windowElapsedSec) : 0.0;
            const uint64_t vsyncDelta = (curVsyncSample >= pacingWindowStartVsync) ? (curVsyncSample - pacingWindowStartVsync) : 0u;
            const double actualGuestVsyncHz = (windowElapsedSec > 0.0) ? (static_cast<double>(vsyncDelta) / windowElapsedSec) : 0.0;
            const std::ios_base::fmtflags oldFlags = std::cerr.flags();
            const std::streamsize oldPrec = std::cerr.precision();
            std::cerr << std::fixed << std::setprecision(2)
                      << "[prof-pacing] hostFps=" << hostFps
                      << " frameMs(avg=" << avgMs
                      << ",min=" << minMs
                      << ",max=" << maxMs
                      << ",p95=" << p95Ms
                      << ",p99=" << p99Ms << ")"
                      << " guestVsyncHz=" << actualGuestVsyncHz
                      << std::defaultfloat
                      << " dup=" << pacingDupCount
                      << " skip=" << pacingSkipCount
                      << " cap=" << hostFpsCap
                      << std::endl;
            std::cerr.flags(oldFlags);
            std::cerr.precision(oldPrec);
            pacingFrameMs.clear();
            pacingDupCount = 0u;
            pacingSkipCount = 0u;
            pacingWindowStart = frameNow;
            pacingWindowStartVsync = curVsyncSample;
        }
    };

    const auto vsyncWaitTimeout = std::chrono::milliseconds(
        std::max<int64_t>(50, (2000 / static_cast<int64_t>(std::max<uint64_t>(1u, guestVsyncHz))) + 10));
    uint64_t lastHeadlessVsyncTick = 0u;
    bool hasHeadlessVsyncTick = false;
    bool hasHeadlessDeadline = false;
    std::chrono::steady_clock::time_point headlessNextDeadline{};

    enum SettingsRow : int
    {
        // Tab 0: Display (12 rows)
        kRowAspectRatio = 0,
        kRowHudAspect,
        kRowResolution,
        kRowDisplayMode,
        kRowInternalScale,
        kRowMsaa,
        kRowMipmaps,
        kRowAniso,
        kRowFilter,
        kRowFrameInterp,
        kRowVsync,
        kRowFpsCap,
        // Tab 1: Audio & FX (11 rows)
        kRowVolume,
        kRowMuteUnfocused,
        kRowPauseUnfocused,
        kRowFastForwardSpeed,
        kRowSharpness,
        kRowDither,
        kRowGamma,
        kRowPostFx,
        kRowSaveSlot,
        kRowQuickSave,
        kRowQuickLoad,
        // Tab 2: Controls (7 rows)
        kRowControlPreset,
        kRowCustomizeControls,
        kRowRumble,
        kRowDeadzone,
        kRowMouseCamera,
        kRowMouseSensitivity,
        kRowMouseInvertY,
    };

    enum SettingsTab : int
    {
        kSettingsTabDisplay = 0,
        kSettingsTabAudioFx = 1,
        kSettingsTabControls = 2,
        kSettingsTabStates = 3,
        kSettingsTabCount = 4,
    };
    static constexpr const char *kSettingsTabNames[kSettingsTabCount] = {
        "Display",
        "Audio & FX",
        "Controls",
        "States",
    };
    const std::array<std::vector<int>, kSettingsTabCount> tabRows{{
        {kRowAspectRatio, kRowHudAspect, kRowResolution, kRowDisplayMode, kRowInternalScale, kRowMsaa,
         kRowMipmaps, kRowAniso, kRowFilter, kRowFrameInterp, kRowVsync, kRowFpsCap},
        {kRowVolume, kRowMuteUnfocused, kRowPauseUnfocused, kRowFastForwardSpeed, kRowSharpness,
         kRowDither, kRowGamma, kRowPostFx, kRowSaveSlot, kRowQuickSave, kRowQuickLoad},
        {kRowControlPreset, kRowCustomizeControls, kRowRumble, kRowDeadzone, kRowMouseCamera,
         kRowMouseSensitivity, kRowMouseInvertY},
        {},
    }};

    static constexpr std::array<const char *, static_cast<size_t>(ps2_stubs::PadAction::Count)> kRemapActionLabels{{
        "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right",
        "Square", "Cross", "Circle", "Triangle",
        "L1", "R1", "L2", "R2",
        "Start", "Select", "L3", "R3",
        "L-Stick Up", "L-Stick Down", "L-Stick Left", "L-Stick Right",
        "R-Stick Up", "R-Stick Down", "R-Stick Left", "R-Stick Right",
    }};

    bool settingsMenuOpen = false;
    int settingsTab = kSettingsTabDisplay;
    int settingsSelectedRow = 0;
    bool inControlsRemapper = false;
    int remapSelectedIndex = 0; // 0..23 = PadAction, 24 = Reset All, 25 = Back
    bool listeningForBinding = false;
    ps2_stubs::PadAction listeningAction = ps2_stubs::PadAction::Cross;

    int activeSaveSlot = 1;
    int statesSelectedAction = 0; // 0 = Load, 1 = Save, 2 = Delete
    SaveStateSlotsUiCache saveSlotsUi{};
    uint64_t lastSeenSaveStateChangeSeq = m_saveStateChangeSeq.load(std::memory_order_acquire);
    bool autotestOpenedF2 = false;
    bool autotestSavedGlShot = false;
    bool pausedByUnfocus = false;
    bool ffToggled = false;
    bool ffHoldActive = false;

    bool isFullscreenActive = isEnvFlagEnabled("DOTHACK_FULLSCREEN");
    int audioVolumePct = parseRequestedVolumePct();
    bool audioMuted = parseRequestedMuted();
    bool audioMuteUnfocused = parseRequestedMuteUnfocused();
    float lastAppliedMasterVol = -1.0f;
    auto syncHostAudioVolume = [&](bool windowFocused)
    {
#if !defined(PLATFORM_VITA)
        if (!IsAudioDeviceReady())
            return;
        const float targetVol = (audioMuted || isHostPaused() || (audioMuteUnfocused && !windowFocused))
                                    ? 0.0f
                                    : std::clamp(static_cast<float>(audioVolumePct) * 0.01f, 0.0f, 1.0f);
        if (std::fabs(targetVol - lastAppliedMasterVol) > 1e-4f)
        {
            SetMasterVolume(targetVol);
            lastAppliedMasterVol = targetVol;
        }
#else
        (void)windowFocused;
#endif
    };
    syncHostAudioVolume(true);

    std::string lastWindowedSize;
    if (const char *wsEnv = std::getenv("DOTHACK_WINDOW_SIZE"); wsEnv)
    {
        int parsedW = 0, parsedH = 0;
        if (ps2_settings::parseResolutionString(wsEnv, parsedW, parsedH))
            lastWindowedSize = ps2_settings::formatResolutionString(parsedW, parsedH);
    }
    if (lastWindowedSize.empty())
    {
        int defaultW = HOST_WINDOW_WIDTH;
        int defaultH = HOST_WINDOW_HEIGHT;
        chooseInitialWindowSize(displayAspectMode(), defaultW, defaultH);
        if (defaultW < 640 || defaultH < 480)
        {
            defaultW = 1280;
            defaultH = 720;
        }
        lastWindowedSize = ps2_settings::formatResolutionString(defaultW, defaultH);
    }
    std::string statusToastText;
    bool statusToastOk = true;
    std::chrono::steady_clock::time_point statusToastUntil{};
    uint64_t lastSeenSaveStateToastSeq = 0u;
    {
        std::lock_guard<std::mutex> lock(m_saveStateToastMutex);
        lastSeenSaveStateToastSeq = m_saveStateToastSeq;
    }

    auto showStatusToast = [&](std::string msg, bool ok = true)
    {
        statusToastText = std::move(msg);
        statusToastOk = ok;
        statusToastUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    };

    auto isStatesActionEnabled = [&](int slot, int action) -> bool
    {
        const int clamped = std::clamp(slot, 1, SaveStateSlotsUiCache::kSlotCount);
        const auto &si = saveSlotsUi.info[static_cast<size_t>(clamped - 1)];
        if (action == 0)
            return si.exists && si.valid; // Load
        if (action == 1)
            return true; // Save
        if (action == 2)
            return si.exists; // Delete
        return false;
    };

    auto snapStatesActionForSlot = [&](int slot)
    {
        if (!isStatesActionEnabled(slot, statesSelectedAction))
        {
            statesSelectedAction = isStatesActionEnabled(slot, 0) ? 0 : 1;
        }
    };

    auto ensureSaveSlotsFresh = [&]()
    {
        if (!headless && saveSlotsUi.dirty)
        {
            saveSlotsUi.refresh(*this);
            snapStatesActionForSlot(activeSaveSlot);
        }
    };

    auto executeStatesAction = [&](int slot, int action)
    {
        const int clamped = std::clamp(slot, 1, SaveStateSlotsUiCache::kSlotCount);
        activeSaveSlot = clamped;
        if (!isStatesActionEnabled(clamped, action))
            return;
        if (action == 0)
        {
            requestPendingSaveStateOp(2, saveStateSlotPath(clamped));
            saveSlotsUi.dirty = true;
            settingsMenuOpen = false;
            inControlsRemapper = false;
            listeningForBinding = false;
            ps2_stubs::setPadUiCapturesInput(false);
        }
        else if (action == 1)
        {
            requestPendingSaveStateOp(1, saveStateSlotPath(clamped));
            saveSlotsUi.dirty = true;
            settingsMenuOpen = false;
            inControlsRemapper = false;
            listeningForBinding = false;
            ps2_stubs::setPadUiCapturesInput(false);
        }
        else if (action == 2)
        {
            std::error_code rmEc;
            const std::filesystem::path delPath = saveStateSlotPath(clamped);
            const bool removed = std::filesystem::remove(delPath, rmEc);
            saveSlotsUi.dirty = true;
            if (removed && !rmEc)
            {
                showStatusToast("Deleted Slot " + std::to_string(clamped), true);
                statesSelectedAction = 1;
            }
            else
            {
                showStatusToast("Failed to delete Slot " + std::to_string(clamped), false);
            }
            ensureSaveSlotsFresh();
        }
    };

    // Frame interpolation cadence tracking
    double guestCadenceMs = 33.3333;
    double guestCadenceFps = 30.0;
    std::chrono::steady_clock::time_point lastGuestFrameTime{};
    bool hasLastGuestFrameTime = false;
    int hostSubframeIndex = 0;
    bool prevInterpIs3d = false;
    uint32_t prevInterpW = 0u;
    uint32_t prevInterpH = 0u;
    uint64_t lastCpuFrameHash = 0u;

    auto persistInteractiveSettings = [&]() -> bool
    {
        if (headless || ps2_settings::isSaveDisabledByEnv())
            return false;
        const std::filesystem::path cfgPath = ps2_settings::settingsFilePath();
        ps2_settings::RuntimeSettings existing{};
        (void)ps2_settings::loadSettingsFile(cfgPath, existing);

        ps2_settings::RuntimeSettings s{};
        s.aspect = aspectModeConfigValue(displayAspectMode());
        s.hudAspect = hudAspectCorrection() ? "4:3" : "stretch";
        {
            std::lock_guard<std::mutex> lock(s_vkBackendMutex);
            if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
            {
                s.gsScale = static_cast<int>(s_activeVkBackend->scaleFactor());
                s.msaa = static_cast<int>(s_activeVkBackend->msaaSamples());
                s.aniso = static_cast<int>(s_activeVkBackend->anisotropyLevel());
                const std::string packDir = s_activeVkBackend->texturePackDirectory();
                s.texturePack = !packDir.empty() ? packDir : existing.texturePack;
            }
            else
            {
                s.gsScale = existing.gsScale;
                s.msaa = existing.msaa;
                s.aniso = existing.aniso;
                s.texturePack = existing.texturePack;
            }
        }
        s.mipmaps = vulkanMipmapsEnabled();
        s.filter = filterModeConfigValue(hostFilterMode);
        s.frameInterp = ps2_present::frameInterpModeConfigValue(frameInterpMode);
        s.sharpness = std::clamp(presentSharpness, 0, 100);
        s.dither = presentDither;
        s.gamma = std::clamp(presentGamma, 0.80f, 1.30f);
        s.postFx = ps2_present::postFxModeConfigValue(presentPostFx);
        s.pauseUnfocused = pauseUnfocused;
        s.fastForwardSpeed = (fastForwardSpeedSetting == 3) ? 3 : 2;
        s.fps = hostFpsCap;
        s.vsync = hostVsyncHint;
        s.vsyncHz = static_cast<int>(guestVsyncHz);
        s.fullscreen = isFullscreenActive;
        if (!isFullscreenActive && IsWindowReady())
        {
            const int curW = GetScreenWidth();
            const int curH = GetScreenHeight();
            if (curW >= 640 && curW <= 7680 && curH >= 480 && curH <= 4320)
            {
                lastWindowedSize = ps2_settings::formatResolutionString(curW, curH);
            }
        }
        s.windowSize = lastWindowedSize;
        s.volume = audioVolumePct;
        s.muted = audioMuted;
        s.muteUnfocused = audioMuteUnfocused;
        s.controlPreset = (ps2_stubs::padControlPreset() == ps2_stubs::PadControlPreset::ModernKbm) ? "kbm" : "classic";
        s.rumble = ps2_stubs::padRumbleEnabled();
        s.mouseCamera = ps2_stubs::padMouseCameraEnabled();
        s.mouseSensitivity = ps2_stubs::padMouseSensitivity();
        s.mouseInvertY = ps2_stubs::padMouseInvertY();
        s.deadzone = analogDeadzone();
        s.controlBindings = ps2_stubs::getPadCustomBindings();
        return ps2_settings::saveSettingsFile(cfgPath, s);
    };

    auto adjustSettingRow = [&](int row, int dir)
    {
        const int step = (dir < 0) ? -1 : 1;
        auto markSharedDirty = [&]()
        {
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            glInterop.forceRePresent = true;
#endif
            framePresenter.invalidateFlow();
        };

        switch (row)
        {
        case kRowAspectRatio:
        {
            constexpr int kAspectCount = 5;
            const int cur = static_cast<int>(displayAspectMode());
            const DisplayAspectMode next = static_cast<DisplayAspectMode>((cur + step + kAspectCount) % kAspectCount);
            setDisplayAspectMode(next);
            markSharedDirty();
            updateRuntimeWindowTitle(m_baseWindowTitle, hostFpsCap, hostFilterMode, sharpShaderReady, hostVsyncHint, next);
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Aspect: ") + aspectModeLabel(next) + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowHudAspect:
        {
            const bool next = !hudAspectCorrection();
            setHudAspectCorrection(next);
            markSharedDirty();
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("2D HUD: ") + (next ? "4:3 Aspect-Correct" : "Stretched") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowResolution:
        {
            if (!IsWindowReady())
                break;
            const int monIdx = (GetMonitorCount() > 0) ? GetCurrentMonitor() : 0;
            const int monW = (GetMonitorCount() > 0) ? GetMonitorWidth(monIdx) : 0;
            const int monH = (GetMonitorCount() > 0) ? GetMonitorHeight(monIdx) : 0;
            const Vector2 monPos = (GetMonitorCount() > 0) ? GetMonitorPosition(monIdx) : Vector2{0.0f, 0.0f};
            const auto presets = ps2_settings::buildResolutionPresets(monW, monH);
            if (presets.empty())
                break;

            const int curW = GetScreenWidth();
            const int curH = GetScreenHeight();
            int idx = -1;
            for (size_t i = 0; i < presets.size(); ++i)
            {
                if (presets[i].width == curW && presets[i].height == curH)
                {
                    idx = static_cast<int>(i);
                    break;
                }
            }
            if (idx < 0)
            {
                long long bestDist = -1;
                const long long curArea = static_cast<long long>(curW) * static_cast<long long>(curH);
                for (size_t i = 0; i < presets.size(); ++i)
                {
                    const long long area = static_cast<long long>(presets[i].width) * static_cast<long long>(presets[i].height);
                    const long long d = std::llabs(area - curArea);
                    if (bestDist < 0 || d < bestDist)
                    {
                        bestDist = d;
                        idx = static_cast<int>(i);
                    }
                }
            }
            const int n = static_cast<int>(presets.size());
            const auto &next = presets[static_cast<size_t>((idx + step + n) % n)];

            const bool matchesMonitorNative = (monW > 0 && monH > 0 && next.width >= monW && next.height >= monH);
            if (matchesMonitorNative)
            {
                if (!isFullscreenActive)
                {
                    if (curW >= 640 && curW < monW && curH >= 480 && curH < monH)
                        lastWindowedSize = ps2_settings::formatResolutionString(curW, curH);
#if defined(PLATFORM_VITA) || defined(__ANDROID__)
                    ToggleFullscreen();
#else
                    ToggleBorderlessWindowed();
                    applyHostVsyncSwapInterval(hostVsyncHint);
#endif
                    isFullscreenActive = true;
                }
                if (lastWindowedSize.empty())
                    lastWindowedSize = ps2_settings::formatResolutionString(next.width, next.height);
            }
            else
            {
                if (isFullscreenActive)
                {
#if defined(PLATFORM_VITA) || defined(__ANDROID__)
                    ToggleFullscreen();
#else
                    ToggleBorderlessWindowed();
                    applyHostVsyncSwapInterval(hostVsyncHint);
#endif
                    isFullscreenActive = false;
                }
                SetWindowSize(next.width, next.height);
                if (monW > 0 && monH > 0)
                {
                    const int posX = static_cast<int>(monPos.x) + std::max(0, (monW - next.width) / 2);
                    const int posY = static_cast<int>(monPos.y) + std::max(28, (monH - next.height) / 2);
                    SetWindowPosition(posX, posY);
                }
                lastWindowedSize = ps2_settings::formatResolutionString(next.width, next.height);
            }

            if (displayAspectMode() == DisplayAspectMode::Auto && next.height > 0)
            {
                const float newAspect = std::clamp(static_cast<float>(next.width) / static_cast<float>(next.height),
                                                   kAspect4x3, 32.0f / 9.0f);
                m_autoWindowAspect.store(newAspect, std::memory_order_release);
                syncVulkanDisplayAspect();
            }
            markSharedDirty();
            const bool saved = persistInteractiveSettings();
            showStatusToast("Resolution: " + ps2_settings::formatResolutionLabel(next.width, next.height, next.native) +
                            (matchesMonitorNative ? " [Fullscreen]" : "") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowDisplayMode:
        {
            const int monIdx = (IsWindowReady() && GetMonitorCount() > 0) ? GetCurrentMonitor() : 0;
            const int monW = (IsWindowReady() && GetMonitorCount() > 0) ? GetMonitorWidth(monIdx) : 0;
            const int monH = (IsWindowReady() && GetMonitorCount() > 0) ? GetMonitorHeight(monIdx) : 0;
            const Vector2 monPos = (IsWindowReady() && GetMonitorCount() > 0) ? GetMonitorPosition(monIdx) : Vector2{0.0f, 0.0f};
            if (!isFullscreenActive && IsWindowReady())
            {
                const int curW = GetScreenWidth();
                const int curH = GetScreenHeight();
                if (curW >= 640 && curW <= 7680 && curH >= 480 && curH <= 4320 &&
                    (monW <= 0 || curW < monW || curH < monH))
                {
                    lastWindowedSize = ps2_settings::formatResolutionString(curW, curH);
                }
            }
#if defined(PLATFORM_VITA) || defined(__ANDROID__)
            ToggleFullscreen();
#else
            ToggleBorderlessWindowed();
            applyHostVsyncSwapInterval(hostVsyncHint);
#endif
            isFullscreenActive = !isFullscreenActive;
            if (!isFullscreenActive && IsWindowReady())
            {
                int restoreW = 0, restoreH = 0;
                if (ps2_settings::parseResolutionString(lastWindowedSize, restoreW, restoreH) &&
                    (monW <= 0 || restoreW < monW || restoreH < monH))
                {
                    SetWindowSize(restoreW, restoreH);
                    if (monW > 0 && monH > 0)
                    {
                        const int posX = static_cast<int>(monPos.x) + std::max(0, (monW - restoreW) / 2);
                        const int posY = static_cast<int>(monPos.y) + std::max(28, (monH - restoreH) / 2);
                        SetWindowPosition(posX, posY);
                    }
                }
            }
            markSharedDirty();
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Display: ") + (isFullscreenActive ? "Borderless Fullscreen" : "Windowed") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowInternalScale:
        {
            uint32_t newScale = 0u;
            uint32_t newScaleX = 0u;
            {
                std::lock_guard<std::mutex> lock(s_vkBackendMutex);
                if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
                {
                    const int cur = static_cast<int>(s_activeVkBackend->scaleFactor()) - 1;
                    newScale = static_cast<uint32_t>(((cur + step + 4) % 4) + 1);
                    s_activeVkBackend->setScaleFactor(newScale);
                    newScaleX = s_activeVkBackend->horizontalScaleFactor();
                    s_activeVkScale = newScale;
                }
            }
            if (newScale != 0u)
            {
                markSharedDirty();
                updateRuntimeWindowTitle(m_baseWindowTitle, hostFpsCap, hostFilterMode, sharpShaderReady, hostVsyncHint, displayAspectMode());
                const bool saved = persistInteractiveSettings();
                const uint32_t effW = 512u * std::max<uint32_t>(1u, newScaleX);
                const uint32_t effH = 512u * newScale;
                showStatusToast("GPU Scale: " + std::to_string(newScale) + "x (" +
                                std::to_string(effW) + "x" + std::to_string(effH) + ")" + (saved ? " (Saved)" : ""));
            }
            break;
        }
        case kRowMsaa:
        {
            uint32_t appliedMsaa = 0u;
            {
                std::lock_guard<std::mutex> lock(s_vkBackendMutex);
                if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
                {
                    const uint32_t maxMsaa = s_activeVkBackend->maxMsaaSamples();
                    std::vector<uint32_t> modes{1u};
                    if (maxMsaa >= 2u)
                        modes.push_back(2u);
                    if (maxMsaa >= 4u)
                        modes.push_back(4u);
                    const uint32_t cur = s_activeVkBackend->msaaSamples();
                    int idx = 0;
                    for (size_t i = 0; i < modes.size(); ++i)
                    {
                        if (modes[i] == cur)
                        {
                            idx = static_cast<int>(i);
                            break;
                        }
                    }
                    const int n = static_cast<int>(modes.size());
                    const uint32_t next = modes[static_cast<size_t>((idx + step + n) % n)];
                    s_activeVkBackend->setMsaaSamples(next);
                    appliedMsaa = s_activeVkBackend->msaaSamples();
                    s_activeVkMsaa = appliedMsaa;
                }
            }
            if (appliedMsaa != 0u)
            {
                markSharedDirty();
                updateRuntimeWindowTitle(m_baseWindowTitle, hostFpsCap, hostFilterMode, sharpShaderReady, hostVsyncHint, displayAspectMode());
                const bool saved = persistInteractiveSettings();
                showStatusToast("MSAA: " + std::to_string(appliedMsaa) + "x" + (saved ? " (Saved)" : ""));
            }
            break;
        }
        case kRowMipmaps:
        {
            const bool next = !vulkanMipmapsEnabled();
            setVulkanMipmapsEnabled(next);
            markSharedDirty();
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("3D Mipmaps: ") + (next ? "On" : "Off") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowAniso:
        {
            uint32_t appliedAniso = 0u;
            {
                std::lock_guard<std::mutex> lock(s_vkBackendMutex);
                if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
                {
                    const uint32_t maxAf = s_activeVkBackend->maxAnisotropyLevel();
                    std::vector<uint32_t> modes{1u};
                    for (uint32_t lv : {2u, 4u, 8u, 16u})
                    {
                        if (maxAf >= lv)
                            modes.push_back(lv);
                    }
                    const uint32_t cur = s_activeVkBackend->anisotropyLevel();
                    int idx = 0;
                    for (size_t i = 0; i < modes.size(); ++i)
                    {
                        if (modes[i] == cur)
                        {
                            idx = static_cast<int>(i);
                            break;
                        }
                    }
                    const int n = static_cast<int>(modes.size());
                    const uint32_t next = modes[static_cast<size_t>((idx + step + n) % n)];
                    s_activeVkBackend->setAnisotropyLevel(next);
                    appliedAniso = s_activeVkBackend->anisotropyLevel();
                }
            }
            if (appliedAniso != 0u)
            {
                markSharedDirty();
                const bool saved = persistInteractiveSettings();
                showStatusToast(std::string("Anisotropic Filter: ") +
                                (appliedAniso > 1u ? (std::to_string(appliedAniso) + "x") : "Off (1x)") +
                                (saved ? " (Saved)" : ""));
            }
            break;
        }
        case kRowFilter:
        {
            const int count = sharpShaderReady ? 3 : 2;
            int cur = static_cast<int>(hostFilterMode);
            if (!sharpShaderReady)
                cur = (hostFilterMode == HostDisplayFilterMode::Nearest) ? 1 : 0;
            const int nextIdx = (cur + step + count) % count;
            if (sharpShaderReady)
                hostFilterMode = static_cast<HostDisplayFilterMode>(nextIdx);
            else
                hostFilterMode = (nextIdx == 1) ? HostDisplayFilterMode::Nearest : HostDisplayFilterMode::Bilinear;
            applyFrameTextureSampling(frameTex, hostFilterMode);
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            glInterop.applyFilter(hostFilterMode);
#endif
            updateRuntimeWindowTitle(m_baseWindowTitle, hostFpsCap, hostFilterMode, sharpShaderReady, hostVsyncHint, displayAspectMode());
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Filter: ") + filterModeLabel(hostFilterMode, sharpShaderReady) + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowFrameInterp:
        {
            const int cur = static_cast<int>(frameInterpMode);
            frameInterpMode = static_cast<ps2_present::FrameInterpMode>((cur + step + 3) % 3);
            const bool interpEnabled = (frameInterpMode != ps2_present::FrameInterpMode::Off);
            syncVulkanFlowGuide(!headless && interpEnabled);
            markSharedDirty();
            if (!interpEnabled)
            {
                framePresenter.releaseFlowResources();
            }
            else
            {
                framePresenter.invalidateFlow();
            }
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Frame Interp: ") + ps2_present::frameInterpModeLabel(frameInterpMode) +
                            (saved ? " (Saved)" : ""));
            break;
        }
        case kRowVsync:
        {
            hostVsyncHint = !hostVsyncHint;
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            if (IsWindowReady())
            {
                if (hostVsyncHint)
                    SetWindowState(FLAG_VSYNC_HINT);
                else
                    ClearWindowState(FLAG_VSYNC_HINT);
            }
#endif
            useGuestSync = applyHostPacingMode(hostFpsCap, guestVsyncHz, hostVsyncHint);
            updateRuntimeWindowTitle(m_baseWindowTitle, hostFpsCap, hostFilterMode, sharpShaderReady, hostVsyncHint, displayAspectMode());
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("VSync: ") + (hostVsyncHint ? "On" : "Off (VRR/FreeSync)") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowFpsCap:
        {
            static constexpr int kFpsPresets[] = {60, 90, 120, 144, 0};
            constexpr int n = static_cast<int>(std::size(kFpsPresets));
            int idx = 0;
            for (int i = 0; i < n; ++i)
            {
                if (hostFpsCap == kFpsPresets[i])
                {
                    idx = i;
                    break;
                }
            }
            hostFpsCap = kFpsPresets[(idx + step + n) % n];
            useGuestSync = applyHostPacingMode(hostFpsCap, guestVsyncHz, hostVsyncHint);
            updateRuntimeWindowTitle(m_baseWindowTitle, hostFpsCap, hostFilterMode, sharpShaderReady, hostVsyncHint, displayAspectMode());
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("FPS Cap: ") + (hostFpsCap == 0 ? "Uncapped" : std::to_string(hostFpsCap)) + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowVolume:
        {
            audioMuted = false;
            audioVolumePct = std::clamp(audioVolumePct + step * 5, 0, 100);
            syncHostAudioVolume(IsWindowReady() ? IsWindowFocused() : true);
            const bool saved = persistInteractiveSettings();
            showStatusToast("Volume: " + std::to_string(audioVolumePct) + "%" + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowMuteUnfocused:
        {
            audioMuteUnfocused = !audioMuteUnfocused;
            syncHostAudioVolume(IsWindowReady() ? IsWindowFocused() : true);
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Mute Unfocused: ") + (audioMuteUnfocused ? "On" : "Off") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowPauseUnfocused:
        {
            pauseUnfocused = !pauseUnfocused;
            if (!pauseUnfocused && pausedByUnfocus)
            {
                pausedByUnfocus = false;
                setHostPaused(false);
            }
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Pause Unfocused: ") + (pauseUnfocused ? "On" : "Off") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowFastForwardSpeed:
        {
            fastForwardSpeedSetting = (fastForwardSpeedSetting == 3) ? 2 : 3;
            if (isHostFastForward())
                setHostFastForward(true, fastForwardSpeedSetting);
            const bool saved = persistInteractiveSettings();
            showStatusToast("Fast-Forward Speed: " + std::to_string(fastForwardSpeedSetting) + "x" + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowSharpness:
        {
            presentSharpness = std::clamp(presentSharpness + step * 4, 0, 100);
            const bool saved = persistInteractiveSettings();
            showStatusToast("CAS Sharpness: " + std::to_string(presentSharpness) + "%" + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowDither:
        {
            presentDither = !presentDither;
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Deband Dither: ") + (presentDither ? "On" : "Off") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowGamma:
        {
            const int curSteps = static_cast<int>(std::lround(presentGamma * 20.0f));
            const int nextSteps = std::clamp(curSteps + step, 16, 26); // 0.80 .. 1.30
            presentGamma = static_cast<float>(nextSteps) * 0.05f;
            const bool saved = persistInteractiveSettings();
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%.2f", presentGamma);
            showStatusToast(std::string("Display Gamma: ") + buf + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowPostFx:
        {
            const int cur = static_cast<int>(presentPostFx);
            presentPostFx = static_cast<ps2_present::PostFxMode>((cur + step + 3) % 3);
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Post-FX: ") + ps2_present::postFxModeLabel(presentPostFx) + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowSaveSlot:
        {
            activeSaveSlot = ((activeSaveSlot - 1 + step + 5) % 5) + 1;
            showStatusToast("Save State Slot: " + std::to_string(activeSaveSlot));
            break;
        }
        case kRowQuickSave:
        {
            requestPendingSaveStateOp(1, saveStateSlotPath(activeSaveSlot));
            saveSlotsUi.dirty = true;
            settingsMenuOpen = false;
            inControlsRemapper = false;
            listeningForBinding = false;
            ps2_stubs::setPadUiCapturesInput(false);
            break;
        }
        case kRowQuickLoad:
        {
            requestPendingSaveStateOp(2, saveStateSlotPath(activeSaveSlot));
            saveSlotsUi.dirty = true;
            settingsMenuOpen = false;
            inControlsRemapper = false;
            listeningForBinding = false;
            ps2_stubs::setPadUiCapturesInput(false);
            break;
        }
        case kRowControlPreset:
        {
            const bool toModern = (ps2_stubs::padControlPreset() != ps2_stubs::PadControlPreset::ModernKbm);
            ps2_stubs::setPadControlPreset(toModern ? ps2_stubs::PadControlPreset::ModernKbm : ps2_stubs::PadControlPreset::Classic);
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Controls: ") +
                            (toModern ? "Modern KB+M (LMB=Atk, Wheel=L1/R1, Tab=Map)" : "Classic KB (WASD+ZXCV)") +
                            (saved ? " (Saved)" : ""));
            break;
        }
        case kRowCustomizeControls:
        {
            inControlsRemapper = true;
            remapSelectedIndex = 0;
            listeningForBinding = false;
            break;
        }
        case kRowRumble:
        {
            const bool next = !ps2_stubs::padRumbleEnabled();
            ps2_stubs::setPadRumbleEnabled(next);
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Rumble: ") + (next ? "On" : "Off") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowDeadzone:
        {
            const int curPct = static_cast<int>(std::lround(analogDeadzone() * 100.0f));
            const int nextPct = std::clamp(curPct + step * 2, 0, 40);
            setAnalogDeadzone(static_cast<float>(nextPct) * 0.01f);
            const bool saved = persistInteractiveSettings();
            showStatusToast("Deadzone: " + std::to_string(nextPct) + "%" + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowMouseCamera:
        {
            const bool next = !ps2_stubs::padMouseCameraEnabled();
            ps2_stubs::setPadMouseCameraEnabled(next);
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Mouse Camera: ") + (next ? "Captured (F5/Esc to release)" : "Off (RMB Hold)") + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowMouseSensitivity:
        {
            const int curTenths = static_cast<int>(std::lround(ps2_stubs::padMouseSensitivity() * 10.0f));
            const int nextTenths = std::clamp(curTenths + step * 2, 2, 30);
            const float nextSens = static_cast<float>(nextTenths) * 0.1f;
            ps2_stubs::setPadMouseCameraOptions(ps2_stubs::padMouseCameraEnabled(), nextSens, ps2_stubs::padMouseInvertY());
            const bool saved = persistInteractiveSettings();
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.1fx", nextSens);
            showStatusToast(std::string("Mouse Sens: ") + buf + (saved ? " (Saved)" : ""));
            break;
        }
        case kRowMouseInvertY:
        {
            const bool next = !ps2_stubs::padMouseInvertY();
            ps2_stubs::setPadMouseCameraOptions(ps2_stubs::padMouseCameraEnabled(), ps2_stubs::padMouseSensitivity(), next);
            const bool saved = persistInteractiveSettings();
            showStatusToast(std::string("Mouse Invert Y: ") + (next ? "On" : "Off") + (saved ? " (Saved)" : ""));
            break;
        }
        default:
            break;
        }
    };

    auto servicePresentPause = [&]()
    {
        if (m_presentPauseRequested.load(std::memory_order_acquire))
        {
            m_presentPausedAck.store(true, std::memory_order_release);
            while (m_presentPauseRequested.load(std::memory_order_acquire) &&
                   !isStopRequested() &&
                   !gameThreadFinished.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            m_presentPausedAck.store(false, std::memory_order_release);
        }
    };

    struct ScopedPresentLoopFlag
    {
        PS2Runtime *rt = nullptr;
        explicit ScopedPresentLoopFlag(PS2Runtime *r) : rt(r)
        {
            if (rt)
                rt->m_presentLoopActive.store(true, std::memory_order_release);
        }
        ~ScopedPresentLoopFlag()
        {
            if (rt)
            {
                rt->m_presentLoopActive.store(false, std::memory_order_release);
                rt->m_presentPausedAck.store(false, std::memory_order_release);
            }
        }
    };

    {
        ScopedPresentLoopFlag presentLoopGuard(this);
        while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
        {
            servicePresentPause();
            if (!headless && useGuestSync && m_eeScheduler &&
                !isHostPaused() && !m_presentPauseRequested.load(std::memory_order_acquire))
            {
                const uint64_t waitTick = m_frameUploadState.hasLatchedInitialFrame
                                              ? m_frameUploadState.lastPresentationTick
                                              : m_eeScheduler->currentVSyncTick();
                m_eeScheduler->waitForVSyncAdvance(waitTick, vsyncWaitTimeout);
            }
            servicePresentPause();

            ++hostFrame;
            const uint64_t curVsync = m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u;
            autotest.applyInputForFrame(hostFrame, curVsync);

            if (autotest.saveStateVsync != 0u && !autotestDidSave && curVsync >= autotest.saveStateVsync)
            {
                autotestDidSave = true;
                const std::filesystem::path savePath = !autotest.saveStateTestPath.empty()
                                                           ? std::filesystem::path(autotest.saveStateTestPath)
                                                           : saveStateSlotPath(1);
                requestPendingSaveStateOp(1, savePath);
            }
            if (autotest.loadStateVsync != 0u && !autotestDidLoad && curVsync >= autotest.loadStateVsync)
            {
                autotestDidLoad = true;
                const std::filesystem::path loadPath = !autotest.saveStateTestPath.empty()
                                                           ? std::filesystem::path(autotest.saveStateTestPath)
                                                           : saveStateSlotPath(1);
                requestPendingSaveStateOp(2, loadPath);
            }
            servicePresentPause();

            bool capturedThisIter = false;
            if (!autotest.screenshotDir.empty())
            {
                if (autotest.screenshotVsyncEvery != 0u)
                {
                    if (curVsync >= nextVsyncShot)
                    {
                        saveAutotestScreenshot(this, curVsync, autotest.screenshotDir, autotestProfState, m_iopSubsystem.get());
                        capturedThisIter = true;
                        while (nextVsyncShot <= curVsync)
                            nextVsyncShot += autotest.screenshotVsyncEvery;
                    }
                }
                else if (hostFrame == 1u || (hostFrame % autotest.screenshotEvery) == 0u)
                {
                    saveAutotestScreenshot(this, hostFrame, autotest.screenshotDir, autotestProfState, m_iopSubsystem.get());
                    capturedThisIter = true;
                }
            }
            if (autotest.maxVsyncs != 0u && curVsync >= autotest.maxVsyncs)
            {
                if (!autotest.screenshotDir.empty() && !capturedThisIter)
                {
                    saveAutotestScreenshot(this, curVsync, autotest.screenshotDir, autotestProfState, m_iopSubsystem.get());
                }
                std::cerr << "[autotest] Reached DOTHACK_MAX_VSYNCS=" << autotest.maxVsyncs << ", stopping cleanly." << std::endl;
                requestStop();
                break;
            }
            if (autotest.maxFrames != 0u && hostFrame >= autotest.maxFrames)
            {
                if (!autotest.screenshotDir.empty() && !capturedThisIter)
                {
                    saveAutotestScreenshot(this, hostFrame, autotest.screenshotDir, autotestProfState, m_iopSubsystem.get());
                }
                std::cerr << "[autotest] Reached DOTHACK_MAX_FRAMES=" << autotest.maxFrames << ", stopping cleanly." << std::endl;
                requestStop();
                break;
            }
            if (headless)
            {
                if (fastHeadless || turboMode)
                {
                    hasHeadlessDeadline = false;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                else if (m_eeScheduler && hostFpsCap > 0 && static_cast<uint64_t>(hostFpsCap) == guestVsyncHz)
                {
                    hasHeadlessDeadline = false;
                    m_eeScheduler->waitForVSyncAdvance(hasHeadlessVsyncTick ? lastHeadlessVsyncTick : curVsync,
                                                       vsyncWaitTimeout);
                    lastHeadlessVsyncTick = m_eeScheduler->currentVSyncTick();
                    hasHeadlessVsyncTick = true;
                }
                else if (hostFpsCap > 0)
                {
                    const auto period = std::chrono::nanoseconds(1000000000ll / static_cast<int64_t>(hostFpsCap));
                    const auto now = std::chrono::steady_clock::now();
                    if (!hasHeadlessDeadline || now > headlessNextDeadline + period * 2)
                    {
                        headlessNextDeadline = now + period;
                        hasHeadlessDeadline = true;
                    }
                    else
                    {
                        headlessNextDeadline += period;
                    }

                    constexpr auto kSpinWindow = std::chrono::microseconds(2500);
                    constexpr auto kCoarseMargin = std::chrono::microseconds(2000);
                    constexpr auto kYieldThreshold = std::chrono::microseconds(250);
                    for (;;)
                    {
                        if (isStopRequested() || m_presentPauseRequested.load(std::memory_order_acquire))
                        {
                            break;
                        }
                        const auto spinNow = std::chrono::steady_clock::now();
                        if (spinNow >= headlessNextDeadline)
                        {
                            break;
                        }
                        const auto remaining = headlessNextDeadline - spinNow;
                        if (remaining > kSpinWindow)
                        {
                            std::this_thread::sleep_until(headlessNextDeadline - kCoarseMargin);
                            continue;
                        }
                        if (remaining > kYieldThreshold)
                        {
                            std::this_thread::yield();
                        }
                        else
                        {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
                            _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
                            __builtin_ia32_pause();
#else
                            std::this_thread::yield();
#endif
                        }
                    }
                }
                else
                {
                    hasHeadlessDeadline = false;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                const uint64_t postFrameVsync = m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u;
                recordPacingSample(postFrameVsync);
                continue;
            }
            PS2_IF_AGRESSIVE_LOGS({
                tick++;
                if ((tick % 120) == 0)
                {
                    uint64_t curDma = m_memory.dmaStartCount();
                    uint64_t curGif = m_memory.gifCopyCount();
                    uint64_t curGs = m_memory.gsWriteCount();
                    uint64_t curVif = m_memory.vifWriteCount();
                    const GSRegisters &gs = m_memory.gs();
                    const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                    const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                    const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                    const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                    const auto eeSnapshot = m_eeScheduler->snapshot();

                    RUNTIME_LOG("[run:tick] tick=" << tick
                                                   << " pc=0x" << std::hex << dbgPc
                                                   << " ra=0x" << dbgRa
                                                   << " sp=0x" << dbgSp
                                                   << " gp=0x" << dbgGp
                                                   << " dispfb1=0x" << gs.dispfb1
                                                   << " display1=0x" << gs.display1
                                                   << std::dec
                                                   << " activeThreads=" << eeSnapshot.threads.size()
                                                   << " dma=" << curDma
                                                   << " gif=" << curGif
                                                   << " gsw=" << curGs
                                                   << " vif=" << curVif
                                                   << std::endl);
                }
            });

            if (m_forceHostRePresent.exchange(false, std::memory_order_acq_rel))
            {
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                glInterop.forceRePresent = true;
                glInterop.lastSharedTick = std::numeric_limits<uint64_t>::max();
#endif
                framePresenter.invalidateHistory();
                m_frameUploadState.reset();
                hasLastGuestFrameTime = false;
                hostSubframeIndex = 0;
            }

            uint32_t presentWidth = FB_WIDTH;
            uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
            bool useSharedGlFrame = false;
            bool sharedGlIsNewFrame = false;
            bool cpuIsNewFrame = false;
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            bool sharedGlWaitReady = false;
            uint32_t sharedGlActiveSlot = 0u;
            uint32_t sharedGlPrevSlot = 0u;
            bool sharedGlHasPrev = false;
#endif

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            if (glInterop.canUse())
            {
                GSVulkanBackend *activeVk = nullptr;
                {
                    std::lock_guard<std::mutex> lock(s_vkBackendMutex);
                    if (s_activeVkOwner == this && s_activeVkBackend != nullptr &&
                        s_activeVkBackend->supportsSharedGlPresent())
                    {
                        activeVk = s_activeVkBackend;
                    }
                }
                if (activeVk != nullptr)
                {
                    const uint64_t currentTick = m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u;
                    const bool needsLatch = !glInterop.hasSharedFrame ||
                                            currentTick != glInterop.lastSharedTick ||
                                            glInterop.forceRePresent;
                    if (needsLatch)
                    {
                        if (glInterop.valid())
                        {
                            if (!glInterop.hasSharedFrame)
                            {
                                glInterop.waitAndDeleteReadFence(0u);
                                glInterop.waitAndDeleteReadFence(1u);
                            }
                            else
                            {
                                glInterop.waitAndDeleteReadFence((glInterop.activeSlot + 1u) & 1u);
                            }
                        }
                        GSPresentationRequest presReq{};
                        GSVulkanBackend::SharedGlFrameExport exp{};
                        bool ok = this->gs().buildPresentationRequest(presReq) &&
                                  activeVk->presentToSharedGlImage(presReq, exp);
                        if (!ok && exp.needsGlReset)
                        {
                            framePresenter.invalidateHistory();
                            glInterop.cleanupObjects();
                            activeVk->notifySharedGlObjectsReleased();
                            exp = {};
                            ok = activeVk->presentToSharedGlImage(presReq, exp);
                        }
                        if (ok && exp.valid)
                        {
                            const uint64_t expGen = (exp.importGeneration != 0u) ? exp.importGeneration : exp.generation;
                            if (expGen != glInterop.generation || !glInterop.valid() || exp.hasFlowGuide != glInterop.hasGuide)
                            {
                                framePresenter.invalidateHistory();
                                glInterop.importGeneration(exp, hostFilterMode);
                            }
                            if (glInterop.valid())
                            {
                                useSharedGlFrame = true;
                                sharedGlWaitReady = exp.signaledReady;
                                sharedGlActiveSlot = exp.activeSlot & 1u;
                                sharedGlPrevSlot = exp.prevSlot & 1u;
                                sharedGlHasPrev = exp.hasPrevSlot && (sharedGlPrevSlot != sharedGlActiveSlot);
                                sharedGlIsNewFrame = exp.isNewFrame;
                                presentWidth = exp.width;
                                presentHeight = exp.height;
                                glInterop.activeSlot = sharedGlActiveSlot;
                                glInterop.prevSlot = sharedGlPrevSlot;
                                glInterop.hasPrevSlot = sharedGlHasPrev;
                                glInterop.hasSharedFrame = true;
                                glInterop.lastSharedTick = currentTick;
                                glInterop.forceRePresent = false;
                                m_frameUploadState.lastPresentationTick = currentTick;
                                m_frameUploadState.hasLatchedInitialFrame = true;
                            }
                        }
                        else
                        {
                            glInterop.hasSharedFrame = false;
                        }
                    }
                    else if (glInterop.valid())
                    {
                        useSharedGlFrame = true;
                        sharedGlWaitReady = false;
                        sharedGlActiveSlot = glInterop.activeSlot;
                        sharedGlPrevSlot = glInterop.prevSlot;
                        sharedGlHasPrev = glInterop.hasPrevSlot;
                        sharedGlIsNewFrame = false;
                        presentWidth = glInterop.width;
                        presentHeight = glInterop.height;
                    }
                }
            }
#endif
            const bool is3dGameplayNow = m_is3dGameplayOverlay.load(std::memory_order_acquire);
            if (!useSharedGlFrame)
            {
                const bool wantCpuHistory =
                    (frameInterpMode != ps2_present::FrameInterpMode::Off) &&
                    is3dGameplayNow &&
                    !isHostPaused() &&
                    !isHostFastForward();
                UploadFrame(frameTex,
                            this,
                            presentWidth,
                            presentHeight,
                            hostFilterMode,
                            &framePresenter,
                            wantCpuHistory,
                            lastCpuFrameHash,
                            cpuIsNewFrame);
            }

            // Pull any async Save/Load toast published by GameThread.
            {
                std::lock_guard<std::mutex> lock(m_saveStateToastMutex);
                if (m_saveStateToastSeq != lastSeenSaveStateToastSeq)
                {
                    lastSeenSaveStateToastSeq = m_saveStateToastSeq;
                    showStatusToast(m_lastSaveStateToast, m_lastSaveStateOk);
                }
            }
            {
                const uint64_t curSaveChangeSeq = m_saveStateChangeSeq.load(std::memory_order_acquire);
                if (curSaveChangeSeq != lastSeenSaveStateChangeSeq)
                {
                    lastSeenSaveStateChangeSeq = curSaveChangeSeq;
                    saveSlotsUi.dirty = true;
                }
                if (autotest.openF2Tab >= 0 && !autotestOpenedF2 &&
                    (autotest.saveStateVsync == 0u || (autotestDidSave && curSaveChangeSeq > 0u)) &&
                    (autotest.loadStateVsync == 0u || autotestDidLoad))
                {
                    autotestOpenedF2 = true;
                    settingsMenuOpen = true;
                    inControlsRemapper = autotest.openF2Remap;
                    listeningForBinding = false;
                    settingsTab = std::clamp(autotest.openF2Tab, 0, kSettingsTabCount - 1);
                    settingsSelectedRow = 0;
                    saveSlotsUi.dirty = true;
                    ps2_stubs::setPadUiCapturesInput(true);
                }
            }

            const bool windowFocused = IsWindowFocused();

            // Pause When Unfocused
            if (pauseUnfocused && !windowFocused)
            {
                if (!pausedByUnfocus)
                {
                    pausedByUnfocus = true;
                    setHostPaused(true);
                    framePresenter.invalidateFlow();
                }
            }
            else if (pausedByUnfocus)
            {
                pausedByUnfocus = false;
                setHostPaused(false);
                framePresenter.invalidateFlow();
            }

            // Thread-safe host pad polling on main thread (XInput + Sony HID + Raylib + KB/M).
            ps2_stubs::pollHostPadInputs();
            const ps2_stubs::PadMenuNavState padNav = ps2_stubs::pollPadMenuNav();
            const bool padMenuToggleChord = ps2_stubs::consumePadMenuToggleChord();

            bool captureScreenshotThisFrame = false;
            const bool wasListeningAtFrameStart = listeningForBinding;

            if (settingsMenuOpen && inControlsRemapper && listeningForBinding)
            {
                ps2_stubs::PadHostBinding captured{};
                bool cancelled = false;
                if (ps2_stubs::captureNextHostBinding(captured, cancelled))
                {
                    const std::string token = ps2_stubs::formatPadHostToken(captured);
                    ps2_stubs::setPadActionCustomBinding(listeningAction, token);
                    const bool saved = persistInteractiveSettings();
                    listeningForBinding = false;
                    showStatusToast(std::string(kRemapActionLabels[static_cast<size_t>(listeningAction)]) +
                                    " -> " + token + (saved ? " (Saved)" : ""));
                }
                else if (cancelled || padNav.cancel || !windowFocused)
                {
                    listeningForBinding = false;
                }
            }
            else if (windowFocused)
            {
                const bool altDown = IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT);
                const bool ctrlDown = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
                const bool shiftDown = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);

                if (IsKeyPressed(KEY_F12))
                {
                    captureScreenshotThisFrame = true;
                }
                if (IsKeyPressed(KEY_F2) || padNav.toggleMenu || padMenuToggleChord)
                {
                    settingsMenuOpen = !settingsMenuOpen;
                    inControlsRemapper = false;
                    listeningForBinding = false;
                    if (settingsMenuOpen)
                    {
                        saveSlotsUi.dirty = true;
                    }
                    ps2_stubs::setPadUiCapturesInput(settingsMenuOpen);
                }
                if (IsKeyPressed(KEY_F3))
                {
                    audioMuted = !audioMuted;
                    syncHostAudioVolume(windowFocused);
                    const bool saved = persistInteractiveSettings();
                    showStatusToast(audioMuted
                                        ? (std::string("Audio: Muted [F3]") + (saved ? " (Saved)" : ""))
                                        : ("Audio: Unmuted (" + std::to_string(audioVolumePct) + "%)" + (saved ? " (Saved)" : "")));
                }
                if (IsKeyPressed(KEY_F11) || (IsKeyPressed(KEY_ENTER) && altDown))
                {
                    adjustSettingRow(kRowDisplayMode, 1);
                }

                if (IsKeyPressed(KEY_ESCAPE))
                {
                    if (settingsMenuOpen && inControlsRemapper)
                    {
                        inControlsRemapper = false;
                    }
                    else if (settingsMenuOpen)
                    {
                        settingsMenuOpen = false;
                        ps2_stubs::setPadUiCapturesInput(false);
                    }
                    else if (ps2_stubs::padMouseCameraEnabled())
                    {
                        ps2_stubs::setPadMouseCameraEnabled(false);
                        showStatusToast("Mouse Camera: Released (RMB Hold active)");
                    }
                }

                if (!settingsMenuOpen && !m_debugUiInitialized)
                {
                    if (IsKeyPressed(KEY_F1))
                    {
                        requestPendingSaveStateOp(shiftDown ? 2 : 1, saveStateSlotPath(activeSaveSlot));
                    }
                    if (ctrlDown)
                    {
                        for (int s = 1; s <= 5; ++s)
                        {
                            if (IsKeyPressed(KEY_ONE + (s - 1)))
                            {
                                activeSaveSlot = s;
                                showStatusToast("Save State Slot: " + std::to_string(activeSaveSlot));
                                break;
                            }
                        }
                    }
                    if (IsKeyPressed(KEY_F4))
                    {
                        if (ctrlDown)
                        {
                            adjustSettingRow(kRowFrameInterp, 1);
                        }
                        else
                        {
                            ffToggled = !ffToggled;
                            showStatusToast(ffToggled
                                                ? ("Fast-Forward: " + std::to_string(fastForwardSpeedSetting) + "x [F4]")
                                                : "Fast-Forward: Off");
                        }
                    }
                    ffHoldActive = IsKeyDown(KEY_GRAVE);

                    if (IsKeyPressed(KEY_F5))
                        adjustSettingRow(kRowMouseCamera, 1);
                    if (IsKeyPressed(KEY_F6))
                        adjustSettingRow(kRowMsaa, 1);
                    if (IsKeyPressed(KEY_F7))
                        adjustSettingRow(kRowAspectRatio, 1);
                    if (IsKeyPressed(KEY_F8))
                        adjustSettingRow(kRowInternalScale, 1);
                    if (IsKeyPressed(KEY_F9))
                        adjustSettingRow(kRowFpsCap, 1);
                    if (IsKeyPressed(KEY_F10))
                        adjustSettingRow(kRowFilter, 1);
                }
                else
                {
                    ffHoldActive = false;
                }

                if (settingsMenuOpen)
                {
                    if (!inControlsRemapper)
                    {
                        if (padNav.tabPrev || IsKeyPressed(KEY_Q) || IsKeyPressed(KEY_LEFT_BRACKET) ||
                            (IsKeyPressed(KEY_TAB) && shiftDown))
                        {
                            settingsTab = (settingsTab + kSettingsTabCount - 1) % kSettingsTabCount;
                            settingsSelectedRow = 0;
                            if (settingsTab == kSettingsTabStates)
                            {
                                ensureSaveSlotsFresh();
                                statesSelectedAction = isStatesActionEnabled(activeSaveSlot, 0) ? 0 : 1;
                            }
                        }
                        if (padNav.tabNext || IsKeyPressed(KEY_E) || IsKeyPressed(KEY_RIGHT_BRACKET) ||
                            (IsKeyPressed(KEY_TAB) && !shiftDown))
                        {
                            settingsTab = (settingsTab + 1) % kSettingsTabCount;
                            settingsSelectedRow = 0;
                            if (settingsTab == kSettingsTabStates)
                            {
                                ensureSaveSlotsFresh();
                                statesSelectedAction = isStatesActionEnabled(activeSaveSlot, 0) ? 0 : 1;
                            }
                        }

                        if (settingsTab == kSettingsTabStates)
                        {
                            ensureSaveSlotsFresh();
                            if (IsKeyPressed(KEY_UP) || IsKeyPressed(KEY_W) || padNav.up)
                            {
                                activeSaveSlot = ((activeSaveSlot - 2 + SaveStateSlotsUiCache::kSlotCount) %
                                                  SaveStateSlotsUiCache::kSlotCount) + 1;
                                snapStatesActionForSlot(activeSaveSlot);
                            }
                            if (IsKeyPressed(KEY_DOWN) || IsKeyPressed(KEY_S) || padNav.down)
                            {
                                activeSaveSlot = (activeSaveSlot % SaveStateSlotsUiCache::kSlotCount) + 1;
                                snapStatesActionForSlot(activeSaveSlot);
                            }
                            if (IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_A) || padNav.left)
                            {
                                for (int tries = 0; tries < 3; ++tries)
                                {
                                    statesSelectedAction = (statesSelectedAction + 2) % 3;
                                    if (isStatesActionEnabled(activeSaveSlot, statesSelectedAction))
                                        break;
                                }
                            }
                            if (IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_D) || padNav.right)
                            {
                                for (int tries = 0; tries < 3; ++tries)
                                {
                                    statesSelectedAction = (statesSelectedAction + 1) % 3;
                                    if (isStatesActionEnabled(activeSaveSlot, statesSelectedAction))
                                        break;
                                }
                            }
                            if (IsKeyPressed(KEY_DELETE) || IsKeyPressed(KEY_BACKSPACE))
                            {
                                if (isStatesActionEnabled(activeSaveSlot, 2))
                                {
                                    executeStatesAction(activeSaveSlot, 2);
                                }
                            }
                            if ((IsKeyPressed(KEY_ENTER) && !altDown) || IsKeyPressed(KEY_SPACE) || padNav.confirm)
                            {
                                executeStatesAction(activeSaveSlot, statesSelectedAction);
                            }
                            if (padNav.cancel)
                            {
                                settingsMenuOpen = false;
                                ps2_stubs::setPadUiCapturesInput(false);
                            }
                        }
                        else
                        {
                            const auto &curTabRows = tabRows[static_cast<size_t>(settingsTab)];
                            const int rowCount = static_cast<int>(curTabRows.size());
                            if (settingsSelectedRow >= rowCount)
                                settingsSelectedRow = 0;
                            if (IsKeyPressed(KEY_UP) || IsKeyPressed(KEY_W) || padNav.up)
                                settingsSelectedRow = (settingsSelectedRow + rowCount - 1) % rowCount;
                            if (IsKeyPressed(KEY_DOWN) || IsKeyPressed(KEY_S) || padNav.down)
                                settingsSelectedRow = (settingsSelectedRow + 1) % rowCount;

                            const int curRowId = curTabRows[static_cast<size_t>(settingsSelectedRow)];
                            const bool isActionRow = (curRowId == kRowCustomizeControls ||
                                                      curRowId == kRowQuickSave ||
                                                      curRowId == kRowQuickLoad);
                            if (!isActionRow && (IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_A) || padNav.left))
                                adjustSettingRow(curRowId, -1);
                            if ((!isActionRow && (IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_D) || padNav.right)) ||
                                IsKeyPressed(KEY_SPACE) ||
                                (IsKeyPressed(KEY_ENTER) && !altDown) ||
                                padNav.confirm)
                            {
                                adjustSettingRow(curRowId, 1);
                            }
                            if (padNav.cancel)
                            {
                                settingsMenuOpen = false;
                                ps2_stubs::setPadUiCapturesInput(false);
                            }
                        }
                    }
                    else
                    {
                        // 2-column Controls Remapper grid:
                        // Left col: 0..11, Right col: 12..23, Bottom bar: 24 (Reset All), 25 (Back)
                        constexpr int kActionCount = static_cast<int>(ps2_stubs::PadAction::Count);
                        constexpr int kHalf = kActionCount / 2; // 12
                        constexpr int kIdxResetAll = kActionCount;
                        constexpr int kIdxBack = kActionCount + 1;
                        if (IsKeyPressed(KEY_UP) || IsKeyPressed(KEY_W) || padNav.up)
                        {
                            if (remapSelectedIndex == kIdxResetAll)
                                remapSelectedIndex = kHalf - 1;
                            else if (remapSelectedIndex == kIdxBack)
                                remapSelectedIndex = kActionCount - 1;
                            else if (remapSelectedIndex == 0)
                                remapSelectedIndex = kIdxResetAll;
                            else if (remapSelectedIndex == kHalf)
                                remapSelectedIndex = kIdxBack;
                            else
                                --remapSelectedIndex;
                        }
                        if (IsKeyPressed(KEY_DOWN) || IsKeyPressed(KEY_S) || padNav.down)
                        {
                            if (remapSelectedIndex == kHalf - 1)
                                remapSelectedIndex = kIdxResetAll;
                            else if (remapSelectedIndex == kActionCount - 1)
                                remapSelectedIndex = kIdxBack;
                            else if (remapSelectedIndex == kIdxResetAll)
                                remapSelectedIndex = 0;
                            else if (remapSelectedIndex == kIdxBack)
                                remapSelectedIndex = kHalf;
                            else
                                ++remapSelectedIndex;
                        }
                        if (IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_A) || padNav.left ||
                            IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_D) || padNav.right)
                        {
                            if (remapSelectedIndex == kIdxResetAll)
                                remapSelectedIndex = kIdxBack;
                            else if (remapSelectedIndex == kIdxBack)
                                remapSelectedIndex = kIdxResetAll;
                            else if (remapSelectedIndex < kHalf)
                                remapSelectedIndex += kHalf;
                            else
                                remapSelectedIndex -= kHalf;
                        }
                        if (IsKeyPressed(KEY_DELETE) || IsKeyPressed(KEY_BACKSPACE))
                        {
                            if (remapSelectedIndex >= 0 && remapSelectedIndex < kActionCount)
                            {
                                const auto act = static_cast<ps2_stubs::PadAction>(remapSelectedIndex);
                                ps2_stubs::resetPadActionCustomBinding(act);
                                const bool saved = persistInteractiveSettings();
                                showStatusToast(std::string("Reset ") + kRemapActionLabels[static_cast<size_t>(remapSelectedIndex)] +
                                                (saved ? " (Saved)" : ""));
                            }
                        }
                        if ((IsKeyPressed(KEY_ENTER) && !altDown) || IsKeyPressed(KEY_SPACE) || padNav.confirm)
                        {
                            if (remapSelectedIndex >= 0 && remapSelectedIndex < kActionCount)
                            {
                                listeningAction = static_cast<ps2_stubs::PadAction>(remapSelectedIndex);
                                listeningForBinding = true;
                            }
                            else if (remapSelectedIndex == kIdxResetAll)
                            {
                                ps2_stubs::clearPadCustomBindings();
                                const bool saved = persistInteractiveSettings();
                                showStatusToast(std::string("Controls reset to preset") + (saved ? " (Saved)" : ""));
                            }
                            else if (remapSelectedIndex == kIdxBack)
                            {
                                inControlsRemapper = false;
                            }
                        }
                        if (padNav.cancel)
                        {
                            inControlsRemapper = false;
                        }
                    }
                }
            }
            else
            {
                ffHoldActive = false;
            }

            const bool wantFastForward = (ffToggled || ffHoldActive) && !isHostPaused();
            if (wantFastForward != isHostFastForward() ||
                (wantFastForward && hostFastForwardSpeed() != fastForwardSpeedSetting))
            {
                setHostFastForward(wantFastForward, fastForwardSpeedSetting);
                if (wantFastForward)
                {
                    framePresenter.invalidateFlow();
                }
            }

            syncHostAudioVolume(windowFocused);
            ps2_stubs::updatePadHostMouseCamera();

            BeginDrawing();
            ClearBackground(BLACK);
            const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
            const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
            const float screenWidth = static_cast<float>(std::max<int>(1, GetScreenWidth()));
            const float screenHeight = static_cast<float>(std::max<int>(1, GetScreenHeight()));

            if (displayAspectMode() == DisplayAspectMode::Auto)
            {
                const float curWinAspect = std::clamp(screenWidth / screenHeight, kAspect4x3, 32.0f / 9.0f);
                const float prevWinAspect = m_autoWindowAspect.load(std::memory_order_relaxed);
                if (std::fabs(curWinAspect - prevWinAspect) > 0.01f)
                {
                    m_autoWindowAspect.store(curWinAspect, std::memory_order_release);
                    syncVulkanDisplayAspect();
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                    glInterop.forceRePresent = true;
#endif
                }
            }

            const float displayAspect = effectiveDisplayAspect();
            const float correctedWidth = srcWidth;
            const float correctedHeight = correctedWidth / displayAspect;

            const float fitScale =
                std::min(
                    screenWidth / correctedWidth,
                    screenHeight / correctedHeight);

            const float dstWidth = correctedWidth * fitScale;
            const float dstHeight = correctedHeight * fitScale;

            const ps2_present::PresentRect srcRect{0.0f, 0.0f, srcWidth, srcHeight};
            const ps2_present::PresentRect dstRect{
                (screenWidth - dstWidth) * 0.5f,
                (screenHeight - dstHeight) * 0.5f,
                dstWidth,
                dstHeight};

            if (is3dGameplayNow != prevInterpIs3d ||
                presentWidth != prevInterpW ||
                presentHeight != prevInterpH ||
                isHostPaused() ||
                isHostFastForward())
            {
                framePresenter.invalidateFlow();
                if (presentWidth != prevInterpW || presentHeight != prevInterpH)
                    framePresenter.invalidateHistory();
                hasLastGuestFrameTime = false;
                hostSubframeIndex = 0;
                prevInterpIs3d = is3dGameplayNow;
                prevInterpW = presentWidth;
                prevInterpH = presentHeight;
            }

            const bool newGuestFrame = useSharedGlFrame ? sharedGlIsNewFrame : cpuIsNewFrame;
            const auto presentNow = std::chrono::steady_clock::now();
            if (newGuestFrame)
            {
                if (hasLastGuestFrameTime)
                {
                    const double dtMs = std::chrono::duration<double, std::milli>(presentNow - lastGuestFrameTime).count();
                    if (dtMs >= 2.0 && dtMs <= 250.0)
                    {
                        guestCadenceMs = 0.75 * guestCadenceMs + 0.25 * dtMs;
                        guestCadenceFps = 1000.0 / std::max(1.0, guestCadenceMs);
                    }
                }
                lastGuestFrameTime = presentNow;
                hasLastGuestFrameTime = true;
                hostSubframeIndex = 0;
            }
            else if (hasLastGuestFrameTime)
            {
                ++hostSubframeIndex;
            }

            uint32_t currTexId = frameTex.id;
            uint32_t prevTexId = framePresenter.historyTextureId();
            uint32_t currGuideTexId = 0u;
            uint32_t prevGuideTexId = 0u;
            bool hasValidPrevForInterp = framePresenter.hasValidHistory(static_cast<int>(presentWidth), static_cast<int>(presentHeight));
            bool sampledPrevSlotThisFrame = false;
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            if (useSharedGlFrame)
            {
                currTexId = glInterop.texId[sharedGlActiveSlot];
                prevTexId = sharedGlHasPrev ? glInterop.texId[sharedGlPrevSlot] : 0u;
                if (glInterop.hasGuide)
                {
                    currGuideTexId = glInterop.guideTexId[sharedGlActiveSlot];
                    prevGuideTexId = sharedGlHasPrev ? glInterop.guideTexId[sharedGlPrevSlot] : 0u;
                }
                hasValidPrevForInterp = sharedGlHasPrev && (prevTexId != 0u);
                if (sharedGlWaitReady)
                {
                    rlDrawRenderBatchActive();
                    glInterop.waitVkReady(sharedGlActiveSlot);
                }
            }
#endif
            const bool canRunFlow =
                (frameInterpMode != ps2_present::FrameInterpMode::Off) &&
                is3dGameplayNow &&
                !isHostPaused() &&
                !isHostFastForward() &&
                hasValidPrevForInterp &&
                framePresenter.isFlowSupported();
            if (canRunFlow && newGuestFrame)
            {
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                rlDrawRenderBatchActive();
#endif
                if (framePresenter.updateFlow(prevTexId,
                                              currTexId,
                                              static_cast<int>(presentWidth),
                                              static_cast<int>(presentHeight),
                                              prevGuideTexId,
                                              currGuideTexId))
                {
                    sampledPrevSlotThisFrame = true;
                }
            }

            const double elapsedSinceGuestMs =
                hasLastGuestFrameTime
                    ? std::chrono::duration<double, std::milli>(presentNow - lastGuestFrameTime).count()
                    : 0.0;
            double hostRefreshHz = 60.0;
            const bool vsyncPacesAtMonitorHz =
                hostVsyncHint && (hostFpsCap <= 0 || hostFpsCap >= 60);
            if (!vsyncPacesAtMonitorHz && hostFpsCap > 0)
            {
                hostRefreshHz = static_cast<double>(hostFpsCap);
            }
            else if (IsWindowReady() && GetMonitorCount() > 0)
            {
                const int monHz = GetMonitorRefreshRate(GetCurrentMonitor());
                if (monHz >= 30)
                    hostRefreshHz = static_cast<double>(monHz);
            }
            const bool allowInterp = canRunFlow && framePresenter.hasValidFlow();
            const float interpAlpha =
                allowInterp
                    ? ps2_present::computePhaseLockedInterpAlpha(frameInterpMode,
                                                                 is3dGameplayNow,
                                                                 hasValidPrevForInterp,
                                                                 guestCadenceFps,
                                                                 elapsedSinceGuestMs,
                                                                 hostRefreshHz,
                                                                 hostSubframeIndex)
                    : 1.0f;
            if (allowInterp && interpAlpha > 0.001f && interpAlpha < 0.999f)
            {
                sampledPrevSlotThisFrame = true;
            }
            (void)sampledPrevSlotThisFrame;
            static const bool s_interpProf = []() {
                const char *v = std::getenv("DOTHACK_PROFILE");
                return v != nullptr && v[0] == '1';
            }();
            if (s_interpProf && frameInterpMode != ps2_present::FrameInterpMode::Off)
            {
                static uint64_t s_interpSub = 0u, s_interpExact = 0u, s_flowUpdates = 0u;
                static double s_interpAlphaSum = 0.0;
                static auto s_interpLogT0 = std::chrono::steady_clock::now();
                if (canRunFlow && newGuestFrame)
                    ++s_flowUpdates;
                if (allowInterp && interpAlpha > 0.001f && interpAlpha < 0.999f)
                {
                    ++s_interpSub;
                    s_interpAlphaSum += static_cast<double>(interpAlpha);
                }
                else
                {
                    ++s_interpExact;
                }
                const auto iNow = std::chrono::steady_clock::now();
                if (std::chrono::duration<double>(iNow - s_interpLogT0).count() >= 1.0)
                {
                    const double avgA = (s_interpSub > 0u) ? (s_interpAlphaSum / static_cast<double>(s_interpSub)) : 1.0;
                    std::cerr << "[prof-interp] mode=" << ps2_present::frameInterpModeConfigValue(frameInterpMode)
                              << " flow=" << (framePresenter.hasValidFlow() ? 1 : 0)
                              << " guide=" << (framePresenter.hasGuideFlow() ? 1 : 0)
                              << " sharedGl=" << (useSharedGlFrame ? 1 : 0)
                              << " guestFps=" << std::fixed << std::setprecision(1) << guestCadenceFps
                              << " hostHz=" << hostRefreshHz
                              << " flowUpd=" << s_flowUpdates
                              << " interp=" << s_interpSub
                              << " exact=" << s_interpExact
                              << " avgAlpha=" << std::setprecision(3) << avgA
                              << std::endl;
                    s_interpSub = s_interpExact = s_flowUpdates = 0u;
                    s_interpAlphaSum = 0.0;
                    s_interpLogT0 = iNow;
                }
            }

            ps2_present::PresentOptions presentOpts{};
            presentOpts.filterMode = toPresentFilterMode(hostFilterMode);
            presentOpts.sharpness = presentSharpness;
            presentOpts.dither = presentDither;
            presentOpts.gamma = presentGamma;
            presentOpts.postFx = presentPostFx;
            presentOpts.interpAlpha = interpAlpha;
            presentOpts.allowInterp = allowInterp;

#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            rlSetBlendFactors(RL_ONE, RL_ZERO, RL_FUNC_ADD);
            BeginBlendMode(BLEND_CUSTOM);
#endif
            framePresenter.presentFrame(currTexId,
                                        static_cast<int>(presentWidth),
                                        static_cast<int>(presentHeight),
                                        prevTexId,
                                        srcRect,
                                        dstRect,
                                        presentOpts);
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            EndBlendMode();
#endif
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            if (useSharedGlFrame)
            {
                rlDrawRenderBatchActive();
                if (sharedGlWaitReady)
                {
                    glInterop.signalGlDoneAndFlush(sharedGlActiveSlot);
                    std::lock_guard<std::mutex> lock(s_vkBackendMutex);
                    if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
                        s_activeVkBackend->markSharedGlFrameConsumed(sharedGlActiveSlot);
                }
                else
                {
                    glInterop.recordReadFence(sharedGlActiveSlot);
                }
                if (sampledPrevSlotThisFrame && sharedGlHasPrev)
                {
                    glInterop.recordReadFence(sharedGlPrevSlot);
                }
            }
#endif
            if (captureScreenshotThisFrame)
            {
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                rlDrawRenderBatchActive();
#endif
                Image shot = LoadImageFromScreen();
                if (shot.data != nullptr && shot.width > 0 && shot.height > 0)
                {
                    const std::string gameTag = !m_loadedModules.empty()
                                                    ? m_loadedModules[0].name
                                                    : getIoPaths().elfPath.stem().string();
                    const std::filesystem::path shotDir = dothackUserDataDir() / "screenshots";
                    std::error_code ec;
                    std::filesystem::create_directories(shotDir, ec);
                    const std::string fname = makeScreenshotTimestampFilename(gameTag);
                    const std::filesystem::path outPath = shotDir / fname;
                    if (!ec && ExportImage(shot, outPath.string().c_str()))
                    {
                        showStatusToast("Screenshot: " + fname, true);
                    }
                    else
                    {
                        showStatusToast("Screenshot failed to write", false);
                    }
                    UnloadImage(shot);
                }
                else
                {
                    if (shot.data)
                        UnloadImage(shot);
                    showStatusToast("Screenshot capture failed", false);
                }
            }

            const int rawScrW = std::max<int>(1, GetScreenWidth());
            const int rawScrH = std::max<int>(1, GetScreenHeight());
            const float uiScale = (rawScrH >= 1800) ? 2.0f : ((rawScrH >= 1200) ? 1.5f : 1.0f);
            const int uiScrW = static_cast<int>(std::lround(static_cast<float>(rawScrW) / uiScale));
            const int uiScrH = static_cast<int>(std::lround(static_cast<float>(rawScrH) / uiScale));
            const bool useUiZoom = (uiScale > 1.01f) &&
                                   (settingsMenuOpen || isHostPaused() || isHostFastForward() ||
                                    (!statusToastText.empty() && std::chrono::steady_clock::now() < statusToastUntil));
            if (useUiZoom)
            {
                Camera2D uiCam{};
                uiCam.zoom = uiScale;
                BeginMode2D(uiCam);
            }

            if (settingsMenuOpen)
            {
                const int scrW = uiScrW;
                const int scrH = uiScrH;
                const int panelW = inControlsRemapper
                                       ? std::min(700, std::max(540, scrW - 24))
                                       : std::min(660, std::max(440, scrW - 28));
                const int headerH = 40;
                const int tabBarH = inControlsRemapper ? 26 : 32;
                const int rowH = (scrH < 560) ? 23 : ((scrH < 700) ? 26 : 28);
                const int fontSz = (rowH <= 23) ? 14 : 16;
                const int visibleRows = inControlsRemapper
                                            ? 13
                                            : ((settingsTab == kSettingsTabStates)
                                                   ? 11
                                                   : static_cast<int>(tabRows[static_cast<size_t>(settingsTab)].size()));
                const int footerH = 46;
                const int panelH = headerH + tabBarH + visibleRows * rowH + footerH + 10;
                const int panelX = (scrW - panelW) / 2;
                const int panelY = std::max(4, (scrH - panelH) / 2);

                DrawRectangle(0, 0, scrW, scrH, Color{0, 6, 12, 136});
                DrawRectangle(panelX, panelY, panelW, panelH, Color{10, 22, 32, 238});
                DrawRectangleLinesEx(Rectangle{static_cast<float>(panelX), static_cast<float>(panelY),
                                               static_cast<float>(panelW), static_cast<float>(panelH)},
                                     2.0f, Color{64, 210, 225, 220});
                DrawRectangle(panelX, panelY, panelW, headerH - 2, Color{16, 46, 62, 240});
                DrawText(inControlsRemapper ? "CUSTOMIZE CONTROLS  [Esc: Back]" : "QUICK SETTINGS  [F2]",
                         panelX + 16, panelY + 10, 18, Color{165, 245, 255, 255});

                const Rectangle closeRect{static_cast<float>(panelX + panelW - 34), static_cast<float>(panelY + 6), 26.0f, 26.0f};
                const Vector2 rawMousePos = GetMousePosition();
                const Vector2 mousePos{rawMousePos.x / uiScale, rawMousePos.y / uiScale};
                const Vector2 mouseDelta = GetMouseDelta();
                const bool mouseMovedOrClicked = (mouseDelta.x != 0.0f || mouseDelta.y != 0.0f ||
                                                  IsMouseButtonPressed(MOUSE_BUTTON_LEFT) ||
                                                  IsMouseButtonPressed(MOUSE_BUTTON_RIGHT));
                const bool hoverClose = !wasListeningAtFrameStart && !listeningForBinding && CheckCollisionPointRec(mousePos, closeRect);
                DrawRectangleRec(closeRect, hoverClose ? Color{180, 55, 65, 230} : Color{40, 75, 95, 200});
                DrawText("X", static_cast<int>(closeRect.x) + 8, static_cast<int>(closeRect.y) + 4, 17, WHITE);

                bool closedByClick = false;
                if (!wasListeningAtFrameStart && !listeningForBinding && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                {
                    const Rectangle panelRect{static_cast<float>(panelX), static_cast<float>(panelY),
                                              static_cast<float>(panelW), static_cast<float>(panelH)};
                    if (hoverClose || !CheckCollisionPointRec(mousePos, panelRect))
                    {
                        settingsMenuOpen = false;
                        inControlsRemapper = false;
                        listeningForBinding = false;
                        ps2_stubs::setPadUiCapturesInput(false);
                        closedByClick = true;
                    }
                }

                if (!closedByClick && settingsMenuOpen)
                {
                    const int contentY = panelY + headerH + tabBarH;

                    if (!inControlsRemapper)
                    {
                        // 4-Tab Header Bar (Display | Audio & FX | Controls | States)
                        const int tabPad = 10;
                        const int tabGap = 6;
                        const int tabW = (panelW - tabPad * 2 - tabGap * (kSettingsTabCount - 1)) / kSettingsTabCount;
                        for (int ti = 0; ti < kSettingsTabCount; ++ti)
                        {
                            const int tx = panelX + tabPad + ti * (tabW + tabGap);
                            const int ty = panelY + headerH + 2;
                            const Rectangle tabRect{static_cast<float>(tx), static_cast<float>(ty),
                                                    static_cast<float>(tabW), static_cast<float>(tabBarH - 6)};
                            const bool activeTab = (ti == settingsTab);
                            const bool hoverTab = !wasListeningAtFrameStart && !listeningForBinding && CheckCollisionPointRec(mousePos, tabRect);
                            if (hoverTab && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                            {
                                const bool switchedToStates = (ti == kSettingsTabStates && settingsTab != kSettingsTabStates);
                                settingsTab = ti;
                                settingsSelectedRow = 0;
                                if (switchedToStates)
                                {
                                    ensureSaveSlotsFresh();
                                    statesSelectedAction = isStatesActionEnabled(activeSaveSlot, 0) ? 0 : 1;
                                }
                            }
                            DrawRectangleRec(tabRect, activeTab
                                                          ? Color{32, 108, 132, 240}
                                                          : (hoverTab ? Color{24, 62, 82, 220} : Color{14, 34, 48, 210}));
                            DrawRectangleLinesEx(tabRect, 1.0f,
                                                 activeTab ? Color{115, 240, 255, 235} : Color{45, 110, 130, 180});
                            const int lblW = MeasureText(kSettingsTabNames[ti], 15);
                            DrawText(kSettingsTabNames[ti],
                                     tx + (tabW - lblW) / 2,
                                     ty + std::max(2, (tabBarH - 6 - 15) / 2),
                                     15,
                                     activeTab ? WHITE : Color{175, 215, 225, 240});
                        }

                        uint32_t curVkScale = 0u;
                        uint32_t curVkScaleX = 0u;
                        uint32_t curVkMsaa = 1u;
                        uint32_t curVkAniso = 1u;
                        size_t curPackEntries = 0u;
                        size_t curPackLoaded = 0u;
                        bool vkActive = false;
                        {
                            std::lock_guard<std::mutex> lock(s_vkBackendMutex);
                            if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
                            {
                                vkActive = true;
                                curVkScale = s_activeVkBackend->scaleFactor();
                                curVkScaleX = s_activeVkBackend->horizontalScaleFactor();
                                curVkMsaa = s_activeVkBackend->msaaSamples();
                                curVkAniso = s_activeVkBackend->anisotropyLevel();
                                curPackEntries = s_activeVkBackend->texturePackEntryCount();
                                curPackLoaded = s_activeVkBackend->texturePackLoadedCount();
                            }
                        }

                        if (settingsTab == kSettingsTabStates)
                        {
                            ensureSaveSlotsFresh();
                            const int contentX = panelX + 12;
                            const int contentW = panelW - 24;
                            const int contentH = visibleRows * rowH;
                            const int colGap = 12;
                            const int leftW = std::clamp((contentW * 38) / 100, 196, 240);
                            const int rightX = contentX + leftW + colGap;
                            const int rightW = contentW - leftW - colGap;

                            // Left Column: Compact Slot List (Slots 1-5)
                            const int slotGap = 5;
                            const int slotH = std::max(38, (contentH - 8 - slotGap * (SaveStateSlotsUiCache::kSlotCount - 1)) /
                                                               SaveStateSlotsUiCache::kSlotCount);
                            for (int s = 1; s <= SaveStateSlotsUiCache::kSlotCount; ++s)
                            {
                                const size_t sIdx = static_cast<size_t>(s - 1);
                                const auto &sInfo = saveSlotsUi.info[sIdx];
                                const int sy = contentY + 4 + (s - 1) * (slotH + slotGap);
                                const Rectangle slotRect{static_cast<float>(contentX), static_cast<float>(sy),
                                                         static_cast<float>(leftW), static_cast<float>(slotH)};
                                const bool hovered = !wasListeningAtFrameStart && !listeningForBinding &&
                                                     CheckCollisionPointRec(mousePos, slotRect);
                                if (hovered)
                                {
                                    if (mouseMovedOrClicked && activeSaveSlot != s)
                                    {
                                        activeSaveSlot = s;
                                        snapStatesActionForSlot(activeSaveSlot);
                                    }
                                    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                                    {
                                        activeSaveSlot = s;
                                        snapStatesActionForSlot(activeSaveSlot);
                                    }
                                }

                                const bool selected = (activeSaveSlot == s);
                                if (selected)
                                {
                                    DrawRectangleRec(slotRect, Color{30, 96, 118, 228});
                                    DrawRectangleLinesEx(slotRect, 1.5f, Color{110, 235, 250, 235});
                                }
                                else
                                {
                                    DrawRectangleRec(slotRect, (s & 1) ? Color{15, 31, 44, 190} : Color{12, 25, 36, 190});
                                    DrawRectangleLinesEx(slotRect, 1.0f, Color{42, 92, 112, 165});
                                }

                                const std::string slotTitle = "Slot " + std::to_string(s);
                                DrawText(slotTitle.c_str(), contentX + 10, sy + 5, 15,
                                         selected ? WHITE : Color{195, 222, 232, 255});

                                if (selected)
                                {
                                    const char *f1Badge = "F1 Active";
                                    const int bw = MeasureText(f1Badge, 11);
                                    const Rectangle badgeRect{
                                        static_cast<float>(contentX + leftW - bw - 16),
                                        static_cast<float>(sy + 4),
                                        static_cast<float>(bw + 10),
                                        17.0f};
                                    DrawRectangleRec(badgeRect, Color{20, 140, 155, 225});
                                    DrawRectangleLinesEx(badgeRect, 1.0f, Color{145, 255, 245, 235});
                                    DrawText(f1Badge, static_cast<int>(badgeRect.x) + 5, static_cast<int>(badgeRect.y) + 3,
                                             11, Color{235, 255, 255, 255});
                                }
                                else
                                {
                                    const std::string rightTag =
                                        (sInfo.exists && sInfo.valid)
                                            ? formatSaveStateFileSize(sInfo.fileSizeBytes)
                                            : (sInfo.exists ? std::string("Invalid") : std::string("Empty"));
                                    const Color rightCol =
                                        (sInfo.exists && sInfo.valid)
                                            ? Color{135, 215, 225, 225}
                                            : (sInfo.exists ? Color{235, 125, 115, 230} : Color{115, 145, 160, 190});
                                    const int rw = MeasureText(rightTag.c_str(), 12);
                                    DrawText(rightTag.c_str(), contentX + leftW - 8 - rw, sy + 7, 12, rightCol);
                                }

                                std::string subLine;
                                Color subCol = Color{125, 155, 170, 210};
                                if (sInfo.exists && sInfo.valid)
                                {
                                    subLine = formatSaveStateTimestamp(sInfo.timestampUtc, true);
                                    subCol = selected ? Color{185, 245, 250, 245} : Color{145, 200, 215, 220};
                                }
                                else if (sInfo.exists)
                                {
                                    subLine = "Corrupt Save State";
                                    subCol = Color{240, 140, 130, 235};
                                }
                                else
                                {
                                    subLine = "Empty Slot";
                                }
                                DrawText(subLine.c_str(), contentX + 10, sy + slotH - 18, 12, subCol);
                            }

                            // Right Column: Large Thumbnail Preview Card + Metadata + 3 Action Buttons
                            const int cardY = contentY + 4;
                            const int cardH = contentH - 8;
                            const Rectangle cardRect{static_cast<float>(rightX), static_cast<float>(cardY),
                                                     static_cast<float>(rightW), static_cast<float>(cardH)};
                            DrawRectangleRec(cardRect, Color{12, 28, 40, 225});
                            DrawRectangleLinesEx(cardRect, 1.0f, Color{55, 145, 165, 200});

                            const int selIdx = std::clamp(activeSaveSlot, 1, SaveStateSlotsUiCache::kSlotCount) - 1;
                            const auto &selInfo = saveSlotsUi.info[static_cast<size_t>(selIdx)];
                            const Texture2D &selTex = saveSlotsUi.thumbTex[static_cast<size_t>(selIdx)];

                            const int pad = 10;
                            const int btnH = (scrH < 560) ? 28 : 32;
                            const int btnY = cardY + cardH - pad - btnH;
                            const int metaH = 44;
                            const int metaY = btnY - metaH - 6;
                            const int frameTop = cardY + pad;
                            const int availW = std::max(60, rightW - pad * 2);
                            const int availH = std::max(56, metaY - frameTop - 8);

                            float targetAspect = 2.0f; // 240x120
                            if (selTex.id != 0u && selTex.width > 0 && selTex.height > 0)
                            {
                                targetAspect = static_cast<float>(selTex.width) / static_cast<float>(selTex.height);
                            }
                            float drawW = static_cast<float>(availW);
                            float drawH = drawW / targetAspect;
                            if (drawH > static_cast<float>(availH))
                            {
                                drawH = static_cast<float>(availH);
                                drawW = drawH * targetAspect;
                            }
                            const Rectangle thumbRect{
                                static_cast<float>(rightX + pad) + (static_cast<float>(availW) - drawW) * 0.5f,
                                static_cast<float>(frameTop) + (static_cast<float>(availH) - drawH) * 0.5f,
                                drawW,
                                drawH};

                            DrawRectangleRec(thumbRect, Color{6, 14, 22, 245});
                            if (selTex.id != 0u)
                            {
                                const Rectangle srcRec{0.0f, 0.0f,
                                                       static_cast<float>(selTex.width),
                                                       static_cast<float>(selTex.height)};
                                DrawTexturePro(selTex, srcRec, thumbRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                            }
                            else
                            {
                                const Rectangle innerFrame{thumbRect.x + 8.0f, thumbRect.y + 8.0f,
                                                           std::max(10.0f, thumbRect.width - 16.0f),
                                                           std::max(10.0f, thumbRect.height - 16.0f)};
                                DrawRectangleLinesEx(innerFrame, 1.0f, Color{40, 88, 108, 130});
                                const char *phMain = !selInfo.exists
                                                         ? "Empty Slot"
                                                         : (!selInfo.valid ? "Invalid Save State" : "No Thumbnail");
                                const char *phSub = !selInfo.exists
                                                        ? "Click Save or press F1 in-game"
                                                        : (!selInfo.valid ? "Corrupt or incompatible file" : "Legacy state without preview");
                                const int mw = MeasureText(phMain, 17);
                                const int sw = MeasureText(phSub, 12);
                                const int cx = static_cast<int>(thumbRect.x + thumbRect.width * 0.5f);
                                const int cy = static_cast<int>(thumbRect.y + thumbRect.height * 0.5f);
                                DrawText(phMain, cx - mw / 2, cy - 16, 17,
                                         (!selInfo.exists || selInfo.valid) ? Color{150, 195, 210, 225} : Color{240, 130, 120, 240});
                                DrawText(phSub, cx - sw / 2, cy + 6, 12, Color{115, 150, 168, 210});
                            }
                            DrawRectangleLinesEx(thumbRect, 1.5f,
                                                 selTex.id != 0u ? Color{85, 215, 235, 230} : Color{50, 125, 145, 195});

                            // Metadata block
                            DrawLine(rightX + pad, metaY - 2, rightX + rightW - pad, metaY - 2, Color{42, 102, 122, 165});
                            const std::string hdrLeft = "Slot " + std::to_string(activeSaveSlot) + "  [F1 Active]";
                            DrawText(hdrLeft.c_str(), rightX + pad, metaY + 3, 15, Color{175, 248, 255, 255});
                            const std::string sizeStr = selInfo.exists ? formatSaveStateFileSize(selInfo.fileSizeBytes) : std::string("--");
                            const int sizeW = MeasureText(sizeStr.c_str(), 14);
                            DrawText(sizeStr.c_str(), rightX + rightW - pad - sizeW, metaY + 4, 14,
                                     selInfo.exists ? Color{140, 230, 220, 245} : Color{120, 145, 160, 200});

                            if (selInfo.exists && selInfo.valid)
                            {
                                const std::string tsFull = formatSaveStateTimestamp(selInfo.timestampUtc, false);
                                DrawText(tsFull.c_str(), rightX + pad, metaY + 23, 13, Color{195, 225, 235, 240});
                                if (!selInfo.activeOverlay.empty())
                                {
                                    std::string ovTag = selInfo.activeOverlay;
                                    const int tsW = MeasureText(tsFull.c_str(), 13);
                                    const int maxOvW = rightW - pad * 2 - tsW - 12;
                                    if (maxOvW > 36)
                                    {
                                        while (ovTag.size() > 4u && MeasureText(ovTag.c_str(), 12) > maxOvW)
                                        {
                                            ovTag.pop_back();
                                        }
                                        const int ovW = MeasureText(ovTag.c_str(), 12);
                                        DrawText(ovTag.c_str(), rightX + rightW - pad - ovW, metaY + 24, 12,
                                                 Color{135, 200, 215, 215});
                                    }
                                }
                            }
                            else if (selInfo.exists)
                            {
                                DrawText("File cannot be loaded (corrupt or unsupported)", rightX + pad, metaY + 23, 12,
                                         Color{240, 135, 125, 235});
                            }
                            else
                            {
                                DrawText("No save state stored in this slot yet", rightX + pad, metaY + 23, 13,
                                         Color{130, 165, 180, 215});
                            }

                            // 3 Action Buttons: [Load], [Save], [Delete]
                            static constexpr const char *kActionLabels[3] = {"Load", "Save", "Delete"};
                            const int btnGap = 8;
                            const int btnW = (rightW - pad * 2 - btnGap * 2) / 3;
                            const int btnFont = (scrH < 560) ? 14 : 15;
                            for (int bi = 0; bi < 3; ++bi)
                            {
                                const int bx = rightX + pad + bi * (btnW + btnGap);
                                const Rectangle bRect{static_cast<float>(bx), static_cast<float>(btnY),
                                                      static_cast<float>(btnW), static_cast<float>(btnH)};
                                const bool enabled = isStatesActionEnabled(activeSaveSlot, bi);
                                const bool hovered = enabled && !wasListeningAtFrameStart && !listeningForBinding &&
                                                     CheckCollisionPointRec(mousePos, bRect);
                                if (hovered)
                                {
                                    if (mouseMovedOrClicked)
                                    {
                                        statesSelectedAction = bi;
                                    }
                                    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                                    {
                                        executeStatesAction(activeSaveSlot, bi);
                                    }
                                }

                                const bool focused = enabled && (statesSelectedAction == bi);
                                Color fillCol = Color{22, 30, 38, 165};
                                Color borderCol = Color{52, 70, 82, 140};
                                Color txtCol = Color{102, 122, 134, 175};
                                if (enabled)
                                {
                                    if (bi == 2) // Delete
                                    {
                                        fillCol = focused ? Color{135, 44, 54, 240} : Color{54, 26, 32, 215};
                                        borderCol = focused ? Color{255, 140, 145, 245} : Color{140, 72, 82, 205};
                                        txtCol = focused ? WHITE : Color{240, 185, 190, 240};
                                    }
                                    else if (bi == 0) // Load
                                    {
                                        fillCol = focused ? Color{26, 118, 126, 240} : Color{18, 52, 66, 220};
                                        borderCol = focused ? Color{125, 250, 240, 245} : Color{56, 138, 152, 205};
                                        txtCol = focused ? WHITE : Color{190, 242, 245, 245};
                                    }
                                    else // Save
                                    {
                                        fillCol = focused ? Color{32, 100, 138, 240} : Color{20, 48, 68, 220};
                                        borderCol = focused ? Color{120, 235, 255, 245} : Color{58, 128, 156, 205};
                                        txtCol = focused ? WHITE : Color{195, 235, 248, 245};
                                    }
                                }
                                DrawRectangleRec(bRect, fillCol);
                                DrawRectangleLinesEx(bRect, focused ? 1.5f : 1.0f, borderCol);
                                const int tw = MeasureText(kActionLabels[bi], btnFont);
                                DrawText(kActionLabels[bi],
                                         bx + (btnW - tw) / 2,
                                         btnY + std::max(2, (btnH - btnFont) / 2),
                                         btnFont,
                                         txtCol);
                            }
                        }
                        else
                        {
                            const int monIdx = (GetMonitorCount() > 0) ? GetCurrentMonitor() : 0;
                            const int monW = (GetMonitorCount() > 0) ? GetMonitorWidth(monIdx) : 0;
                            const int monH = (GetMonitorCount() > 0) ? GetMonitorHeight(monIdx) : 0;
                            const bool isNativeRes = (monW > 0 && monH > 0 && rawScrW == monW && rawScrH == monH);
                            const std::string resDisplay = ps2_settings::formatResolutionLabel(rawScrW, rawScrH, isNativeRes);
                            const std::string scaleDisplay =
                                vkActive
                                    ? (std::to_string(curVkScale) + "x (" +
                                       std::to_string(512u * std::max<uint32_t>(1u, curVkScaleX)) + "x" +
                                       std::to_string(512u * curVkScale) + ")")
                                    : "CPU (N/A)";
                            const std::string anisoDisplay =
                                vkActive
                                    ? (curVkAniso > 1u ? (std::to_string(curVkAniso) + "x") : "Off (1x)")
                                    : "CPU (N/A)";
                            const std::string volDisplay =
                                audioMuted ? ("Muted (" + std::to_string(audioVolumePct) + "%)")
                                           : (std::to_string(audioVolumePct) + "%");
                            const std::string presetDisplay =
                                (ps2_stubs::padControlPreset() == ps2_stubs::PadControlPreset::ModernKbm)
                                    ? "Modern KB+M"
                                    : "Classic KB";
                            char sensBuf[24];
                            std::snprintf(sensBuf, sizeof(sensBuf), "%.1fx", ps2_stubs::padMouseSensitivity());
                            char gammaBuf[24];
                            std::snprintf(gammaBuf, sizeof(gammaBuf), "%.2f", presentGamma);
                            const int dzPct = static_cast<int>(std::lround(analogDeadzone() * 100.0f));
                            const size_t customBindCount = ps2_stubs::getPadCustomBindings().size();

                            auto describeRow = [&](int rowId, const char *&outLabel, std::string &outVal, bool &outIsAction)
                            {
                                outIsAction = false;
                                switch (rowId)
                                {
                                case kRowAspectRatio:
                                    outLabel = "Aspect Ratio [F7]";
                                    outVal = aspectModeLabel(displayAspectMode());
                                    break;
                                case kRowHudAspect:
                                    outLabel = "2D HUD Aspect";
                                    outVal = hudAspectCorrection() ? "4:3 (Aspect-Correct)" : "Stretch";
                                    break;
                                case kRowResolution:
                                    outLabel = "Resolution";
                                    outVal = resDisplay;
                                    break;
                                case kRowDisplayMode:
                                    outLabel = "Display Mode [F11]";
                                    outVal = isFullscreenActive ? "Borderless Fullscreen" : "Windowed";
                                    break;
                                case kRowInternalScale:
                                    outLabel = "Internal Scale [F8]";
                                    outVal = scaleDisplay;
                                    break;
                                case kRowMsaa:
                                    outLabel = "Hardware MSAA [F6]";
                                    outVal = vkActive ? (curVkMsaa > 1u ? std::to_string(curVkMsaa) + "x" : "Off (1x)") : "CPU (N/A)";
                                    break;
                                case kRowMipmaps:
                                    outLabel = "3D Mipmaps";
                                    outVal = vkActive ? (vulkanMipmapsEnabled() ? "On (Trilinear)" : "Off") : "CPU (N/A)";
                                    break;
                                case kRowAniso:
                                    outLabel = "Anisotropic Filter";
                                    outVal = anisoDisplay;
                                    break;
                                case kRowFilter:
                                    outLabel = "Display Filter [F10]";
                                    outVal = filterModeLabel(hostFilterMode, sharpShaderReady);
                                    break;
                                case kRowFrameInterp:
                                    outLabel = "Frame Interp [Ctrl+F4]";
                                    outVal = ps2_present::frameInterpModeLabel(frameInterpMode);
                                    break;
                                case kRowVsync:
                                    outLabel = "VSync";
                                    outVal = hostVsyncHint ? "On" : "Off (VRR / FreeSync)";
                                    break;
                                case kRowFpsCap:
                                    outLabel = "Host FPS Cap [F9]";
                                    outVal = hostFpsCap == 0 ? "Uncapped" : (std::to_string(hostFpsCap) + " FPS");
                                    break;
                                case kRowVolume:
                                    outLabel = "Master Volume [F3]";
                                    outVal = volDisplay;
                                    break;
                                case kRowMuteUnfocused:
                                    outLabel = "Mute When Unfocused";
                                    outVal = audioMuteUnfocused ? "On" : "Off";
                                    break;
                                case kRowPauseUnfocused:
                                    outLabel = "Pause When Unfocused";
                                    outVal = pauseUnfocused ? "On" : "Off";
                                    break;
                                case kRowFastForwardSpeed:
                                    outLabel = "Fast-Forward Speed [F4]";
                                    outVal = std::to_string(fastForwardSpeedSetting) + "x";
                                    break;
                                case kRowSharpness:
                                    outLabel = "CAS Sharpness";
                                    outVal = std::to_string(presentSharpness) + "%";
                                    break;
                                case kRowDither:
                                    outLabel = "Deband Dither";
                                    outVal = presentDither ? "On (IGN)" : "Off";
                                    break;
                                case kRowGamma:
                                    outLabel = "Display Gamma";
                                    outVal = gammaBuf;
                                    break;
                                case kRowPostFx:
                                    outLabel = "Post-FX";
                                    outVal = ps2_present::postFxModeLabel(presentPostFx);
                                    break;
                                case kRowSaveSlot:
                                    outLabel = "Save State Slot";
                                    outVal = "Slot " + std::to_string(activeSaveSlot);
                                    break;
                                case kRowQuickSave:
                                    outLabel = "Quick Save State [F1]";
                                    outVal = "Save Slot " + std::to_string(activeSaveSlot) + " >";
                                    outIsAction = true;
                                    break;
                                case kRowQuickLoad:
                                    outLabel = "Quick Load State [Shift+F1]";
                                    outVal = "Load Slot " + std::to_string(activeSaveSlot) + " >";
                                    outIsAction = true;
                                    break;
                                case kRowControlPreset:
                                    outLabel = "Control Preset";
                                    outVal = presetDisplay;
                                    break;
                                case kRowCustomizeControls:
                                    outLabel = "Customize Controls...";
                                    outVal = (customBindCount > 0u)
                                                 ? (std::to_string(customBindCount) + " Custom >")
                                                 : "Open Remapper >";
                                    outIsAction = true;
                                    break;
                                case kRowRumble:
                                    outLabel = "Gamepad Rumble";
                                    outVal = ps2_stubs::padRumbleEnabled() ? "On" : "Off";
                                    break;
                                case kRowDeadzone:
                                    outLabel = "Analog Deadzone";
                                    outVal = std::to_string(dzPct) + "%";
                                    break;
                                case kRowMouseCamera:
                                    outLabel = "Mouse Camera [F5]";
                                    outVal = ps2_stubs::padMouseCameraEnabled() ? "Captured" : "Off (RMB Hold)";
                                    break;
                                case kRowMouseSensitivity:
                                    outLabel = "Mouse Sensitivity";
                                    outVal = sensBuf;
                                    break;
                                case kRowMouseInvertY:
                                    outLabel = "Mouse Invert Y";
                                    outVal = ps2_stubs::padMouseInvertY() ? "On" : "Off";
                                    break;
                                default:
                                    outLabel = "";
                                    outVal.clear();
                                    break;
                                }
                            };

                            const auto &curTabRows = tabRows[static_cast<size_t>(settingsTab)];
                            for (int r = 0; r < static_cast<int>(curTabRows.size()); ++r)
                            {
                                const int rowId = curTabRows[static_cast<size_t>(r)];
                                const char *label = "";
                                std::string val;
                                bool isAction = false;
                                describeRow(rowId, label, val, isAction);

                                const std::string valText = isAction ? val : ("< " + val + " >");
                                const int valW = MeasureText(valText.c_str(), fontSz);
                                const float valRightX = static_cast<float>(panelX + panelW - 22);
                                const float valLeftX = valRightX - static_cast<float>(valW);
                                const float valCenterX = valRightX - static_cast<float>(valW) * 0.5f;

                                const int ry = contentY + r * rowH;
                                const Rectangle rowRect{static_cast<float>(panelX + 10), static_cast<float>(ry),
                                                        static_cast<float>(panelW - 20), static_cast<float>(rowH - 2)};
                                const bool hovered = !wasListeningAtFrameStart && !listeningForBinding && CheckCollisionPointRec(mousePos, rowRect);
                                if (hovered)
                                {
                                    if (mouseMovedOrClicked)
                                    {
                                        settingsSelectedRow = r;
                                    }
                                    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                                    {
                                        if (isAction)
                                        {
                                            adjustSettingRow(rowId, 1);
                                        }
                                        else
                                        {
                                            const float decLeftX = valLeftX - 12.0f;
                                            const int clickDir = (mousePos.x >= decLeftX && mousePos.x < valCenterX) ? -1 : 1;
                                            adjustSettingRow(rowId, clickDir);
                                        }
                                    }
                                    else if (!isAction && IsMouseButtonPressed(MOUSE_BUTTON_RIGHT))
                                    {
                                        adjustSettingRow(rowId, -1);
                                    }
                                }
                                const bool selected = (r == settingsSelectedRow);
                                if (selected)
                                {
                                    DrawRectangleRec(rowRect, Color{30, 96, 118, 220});
                                    DrawRectangleLinesEx(rowRect, 1.0f, Color{110, 235, 250, 220});
                                }
                                else if ((r & 1) == 1)
                                {
                                    DrawRectangleRec(rowRect, Color{16, 32, 44, 140});
                                }

                                const Color labelCol = selected ? WHITE : Color{195, 220, 230, 255};
                                const Color valCol = selected ? Color{130, 255, 235, 255} : Color{140, 215, 230, 255};
                                const int textY = ry + std::max(2, (rowH - fontSz) / 2 - 1);
                                DrawText(label, panelX + 20, textY, fontSz, labelCol);
                                DrawText(valText.c_str(), panelX + panelW - 22 - valW, textY, fontSz, valCol);
                            }
                        }

                        const int footerY = contentY + visibleRows * rowH + 6;
                        DrawLine(panelX + 12, footerY - 3, panelX + panelW - 12, footerY - 3, Color{50, 120, 140, 180});

                        std::string statusLine = vkActive
                                                     ? ("Vulkan " + std::to_string(curVkScale) + "x " + std::to_string(curVkMsaa) + "xMSAA " +
                                                        std::to_string(curVkAniso) + "xAF | " +
                                                        (useSharedGlFrame ? "Zero-Copy GL" : "CPU Present"))
                                                     : "CPU Software GS";
                        if (frameInterpMode != ps2_present::FrameInterpMode::Off)
                        {
                            statusLine += (frameInterpMode == ps2_present::FrameInterpMode::Auto)
                                              ? " | Interp:Auto"
                                              : " | Interp:60";
                            if (framePresenter.hasGuideFlow())
                                statusLine += "+DepthGuide";
                        }
                        if (curPackEntries > 0u)
                            statusLine += " | HD:" + std::to_string(curPackLoaded) + "/" + std::to_string(curPackEntries);

                        const ps2_stubs::PadControllerInfo padInfo = ps2_stubs::getPadControllerInfo(0);
                        const bool sonyHidConnected = ps2_stubs::isSonyHidControllerConnected();
                        if (padInfo.kind != ps2_stubs::PadControllerKind::None)
                        {
                            std::string padTag = !padInfo.name.empty() ? padInfo.name : "Gamepad";
                            if (padInfo.transport == ps2_stubs::PadControllerTransport::USB)
                                padTag += " (USB)";
                            else if (padInfo.transport == ps2_stubs::PadControllerTransport::Bluetooth)
                                padTag += " (BT)";
                            statusLine += " | " + padTag;
                        }
                        if (sonyHidConnected)
                        {
                            statusLine += " | Sony HID";
                        }
                        statusLine += ps2_settings::isSaveDisabledByEnv() ? " | Save Off" : " | Auto-Saved";
                        const int statusFontSz = (MeasureText(statusLine.c_str(), 13) > panelW - 32) ? 11 : 13;
                        DrawText(statusLine.c_str(), panelX + 16, footerY + 3, statusFontSz, Color{120, 225, 215, 235});
                        const char *hintLine =
                            (settingsTab == kSettingsTabStates)
                                ? "Up/Down: Slot | Left/Right: Action | Enter/Cross: Run | Del: Delete | F2 / Select+R3 / PS: Close"
                                : "Q/E or L1/R1: Tabs | Arrows/Click: Adjust | F1/Shift+F1: Save/Load | F2 / Select+R3 / PS: Close";
                        const int hintFontSz = (MeasureText(hintLine, 13) > panelW - 32) ? 11 : 13;
                        DrawText(hintLine, panelX + 16, footerY + 22, hintFontSz, Color{170, 195, 210, 220});
                    }
                    else
                    {
                        // Interactive Controls Remapper Sub-Screen (2 columns x 12 rows + Reset All / Back)
                        DrawText(listeningForBinding
                                     ? "Press any Key, Mouse Button, or Wheel...  [Esc / Circle: Cancel]"
                                     : "Click or Enter: Rebind  |  Del / Backspace / Right-Click: Reset Action",
                                 panelX + 16, panelY + headerH + 5, 13,
                                 listeningForBinding ? Color{255, 230, 120, 255} : Color{150, 215, 225, 235});

                        constexpr int kActionCount = static_cast<int>(ps2_stubs::PadAction::Count);
                        constexpr int kHalf = kActionCount / 2;
                        const int colGap = 10;
                        const int colW = (panelW - 24 - colGap) / 2;
                        const int remapFont = (rowH <= 23) ? 13 : 14;
                        const auto customMap = ps2_stubs::getPadCustomBindings();

                        for (int idx = 0; idx < kActionCount; ++idx)
                        {
                            const int col = idx / kHalf;
                            const int row = idx % kHalf;
                            const int rx = panelX + 12 + col * (colW + colGap);
                            const int ry = contentY + row * rowH;
                            const Rectangle cellRect{static_cast<float>(rx), static_cast<float>(ry),
                                                     static_cast<float>(colW), static_cast<float>(rowH - 2)};
                            const auto act = static_cast<ps2_stubs::PadAction>(idx);
                            const bool isListeningThis = listeningForBinding && (listeningAction == act);
                            const bool hovered = !wasListeningAtFrameStart && !listeningForBinding && CheckCollisionPointRec(mousePos, cellRect);
                            if (hovered)
                            {
                                if (mouseMovedOrClicked)
                                {
                                    remapSelectedIndex = idx;
                                }
                                if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                                {
                                    listeningAction = act;
                                    listeningForBinding = true;
                                }
                                else if (IsMouseButtonPressed(MOUSE_BUTTON_RIGHT))
                                {
                                    ps2_stubs::resetPadActionCustomBinding(act);
                                    const bool saved = persistInteractiveSettings();
                                    showStatusToast(std::string("Reset ") + kRemapActionLabels[static_cast<size_t>(idx)] +
                                                    (saved ? " (Saved)" : ""));
                                }
                            }
                            const bool selected = (remapSelectedIndex == idx);
                            if (isListeningThis)
                            {
                                DrawRectangleRec(cellRect, Color{110, 75, 20, 235});
                                DrawRectangleLinesEx(cellRect, 1.5f, Color{255, 220, 100, 255});
                            }
                            else if (selected)
                            {
                                DrawRectangleRec(cellRect, Color{30, 96, 118, 220});
                                DrawRectangleLinesEx(cellRect, 1.0f, Color{110, 235, 250, 220});
                            }
                            else if ((row & 1) == 1)
                            {
                                DrawRectangleRec(cellRect, Color{16, 32, 44, 140});
                            }

                            const bool hasCustom = customMap.find(ps2_stubs::padActionName(act)) != customMap.end();
                            const std::string bindText = isListeningThis
                                                             ? "[Press Key...]"
                                                             : ps2_stubs::formatPadBindingsSummary(act);
                            const int textY = ry + std::max(2, (rowH - remapFont) / 2 - 1);
                            DrawText(kRemapActionLabels[static_cast<size_t>(idx)], rx + 8, textY, remapFont,
                                     selected ? WHITE : Color{195, 220, 230, 255});
                            const int bw = MeasureText(bindText.c_str(), remapFont);
                            const Color bindCol = isListeningThis
                                                      ? Color{255, 240, 140, 255}
                                                      : (hasCustom ? Color{140, 255, 185, 255} : Color{140, 215, 230, 255});
                            DrawText(bindText.c_str(), rx + colW - 8 - bw, textY, remapFont, bindCol);
                        }

                        // Bottom action buttons: [Reset All to Preset] & [Back to Controls]
                        const int btnY = contentY + kHalf * rowH + 2;
                        const Rectangle resetRect{static_cast<float>(panelX + 12), static_cast<float>(btnY),
                                                  static_cast<float>(colW), static_cast<float>(rowH - 2)};
                        const Rectangle backRect{static_cast<float>(panelX + 12 + colW + colGap), static_cast<float>(btnY),
                                                 static_cast<float>(colW), static_cast<float>(rowH - 2)};
                        const bool hoverReset = !wasListeningAtFrameStart && !listeningForBinding && CheckCollisionPointRec(mousePos, resetRect);
                        const bool hoverBack = !wasListeningAtFrameStart && !listeningForBinding && CheckCollisionPointRec(mousePos, backRect);
                        if (hoverReset)
                        {
                            if (mouseMovedOrClicked)
                            {
                                remapSelectedIndex = kActionCount;
                            }
                            if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                            {
                                ps2_stubs::clearPadCustomBindings();
                                const bool saved = persistInteractiveSettings();
                                showStatusToast(std::string("Controls reset to preset") + (saved ? " (Saved)" : ""));
                            }
                        }
                        if (hoverBack)
                        {
                            if (mouseMovedOrClicked)
                            {
                                remapSelectedIndex = kActionCount + 1;
                            }
                            if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                            {
                                inControlsRemapper = false;
                            }
                        }

                        const bool selReset = (remapSelectedIndex == kActionCount);
                        const bool selBack = (remapSelectedIndex == kActionCount + 1);
                        DrawRectangleRec(resetRect, selReset ? Color{120, 48, 56, 230} : Color{48, 28, 34, 210});
                        DrawRectangleLinesEx(resetRect, 1.0f, selReset ? Color{255, 140, 145, 240} : Color{130, 70, 80, 200});
                        const char *resetLbl = "Reset All to Preset";
                        DrawText(resetLbl,
                                 static_cast<int>(resetRect.x) + (colW - MeasureText(resetLbl, remapFont)) / 2,
                                 btnY + std::max(2, (rowH - 2 - remapFont) / 2),
                                 remapFont, WHITE);

                        DrawRectangleRec(backRect, selBack ? Color{30, 96, 118, 230} : Color{20, 48, 64, 210});
                        DrawRectangleLinesEx(backRect, 1.0f, selBack ? Color{110, 235, 250, 240} : Color{50, 120, 140, 200});
                        const char *backLbl = "< Back to Controls";
                        DrawText(backLbl,
                                 static_cast<int>(backRect.x) + (colW - MeasureText(backLbl, remapFont)) / 2,
                                 btnY + std::max(2, (rowH - 2 - remapFont) / 2),
                                 remapFont, WHITE);

                        const int footerY = contentY + visibleRows * rowH + 6;
                        DrawLine(panelX + 12, footerY - 3, panelX + panelW - 12, footerY - 3, Color{50, 120, 140, 180});
                        const std::string presetName =
                            (ps2_stubs::padControlPreset() == ps2_stubs::PadControlPreset::ModernKbm)
                                ? "Modern KB+M"
                                : "Classic KB";
                        const std::string footInfo = "Active Preset: " + presetName +
                                                     "  |  Custom Overrides: " + std::to_string(customMap.size()) +
                                                     (ps2_settings::isSaveDisabledByEnv() ? "  |  Save Off" : "  |  Auto-Saved to [controls]");
                        DrawText(footInfo.c_str(), panelX + 16, footerY + 4, 13, Color{120, 225, 215, 235});
                        DrawText("Green = Custom Override  |  Blue = Preset Default  |  Gamepad buttons auto-mapped",
                                 panelX + 16, footerY + 22, 13, Color{170, 195, 210, 220});
                    }
                }
            }
            else
            {
                // Compact top-right state indicator for Fast-Forward / Pause
                const int scrW = uiScrW;
                if (isHostPaused())
                {
                    const char *badge = "PAUSED";
                    const int bw = MeasureText(badge, 16);
                    DrawRectangle(scrW - bw - 32, 14, bw + 20, 28, Color{12, 26, 38, 215});
                    DrawRectangleLinesEx(Rectangle{static_cast<float>(scrW - bw - 32), 14.0f, static_cast<float>(bw + 20), 28.0f},
                                         1.5f, Color{240, 195, 80, 225});
                    DrawText(badge, scrW - bw - 22, 20, 16, Color{255, 230, 150, 255});
                }
                else if (isHostFastForward())
                {
                    const std::string badge = "FF " + std::to_string(hostFastForwardSpeed()) + "x";
                    const int bw = MeasureText(badge.c_str(), 16);
                    DrawRectangle(scrW - bw - 32, 14, bw + 20, 28, Color{12, 26, 38, 215});
                    DrawRectangleLinesEx(Rectangle{static_cast<float>(scrW - bw - 32), 14.0f, static_cast<float>(bw + 20), 28.0f},
                                         1.5f, Color{90, 235, 215, 225});
                    DrawText(badge.c_str(), scrW - bw - 22, 20, 16, Color{165, 255, 235, 255});
                }
            }

            if (!statusToastText.empty() && std::chrono::steady_clock::now() < statusToastUntil)
            {
                const int tw = MeasureText(statusToastText.c_str(), 17);
                const Color borderCol = statusToastOk ? Color{70, 215, 230, 220} : Color{235, 110, 95, 230};
                const Color textCol = statusToastOk ? Color{205, 250, 255, 255} : Color{255, 205, 195, 255};
                DrawRectangle(14, 14, tw + 24, 34, Color{10, 24, 34, 220});
                DrawRectangleLinesEx(Rectangle{14.0f, 14.0f, static_cast<float>(tw + 24), 34.0f}, 1.5f, borderCol);
                DrawText(statusToastText.c_str(), 26, 22, 17, textCol);
            }
            if (useUiZoom)
            {
                EndMode2D();
            }

            if (m_debugUiInitialized && m_debugUiDrawCallback)
            {
                m_debugUiDrawCallback(*this, m_debugUiUserData);
            }
            if (!autotest.glShotPath.empty() && !autotestSavedGlShot &&
                curVsync >= autotest.glShotVsync &&
                (!autotest.glShotInterpOnly || (allowInterp && interpAlpha > 0.15f && interpAlpha < 0.85f)))
            {
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                rlDrawRenderBatchActive();
#endif
                Image glShot = LoadImageFromScreen();
                if (glShot.data != nullptr && glShot.width > 0 && glShot.height > 0)
                {
                    if (ExportImage(glShot, autotest.glShotPath.c_str()))
                    {
                        autotestSavedGlShot = true;
                        std::cerr << "[autotest] glShot=" << autotest.glShotPath
                                  << " size=" << glShot.width << "x" << glShot.height
                                  << " vsync=" << curVsync
                                  << " interpAlpha=" << std::fixed << std::setprecision(3) << interpAlpha
                                  << " guide=" << (framePresenter.hasGuideFlow() ? 1 : 0)
                                  << std::endl;
                    }
                    UnloadImage(glShot);
                }
                else if (glShot.data)
                {
                    UnloadImage(glShot);
                }
            }
            EndDrawing();
            const uint64_t postFrameVsync = m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u;
            recordPacingSample(postFrameVsync);

            if (WindowShouldClose())
            {
                RUNTIME_LOG("[run] window close requested, breaking out of loop");
                requestStop();
                break;
            }
        }
    }

    setHostPaused(false);
    setHostFastForward(false, 2);
    requestStop();
    ps2_stubs::stopPadRumble();
    ps2_stubs::setPadUiCapturesInput(false);
    spu2AudioStop.store(true, std::memory_order_release);
    if (spu2AudioThread.joinable())
    {
        spu2AudioThread.join();
    }
    if (gameThread.joinable())
    {
        gameThread.join();
    }
    if (m_eeScheduler)
    {
        m_eeScheduler->setSafePointCallback({});
    }

    {
        std::lock_guard<std::mutex> lock(s_vkBackendMutex);
        if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
        {
            s_activeVkBackend->flushPipelineCache();
        }
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    if (!headless)
    {
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        glInterop.cleanupObjects();
        {
            std::lock_guard<std::mutex> lock(s_vkBackendMutex);
            if (s_activeVkOwner == this && s_activeVkBackend != nullptr)
                s_activeVkBackend->releaseSharedGlResources();
        }
#endif
        saveSlotsUi.unloadTextures();
        framePresenter.shutdown();
        UnloadTexture(frameTex);
        CloseWindow();
    }
    if (IsAudioDeviceReady())
    {
        CloseAudioDevice();
    }

    m_frameUploadState.reset();
    std::vector<uint8_t>().swap(m_frameUploadState.scratch);
    RUNTIME_LOG("[run] exiting loop");
}
