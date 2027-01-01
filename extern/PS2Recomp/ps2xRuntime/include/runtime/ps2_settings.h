#pragma once

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace ps2_settings
{
    struct ResolutionPreset
    {
        int width = 0;
        int height = 0;
        bool native = false;
    };

    struct RuntimeSettings
    {
        std::string aspect = "4:3";
        std::string hudAspect = "4:3";
        int gsScale = 2;
        int msaa = 4;
        bool mipmaps = true;
        int aniso = 16;
        std::string filter = "sharp";
        int fps = 60;
        bool vsync = true;
        int vsyncHz = 60;
        bool fullscreen = false;
        std::string windowSize;
        std::string texturePack;
        std::string frameInterp = "off";
        int sharpness = 28;
        bool dither = true;
        float gamma = 1.00f;
        std::string postFx = "off";
        bool pauseUnfocused = false;
        int fastForwardSpeed = 2;
        int volume = 100;
        bool muted = false;
        bool muteUnfocused = false;
        bool rumble = true;
        bool mouseCamera = false;
        float mouseSensitivity = 1.0f;
        bool mouseInvertY = false;
        float deadzone = 0.12f;
        std::string controlPreset = "classic";
        std::map<std::string, std::string> controlBindings;
    };

    inline std::string trimAscii(std::string s)
    {
        auto notSpace = [](unsigned char c) { return !std::isspace(c); };
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
        s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
        return s;
    }

    inline std::string toLowerAscii(std::string s)
    {
        for (char &c : s)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return s;
    }

    inline bool parseBoolValue(const std::string &raw, bool defaultVal)
    {
        const std::string v = toLowerAscii(trimAscii(raw));
        if (v == "1" || v == "true" || v == "yes" || v == "on")
            return true;
        if (v == "0" || v == "false" || v == "no" || v == "off")
            return false;
        return defaultVal;
    }

    inline bool parseIntValue(const std::string &raw, int minVal, int maxVal, int &out)
    {
        const std::string s = trimAscii(raw);
        if (s.empty())
            return false;
        char *end = nullptr;
        errno = 0;
        const long v = std::strtol(s.c_str(), &end, 10);
        if (errno != 0 || end == s.c_str() || *end != '\0')
            return false;
        if (v < static_cast<long>(minVal) || v > static_cast<long>(maxVal))
            return false;
        out = static_cast<int>(v);
        return true;
    }

    inline bool parseFloatValue(const std::string &raw, float minVal, float maxVal, float &out)
    {
        const std::string s = trimAscii(raw);
        if (s.empty())
            return false;
        char *end = nullptr;
        errno = 0;
        const float v = std::strtof(s.c_str(), &end);
        if (errno != 0 || end == s.c_str() || *end != '\0' || !std::isfinite(v))
            return false;
        out = std::clamp(v, minVal, maxVal);
        return true;
    }

    inline bool parseResolutionString(const std::string &raw, int &outW, int &outH)
    {
        const std::string s = toLowerAscii(trimAscii(raw));
        size_t sepPos = s.find('x');
        if (sepPos == std::string::npos)
            sepPos = s.find(':');
        if (sepPos == std::string::npos || sepPos == 0u || sepPos + 1u >= s.size())
            return false;
        if (s.find('x', sepPos + 1u) != std::string::npos || s.find(':', sepPos + 1u) != std::string::npos)
            return false;
        int w = 0, h = 0;
        if (!parseIntValue(s.substr(0u, sepPos), 640, 7680, w) ||
            !parseIntValue(s.substr(sepPos + 1u), 480, 4320, h))
        {
            return false;
        }
        outW = w;
        outH = h;
        return true;
    }

    inline std::string formatResolutionString(int w, int h)
    {
        return std::to_string(w) + "x" + std::to_string(h);
    }

    inline bool isValidWindowSizeString(const std::string &raw)
    {
        int w = 0, h = 0;
        return parseResolutionString(raw, w, h);
    }

    inline const char *resolutionAspectTag(int w, int h) noexcept
    {
        if (w <= 0 || h <= 0)
            return "";
        const float aspect = static_cast<float>(w) / static_cast<float>(h);
        if (std::fabs(aspect - (4.0f / 3.0f)) < 0.04f)
            return "4:3";
        if (std::fabs(aspect - (16.0f / 10.0f)) < 0.04f)
            return "16:10";
        if (std::fabs(aspect - (16.0f / 9.0f)) < 0.04f)
            return "16:9";
        if (std::fabs(aspect - (21.0f / 9.0f)) < 0.08f || std::fabs(aspect - (3440.0f / 1440.0f)) < 0.08f)
            return "21:9";
        if (std::fabs(aspect - (32.0f / 9.0f)) < 0.10f)
            return "32:9";
        return "";
    }

    inline std::string formatResolutionLabel(int w, int h, bool isNative = false)
    {
        std::string label = formatResolutionString(w, h);
        const char *tag = resolutionAspectTag(w, h);
        if (tag[0] != '\0' && isNative)
            label += std::string(" (") + tag + " Native)";
        else if (tag[0] != '\0')
            label += std::string(" (") + tag + ")";
        else if (isNative)
            label += " (Native)";
        return label;
    }

    inline std::vector<ResolutionPreset> buildResolutionPresets(int monitorW, int monitorH)
    {
        static constexpr std::pair<int, int> kStandardPresets[] = {
            {800, 600},
            {1024, 768},
            {1280, 720},
            {1280, 800},
            {1280, 960},
            {1440, 1080},
            {1600, 900},
            {1680, 1050},
            {1720, 720},
            {1920, 1080},
            {1920, 1200},
            {1920, 1440},
            {2560, 1080},
            {2560, 1440},
            {2560, 1600},
            {3440, 1440},
            {3840, 2160},
        };

        const bool hasMonitor = (monitorW >= 640 && monitorW <= 7680 && monitorH >= 480 && monitorH <= 4320);
        std::vector<ResolutionPreset> out;
        out.reserve(std::size(kStandardPresets) + 1u);
        bool foundNative = false;
        for (const auto &[w, h] : kStandardPresets)
        {
            if (hasMonitor && (w > monitorW || h > monitorH))
                continue;
            const bool isNat = hasMonitor && (w == monitorW && h == monitorH);
            if (isNat)
                foundNative = true;
            out.push_back(ResolutionPreset{w, h, isNat});
        }
        if (hasMonitor && !foundNative)
        {
            out.push_back(ResolutionPreset{monitorW, monitorH, true});
        }
        std::sort(out.begin(), out.end(), [](const ResolutionPreset &a, const ResolutionPreset &b) {
            if (a.height != b.height)
                return a.height < b.height;
            return a.width < b.width;
        });
        return out;
    }

    inline std::filesystem::path settingsFilePath()
    {
        if (const char *overridePath = std::getenv("DOTHACK_SETTINGS_PATH"); overridePath && overridePath[0] != '\0')
        {
            return std::filesystem::path(overridePath);
        }
        if (const char *data = std::getenv("RECOMPLAUNCHER_DATA"); data && data[0] != '\0')
        {
            return std::filesystem::path(data) / "settings.ini";
        }
#if defined(_WIN32)
        if (const char *localAppData = std::getenv("LOCALAPPDATA"); localAppData && localAppData[0] != '\0')
        {
            return std::filesystem::path(localAppData) / "dothack-recomp" / "settings.ini";
        }
        return std::filesystem::path("settings.ini");
#else
        if (const char *xdg = std::getenv("XDG_CONFIG_HOME"); xdg && xdg[0] != '\0')
        {
            return std::filesystem::path(xdg) / "dothack-recomp" / "settings.ini";
        }
        if (const char *home = std::getenv("HOME"); home && home[0] != '\0')
        {
            return std::filesystem::path(home) / ".config" / "dothack-recomp" / "settings.ini";
        }
        return std::filesystem::path("settings.ini");
#endif
    }

    inline bool isSaveDisabledByEnv()
    {
        const char *headless = std::getenv("DOTHACK_HEADLESS");
        if (headless && headless[0] != '\0' && headless[0] != '0')
            return true;
        const char *noSave = std::getenv("DOTHACK_NO_SAVE_SETTINGS");
        if (noSave && noSave[0] != '\0' && noSave[0] != '0')
            return true;
        return false;
    }

    inline bool loadSettingsFile(const std::filesystem::path &path, RuntimeSettings &out)
    {
        std::ifstream in(path);
        if (!in.is_open())
            return false;

        std::string line;
        std::string section;
        while (std::getline(in, line))
        {
            const std::string trimmed = trimAscii(line);
            if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
                continue;
            if (trimmed[0] == '[')
            {
                const size_t close = trimmed.find(']');
                if (close != std::string::npos)
                    section = toLowerAscii(trimAscii(trimmed.substr(1u, close - 1u)));
                continue;
            }
            const size_t eq = trimmed.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = toLowerAscii(trimAscii(trimmed.substr(0u, eq)));
            const std::string val = trimAscii(trimmed.substr(eq + 1u));
            if (key.empty() || val.empty())
                continue;

            if (section == "controls")
            {
                out.controlBindings[key] = val;
                continue;
            }

            if (key == "aspect")
            {
                const std::string lo = toLowerAscii(val);
                if (lo == "4:3" || lo == "16:10" || lo == "16:9" || lo == "21:9" || lo == "auto")
                    out.aspect = lo;
            }
            else if (key == "hud_aspect")
            {
                const std::string lo = toLowerAscii(val);
                if (lo == "4:3" || lo == "stretch")
                    out.hudAspect = lo;
            }
            else if (key == "gs_scale")
            {
                int v = out.gsScale;
                if (parseIntValue(val, 1, 4, v))
                    out.gsScale = v;
            }
            else if (key == "msaa")
            {
                int v = out.msaa;
                if (parseIntValue(val, 1, 4, v) && (v == 1 || v == 2 || v == 4))
                    out.msaa = v;
            }
            else if (key == "mipmaps")
            {
                out.mipmaps = parseBoolValue(val, out.mipmaps);
            }
            else if (key == "aniso")
            {
                int v = out.aniso;
                if (parseIntValue(val, 1, 16, v) && (v == 1 || v == 2 || v == 4 || v == 8 || v == 16))
                    out.aniso = v;
            }
            else if (key == "filter")
            {
                const std::string lo = toLowerAscii(val);
                if (lo == "sharp" || lo == "bilinear" || lo == "nearest")
                    out.filter = lo;
            }
            else if (key == "fps")
            {
                int v = out.fps;
                if (parseIntValue(val, 0, 1000, v) && (v == 0 || v >= 15))
                    out.fps = v;
            }
            else if (key == "vsync")
            {
                out.vsync = parseBoolValue(val, out.vsync);
            }
            else if (key == "vsync_hz")
            {
                int v = out.vsyncHz;
                if (parseIntValue(val, 30, 120, v))
                    out.vsyncHz = v;
            }
            else if (key == "fullscreen")
            {
                out.fullscreen = parseBoolValue(val, out.fullscreen);
            }
            else if (key == "window_size")
            {
                int w = 0, h = 0;
                if (parseResolutionString(val, w, h))
                    out.windowSize = formatResolutionString(w, h);
            }
            else if (key == "texture_pack")
            {
                out.texturePack = val;
            }
            else if (key == "frame_interp")
            {
                const std::string lo = toLowerAscii(val);
                if (lo == "off" || lo == "60" || lo == "auto")
                    out.frameInterp = lo;
                else if (lo == "0" || lo == "false")
                    out.frameInterp = "off";
                else if (lo == "1" || lo == "true" || lo == "on")
                    out.frameInterp = "60";
            }
            else if (key == "sharpness")
            {
                int v = out.sharpness;
                if (parseIntValue(val, 0, 100, v))
                    out.sharpness = v;
            }
            else if (key == "dither")
            {
                out.dither = parseBoolValue(val, out.dither);
            }
            else if (key == "gamma")
            {
                float v = out.gamma;
                if (parseFloatValue(val, 0.80f, 1.30f, v))
                    out.gamma = v;
            }
            else if (key == "post_fx")
            {
                const std::string lo = toLowerAscii(val);
                if (lo == "off" || lo == "crt" || lo == "vibrant")
                    out.postFx = lo;
            }
            else if (key == "pause_unfocused")
            {
                out.pauseUnfocused = parseBoolValue(val, out.pauseUnfocused);
            }
            else if (key == "fast_forward_speed")
            {
                int v = out.fastForwardSpeed;
                if (parseIntValue(val, 2, 3, v) && (v == 2 || v == 3))
                    out.fastForwardSpeed = v;
            }
            else if (key == "volume")
            {
                int v = out.volume;
                if (parseIntValue(val, 0, 100, v))
                    out.volume = v;
            }
            else if (key == "muted")
            {
                out.muted = parseBoolValue(val, out.muted);
            }
            else if (key == "mute_unfocused")
            {
                out.muteUnfocused = parseBoolValue(val, out.muteUnfocused);
            }
            else if (key == "rumble")
            {
                out.rumble = parseBoolValue(val, out.rumble);
            }
            else if (key == "mouse_camera")
            {
                out.mouseCamera = parseBoolValue(val, out.mouseCamera);
            }
            else if (key == "mouse_sensitivity")
            {
                float v = out.mouseSensitivity;
                if (parseFloatValue(val, 0.1f, 5.0f, v))
                    out.mouseSensitivity = v;
            }
            else if (key == "mouse_invert_y")
            {
                out.mouseInvertY = parseBoolValue(val, out.mouseInvertY);
            }
            else if (key == "deadzone")
            {
                float v = out.deadzone;
                if (parseFloatValue(val, 0.0f, 0.50f, v))
                    out.deadzone = v;
            }
            else if (key == "control_preset")
            {
                const std::string lo = toLowerAscii(val);
                if (lo == "classic" || lo == "kbm")
                    out.controlPreset = lo;
            }
        }
        return true;
    }

    inline bool saveSettingsFile(const std::filesystem::path &path, const RuntimeSettings &s)
    {
        std::error_code ec;
        if (path.has_parent_path())
        {
            std::filesystem::create_directories(path.parent_path(), ec);
            if (ec)
                return false;
        }

        const int validAniso = (s.aniso == 1 || s.aniso == 2 || s.aniso == 4 || s.aniso == 8 || s.aniso == 16) ? s.aniso : 16;
        const std::string validPreset = (s.controlPreset == "kbm") ? "kbm" : "classic";
        const std::string frameInterpLo = toLowerAscii(trimAscii(s.frameInterp));
        const std::string validFrameInterp =
            (frameInterpLo == "60" || frameInterpLo == "auto") ? frameInterpLo : "off";
        const std::string postFxLo = toLowerAscii(trimAscii(s.postFx));
        const std::string validPostFx =
            (postFxLo == "crt" || postFxLo == "vibrant") ? postFxLo : "off";
        const float validGamma = std::isfinite(s.gamma) ? std::clamp(s.gamma, 0.80f, 1.30f) : 1.00f;
        const int validFastForward = (s.fastForwardSpeed == 3) ? 3 : 2;

        const std::filesystem::path tmpPath = path.string() + ".tmp";
        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
                return false;
            out << "# dothack-recomp persistent settings (CLI flags override these values)\n"
                << "[display]\n"
                << "aspect=" << s.aspect << "\n"
                << "hud_aspect=" << s.hudAspect << "\n"
                << "gs_scale=" << std::clamp(s.gsScale, 1, 4) << "\n"
                << "msaa=" << ((s.msaa == 1 || s.msaa == 2 || s.msaa == 4) ? s.msaa : 4) << "\n"
                << "mipmaps=" << (s.mipmaps ? "1" : "0") << "\n"
                << "aniso=" << validAniso << "\n"
                << "filter=" << s.filter << "\n"
                << "frame_interp=" << validFrameInterp << "\n"
                << "sharpness=" << std::clamp(s.sharpness, 0, 100) << "\n"
                << "dither=" << (s.dither ? "1" : "0") << "\n"
                << "gamma=" << std::fixed << std::setprecision(2) << validGamma << "\n"
                << "post_fx=" << validPostFx << "\n"
                << "pause_unfocused=" << (s.pauseUnfocused ? "1" : "0") << "\n"
                << "fast_forward_speed=" << validFastForward << "\n"
                << "fps=" << ((s.fps == 0 || (s.fps >= 15 && s.fps <= 1000)) ? s.fps : 60) << "\n"
                << "vsync=" << (s.vsync ? "1" : "0") << "\n"
                << "vsync_hz=" << std::clamp(s.vsyncHz, 30, 120) << "\n"
                << "fullscreen=" << (s.fullscreen ? "1" : "0") << "\n";
            if (!s.windowSize.empty() && isValidWindowSizeString(s.windowSize))
            {
                out << "window_size=" << s.windowSize << "\n";
            }
            if (!s.texturePack.empty())
            {
                out << "texture_pack=" << s.texturePack << "\n";
            }
            out << "\n[audio]\n"
                << "volume=" << std::clamp(s.volume, 0, 100) << "\n"
                << "muted=" << (s.muted ? "1" : "0") << "\n"
                << "mute_unfocused=" << (s.muteUnfocused ? "1" : "0") << "\n";
            out << "\n[input]\n"
                << "control_preset=" << validPreset << "\n"
                << "rumble=" << (s.rumble ? "1" : "0") << "\n"
                << "mouse_camera=" << (s.mouseCamera ? "1" : "0") << "\n"
                << "mouse_sensitivity=" << std::fixed << std::setprecision(2) << std::clamp(s.mouseSensitivity, 0.1f, 5.0f) << "\n"
                << "mouse_invert_y=" << (s.mouseInvertY ? "1" : "0") << "\n"
                << "deadzone=" << std::fixed << std::setprecision(2) << std::clamp(s.deadzone, 0.0f, 0.50f) << "\n";
            if (!s.controlBindings.empty())
            {
                out << "\n[controls]\n";
                for (const auto &[k, v] : s.controlBindings)
                {
                    if (!k.empty() && !v.empty())
                        out << k << "=" << v << "\n";
                }
            }
            out.flush();
            if (!out.good())
                return false;
        }

        std::filesystem::rename(tmpPath, path, ec);
        if (ec)
        {
            std::error_code rmEc;
            std::filesystem::remove(path, rmEc);
            ec.clear();
            std::filesystem::rename(tmpPath, path, ec);
            if (ec)
            {
                std::filesystem::remove(tmpPath, rmEc);
                return false;
            }
        }
        return true;
    }

    inline void setEnvIfUnset(const char *name, const std::string &value)
    {
        if (!name || value.empty())
            return;
        const char *existing = std::getenv(name);
        if (existing && existing[0] != '\0')
            return;
#if defined(_WIN32)
        _putenv_s(name, value.c_str());
#else
        setenv(name, value.c_str(), 0);
#endif
    }

    inline bool applySettingsFileToEnvIfUnset(const std::filesystem::path &path)
    {
        RuntimeSettings s{};
        if (!loadSettingsFile(path, s))
            return false;

        setEnvIfUnset("DOTHACK_ASPECT", s.aspect);
        setEnvIfUnset("DOTHACK_HUD_ASPECT", s.hudAspect);
        setEnvIfUnset("DOTHACK_GS_SCALE", std::to_string(s.gsScale));
        setEnvIfUnset("DOTHACK_GS_MSAA", std::to_string(s.msaa));
        setEnvIfUnset("DOTHACK_VK_MIPMAPS", s.mipmaps ? "1" : "0");
        setEnvIfUnset("DOTHACK_VK_ANISO", std::to_string(s.aniso));
        setEnvIfUnset("DOTHACK_DISPLAY_FILTER", s.filter);
        setEnvIfUnset("DOTHACK_FRAME_INTERP", s.frameInterp);
        setEnvIfUnset("DOTHACK_SHARPNESS", std::to_string(std::clamp(s.sharpness, 0, 100)));
        setEnvIfUnset("DOTHACK_DITHER", s.dither ? "1" : "0");
        {
            std::ostringstream oss;
            const float validGamma = std::isfinite(s.gamma) ? std::clamp(s.gamma, 0.80f, 1.30f) : 1.00f;
            oss << std::fixed << std::setprecision(2) << validGamma;
            setEnvIfUnset("DOTHACK_GAMMA", oss.str());
        }
        setEnvIfUnset("DOTHACK_POST_FX", s.postFx);
        setEnvIfUnset("DOTHACK_PAUSE_UNFOCUSED", s.pauseUnfocused ? "1" : "0");
        setEnvIfUnset("DOTHACK_FAST_FORWARD_SPEED", std::to_string((s.fastForwardSpeed == 3) ? 3 : 2));
        setEnvIfUnset("DOTHACK_MAX_FPS", std::to_string(s.fps));
        setEnvIfUnset("DOTHACK_VSYNC", s.vsync ? "1" : "0");
        setEnvIfUnset("DOTHACK_VSYNC_HZ", std::to_string(s.vsyncHz));
        setEnvIfUnset("DOTHACK_FULLSCREEN", s.fullscreen ? "1" : "0");
        if (!s.windowSize.empty())
            setEnvIfUnset("DOTHACK_WINDOW_SIZE", s.windowSize);
        if (!s.texturePack.empty())
            setEnvIfUnset("DOTHACK_TEXTURE_PACK", s.texturePack);
        setEnvIfUnset("DOTHACK_VOLUME", std::to_string(std::clamp(s.volume, 0, 100)));
        setEnvIfUnset("DOTHACK_MUTE", s.muted ? "1" : "0");
        setEnvIfUnset("DOTHACK_MUTE_UNFOCUSED", s.muteUnfocused ? "1" : "0");
        setEnvIfUnset("DOTHACK_CONTROL_PRESET", s.controlPreset);
        setEnvIfUnset("DOTHACK_RUMBLE", s.rumble ? "1" : "0");
        setEnvIfUnset("DOTHACK_MOUSE_CAMERA", s.mouseCamera ? "1" : "0");
        {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2) << s.mouseSensitivity;
            setEnvIfUnset("DOTHACK_MOUSE_SENSITIVITY", oss.str());
        }
        setEnvIfUnset("DOTHACK_MOUSE_INVERT_Y", s.mouseInvertY ? "1" : "0");
        {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2) << s.deadzone;
            setEnvIfUnset("DOTHACK_DEADZONE", oss.str());
        }
        return true;
    }
}
