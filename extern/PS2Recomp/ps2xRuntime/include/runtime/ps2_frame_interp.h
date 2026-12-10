#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string_view>

namespace ps2_present
{
    enum class FrameInterpMode : int
    {
        Off = 0,
        Fixed60 = 1, // "60": 16.67 ms phase-locked alternating 0.5 / 1.0 cadence
        Auto = 2,    // "auto": 0.5 / 1.0 on 60 Hz, smooth t in (0, 1) on 90/120/144 Hz VRR
    };

    enum class DisplayFilterMode : int
    {
        Sharp = 0,
        Bilinear = 1,
        Nearest = 2,
    };

    enum class PostFxMode : int
    {
        Off = 0,
        Crt = 1,
        Vibrant = 2,
    };

    struct PresentRect
    {
        float x = 0.0f;
        float y = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
    };

    struct PresentOptions
    {
        DisplayFilterMode filterMode = DisplayFilterMode::Sharp;
        int sharpness = 28;       // 0..100 -> CAS weight 0.00..0.50 (28 -> 0.14)
        bool dither = true;       // Interleaved Gradient Noise dithering
        float gamma = 1.00f;      // 0.80..1.30
        PostFxMode postFx = PostFxMode::Off;
        float interpAlpha = 1.0f; // <= 0.001 or >= 0.999 bypasses optical flow completely
        bool allowInterp = false; // Gate: true only when frame interpolation is active for 3D gameplay
    };

    struct InterpCadenceParams
    {
        FrameInterpMode mode = FrameInterpMode::Off;
        bool is3dGameplay = false;
        bool hasValidHistory = false;
        double guestCadenceFps = 30.0;         // Automatically bypassed when >= 45.0 or < 10.0
        double elapsedSinceGuestFrameMs = 0.0; // Host ms elapsed since latest unique guest frame arrived
        double hostRefreshHz = 60.0;           // Host display / pacing target Hz (60, 90, 120, 144...)
        int hostSubframeIndex = 0;             // 0 on tick new guest frame arrives, 1, 2, ...
    };

    inline FrameInterpMode parseFrameInterpMode(std::string_view raw) noexcept
    {
        char buf[32]{};
        size_t len = 0u;
        for (char c : raw)
        {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (!std::isspace(uc))
            {
                if (len + 1u >= sizeof(buf))
                    return FrameInterpMode::Off;
                buf[len++] = static_cast<char>(std::tolower(uc));
            }
        }
        const std::string_view lo(buf, len);
        if (lo == "auto")
            return FrameInterpMode::Auto;
        if (lo == "60" || lo == "on" || lo == "1" || lo == "true")
            return FrameInterpMode::Fixed60;
        return FrameInterpMode::Off;
    }

    inline const char *frameInterpModeConfigValue(FrameInterpMode mode) noexcept
    {
        switch (mode)
        {
        case FrameInterpMode::Fixed60:
            return "60";
        case FrameInterpMode::Auto:
            return "auto";
        case FrameInterpMode::Off:
        default:
            return "off";
        }
    }

    inline const char *frameInterpModeLabel(FrameInterpMode mode) noexcept
    {
        switch (mode)
        {
        case FrameInterpMode::Fixed60:
            return "60 FPS (3D)";
        case FrameInterpMode::Auto:
            return "Auto (VRR)";
        case FrameInterpMode::Off:
        default:
            return "Off";
        }
    }

    inline PostFxMode parsePostFxMode(std::string_view raw) noexcept
    {
        char buf[32]{};
        size_t len = 0u;
        for (char c : raw)
        {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (!std::isspace(uc))
            {
                if (len + 1u >= sizeof(buf))
                    return PostFxMode::Off;
                buf[len++] = static_cast<char>(std::tolower(uc));
            }
        }
        const std::string_view lo(buf, len);
        if (lo == "crt" || lo == "scanlines")
            return PostFxMode::Crt;
        if (lo == "vibrant")
            return PostFxMode::Vibrant;
        return PostFxMode::Off;
    }

    inline const char *postFxModeConfigValue(PostFxMode mode) noexcept
    {
        switch (mode)
        {
        case PostFxMode::Crt:
            return "crt";
        case PostFxMode::Vibrant:
            return "vibrant";
        case PostFxMode::Off:
        default:
            return "off";
        }
    }

    inline const char *postFxModeLabel(PostFxMode mode) noexcept
    {
        switch (mode)
        {
        case PostFxMode::Crt:
            return "Subtle CRT";
        case PostFxMode::Vibrant:
            return "Vibrant";
        case PostFxMode::Off:
        default:
            return "Off";
        }
    }

    inline float sharpnessToCasWeight(int sharpness) noexcept
    {
        return static_cast<float>(std::clamp(sharpness, 0, 100)) * 0.005f;
    }

    // Computes optical-flow base grid dimensions capped at <= 960x540 (1/2 source, aspect-preserving).
    inline void computeFlowGridSize(int srcW, int srcH, int &outW, int &outH) noexcept
    {
        constexpr int kMaxFlowW = 960;
        constexpr int kMaxFlowH = 540;
        constexpr int kMinFlowDim = 16;

        const int safeSrcW = std::max(kMinFlowDim, srcW);
        const int safeSrcH = std::max(kMinFlowDim, srcH);

        int baseW = std::max(kMinFlowDim, (safeSrcW + 1) / 2);
        int baseH = std::max(kMinFlowDim, (safeSrcH + 1) / 2);
        if (baseW > kMaxFlowW || baseH > kMaxFlowH)
        {
            const double scaleX = static_cast<double>(kMaxFlowW) / static_cast<double>(baseW);
            const double scaleY = static_cast<double>(kMaxFlowH) / static_cast<double>(baseH);
            const double s = std::min(scaleX, scaleY);
            baseW = std::clamp(static_cast<int>(std::lround(static_cast<double>(baseW) * s)), kMinFlowDim, kMaxFlowW);
            baseH = std::clamp(static_cast<int>(std::lround(static_cast<double>(baseH) * s)), kMinFlowDim, kMaxFlowH);
        }
        outW = baseW;
        outH = baseH;
    }

    // Pure-C++ phase-locked interpolation cadence helper (unit-testable without OpenGL):
    // - Returns 1.0f (crisp current frame, zero flow blend) whenever mode == Off, !is3dGameplay,
    //   !hasValidHistory, or guestCadenceFps >= 45.0 (or < 10.0).
    // - Fixed60 (and Auto at <= 75 Hz): 16.67 ms phase-locked alternating 0.5f / 1.0f cadence.
    // - Auto on > 75 Hz VRR displays (90/120/144 Hz): smooth t in (0, 1) advancing cleanly to 1.0f.
    inline float computePhaseLockedInterpAlpha(const InterpCadenceParams &params) noexcept
    {
        if (params.mode == FrameInterpMode::Off ||
            !params.is3dGameplay ||
            !params.hasValidHistory ||
            !std::isfinite(params.guestCadenceFps) ||
            params.guestCadenceFps < 10.0 ||
            params.guestCadenceFps >= 45.0)
        {
            return 1.0f;
        }

        const double guestPeriodMs = 1000.0 / params.guestCadenceFps;
        const double elapsedMs =
            (std::isfinite(params.elapsedSinceGuestFrameMs) && params.elapsedSinceGuestFrameMs > 0.0)
                ? params.elapsedSinceGuestFrameMs
                : 0.0;
        const double effHostHz =
            (std::isfinite(params.hostRefreshHz) && params.hostRefreshHz >= 30.0)
                ? params.hostRefreshHz
                : 60.0;

        if (params.mode == FrameInterpMode::Fixed60 || effHostHz <= 75.0)
        {
            if (effHostHz <= 75.0)
            {
                // Phase-locked 60 Hz cadence: subframe 0 -> 0.5f, subframe >= 1 -> 1.0f.
                // Also guard against elapsedMs already crossing the midpoint if caller did not advance subframe.
                if (params.hostSubframeIndex >= 1 || elapsedMs >= 0.5 * guestPeriodMs * 0.85)
                    return 1.0f;
                return 0.5f;
            }

            // Fixed60 on a >75 Hz display: emit midpoint for the first half of the guest interval,
            // then exact current frame for the second half (clean 60 Hz effective cadence).
            return (elapsedMs < 0.5 * guestPeriodMs) ? 0.5f : 1.0f;
        }

        // Auto mode on 90 / 120 / 144+ Hz / VRR displays:
        // Advance uniformly from (hostPeriod / guestPeriod) on subframe 0 up to 1.0f without duplicating prev frame.
        const double hostPeriodMs = 1000.0 / effHostHz;
        const double rawT = (elapsedMs + hostPeriodMs) / guestPeriodMs;
        if (rawT >= 0.95)
            return 1.0f;
        return static_cast<float>(std::clamp(rawT, 0.05, 0.95));
    }

    inline float computePhaseLockedInterpAlpha(FrameInterpMode mode,
                                               bool is3dGameplay,
                                               bool hasValidHistory,
                                               double guestCadenceFps,
                                               double elapsedSinceGuestFrameMs,
                                               double hostRefreshHz,
                                               int hostSubframeIndex) noexcept
    {
        InterpCadenceParams params{};
        params.mode = mode;
        params.is3dGameplay = is3dGameplay;
        params.hasValidHistory = hasValidHistory;
        params.guestCadenceFps = guestCadenceFps;
        params.elapsedSinceGuestFrameMs = elapsedSinceGuestFrameMs;
        params.hostRefreshHz = hostRefreshHz;
        params.hostSubframeIndex = hostSubframeIndex;
        return computePhaseLockedInterpAlpha(params);
    }

    class FrameInterpPresenter
    {
    public:
        FrameInterpPresenter();
        ~FrameInterpPresenter();

        FrameInterpPresenter(const FrameInterpPresenter &) = delete;
        FrameInterpPresenter &operator=(const FrameInterpPresenter &) = delete;
        FrameInterpPresenter(FrameInterpPresenter &&) noexcept;
        FrameInterpPresenter &operator=(FrameInterpPresenter &&) noexcept;

        // Loads the final GLSL 3.3 presentation shader and resolves OpenGL 3.3 function pointers.
        // Allocates ZERO optical-flow FBOs or history textures until updateFlow / captureHistoryFrame is called.
        bool init();

        // Frees all GPU resources (presentation shader, flow FBOs, history snapshot).
        void shutdown();

        bool isReady() const noexcept;
        bool isFlowSupported() const noexcept;
        bool isFlowAllocated() const noexcept;
        bool hasValidFlow() const noexcept;
        bool hasGuideFlow() const noexcept;
        int flowWidth() const noexcept;
        int flowHeight() const noexcept;

        // Frees optical-flow FBOs and GPU history texture immediately (e.g., when switching Frame Interp to Off),
        // keeping the lightweight final presentation shader ready.
        void releaseFlowResources();

        // Invalidates current motion vectors / history without releasing allocated buffers
        // (e.g., on overlay change, pause, or resolution change).
        void invalidateFlow() noexcept;
        void invalidateHistory() noexcept;

        // Optional GPU-side history frame snapshot (lazily allocates a GL_RGBA8 texture + FBO, zero CPU readback).
        // Samples srcTexId via fragment shader (compatible with Vulkan-GL shared images in SHADER_READ_ONLY layout).
        bool captureHistoryFrame(uint32_t srcTexId, int srcW, int srcH);
        uint32_t historyTextureId() const noexcept;
        bool hasValidHistory(int srcW, int srcH) const noexcept;

        // 3-pass GLSL 3.3 GPU optical flow estimation (called ONCE per new 30 Hz 3D gameplay frame).
        // Lazily allocates <= 960x540 4-level luma+gradient pyramids, ping-pong RG16F flow buffers,
        // filtered RGBA16F mvFiltered, and 16x16 R16F mipmapped sceneCutTex (zero CPU readback).
        // Optional prevGuideTexId / currGuideTexId (RGBA8: R=depth, G=2D-HUD, B=hasDepth) enable
        // depth-guided bilateral filtering, depth-aware occlusion confidence, and hardware 2D-HUD lock.
        // Passing 0u for either guide texture falls back cleanly to pure RGB optical flow.
        // Saves and restores OpenGL viewport, FBO, texture units, shader program, VAO, and blend/test state cleanly.
        bool updateFlow(uint32_t prevTexId,
                        uint32_t currTexId,
                        int srcW,
                        int srcH,
                        uint32_t prevGuideTexId = 0u,
                        uint32_t currGuideTexId = 0u);

        // Presents currTexId (and optional motion-compensated blend with prevTexId) using the unified
        // GLSL 3.3 presentation shader (sharp-bilinear / 4-tap RGSS downscale, motion-compensated blend with
        // scene-cut & static-HUD lock & disocclusion protection, destination-pitch CAS, Post-FX, Gamma, IGN dither).
        // When interpAlpha <= 0.001 || interpAlpha >= 0.999 (or !allowInterp / !hasValidFlow()),
        // executes with zero optical-flow overhead.
        // Returns true if drawn via custom presentation shader, false if fallen back to plain DrawTexturePro.
        bool presentFrame(uint32_t currTexId,
                          int currW,
                          int currH,
                          uint32_t prevTexId,
                          const PresentRect &srcRect,
                          const PresentRect &dstRect,
                          const PresentOptions &options);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
