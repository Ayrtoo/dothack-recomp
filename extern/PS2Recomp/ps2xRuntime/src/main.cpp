#include "ps2_runtime.h"
#include "runtime/ps2_settings.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(void *hModule, wchar_t *lpFilename, unsigned long nSize);
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    void setEnvFlag(const char *name, const char *value)
    {
#if defined(_WIN32)
        _putenv_s(name, value ? value : "");
#else
        setenv(name, value ? value : "", 1);
#endif
    }

    bool isBootLogEnabled()
    {
#if PS2_RUNTIME_LOGS || AGRESSIVE_LOGS
        return true;
#else
        auto envOn = [](const char *name) -> bool
        {
            const char *v = std::getenv(name);
            return v && v[0] != '\0' && v[0] != '0';
        };
        return envOn("DOTHACK_PROFILE") || envOn("DOTHACK_VERBOSE_LOGS");
#endif
    }

    std::string toLowerAscii(const char *s)
    {
        std::string out;
        if (!s)
            return out;
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p != '\0'; ++p)
        {
            out.push_back(static_cast<char>(std::tolower(*p)));
        }
        return out;
    }

    bool parseStrictInt(const char *str, int minVal, int maxVal, int &out)
    {
        if (!str || str[0] == '\0' || str[0] == '+')
            return false;
        if (minVal >= 0 && str[0] == '-')
            return false;
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(str); *p != '\0'; ++p)
        {
            if (std::isspace(*p))
                return false;
        }
        char *end = nullptr;
        errno = 0;
        const long val = std::strtol(str, &end, 10);
        if (errno != 0 || end == str || *end != '\0')
            return false;
        if (val < static_cast<long>(minVal) || val > static_cast<long>(maxVal))
            return false;
        out = static_cast<int>(val);
        return true;
    }

    bool parseCliOptions(int argc, char *argv[], std::string &positionalElf, bool &showHelp)
    {
        showHelp = false;
        positionalElf.clear();
        auto startsWith = [](const std::string &s, const char *prefix)
        {
            const size_t n = std::char_traits<char>::length(prefix);
            return s.size() >= n && s.compare(0, n, prefix) == 0;
        };

        auto handleFpsValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int parsed = 0;
            if (!parseStrictInt(val, 0, 1000, parsed) || (parsed != 0 && parsed < 15))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 0 or 15..1000)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_MAX_FPS", val);
            return true;
        };

        auto handleFilterValue = [&](const char *val, const std::string &flagName) -> bool
        {
            const std::string mode = toLowerAscii(val);
            if (mode != "sharp" && mode != "bilinear" && mode != "nearest")
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected sharp, bilinear, or nearest)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_DISPLAY_FILTER", mode.c_str());
            return true;
        };

        auto handleVsyncHzValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int parsed = 0;
            if (!parseStrictInt(val, 30, 120, parsed))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 30..120)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_VSYNC_HZ", val);
            return true;
        };

        auto handleGsValue = [&](const char *val, const std::string &flagName) -> bool
        {
            const std::string mode = toLowerAscii(val);
            if (mode != "auto" && mode != "vulkan" && mode != "cpu")
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected auto, vulkan, or cpu)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_GS_BACKEND", mode.c_str());
            return true;
        };

        auto handleGsScaleValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int parsed = 0;
            if (!parseStrictInt(val, 1, 4, parsed))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 1..4)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_GS_SCALE", val);
            return true;
        };

        auto handleMsaaValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int parsed = 0;
            if (!parseStrictInt(val, 1, 4, parsed) || (parsed != 1 && parsed != 2 && parsed != 4))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 1, 2, or 4)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_GS_MSAA", val);
            return true;
        };

        auto handleAnisoValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int parsed = 0;
            if (!parseStrictInt(val, 1, 16, parsed) ||
                (parsed != 1 && parsed != 2 && parsed != 4 && parsed != 8 && parsed != 16))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 1, 2, 4, 8, or 16)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_VK_ANISO", val);
            return true;
        };

        auto handleVolumeValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int parsed = 0;
            if (!parseStrictInt(val, 0, 100, parsed))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 0..100)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_VOLUME", val);
            return true;
        };

        auto handleControlPresetValue = [&](const char *val, const std::string &flagName) -> bool
        {
            const std::string mode = toLowerAscii(val);
            if (mode != "classic" && mode != "kbm")
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected classic or kbm)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_CONTROL_PRESET", mode.c_str());
            return true;
        };

        auto handleAspectValue = [&](const char *val, const std::string &flagName) -> bool
        {
            const std::string mode = toLowerAscii(val);
            if (mode != "4:3" && mode != "16:10" && mode != "16:9" && mode != "21:9" && mode != "auto")
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 4:3, 16:10, 16:9, 21:9, or auto)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_ASPECT", mode.c_str());
            return true;
        };

        auto handleWindowSizeValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int w = 0, h = 0;
            if (!val || !ps2_settings::parseResolutionString(val, w, h))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected WxH with width 640..7680 and height 480..4320, e.g. 3440x1440 or 1920x1080)" << std::endl;
                return false;
            }
            const std::string normalized = ps2_settings::formatResolutionString(w, h);
            setEnvFlag("DOTHACK_WINDOW_SIZE", normalized.c_str());
            return true;
        };

        auto handleHudAspectValue = [&](const char *val, const std::string &flagName) -> bool
        {
            const std::string mode = toLowerAscii(val);
            if (mode != "4:3" && mode != "stretch")
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 4:3 or stretch)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_HUD_ASPECT", mode.c_str());
            return true;
        };

        auto handleFrameInterpValue = [&](const char *val, const std::string &flagName) -> bool
        {
            const std::string mode = toLowerAscii(val);
            if (mode == "off" || mode == "0" || mode == "false")
            {
                setEnvFlag("DOTHACK_FRAME_INTERP", "off");
                return true;
            }
            if (mode == "60" || mode == "on" || mode == "1" || mode == "true")
            {
                setEnvFlag("DOTHACK_FRAME_INTERP", "60");
                return true;
            }
            if (mode == "auto")
            {
                setEnvFlag("DOTHACK_FRAME_INTERP", "auto");
                return true;
            }
            std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                      << "' (expected off, 60, on, or auto)" << std::endl;
            return false;
        };

        auto handleSharpnessValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int parsed = 0;
            if (!parseStrictInt(val, 0, 100, parsed))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 0..100)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_SHARPNESS", val);
            return true;
        };

        auto handlePostFxValue = [&](const char *val, const std::string &flagName) -> bool
        {
            const std::string mode = toLowerAscii(val);
            if (mode != "off" && mode != "crt" && mode != "vibrant")
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected off, crt, or vibrant)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_POST_FX", mode.c_str());
            return true;
        };

        auto handleFastForwardSpeedValue = [&](const char *val, const std::string &flagName) -> bool
        {
            int parsed = 0;
            if (!parseStrictInt(val, 2, 3, parsed) || (parsed != 2 && parsed != 3))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected 2 or 3)" << std::endl;
                return false;
            }
            setEnvFlag("DOTHACK_FAST_FORWARD_SPEED", val);
            return true;
        };

        auto handleStrictFloatRange = [&](const char *val, float minVal, float maxVal, const char *envName, const std::string &flagName) -> bool
        {
            float parsed = 0.0f;
            if (!val || val[0] == '\0' || !ps2_settings::parseFloatValue(val, minVal, maxVal, parsed))
            {
                std::cerr << "[cli] Invalid value for " << flagName << ": '" << (val ? val : "")
                          << "' (expected " << minVal << ".." << maxVal << ")" << std::endl;
                return false;
            }
            // Reject out-of-range values strictly on CLI instead of silently clamping.
            char *end = nullptr;
            const float raw = std::strtof(val, &end);
            if (raw < minVal - 1e-6f || raw > maxVal + 1e-6f)
            {
                std::cerr << "[cli] Out-of-range value for " << flagName << ": '" << val
                          << "' (expected " << minVal << ".." << maxVal << ")" << std::endl;
                return false;
            }
            setEnvFlag(envName, val);
            return true;
        };

        for (int i = 1; i < argc; ++i)
        {
            if (!argv[i])
                continue;
            if (argv[i][0] == '\0')
            {
                std::cerr << "[cli] Empty argument is not a valid option or ELF path" << std::endl;
                return false;
            }
            const std::string arg = argv[i];
            if (arg == "--help" || arg == "-h")
            {
                showHelp = true;
                return true;
            }
            if (arg == "--fps" || arg == "--max-fps")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for " << arg << " (expected 0 or 15..1000)" << std::endl;
                    return false;
                }
                if (!handleFpsValue(argv[++i], arg))
                    return false;
                continue;
            }
            if (startsWith(arg, "--fps="))
            {
                if (!handleFpsValue(arg.c_str() + 6, "--fps"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--max-fps="))
            {
                if (!handleFpsValue(arg.c_str() + 10, "--max-fps"))
                    return false;
                continue;
            }
            if (arg == "--vsync")
            {
                setEnvFlag("DOTHACK_VSYNC", "1");
                continue;
            }
            if (arg == "--no-vsync")
            {
                setEnvFlag("DOTHACK_VSYNC", "0");
                continue;
            }
            if (arg == "--filter")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --filter (expected sharp, bilinear, or nearest)" << std::endl;
                    return false;
                }
                if (!handleFilterValue(argv[++i], "--filter"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--filter="))
            {
                if (!handleFilterValue(arg.c_str() + 9, "--filter"))
                    return false;
                continue;
            }
            if (arg == "--msaa")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --msaa (expected 1, 2, or 4)" << std::endl;
                    return false;
                }
                if (!handleMsaaValue(argv[++i], "--msaa"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--msaa="))
            {
                if (!handleMsaaValue(arg.c_str() + 7, "--msaa"))
                    return false;
                continue;
            }
            if (arg == "--aspect")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --aspect (expected 4:3, 16:10, 16:9, 21:9, or auto)" << std::endl;
                    return false;
                }
                if (!handleAspectValue(argv[++i], "--aspect"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--aspect="))
            {
                if (!handleAspectValue(arg.c_str() + 9, "--aspect"))
                    return false;
                continue;
            }
            if (arg == "--window-size" || arg == "--resolution" || arg == "--res")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for " << arg << " (expected WxH, e.g. 3440x1440 or 1920x1080)" << std::endl;
                    return false;
                }
                if (!handleWindowSizeValue(argv[++i], arg))
                    return false;
                continue;
            }
            if (startsWith(arg, "--window-size="))
            {
                if (!handleWindowSizeValue(arg.c_str() + 14, "--window-size"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--resolution="))
            {
                if (!handleWindowSizeValue(arg.c_str() + 13, "--resolution"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--res="))
            {
                if (!handleWindowSizeValue(arg.c_str() + 6, "--res"))
                    return false;
                continue;
            }
            if (arg == "--fullscreen")
            {
                setEnvFlag("DOTHACK_FULLSCREEN", "1");
                continue;
            }
            if (arg == "--no-fullscreen")
            {
                setEnvFlag("DOTHACK_FULLSCREEN", "0");
                continue;
            }
            if (arg == "--vsync-hz")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --vsync-hz (expected 30..120)" << std::endl;
                    return false;
                }
                if (!handleVsyncHzValue(argv[++i], "--vsync-hz"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--vsync-hz="))
            {
                if (!handleVsyncHzValue(arg.c_str() + 11, "--vsync-hz"))
                    return false;
                continue;
            }
            if (arg == "--gs")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --gs (expected auto, vulkan, or cpu)" << std::endl;
                    return false;
                }
                if (!handleGsValue(argv[++i], "--gs"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--gs="))
            {
                if (!handleGsValue(arg.c_str() + 5, "--gs"))
                    return false;
                continue;
            }
            if (arg == "--gs-scale")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --gs-scale (expected 1..4)" << std::endl;
                    return false;
                }
                if (!handleGsScaleValue(argv[++i], "--gs-scale"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--gs-scale="))
            {
                if (!handleGsScaleValue(arg.c_str() + 11, "--gs-scale"))
                    return false;
                continue;
            }
            if (arg == "--turbo")
            {
                setEnvFlag("DOTHACK_TURBO", "1");
                continue;
            }
            if (arg == "--hud-aspect")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --hud-aspect (expected 4:3 or stretch)" << std::endl;
                    return false;
                }
                if (!handleHudAspectValue(argv[++i], "--hud-aspect"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--hud-aspect="))
            {
                if (!handleHudAspectValue(arg.c_str() + 13, "--hud-aspect"))
                    return false;
                continue;
            }
            if (arg == "--frame-interp")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --frame-interp (expected off, 60, on, or auto)" << std::endl;
                    return false;
                }
                if (!handleFrameInterpValue(argv[++i], "--frame-interp"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--frame-interp="))
            {
                if (!handleFrameInterpValue(arg.c_str() + 15, "--frame-interp"))
                    return false;
                continue;
            }
            if (arg == "--sharpness")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --sharpness (expected 0..100)" << std::endl;
                    return false;
                }
                if (!handleSharpnessValue(argv[++i], "--sharpness"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--sharpness="))
            {
                if (!handleSharpnessValue(arg.c_str() + 12, "--sharpness"))
                    return false;
                continue;
            }
            if (arg == "--dither")
            {
                setEnvFlag("DOTHACK_DITHER", "1");
                continue;
            }
            if (arg == "--no-dither")
            {
                setEnvFlag("DOTHACK_DITHER", "0");
                continue;
            }
            if (arg == "--gamma")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --gamma (expected 0.80..1.30)" << std::endl;
                    return false;
                }
                if (!handleStrictFloatRange(argv[++i], 0.80f, 1.30f, "DOTHACK_GAMMA", "--gamma"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--gamma="))
            {
                if (!handleStrictFloatRange(arg.c_str() + 8, 0.80f, 1.30f, "DOTHACK_GAMMA", "--gamma"))
                    return false;
                continue;
            }
            if (arg == "--post-fx")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --post-fx (expected off, crt, or vibrant)" << std::endl;
                    return false;
                }
                if (!handlePostFxValue(argv[++i], "--post-fx"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--post-fx="))
            {
                if (!handlePostFxValue(arg.c_str() + 10, "--post-fx"))
                    return false;
                continue;
            }
            if (arg == "--pause-unfocused")
            {
                setEnvFlag("DOTHACK_PAUSE_UNFOCUSED", "1");
                continue;
            }
            if (arg == "--no-pause-unfocused")
            {
                setEnvFlag("DOTHACK_PAUSE_UNFOCUSED", "0");
                continue;
            }
            if (arg == "--fast-forward-speed")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --fast-forward-speed (expected 2 or 3)" << std::endl;
                    return false;
                }
                if (!handleFastForwardSpeedValue(argv[++i], "--fast-forward-speed"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--fast-forward-speed="))
            {
                if (!handleFastForwardSpeedValue(arg.c_str() + 21, "--fast-forward-speed"))
                    return false;
                continue;
            }
            if (arg == "--mipmaps")
            {
                setEnvFlag("DOTHACK_VK_MIPMAPS", "1");
                continue;
            }
            if (arg == "--no-mipmaps")
            {
                setEnvFlag("DOTHACK_VK_MIPMAPS", "0");
                continue;
            }
            if (arg == "--aniso")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --aniso (expected 1, 2, 4, 8, or 16)" << std::endl;
                    return false;
                }
                if (!handleAnisoValue(argv[++i], "--aniso"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--aniso="))
            {
                if (!handleAnisoValue(arg.c_str() + 8, "--aniso"))
                    return false;
                continue;
            }
            if (arg == "--texture-pack")
            {
                if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '\0')
                {
                    std::cerr << "[cli] Missing directory path for --texture-pack" << std::endl;
                    return false;
                }
                setEnvFlag("DOTHACK_TEXTURE_PACK", argv[++i]);
                continue;
            }
            if (startsWith(arg, "--texture-pack="))
            {
                const char *val = arg.c_str() + 15;
                if (val[0] == '\0')
                {
                    std::cerr << "[cli] Empty directory path for --texture-pack=" << std::endl;
                    return false;
                }
                setEnvFlag("DOTHACK_TEXTURE_PACK", val);
                continue;
            }
            if (arg == "--dump-textures")
            {
                if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '\0')
                {
                    std::cerr << "[cli] Missing directory path for --dump-textures" << std::endl;
                    return false;
                }
                setEnvFlag("DOTHACK_DUMP_TEXTURES", argv[++i]);
                continue;
            }
            if (startsWith(arg, "--dump-textures="))
            {
                const char *val = arg.c_str() + 16;
                if (val[0] == '\0')
                {
                    std::cerr << "[cli] Empty directory path for --dump-textures=" << std::endl;
                    return false;
                }
                setEnvFlag("DOTHACK_DUMP_TEXTURES", val);
                continue;
            }
            if (arg == "--volume")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --volume (expected 0..100)" << std::endl;
                    return false;
                }
                if (!handleVolumeValue(argv[++i], "--volume"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--volume="))
            {
                if (!handleVolumeValue(arg.c_str() + 9, "--volume"))
                    return false;
                continue;
            }
            if (arg == "--mute")
            {
                setEnvFlag("DOTHACK_MUTE", "1");
                continue;
            }
            if (arg == "--no-mute")
            {
                setEnvFlag("DOTHACK_MUTE", "0");
                continue;
            }
            if (arg == "--mute-unfocused")
            {
                setEnvFlag("DOTHACK_MUTE_UNFOCUSED", "1");
                continue;
            }
            if (arg == "--no-mute-unfocused")
            {
                setEnvFlag("DOTHACK_MUTE_UNFOCUSED", "0");
                continue;
            }
            if (arg == "--control-preset")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --control-preset (expected classic or kbm)" << std::endl;
                    return false;
                }
                if (!handleControlPresetValue(argv[++i], "--control-preset"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--control-preset="))
            {
                if (!handleControlPresetValue(arg.c_str() + 17, "--control-preset"))
                    return false;
                continue;
            }
            if (arg == "--rumble")
            {
                setEnvFlag("DOTHACK_RUMBLE", "1");
                continue;
            }
            if (arg == "--no-rumble")
            {
                setEnvFlag("DOTHACK_RUMBLE", "0");
                continue;
            }
            if (arg == "--mouse-camera")
            {
                setEnvFlag("DOTHACK_MOUSE_CAMERA", "1");
                continue;
            }
            if (arg == "--no-mouse-camera")
            {
                setEnvFlag("DOTHACK_MOUSE_CAMERA", "0");
                continue;
            }
            if (arg == "--mouse-sensitivity")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --mouse-sensitivity (expected 0.1..5.0)" << std::endl;
                    return false;
                }
                if (!handleStrictFloatRange(argv[++i], 0.1f, 5.0f, "DOTHACK_MOUSE_SENSITIVITY", "--mouse-sensitivity"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--mouse-sensitivity="))
            {
                if (!handleStrictFloatRange(arg.c_str() + 20, 0.1f, 5.0f, "DOTHACK_MOUSE_SENSITIVITY", "--mouse-sensitivity"))
                    return false;
                continue;
            }
            if (arg == "--mouse-invert-y")
            {
                setEnvFlag("DOTHACK_MOUSE_INVERT_Y", "1");
                continue;
            }
            if (arg == "--no-mouse-invert-y")
            {
                setEnvFlag("DOTHACK_MOUSE_INVERT_Y", "0");
                continue;
            }
            if (arg == "--deadzone")
            {
                if (i + 1 >= argc)
                {
                    std::cerr << "[cli] Missing value for --deadzone (expected 0.0..0.5)" << std::endl;
                    return false;
                }
                if (!handleStrictFloatRange(argv[++i], 0.0f, 0.50f, "DOTHACK_DEADZONE", "--deadzone"))
                    return false;
                continue;
            }
            if (startsWith(arg, "--deadzone="))
            {
                if (!handleStrictFloatRange(arg.c_str() + 11, 0.0f, 0.50f, "DOTHACK_DEADZONE", "--deadzone"))
                    return false;
                continue;
            }
            if (arg == "--no-save-settings")
            {
                setEnvFlag("DOTHACK_NO_SAVE_SETTINGS", "1");
                continue;
            }
            if (arg == "--debug-ui")
            {
                setEnvFlag("PS2X_DEBUG_UI", "1");
                continue;
            }
            if (arg == "--mc0")
            {
                if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '\0')
                {
                    std::cerr << "[cli] Missing directory path for --mc0" << std::endl;
                    return false;
                }
                setEnvFlag("DOTHACK_MC0_DIR", argv[++i]);
                continue;
            }
            if (startsWith(arg, "--mc0="))
            {
                const char *val = arg.c_str() + 6;
                if (val[0] == '\0')
                {
                    std::cerr << "[cli] Empty directory path for --mc0=" << std::endl;
                    return false;
                }
                setEnvFlag("DOTHACK_MC0_DIR", val);
                continue;
            }
            if (arg == "--iso")
            {
                if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '\0')
                {
                    std::cerr << "[cli] Missing file path for --iso" << std::endl;
                    return false;
                }
                setEnvFlag("DOTHACK_ISO_PATH", argv[++i]);
                continue;
            }
            if (startsWith(arg, "--iso="))
            {
                const char *val = arg.c_str() + 6;
                if (val[0] == '\0')
                {
                    std::cerr << "[cli] Empty file path for --iso=" << std::endl;
                    return false;
                }
                setEnvFlag("DOTHACK_ISO_PATH", val);
                continue;
            }
            if (arg[0] == '-')
            {
                std::cerr << "[cli] Unknown option: " << arg << std::endl;
                return false;
            }
            if (!positionalElf.empty())
            {
                std::cerr << "[cli] Unexpected extra positional argument: " << arg << std::endl;
                return false;
            }
            positionalElf = arg;
        }
        return true;
    }

    void printCliHelp(std::ostream &os)
    {
#if defined(PS2X_APP_BINARY_NAME)
        constexpr const char *kAppBinaryName = PS2X_APP_BINARY_NAME;
#else
        constexpr const char *kAppBinaryName = "dothack-infection-recomp";
#endif
        os << "Usage: " << kAppBinaryName << " [options] [elf_path]\n"
           << "Runtime display & timing options:\n"
           << "  -h, --help                Show this help message and exit\n"
           << "  --fps <N>                 Host display FPS cap (0=uncapped or 15..1000; default: 60)\n"
           << "  --max-fps <N>             Alias for --fps\n"
           << "  --vsync / --no-vsync      Hint GPU VSync during windowed presentation\n"
           << "  --filter <mode>           Display scaling filter: sharp (default), bilinear, or nearest\n"
           << "  --frame-interp <mode>     3D GPU motion-compensated frame interpolation: off (default), 60 (or on), auto\n"
           << "  --sharpness <0..100>      CAS sharpening strength percentage (default: 28)\n"
           << "  --dither / --no-dither    Enable/disable interleaved gradient noise deband dithering (default: on)\n"
           << "  --gamma <0.80..1.30>      Display gamma curve adjustment (default: 1.00)\n"
           << "  --post-fx <mode>          Post-processing preset: off (default), crt, or vibrant\n"
           << "  --pause-unfocused         Pause emulation when game window loses focus (--no-pause-unfocused)\n"
           << "  --fast-forward-speed <2|3> Fast-forward multiplier for F4 / ` hold (default: 2)\n"
           << "  --gs <backend>            GS rasterizer: auto (default, prefers Vulkan), vulkan, or cpu\n"
           << "  --gs-scale <1..4>         Vulkan internal resolution scale (1x..4x, default 2x; scales X for widescreen)\n"
           << "  --msaa <1|2|4>            Vulkan hardware MSAA samples (default: 4 when supported by GPU)\n"
           << "  --mipmaps / --no-mipmaps  Auto-generated GPU mipmaps + trilinear filtering for 3D textures (default: on)\n"
           << "  --aniso <1|2|4|8|16>      Hardware anisotropic filtering for 3D textures (default: 16 when supported)\n"
           << "  --texture-pack <dir>      Load upscaled HD PNG texture overrides (<16hex>[_WxH].png) from directory\n"
           << "  --dump-textures <dir>     Dump unique decoded PS2 textures as PNGs (<16hex>_WxH.png) to directory\n"
           << "  --aspect <mode>           Display aspect ratio: 4:3 (default), 16:10, 16:9, 21:9 (3440x1440), or auto\n"
           << "  --hud-aspect <4:3|stretch> 2D HUD/portraits/menus aspect in widescreen (default: 4:3)\n"
           << "  --resolution <WxH>        Window/output resolution, e.g. 1920x1080, 2560x1440, or 3440x1440\n"
           << "  --window-size <WxH>       Alias for --resolution (--res also accepted)\n"
           << "  --fullscreen              Start in native borderless fullscreen (--no-fullscreen to override)\n"
           << "  --vsync-hz <N>            Guest VBlank rate in Hz (30..120; 50=PAL native, 60=default smooth)\n"
           << "  --turbo                   Run guest execution unthrottled\n"
           << "Audio options:\n"
           << "  --volume <0..100>         Master audio volume percentage (default: 100)\n"
           << "  --mute / --no-mute        Start muted or unmuted (toggle live with F3)\n"
           << "  --mute-unfocused          Automatically mute audio when game window loses focus (--no-mute-unfocused)\n"
           << "Input & persistence options:\n"
           << "  --control-preset <mode>   Keyboard+mouse layout: classic (default) or kbm (LMB=Attack, Wheel=L1/R1, Tab=Map)\n"
           << "  --rumble / --no-rumble    Enable/disable XInput gamepad vibration (default: on)\n"
           << "  --deadzone <0.0..0.5>     Gamepad radial analog stick deadzone (default: 0.12)\n"
           << "  --mouse-camera            Start with captured mouse-look camera (RMB hold always orbits)\n"
           << "  --mouse-sensitivity <F>   Mouse-look sensitivity multiplier (0.1..5.0; default: 1.0)\n"
           << "  --mouse-invert-y          Invert vertical mouse-look axis (--no-mouse-invert-y to override)\n"
           << "  --no-save-settings        Do not write interactive changes to settings.ini\n"
           << "  --debug-ui                Enable the ImGui Runtime Debugger overlay (F1 toggles)\n"
           << "  --mc0 <dir>               Virtual Memory Card 0 directory for shared IMOQ saves\n"
           << "  --iso <path>              Explicit PS2 disc ISO image path for CD/DVD streaming\n"
           << "Hotkeys in window: F1 Quick Save, Shift+F1 Quick Load, Ctrl+1..5 Select Save Slot,\n"
           << "                   F2 Settings Menu (Display, Audio & FX, Controls + Remapper),\n"
           << "                   F3 Mute Audio, F4 Toggle Fast-Forward (or hold `), Ctrl+F4 Frame Interp,\n"
           << "                   F5 Mouse Camera (or hold RMB), F6 MSAA (1x/2x/4x),\n"
           << "                   F7 Aspect (4:3/16:10/16:9/21:9/Auto), F8 GPU Scale (1x..4x),\n"
           << "                   F9 FPS Cap, F10 Filter (Sharp/Bilinear/Nearest), F11/Alt+Enter Fullscreen,\n"
           << "                   F12 Save Screenshot (PNG)\n"
           << "Settings file: " << ps2_settings::settingsFilePath().string() << " (CLI flags always override)\n";
    }

    std::filesystem::path resolveExecutableDirectory(const char *argv0)
    {
#if defined(_WIN32)
        wchar_t modulePath[4096]{};
        const unsigned long len = GetModuleFileNameW(nullptr, modulePath, static_cast<unsigned long>(std::size(modulePath)));
        if (len > 0 && len < std::size(modulePath))
        {
            return std::filesystem::path(modulePath).parent_path();
        }
#elif defined(__linux__)
        std::error_code ec;
        const std::filesystem::path selfExe = std::filesystem::read_symlink("/proc/self/exe", ec);
        if (!ec && !selfExe.empty())
        {
            return selfExe.parent_path();
        }
#endif
        if (argv0 && argv0[0] != '\0')
        {
            std::error_code ec;
            const std::filesystem::path p = std::filesystem::weakly_canonical(argv0, ec);
            if (!ec && p.has_parent_path())
            {
                return p.parent_path();
            }
        }
        return std::filesystem::current_path();
    }

    std::filesystem::path getExecutablePath(const std::string &positionalElf, const char *argv0)
    {
        if (!positionalElf.empty())
        {
            if (isBootLogEnabled())
            {
                std::cout << "Using argv boot path" << std::endl;
            }
            return std::filesystem::path(positionalElf);
        }
        if (isBootLogEnabled())
        {
            std::cout << "Using default boot file" << std::endl;
        }
        const std::filesystem::path exeDir = resolveExecutableDirectory(argv0);
        const std::filesystem::path cwd = std::filesystem::current_path();
#if defined(PS2X_DEFAULT_BOOT_ELF)
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (!configuredPath.empty())
        {
            const std::filesystem::path elfFile = configuredPath.filename();
            std::error_code ec;
            if (configuredPath.is_absolute())
            {
                if (std::filesystem::is_regular_file(configuredPath, ec) && !ec)
                {
                    return configuredPath;
                }
                if (!elfFile.empty())
                {
                    const std::filesystem::path flatExeCandidate = (exeDir / elfFile).lexically_normal();
                    if (std::filesystem::is_regular_file(flatExeCandidate, ec) && !ec)
                    {
                        return flatExeCandidate;
                    }
                    const std::filesystem::path gameDirName = configuredPath.parent_path().filename();
                    if (!gameDirName.empty())
                    {
                        const std::filesystem::path relCandidates[] = {
                            (exeDir / "game" / gameDirName / elfFile).lexically_normal(),
                            (cwd / "game" / gameDirName / elfFile).lexically_normal(),
                        };
                        for (const auto &cand : relCandidates)
                        {
                            if (std::filesystem::is_regular_file(cand, ec) && !ec)
                            {
                                return cand;
                            }
                        }
                    }
                }
                return configuredPath;
            }
            else
            {
                const std::filesystem::path cwdCandidate = (cwd / configuredPath).lexically_normal();
                if (std::filesystem::is_regular_file(cwdCandidate, ec) && !ec)
                {
                    return cwdCandidate;
                }
                const std::filesystem::path exeCandidate = (exeDir / configuredPath).lexically_normal();
                if (std::filesystem::is_regular_file(exeCandidate, ec) && !ec)
                {
                    return exeCandidate;
                }
                if (!elfFile.empty())
                {
                    const std::filesystem::path flatExeCandidate = (exeDir / elfFile).lexically_normal();
                    if (std::filesystem::is_regular_file(flatExeCandidate, ec) && !ec)
                    {
                        return flatExeCandidate;
                    }
                }
                std::filesystem::path ancestor = exeDir.parent_path();
                for (int depth = 0; depth < 6 && !ancestor.empty(); ++depth)
                {
                    const std::filesystem::path ancestorCandidate = (ancestor / configuredPath).lexically_normal();
                    if (std::filesystem::is_regular_file(ancestorCandidate, ec) && !ec)
                    {
                        return ancestorCandidate;
                    }
                    const std::filesystem::path nextParent = ancestor.parent_path();
                    if (nextParent == ancestor)
                    {
                        break;
                    }
                    ancestor = nextParent;
                }
                return (cwd / configuredPath).lexically_normal();
            }
        }
#endif
        const std::filesystem::path packagedCandidates[] = {
            exeDir / "HACK.01E",
            exeDir / "game" / "infection-pal" / "HACK.01E",
            cwd / "game" / "infection-pal" / "HACK.01E",
        };
        for (const auto &candidate : packagedCandidates)
        {
            std::error_code ec;
            if (!candidate.empty() && std::filesystem::is_regular_file(candidate, ec) && !ec)
            {
                return candidate.lexically_normal();
            }
        }
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
    }
}

int main(int argc, char *argv[])
{
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    setupTerminateLogger();

    try
    {
        const char *headlessEnv = std::getenv("DOTHACK_HEADLESS");
        const bool isHeadlessEnv = headlessEnv && headlessEnv[0] != '\0' && headlessEnv[0] != '0';
        const char *explicitSettingsPath = std::getenv("DOTHACK_SETTINGS_PATH");
        const bool hasExplicitSettingsPath = explicitSettingsPath && explicitSettingsPath[0] != '\0';
        if (!isHeadlessEnv || hasExplicitSettingsPath)
        {
            ps2_settings::applySettingsFileToEnvIfUnset(ps2_settings::settingsFilePath());
        }

        std::string positionalElf;
        bool showHelp = false;
        if (!parseCliOptions(argc, argv, positionalElf, showHelp))
        {
            printCliHelp(std::cerr);
            std::cout.flush();
            std::cerr.flush();
            std::_Exit(1);
        }
        if (showHelp)
        {
            printCliHelp(std::cout);
            std::cout.flush();
            std::cerr.flush();
            std::_Exit(0);
        }
        std::filesystem::path pathObj = getExecutablePath(positionalElf, argc > 0 ? argv[0] : nullptr);

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // Opt-in via --debug-ui or PS2X_DEBUG_UI=1 so normal gameplay launches cleanly without
        // the ImGui Runtime Debugger covering the viewport or blocking F1/F4-F10 player hotkeys.
        PS2DebugPanel debugPanel;
        const char *debugUiEnv = std::getenv("PS2X_DEBUG_UI");
        const bool enableDebugUi = (debugUiEnv != nullptr && debugUiEnv[0] != '\0' && debugUiEnv[0] != '0');
        if (enableDebugUi)
        {
            runtime.setDebugUiCallbacks(
                [](PS2Runtime &rt, void *userData)
                {
                    (void)rt;
                    static_cast<PS2DebugPanel *>(userData)->initialize();
                },
                [](PS2Runtime &rt, void *userData)
                {
                    static_cast<PS2DebugPanel *>(userData)->draw(rt);
                },
                [](PS2Runtime &rt, void *userData)
                {
                    (void)rt;
                    static_cast<PS2DebugPanel *>(userData)->shutdown();
                },
                &debugPanel);
        }
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
