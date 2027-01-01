#include "runtime/gs/gs_vulkan_backend.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <unordered_set>

namespace ps2x_png
{
    bool loadPngRgba8(const char *path, uint32_t &outW, uint32_t &outH, std::vector<uint8_t> &outRgba);
    bool savePngRgba8(const char *path, uint32_t w, uint32_t h, const uint8_t *rgba);
}

uint64_t GSVulkanBackend::computeTextureContentHash(uint32_t w, uint32_t h, const uint32_t *rgba) noexcept
{
    uint64_t hval = 14695981039346656037ull;
    auto mix64 = [&](uint64_t v) noexcept
    {
        hval ^= v;
        hval *= 1099511628211ull;
    };
    mix64((static_cast<uint64_t>(w) << 32u) | static_cast<uint64_t>(h));
    if (rgba && w > 0u && h > 0u)
    {
        const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);
        size_t i = 0u;
        for (; i + 1u < count; i += 2u)
        {
            const uint64_t pair = static_cast<uint64_t>(rgba[i]) | (static_cast<uint64_t>(rgba[i + 1u]) << 32u);
            mix64(pair);
        }
        if (i < count)
            mix64(static_cast<uint64_t>(rgba[i]));
    }
    // SplitMix64 avalanche finalizer for uniform distribution across hex filenames
    hval ^= (hval >> 30u);
    hval *= 0xBF58476D1CE4E5B9ull;
    hval ^= (hval >> 27u);
    hval *= 0x94D049BB133111EBull;
    hval ^= (hval >> 31u);
    return hval;
}

std::atomic<uint64_t> g_profVkSubmitUs{0};
std::atomic<uint64_t> g_profVkSubmitCalls{0};
std::atomic<uint64_t> g_profVkBeginTxUs{0};
std::atomic<uint64_t> g_profVkBeginTxCalls{0};
std::atomic<uint64_t> g_profVkUploadImgUs{0};
std::atomic<uint64_t> g_profVkUploadImgCalls{0};
std::atomic<uint64_t> g_profVkFlushSyncUs{0};
std::atomic<uint64_t> g_profVkFlushSyncCalls{0};
std::atomic<uint64_t> g_profVkRecordDrawsUs{0};
std::atomic<uint64_t> g_profVkRecordDrawsCalls{0};
std::atomic<uint64_t> g_profVkReadbackUs{0};
std::atomic<uint64_t> g_profVkReadbackCalls{0};
std::atomic<uint64_t> g_profVkTexUpUs{0};
std::atomic<uint64_t> g_profVkTexCreateUs{0};
std::atomic<uint64_t> g_profVkTexCreateCalls{0};
std::atomic<uint64_t> g_profVkSnapUs{0};
std::atomic<uint64_t> g_profVkSnapCalls{0};
std::atomic<uint64_t> g_profVkWaitFenceUs{0};
std::atomic<uint64_t> g_profVkWaitFenceCalls{0};

namespace
{
    bool isVkProfEnabled()
    {
        static const bool s_enabled = []() noexcept {
            const char *v = std::getenv("DOTHACK_PROFILE");
            return v && v[0] != '\0' && v[0] != '0';
        }();
        return s_enabled;
    }

    struct VkScopedProf
    {
        std::atomic<uint64_t> *us;
        std::atomic<uint64_t> *calls;
        std::chrono::steady_clock::time_point t0;
        bool on;
        VkScopedProf(std::atomic<uint64_t> &u, std::atomic<uint64_t> &c)
            : us(&u), calls(&c), t0(isVkProfEnabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}), on(isVkProfEnabled())
        {
        }
        VkScopedProf(std::atomic<uint64_t> &u)
            : us(&u), calls(nullptr), t0(isVkProfEnabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}), on(isVkProfEnabled())
        {
        }
        ~VkScopedProf()
        {
            if (on)
            {
                const uint64_t dt = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                us->fetch_add(dt, std::memory_order_relaxed);
                if (calls)
                    calls->fetch_add(1u, std::memory_order_relaxed);
            }
        }
    };
} // namespace

#if defined(PS2X_HAS_VULKAN) && PS2X_HAS_VULKAN

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#endif

#define VOLK_IMPLEMENTATION
#include <volk.h>

#include "gs_vulkan_shaders.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_memory.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif
#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <list>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
    constexpr uint32_t kDefaultHostW = 640u;
    constexpr uint32_t kDefaultHostH = 448u;
    constexpr uint32_t kMaxHostW = 640u;
    constexpr uint32_t kMaxHostH = 512u;
    constexpr uint32_t kMaxScale = 4u;
    constexpr uint32_t kMaxScaleX = 8u;
    constexpr uint32_t kMaxRenderTargetW = 1024u;
    constexpr uint32_t kMaxRenderTargetH = 512u;
    constexpr float kNativeDisplayAspect = 4.0f / 3.0f;

    constexpr size_t kTexCacheCapacity = 2048u;
    constexpr size_t kTexPoolMaxImages = 512u;
    constexpr size_t kInFlightSlots = 3u;
    constexpr uint32_t kMaxDescriptorsPerSlot = 16384u;
    constexpr uint32_t kMaxDepthDescriptorsPerSlot = 256u;
    constexpr uint32_t kMaxPersistentTexDescSets = static_cast<uint32_t>(kTexCacheCapacity) * 4u;
    constexpr VkDeviceSize kVtxSlotBytes = 16ull * 1024ull * 1024ull;
    constexpr VkDeviceSize kDefaultStageSlotBytes = 48ull * 1024ull * 1024ull;
    constexpr VkDeviceSize kFallbackStageSlotBytes = 16ull * 1024ull * 1024ull;
    constexpr VkDeviceSize kSafeReadbackBytes = 42ull * 1024ull * 1024ull; // up to 640*8 x 512*4 x 4 + margin

    constexpr uint8_t kGuideDraw3dDepth = 0x1u;
    constexpr uint8_t kGuideDrawFullClear = 0x2u;
    constexpr uint8_t kGuideDrawDepthClear = 0x4u;
    constexpr uint8_t kGuideDraw2dHudCandidate = 0x8u;

    struct alignas(4) DepthBlitPushConstants
    {
        float srcOffX = 0.0f;
        float srcOffY = 0.0f;
        float srcScaleX = 1.0f;
        float srcScaleY = 1.0f;
        float maxSrcX = 0.0f;
        float maxSrcY = 0.0f;
        float dstOffX = 0.0f;
        float dstOffY = 0.0f;
    };
    static_assert(sizeof(DepthBlitPushConstants) == 32u, "DepthBlitPushConstants layout mismatch");

    struct AppPipeCacheHeader
    {
        uint32_t magic = 0x5043564Bu; // 'KVCP'
        uint32_t version = 1u;
        uint32_t vendorID = 0u;
        uint32_t deviceID = 0u;
        uint32_t driverVersion = 0u;
        uint32_t shaderSig = 0u;
        uint8_t pipelineCacheUUID[VK_UUID_SIZE]{};
    };

    uint32_t computeShaderSignature() noexcept
    {
        auto mixWords = [](uint32_t h, const uint32_t *words, size_t count) noexcept -> uint32_t {
            h ^= static_cast<uint32_t>(count) * 0x9E3779B1u;
            for (size_t i = 0u; i < count; ++i)
            {
                h ^= words[i];
                h = (h << 13u) | (h >> 19u);
                h = h * 5u + 0xE6546B64u;
            }
            return h;
        };
        uint32_t sig = 0x243F6A88u;
        sig = mixWords(sig, kGsVertSpv, sizeof(kGsVertSpv) / sizeof(uint32_t));
        sig = mixWords(sig, kGsFragSpv, sizeof(kGsFragSpv) / sizeof(uint32_t));
        sig = mixWords(sig, kDepthBlitVertSpv, sizeof(kDepthBlitVertSpv) / sizeof(uint32_t));
        sig = mixWords(sig, kDepthBlitFragSpv, sizeof(kDepthBlitFragSpv) / sizeof(uint32_t));
        sig = mixWords(sig, kFlowGuideDepth1xFragSpv, sizeof(kFlowGuideDepth1xFragSpv) / sizeof(uint32_t));
        sig = mixWords(sig, kFlowGuideDepthMsFragSpv, sizeof(kFlowGuideDepthMsFragSpv) / sizeof(uint32_t));
        sig = mixWords(sig, kFlowGuideHudFragSpv, sizeof(kFlowGuideHudFragSpv) / sizeof(uint32_t));
        return sig;
    }

    bool isPipelineCacheDisabledByEnv() noexcept
    {
        const char *v = std::getenv("DOTHACK_VK_NO_PIPELINE_CACHE");
        return v && v[0] != '\0' && v[0] != '0';
    }

    bool isGlInteropDisabledByEnv() noexcept
    {
        const char *v = std::getenv("DOTHACK_VK_NO_GL_INTEROP");
        return v && v[0] != '\0' && v[0] != '0';
    }

    bool parseHexHashPrefix16(const std::string &stem, uint64_t &outHash) noexcept
    {
        if (stem.size() < 16u)
            return false;
        if (stem.size() > 16u && stem[16u] != '_' && stem[16u] != '-' && stem[16u] != '.')
            return false;
        uint64_t val = 0u;
        for (size_t i = 0u; i < 16u; ++i)
        {
            const char c = stem[i];
            uint64_t nibble = 0u;
            if (c >= '0' && c <= '9')
                nibble = static_cast<uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                nibble = static_cast<uint64_t>(10 + (c - 'a'));
            else if (c >= 'A' && c <= 'F')
                nibble = static_cast<uint64_t>(10 + (c - 'A'));
            else
                return false;
            val = (val << 4u) | nibble;
        }
        outHash = val;
        return true;
    }

    std::string formatHash16Hex(uint64_t h)
    {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
        return std::string(buf);
    }

    bool defaultMipmapsEnabled() noexcept
    {
        const char *v = std::getenv("DOTHACK_VK_MIPMAPS");
        if (v && v[0] == '0' && v[1] == '\0')
            return false;
        return true;
    }

    uint32_t clampRequestedAniso(uint32_t level) noexcept
    {
        if (level <= 1u)
            return 1u;
        if (level < 4u)
            return 2u;
        if (level < 8u)
            return 4u;
        if (level < 16u)
            return 8u;
        return 16u;
    }

    uint32_t defaultRequestedAniso() noexcept
    {
        const char *v = std::getenv("DOTHACK_VK_ANISO");
        if (!v || v[0] == '\0')
            return 16u;
        if ((v[0] == '0' && v[1] == '\0') ||
            ((v[0] == 'o' || v[0] == 'O') && (v[1] == 'f' || v[1] == 'F')))
            return 1u;
        char *end = nullptr;
        const long parsed = std::strtol(v, &end, 10);
        if (end == v || parsed <= 1)
            return 1u;
        return clampRequestedAniso(static_cast<uint32_t>(parsed));
    }

    uint32_t computeMaxAnisoLevel(bool hasAniso, float gpuMaxAniso) noexcept
    {
        if (!hasAniso || !std::isfinite(gpuMaxAniso) || gpuMaxAniso < 2.0f)
            return 1u;
        if (gpuMaxAniso >= 16.0f)
            return 16u;
        if (gpuMaxAniso >= 8.0f)
            return 8u;
        if (gpuMaxAniso >= 4.0f)
            return 4u;
        return 2u;
    }

    uint32_t computeMipLevels(uint32_t w, uint32_t h) noexcept
    {
        uint32_t levels = 1u;
        uint32_t dim = std::max(w, h);
        while (dim > 1u)
        {
            dim >>= 1u;
            ++levels;
        }
        return levels;
    }

    uint64_t packTexPoolKey(uint32_t w, uint32_t h, uint32_t mipLevels) noexcept
    {
        return (static_cast<uint64_t>(w) << 32u) |
               (static_cast<uint64_t>(h) << 8u) |
               static_cast<uint64_t>(mipLevels & 0xFFu);
    }

    struct FastTexContentHash
    {
        uint64_t lo = 0u;
        uint64_t hi = 0u;
        uint8_t minAlpha = 0u;
        uint8_t maxAlpha = 0u;
    };

    // Fast 4-way unrolled 128-bit content hash + min/max-alpha scan over decoded RGBA32 pixels.
    // Used strictly for Vulkan texture-cache deduplication across dynamic VRAM re-streams;
    // HD texture packs & dumps continue to use GSVulkanBackend::computeTextureContentHash verbatim.
    FastTexContentHash computeFastTexContentHashAndMaxAlpha(uint32_t w, uint32_t h, const uint32_t *rgba) noexcept
    {
        FastTexContentHash out{};
        const uint64_t dimTag = (static_cast<uint64_t>(w) << 32u) | static_cast<uint64_t>(h);
        uint64_t h0 = 0x9E3779B97F4A7C15ull ^ dimTag;
        uint64_t h1 = 0xBF58476D1CE4E5B9ull ^ (dimTag * 0x94D049BB133111EBull);
        uint64_t h2 = 0x94D049BB133111EBull + dimTag;
        uint64_t h3 = 0xD6E8FEB86659FD93ull ^ (dimTag >> 17u);
        uint32_t minA = 255u;
        uint32_t maxA = 0u;

        auto mixLane = [](uint64_t acc, uint64_t word, uint64_t mul) noexcept -> uint64_t {
            acc = (acc ^ word) * mul;
            return (acc << 27u) | (acc >> 37u);
        };

        if (rgba && w > 0u && h > 0u)
        {
            const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);
            size_t i = 0u;
            constexpr uint64_t kMul0 = 0x9E3779B185EBCA87ull;
            constexpr uint64_t kMul1 = 0xC2B2AE3D27D4EB4Full;
            constexpr uint64_t kMul2 = 0x165667B19E3779F9ull;
            constexpr uint64_t kMul3 = 0x85EBCA77C2B2AE63ull;
            for (; i + 7u < count; i += 8u)
            {
                const uint32_t p0 = rgba[i + 0u];
                const uint32_t p1 = rgba[i + 1u];
                const uint32_t p2 = rgba[i + 2u];
                const uint32_t p3 = rgba[i + 3u];
                const uint32_t p4 = rgba[i + 4u];
                const uint32_t p5 = rgba[i + 5u];
                const uint32_t p6 = rgba[i + 6u];
                const uint32_t p7 = rgba[i + 7u];

                const uint64_t w0 = static_cast<uint64_t>(p0) | (static_cast<uint64_t>(p1) << 32u);
                const uint64_t w1 = static_cast<uint64_t>(p2) | (static_cast<uint64_t>(p3) << 32u);
                const uint64_t w2 = static_cast<uint64_t>(p4) | (static_cast<uint64_t>(p5) << 32u);
                const uint64_t w3 = static_cast<uint64_t>(p6) | (static_cast<uint64_t>(p7) << 32u);

                h0 = mixLane(h0, w0, kMul0);
                h1 = mixLane(h1, w1, kMul1);
                h2 = mixLane(h2, w2, kMul2);
                h3 = mixLane(h3, w3, kMul3);

                const uint32_t a0 = p0 >> 24u, a1 = p1 >> 24u, a2 = p2 >> 24u, a3 = p3 >> 24u;
                const uint32_t a4 = p4 >> 24u, a5 = p5 >> 24u, a6 = p6 >> 24u, a7 = p7 >> 24u;
                maxA = std::max(maxA, std::max(std::max(std::max(a0, a1), std::max(a2, a3)),
                                               std::max(std::max(a4, a5), std::max(a6, a7))));
                minA = std::min(minA, std::min(std::min(std::min(a0, a1), std::min(a2, a3)),
                                               std::min(std::min(a4, a5), std::min(a6, a7))));
            }
            for (; i < count; ++i)
            {
                const uint32_t p = rgba[i];
                h0 = mixLane(h0, static_cast<uint64_t>(p) ^ (static_cast<uint64_t>(i) << 32u), kMul0);
                const uint32_t a = p >> 24u;
                maxA = std::max(maxA, a);
                minA = std::min(minA, a);
            }
        }
        else
        {
            minA = 0u;
        }

        uint64_t lo = h0 ^ (h2 * 0x9E3779B97F4A7C15ull) ^ (h1 >> 29u);
        uint64_t hi = h1 ^ (h3 * 0xBF58476D1CE4E5B9ull) ^ (h0 >> 31u);
        lo ^= (lo >> 30u);
        lo *= 0xBF58476D1CE4E5B9ull;
        lo ^= (lo >> 27u);
        lo *= 0x94D049BB133111EBull;
        lo ^= (lo >> 31u);
        hi ^= (hi >> 30u);
        hi *= 0xBF58476D1CE4E5B9ull;
        hi ^= (hi >> 27u);
        hi *= 0x94D049BB133111EBull;
        hi ^= (hi >> 31u);

        out.lo = lo;
        out.hi = hi;
        out.minAlpha = static_cast<uint8_t>(minA);
        out.maxAlpha = static_cast<uint8_t>(maxA);
        return out;
    }

    uint64_t makeTexContentMapKey(uint64_t hashLo, uint64_t hashHi, uint32_t w, uint32_t h, uint64_t packGen) noexcept
    {
        uint64_t k = hashLo ^ (hashHi * 0x9E3779B97F4A7C15ull);
        k ^= ((static_cast<uint64_t>(w) << 32u) | static_cast<uint64_t>(h)) * 0xBF58476D1CE4E5B9ull;
        k ^= packGen * 0x94D049BB133111EBull;
        k ^= (k >> 31u);
        return k;
    }

    constexpr uint64_t makeDecodeSeqKey(uint64_t decSeq, uint64_t regHash64) noexcept
    {
        return (decSeq * 0x9E3779B97F4A7C15ull) ^ regHash64;
    }

    std::filesystem::path resolvePipelineCachePath()
    {
        if (isPipelineCacheDisabledByEnv())
            return {};
        if (const char *data = std::getenv("RECOMPLAUNCHER_DATA"); data && data[0] != '\0')
            return std::filesystem::path(data) / "cache" / "vk_pipeline_cache.bin";
#if defined(_WIN32)
        const char *base = std::getenv("LOCALAPPDATA");
        if (!base || base[0] == '\0')
            base = std::getenv("TEMP");
        if (!base || base[0] == '\0')
            return {};
        return std::filesystem::path(base) / "dothack-recomp" / "vk_pipeline_cache.bin";
#else
        if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] != '\0')
            return std::filesystem::path(xdg) / "dothack-recomp" / "vk_pipeline_cache.bin";
        if (const char *home = std::getenv("HOME"); home && home[0] != '\0')
            return std::filesystem::path(home) / ".cache" / "dothack-recomp" / "vk_pipeline_cache.bin";
        return {};
#endif
    }

    uint32_t clampRequestedMsaa(uint32_t requested) noexcept
    {
        if (requested == 0u)
        {
            if (const char *env = std::getenv("DOTHACK_GS_MSAA"))
            {
                char *endp = nullptr;
                const long val = std::strtol(env, &endp, 10);
                if (endp != env && (val == 1 || val == 2 || val == 4))
                    return static_cast<uint32_t>(val);
            }
            return 4u;
        }
        if (requested >= 4u)
            return 4u;
        if (requested >= 2u)
            return 2u;
        return 1u;
    }

    uint32_t resolveSupportedMsaa(uint32_t requested, VkSampleCountFlags supportedMask) noexcept
    {
        if (requested >= 4u && (supportedMask & VK_SAMPLE_COUNT_4_BIT) != 0u)
            return 4u;
        if (requested >= 2u && (supportedMask & VK_SAMPLE_COUNT_2_BIT) != 0u)
            return 2u;
        return 1u;
    }

    uint8_t sampleModeFromCount(uint32_t count) noexcept
    {
        if (count >= 4u)
            return 2u;
        if (count >= 2u)
            return 1u;
        return 0u;
    }

    VkSampleCountFlagBits sampleBitsFromMode(uint8_t mode) noexcept
    {
        switch (mode)
        {
        case 2u:
            return VK_SAMPLE_COUNT_4_BIT;
        case 1u:
            return VK_SAMPLE_COUNT_2_BIT;
        default:
            return VK_SAMPLE_COUNT_1_BIT;
        }
    }

    uint32_t computeScaleX(uint32_t scaleY, float aspectRatio, uint32_t maxImgDim) noexcept
    {
        const uint32_t dimCap = (maxImgDim >= kMaxRenderTargetW) ? (maxImgDim / kMaxRenderTargetW) : kMaxScale;
        const uint32_t maxAllowed = std::max<uint32_t>(1u, std::min<uint32_t>(kMaxScaleX, dimCap));
        if (!std::isfinite(aspectRatio) || aspectRatio <= kNativeDisplayAspect + 0.02f)
            return std::min<uint32_t>(scaleY, maxAllowed);
        const double ratio = static_cast<double>(aspectRatio) / static_cast<double>(kNativeDisplayAspect);
        const uint32_t sx = static_cast<uint32_t>(std::ceil(static_cast<double>(scaleY) * ratio - 0.05));
        return std::clamp<uint32_t>(sx, scaleY, maxAllowed);
    }

    struct alignas(4) VkGsVertex
    {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        uint32_t rgba = 0u;
        float s = 0.0f;
        float t = 0.0f;
        float q = 1.0f;
        float fog = 0.0f;
    };
    static_assert(sizeof(VkGsVertex) == 32u, "VkGsVertex layout mismatch");

    struct alignas(4) VkGsPushConstants
    {
        float invRtW = 0.0f;
        float invRtH = 0.0f;
        float uvScaleX = 1.0f;
        float uvScaleY = 1.0f;
        float fogR = 0.0f;
        float fogG = 0.0f;
        float fogB = 0.0f;
        float fixAlphaNorm = 1.0f;
        uint32_t flags = 0u;
        uint32_t texSizeFlags = 0u;
        uint32_t clampMinMaxU = 0u;
        uint32_t clampMinMaxV = 0u;
        uint32_t ateAndAlpha = 0u;
        uint32_t fbmsk = 0u;
        float invPhysRtW = 0.0f;
        float invPhysRtH = 0.0f;
    };
    static_assert(sizeof(VkGsPushConstants) == 64u, "VkGsPushConstants layout mismatch");

    uint32_t clampScaleFactor(uint32_t s)
    {
        if (s == 0u)
        {
            if (const char *env = std::getenv("DOTHACK_GS_SCALE"))
            {
                char *endp = nullptr;
                const long val = std::strtol(env, &endp, 10);
                if (endp != env && val >= 1 && val <= static_cast<long>(kMaxScale))
                    return static_cast<uint32_t>(val);
            }
            return 2u;
        }
        return std::clamp<uint32_t>(s, 1u, kMaxScale);
    }

    void psmPageExtent(uint8_t psm, uint32_t &outW, uint32_t &outH)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            outW = 64u;
            outH = 64u;
            return;
        case GS_PSM_T8:
            outW = 128u;
            outH = 64u;
            return;
        case GS_PSM_T4:
            outW = 128u;
            outH = 128u;
            return;
        default:
            outW = 64u;
            outH = 32u;
            return;
        }
    }

    uint32_t invertAlphaTest(uint32_t atst)
    {
        switch (atst & 7u)
        {
        case 0u: return 1u;
        case 1u: return 0u;
        case 2u: return 5u;
        case 3u: return 6u;
        case 4u: return 7u;
        case 5u: return 2u;
        case 6u: return 3u;
        case 7u: return 4u;
        default: return 1u;
        }
    }

    double zMaxForPsm(uint8_t zpsm)
    {
        switch (zpsm)
        {
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 65535.0;
        case GS_PSM_Z32:
            return 4294967295.0;
        case GS_PSM_Z24:
        default:
            return 16777215.0;
        }
    }

    uint32_t zMaskForPsm(uint8_t zpsm)
    {
        switch (zpsm)
        {
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 0xFFFFu;
        case GS_PSM_Z32:
            return 0xFFFFFFFFu;
        case GS_PSM_Z24:
        default:
            return 0xFFFFFFu;
        }
    }

    uint32_t packVertexRgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint32_t>(r) |
               (static_cast<uint32_t>(g) << 8u) |
               (static_cast<uint32_t>(b) << 16u) |
               (static_cast<uint32_t>(a) << 24u);
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultHostW;
            outHeight = kDefaultHostH;
        }
        outWidth = std::min<uint32_t>(outWidth, kMaxHostW);
        outHeight = std::min<uint32_t>(outHeight, kMaxHostH);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct PipelineKey
    {
        uint32_t colorMask = 0xFu;
        bool blendEnable = false;
        uint8_t srcColorFactor = 1; // VkBlendFactor
        uint8_t dstColorFactor = 0;
        uint8_t colorBlendOp = 0; // VkBlendOp
        bool depthTestEnable = false;
        bool depthWriteEnable = false;
        uint8_t depthCompareOp = 7; // VK_COMPARE_OP_ALWAYS
        bool isLineTopology = false;
        uint8_t sampleMode = 0u; // 0 = 1x, 1 = 2x, 2 = 4x

        uint64_t pack() const noexcept
        {
            return (static_cast<uint64_t>(colorMask & 0xFu)) |
                   (static_cast<uint64_t>(blendEnable ? 1u : 0u) << 4u) |
                   (static_cast<uint64_t>(srcColorFactor) << 8u) |
                   (static_cast<uint64_t>(dstColorFactor) << 16u) |
                   (static_cast<uint64_t>(colorBlendOp) << 24u) |
                   (static_cast<uint64_t>(depthTestEnable ? 1u : 0u) << 32u) |
                   (static_cast<uint64_t>(depthWriteEnable ? 1u : 0u) << 33u) |
                   (static_cast<uint64_t>(depthCompareOp & 7u) << 36u) |
                   (static_cast<uint64_t>(isLineTopology ? 1u : 0u) << 40u) |
                   (static_cast<uint64_t>(sampleMode & 3u) << 41u);
        }
    };

    struct ResolvedBlendParams
    {
        uint8_t srcBlendMode = 0u;
        bool needsDstRead = false;
        uint32_t effFbmsk = 0u;
        uint8_t effAsel = 0u;
        uint8_t effBsel = 0u;
        uint8_t effCsel = 0u;
        uint8_t effDsel = 0u;
        bool overrideFixAlpha = false;
        float fixAlphaOverride = 1.0f;
    };

    static bool blendUsesClampedC(uint8_t a, uint8_t b, uint8_t d) noexcept
    {
        return (a == 0u && b == 1u && d == 1u) ||
               (a == 0u && b == 1u && d == 2u) ||
               (a == 1u && b == 0u && d == 0u) ||
               (a == 1u && b == 0u && d == 2u) ||
               (a == 1u && b == 2u && d == 0u) ||
               (a == 1u && b == 2u && d == 2u) ||
               (a == 2u && b == 1u && d == 0u);
    }

    static void snapSubpixelSpriteBounds(float &x0f, float &x1f) noexcept
    {
        if ((x1f - x0f) < 1.0f)
        {
            const int32_t ux0 = static_cast<int32_t>(std::ceil(x0f - 0.5f));
            const int32_t ux1 = static_cast<int32_t>(std::ceil(x1f - 0.5f)) - 1;
            if (ux1 <= ux0)
            {
                x0f = static_cast<float>(ux0);
                x1f = static_cast<float>(ux0 + 1);
            }
        }
    }

    // Match real PS2 GS top-left integer-grid UV evaluation on NEAREST FST=1 sprites
    // across arbitrary GPU internal resolution scales (1x..4x).
    // On PS2 GS, pixel i in [ceil(p0), ceil(p1)-1] evaluates uv(i) = uv0 + (i - p0) * du,
    // so the rightmost/bottommost texel ever sampled is floor(uvLast). Games that pass
    // UV span = width + 1 (e.g. .hack dynamic font chunks with uninitialized padding at
    // column W) rely on floor((W - 1) * (W + 1) / W) == W - 1; clamping uv1 to the
    // texel cell of uvLast prevents GPU pixel-center / upscaled subpixel sampling from
    // stepping into column W (or below floor(uvLast) on flipped sprites).
    static void adjustNearestFstSpriteAxis(float p0, float p1, float &uv0, float &uv1) noexcept
    {
        const float span = p1 - p0;
        if (span < 1.0f || uv0 == uv1)
            return;
        const float du = (uv1 - uv0) / span;
        const int32_t iFirst = static_cast<int32_t>(std::ceil(p0));
        int32_t iLast = static_cast<int32_t>(std::ceil(p1)) - 1;
        if (iLast < iFirst)
            iLast = iFirst;
        if (iLast > iFirst && std::fabs(du) > 1.5f)
            return;
        const float uvLast = uv0 + (static_cast<float>(iLast) - p0) * du;
        const float tLast = std::floor(uvLast);
        constexpr float kEps = 1.0e-4f;
        if (du > 0.0f)
            uv1 = std::min(uv1, tLast + 1.0f - kEps);
        else
            uv1 = std::max(uv1, tLast + kEps);
    }

    // Match real PS2 GS top-left integer-grid UV evaluation on LINEAR FST=1 sprites
    // across arbitrary GPU internal resolution scales (1x..4x).
    // On PS2 GS, pixel i in [ceil(p0), ceil(p1)-1] evaluates uv(i) = uv0 + (i - p0) * du,
    // and bilinear filtering samples at (uv(i) - 0.5). Games therefore pass UV0 = 0.5,
    // UV1 = W + 0.5 (e.g. boot logos / PSS FMV frames in 1024x512 VRAM). Mapping the
    // first/last Vulkan fragment centers (p0 + 0.5/scale, p1 - 0.5/scale) to
    // (uvFirst, uvLast) is exact to PS2 GS at 1x and prevents upscaled subpixels at
    // 2x..4x from stepping past [uvFirst, uvLast] into black VRAM padding.
    static void adjustLinearFstSpriteAxis(float p0, float p1, float &uv0, float &uv1, float axisScale) noexcept
    {
        const float span = p1 - p0;
        if (span < 1.0f || uv0 == uv1)
            return;
        const float du = (uv1 - uv0) / span;
        const int32_t iFirst = static_cast<int32_t>(std::ceil(p0));
        int32_t iLast = static_cast<int32_t>(std::ceil(p1)) - 1;
        if (iLast < iFirst)
            iLast = iFirst;
        const float uvFirst = uv0 + (static_cast<float>(iFirst) - p0) * du;
        const float uvLast = uv0 + (static_cast<float>(iLast) - p0) * du;
        const float s = std::max(1.0f, axisScale);
        const float h = 0.5f / s;
        const float innerSpan = span - 2.0f * h;
        if (innerSpan <= 1.0e-4f || iLast == iFirst)
        {
            uv0 = uvFirst;
            uv1 = uvFirst;
            return;
        }
        const float duAdj = (uvLast - uvFirst) / innerSpan;
        uv0 = uvFirst - h * duAdj;
        uv1 = uvLast + h * duAdj;
    }

    static uint64_t makeCtKey(uint32_t fbpPage, uint32_t fbw, uint8_t psm) noexcept
    {
        return static_cast<uint64_t>(fbpPage & 0x1FFu) |
               (static_cast<uint64_t>(std::max<uint32_t>(fbw, 1u) & 0x3FFu) << 9u) |
               (static_cast<uint64_t>(psm) << 19u);
    }

    void resolveBlendAndMask(uint64_t alphaReg,
                             bool abe,
                             bool pabe,
                             uint8_t fpsm,
                             uint32_t fbmsk,
                             bool forceNoColor,
                             bool forceNoAlpha,
                             PipelineKey &outKey,
                             ResolvedBlendParams &outParams,
                             bool srcAlphaOver80 = false)
    {
        uint32_t effFbmsk = fbmsk;
        if (fpsm == GS_PSM_CT24)
            effFbmsk |= 0xFF000000u;
        if (forceNoColor)
            effFbmsk |= 0x00FFFFFFu;
        if (forceNoAlpha)
            effFbmsk |= 0xFF000000u;

        bool nonByteFbmsk = false;
        for (uint32_t bShift = 0u; bShift < 32u; bShift += 8u)
        {
            const uint32_t byteMask = (effFbmsk >> bShift) & 0xFFu;
            if (byteMask != 0u && byteMask != 0xFFu)
            {
                nonByteFbmsk = true;
                break;
            }
        }

        uint32_t mask = 0u;
        if (!forceNoColor)
        {
            if ((effFbmsk & 0x000000FFu) != 0x000000FFu)
                mask |= VK_COLOR_COMPONENT_R_BIT;
            if ((effFbmsk & 0x0000FF00u) != 0x0000FF00u)
                mask |= VK_COLOR_COMPONENT_G_BIT;
            if ((effFbmsk & 0x00FF0000u) != 0x00FF0000u)
                mask |= VK_COLOR_COMPONENT_B_BIT;
            if (!forceNoAlpha && (effFbmsk & 0xFF000000u) != 0xFF000000u && fpsm != GS_PSM_CT24)
                mask |= VK_COLOR_COMPONENT_A_BIT;
        }
        outKey.colorMask = mask;

        const uint8_t a = std::min<uint8_t>(static_cast<uint8_t>(alphaReg & 3u), 2u);
        const uint8_t b = std::min<uint8_t>(static_cast<uint8_t>((alphaReg >> 2u) & 3u), 2u);
        uint8_t c = std::min<uint8_t>(static_cast<uint8_t>((alphaReg >> 4u) & 3u), 2u);
        const uint8_t d = std::min<uint8_t>(static_cast<uint8_t>((alphaReg >> 6u) & 3u), 2u);

        outParams.srcBlendMode = 0u;
        outParams.needsDstRead = false;
        outParams.effFbmsk = effFbmsk;
        outParams.effAsel = a;
        outParams.effBsel = b;
        outParams.effCsel = c;
        outParams.effDsel = d;
        outParams.overrideFixAlpha = false;
        outParams.fixAlphaOverride = 1.0f;

        if (fpsm == GS_PSM_CT24 && c == 1u)
        {
            c = 2u;
            outParams.effCsel = 2u;
            outParams.overrideFixAlpha = true;
            outParams.fixAlphaOverride = 1.0f;
        }

        const uint8_t fixByte = static_cast<uint8_t>((alphaReg >> 32u) & 0xFFu);
        const bool cOver80 = (c == 2u && !outParams.overrideFixAlpha && fixByte > 0x80u) ||
                             (c == 0u && srcAlphaOver80);
        const bool usesClampedC = blendUsesClampedC(a, b, d);

        if (!abe || mask == 0u)
        {
            outKey.blendEnable = false;
            outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
            outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
            outKey.colorBlendOp = VK_BLEND_OP_ADD;
            if (nonByteFbmsk && mask != 0u)
            {
                outParams.needsDstRead = true;
                outParams.srcBlendMode = 7u;
            }
            return;
        }

        const bool needDstForBlend =
            (a == 1u && b == 0u && d == 1u) ||
            (a == 1u && b == 2u && d == 1u) ||
            (a == 0u && b == 1u && d == 0u) ||
            (c == 1u && a != b) ||
            (cOver80 && usesClampedC) ||
            (pabe && ((a == 2u && b == 0u && d == 1u) || (a == 1u && b == 0u && d == 2u)));

        if (nonByteFbmsk || needDstForBlend)
        {
            outParams.needsDstRead = true;
            outParams.srcBlendMode = 7u;
            outKey.blendEnable = false;
            outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
            outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
            outKey.colorBlendOp = VK_BLEND_OP_ADD;
            return;
        }

        outKey.blendEnable = true;
        outKey.colorBlendOp = VK_BLEND_OP_ADD;

        if (a == b)
        {
            if (d == 0u)
            {
                outKey.blendEnable = false;
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
                outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
            }
            else if (d == 1u)
            {
                if (!pabe)
                {
                    outKey.srcColorFactor = VK_BLEND_FACTOR_ZERO;
                    outKey.dstColorFactor = VK_BLEND_FACTOR_ONE;
                }
                else
                {
                    outKey.srcColorFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
                    outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                    outParams.srcBlendMode = 1u;
                    outParams.effCsel = 2u;
                    outParams.overrideFixAlpha = true;
                    outParams.fixAlphaOverride = 1.0f;
                }
            }
            else
            {
                if (!pabe)
                {
                    outKey.srcColorFactor = VK_BLEND_FACTOR_ZERO;
                    outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                }
                else
                {
                    outKey.srcColorFactor = VK_BLEND_FACTOR_SRC1_COLOR;
                    outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                    outParams.srcBlendMode = 5u;
                }
            }
            return;
        }

        // ((A - B) * C) + D
        if (a == 0u && b == 1u)
        {
            if (d == 1u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outKey.dstColorFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
                outParams.srcBlendMode = 0u;
            }
            else // d == 2u (d == 0u routed to Mode 7)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_SRC1_COLOR;
                outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outKey.colorBlendOp = VK_BLEND_OP_SUBTRACT;
                outParams.srcBlendMode = 6u;
            }
        }
        else if (a == 0u && b == 2u)
        {
            if (d == 0u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
                outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                outParams.srcBlendMode = 3u;
            }
            else if (d == 1u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
                outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outParams.srcBlendMode = 2u;
            }
            else
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
                outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                outParams.srcBlendMode = 2u;
            }
        }
        else if (a == 2u && b == 0u)
        {
            if (d == 0u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
                outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                outParams.srcBlendMode = 1u;
            }
            else if (d == 1u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
                outKey.dstColorFactor = VK_BLEND_FACTOR_ONE;
                outKey.colorBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT;
                outParams.srcBlendMode = 2u;
            }
            else
            {
                if (!pabe)
                {
                    outKey.srcColorFactor = VK_BLEND_FACTOR_ZERO;
                    outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                }
                else
                {
                    outKey.srcColorFactor = VK_BLEND_FACTOR_SRC1_COLOR;
                    outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                    outParams.srcBlendMode = 5u;
                }
            }
        }
        else if (a == 2u && b == 1u)
        {
            if (d == 0u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
                outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outKey.colorBlendOp = VK_BLEND_OP_SUBTRACT;
                outParams.srcBlendMode = 1u;
            }
            else if (d == 1u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_SRC1_COLOR;
                outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outParams.srcBlendMode = 4u;
            }
            else
            {
                if (!pabe)
                {
                    outKey.srcColorFactor = VK_BLEND_FACTOR_ZERO;
                    outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                }
                else
                {
                    outKey.srcColorFactor = VK_BLEND_FACTOR_SRC1_COLOR;
                    outKey.dstColorFactor = VK_BLEND_FACTOR_ZERO;
                    outParams.srcBlendMode = 5u;
                }
            }
        }
        else if (a == 1u && b == 0u)
        {
            if (d == 0u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
                outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outParams.srcBlendMode = 1u;
            }
            else // d == 2u (d == 1u routed to Mode 7)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outKey.colorBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT;
                outParams.srcBlendMode = 0u;
            }
        }
        else // (1, 2)
        {
            if (d == 0u)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_ONE;
                outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outParams.srcBlendMode = 1u;
            }
            else // d == 2u (d == 1u routed to Mode 7)
            {
                outKey.srcColorFactor = VK_BLEND_FACTOR_SRC1_COLOR;
                outKey.dstColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
                outParams.srcBlendMode = 5u;
            }
        }
    }
} // namespace

struct GSVulkanBackend::Impl
{
    struct AllocatedImage
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t mipLevels = 1u;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    };

    struct ColorTarget
    {
        uint32_t fbpPages = 0u;
        uint32_t fbw = 10u;
        uint8_t psm = GS_PSM_CT32;
        uint32_t allocW = 640u;
        uint32_t allocH = kMaxRenderTargetH;
        uint32_t logicalW = 640u;
        uint32_t logicalH = kMaxRenderTargetH;
        uint32_t drawnMaxY = kDefaultHostH;
        uint32_t pageCount = 160u;
        AllocatedImage color;
        AllocatedImage msaaColor;
        AllocatedImage sampleCopy;
        bool initializedOnGpu = false;
        bool needsVramUpload = false;
        uint32_t vramUploadMinY = 0u;
        bool msaaDirty = false;
        bool msaaNeedsSyncFromColor = false;
        bool msaaNeedsClear = false;
        bool allColsGpuOwned = false;
        uint32_t markedPageCount = 0u;
        bool lastMarkedValid = false;
        uint32_t lastMarkedX0 = 0u;
        uint32_t lastMarkedY0 = 0u;
        uint32_t lastMarkedX1 = 0u;
        uint32_t lastMarkedY1 = 0u;
        uint32_t lastMarkedFbw = 0u;
        uint8_t lastMarkedPsm = 0u;
        std::array<uint64_t, 8> ownedPageBits{};
        std::array<uint64_t, 1024> ownedColBits{};
        std::unordered_map<uint32_t, uint64_t> partialCpuColByteMask;
        uint64_t gpuSeq = 0u;
        uint64_t executedGpuSeq = 0u;
        uint64_t cpuSeq = 0u;
        uint64_t syncedGpuSeq = 0u;
        uint64_t lastVramUploadSeq = 0u;
        uint64_t checkedOverlapSeq = 0u;
        uint64_t pendingBatchGen = 0u;
        uint32_t clearedMaxY = 0u;
        uint8_t maxAlpha = 0u;

        // Opt-in flow guide target (1x logical RGBA8_UNORM, allocated ONLY when flowGuideEnabledFlag == true)
        AllocatedImage guideImg;
        VkFramebuffer guideFb = VK_NULL_HANDLE;
        uint32_t last3dZbpPages = UINT32_MAX;
        bool has3dDrawThisFrame = false;
        bool guideDepthDirty = false;
        bool guideNeedsClear = true;
        bool guideHasData = false;
    };

    struct DepthTarget
    {
        uint32_t zbpPages = 0u;
        uint32_t zbw = 10u;
        uint32_t logicalW = 640u;
        uint32_t logicalH = kMaxRenderTargetH;
        AllocatedImage depth;
        VkFramebuffer depthOnlyFb = VK_NULL_HANDLE;
        bool initializedOnGpu = false;
        bool supportsSampling = false;
        uint64_t lastGuideOwnerCtKey = UINT64_MAX;
    };

    struct FramebufferEntry
    {
        VkFramebuffer fb = VK_NULL_HANDLE;
        VkImageView colorView = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        uint32_t width = 0u;
        uint32_t height = 0u;
    };

    struct TexCacheSlot
    {
        static constexpr size_t kInlineDescCap = 4u;
        struct CachedDesc
        {
            uint8_t samplerIdx = 0xFFu;
            VkDescriptorSet set = VK_NULL_HANDLE;
        };

        bool valid = false;
        uint64_t contentHashLo = 0u;
        uint64_t contentHashHi = 0u;
        uint64_t contentMapKey = 0u;
        uint64_t packGen = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint8_t minAlpha = 0u;
        uint8_t maxAlpha = 255u;
        uint64_t lastUse = 0u;
        uint64_t lastBatchSeq = 0u;
        uint64_t lastPendingBatchGen = 0u;
        uint64_t lastSubmitSeq = 0u;
        uint32_t lastSlotIdx = 0u;
        AllocatedImage img;
        std::array<CachedDesc, kInlineDescCap> cachedDescs{};
        uint8_t cachedDescCount = 0u;
    };

    // Level-1 O(1) direct-mapped lookup for unchanged (decodeSeq, regHash64): avoids re-hashing
    // decoded RGBA pixels when VRAM did not change while keeping bounded fixed memory.
    struct DecodeSeqCacheEntry
    {
        uint64_t decodeSeq = 0u;
        uint64_t regHash64 = 0u;
        uint64_t contentHashLo = 0u;
        uint64_t contentHashHi = 0u;
        uint64_t packGen = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint8_t minAlpha = 0u;
        uint8_t maxAlpha = 255u;
        size_t slotIdx = SIZE_MAX;
    };

    struct DrawCmdItem
    {
        uint32_t firstVertex = 0u;
        uint32_t vertexCount = 0u;
        uint32_t fbpPages = 0u;
        uint32_t fbw = 10u;
        uint8_t fpsm = GS_PSM_CT32;
        uint32_t zbpPages = 0u;
        uint32_t rtLogicalW = 640u;
        uint32_t rtLogicalH = kMaxRenderTargetH;
        int32_t scX = 0;
        int32_t scY = 0;
        uint32_t scW = 640u;
        uint32_t scH = 512u;
        PipelineKey pipe{};
        VkGsPushConstants pc{};
        bool hasTex = false;
        bool texFromTarget = false;
        bool needsDstRead = false;
        uint32_t drawMaxY = 32u;
        uint32_t texSrcFbpPages = 0u;
        uint32_t texSrcFbw = 1u;
        uint8_t texSrcPsm = 0u;
        uint64_t texDecodeSeq = 0u;
        uint64_t texHash64 = 0u;
        uint64_t texContentHashLo = 0u;
        uint64_t texContentHashHi = 0u;
        uint64_t texPackGen = 0u;
        bool hasTexContentHash = false;
        int texW = 1;
        int texH = 1;
        const uint32_t *texPixels = nullptr; // valid only if cached in GSCpuBackend before flush
        uint32_t pendingTexIdx = UINT32_MAX;
        uint32_t resolvedTexSlot = UINT32_MAX;
        uint64_t resolvedTexBatchSeq = 0u;
        uint64_t drawOpSeq = 0u;
        uint8_t samplerIdx = 0u;
        uint8_t guideDrawFlags = 0u;

        uint64_t contentMapKey() const noexcept
        {
            return makeTexContentMapKey(texContentHashLo, texContentHashHi,
                                        static_cast<uint32_t>(std::max<int>(1, texW)),
                                        static_cast<uint32_t>(std::max<int>(1, texH)),
                                        texPackGen);
        }
    };

    struct DeferredBuffer
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };

    struct FrameSlot
    {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool cmdRecording = false;
        bool fenceSubmitted = false;
        uint64_t submitSeq = 0u;
        VkDescriptorPool descPool = VK_NULL_HANDLE;
        uint32_t descAllocCount = 0u;
        uint32_t depthDescAllocCount = 0u;
        std::unordered_map<uint64_t, VkDescriptorSet> descCache;
        std::unordered_map<uint64_t, VkDescriptorSet> depthDescCache;
        VkDeviceSize vtxBase = 0u;
        VkDeviceSize vtxOffset = 0u;
        VkDeviceSize stageBase = 0u;
        VkDeviceSize stageOffset = 0u;
        std::vector<AllocatedImage> deferredDestroyImages;
        std::vector<VkFramebuffer> deferredDestroyFramebuffers;
        std::vector<AllocatedImage> deferredPoolImages;
        std::vector<DeferredBuffer> deferredDestroyBuffers;
        std::vector<VkDescriptorSet> deferredFreePersistentDescs;
    };

    struct PendingTexSpan
    {
        uint32_t offset = 0u;
        uint32_t count = 0u;
        uint8_t minAlpha = 0u;
        uint8_t maxAlpha = 255u;
        uint64_t contentHashLo = 0u;
        uint64_t contentHashHi = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
    };

    struct ColWordMask
    {
        uint32_t wordIdx = 0u;
        uint64_t mask = 0ull;
    };

    struct LastVramTexCache
    {
        bool valid = false;
        bool spValid = false;
        bool colWordsValid = false;
        bool colWordsFailed = false;
        bool clutSpValid = false;
        bool clutColWordsValid = false;
        bool clutColWordsFailed = false;
        uint64_t mutationSeq = 0u;
        int texW = 0;
        int texH = 0;
        int decW = 0;
        int decH = 0;
        uint32_t sampX = 0u;
        uint32_t sampY = 0u;
        uint32_t sampW = 0u;
        uint32_t sampH = 0u;
        uint8_t minAlpha = 0u;
        uint8_t maxAlpha = 255u;
        uint64_t decodeSeq = 0u;
        uint64_t hash64 = 0u;
        uint64_t contentHashLo = 0u;
        uint64_t contentHashHi = 0u;
        uint64_t packGen = 0u;
        bool hasContentHash = false;
        uint32_t spStartPage = 0u;
        uint32_t spEndPage = 0u;
        uint32_t clutSpStartPage = 0u;
        uint32_t clutSpEndPage = 0u;
        uint32_t tbp0 = 0u;
        uint32_t tbw = 0u;
        uint8_t tpsm = 0u;
        uint32_t cbp = 0u;
        uint8_t cpsm = 0u;
        uint8_t csm = 0u;
        uint8_t csa = 0u;
        uint8_t cld = 0u;
        uint8_t cbw = 0u;
        uint8_t cou = 0u;
        uint16_t cov = 0u;
        uint8_t ta0 = 0u;
        uint8_t ta1 = 0u;
        bool aem = false;
        size_t texCacheIdx = SIZE_MAX;
        uint32_t pendingTexIdx = UINT32_MAX;
        uint64_t pendingBatchGen = 0u;
        std::vector<ColWordMask> colWords;
        std::vector<ColWordMask> clutColWords;
    };

    struct LastFastEnqueue
    {
        bool valid = false;
        bool isSprite = false;
        bool writesFb = false;
        bool twoPass = false;
        bool twoPassFbOnly = false;
        bool checkAlphaOver80 = false;
        bool checkVertAlphaRange = false;
        bool ctAlphaWritable = false;
        bool fbaOn = false;
        bool hasTex = false;
        bool texPagesValid = false;
        bool checkUvBounds = false;
        uint8_t minAllowedVertA = 0u;
        uint8_t maxAllowedVertA = 255u;
        uint8_t tcc = 0u;
        uint8_t tfx = 0u;
        uint8_t fixedTexMaxA = 0u;
        uint32_t texStartPage = 0u;
        uint32_t texEndPage = 0u;
        uint32_t sampX = 0u;
        uint32_t sampY = 0u;
        uint32_t sampW = 0u;
        uint32_t sampH = 0u;
        uint64_t batchGen = 0u;
        uint64_t mutationSeq = 0u;
        ColorTarget *ct = nullptr;
        uint32_t rtW = 640u;
        uint32_t rtH = kMaxRenderTargetH;
        float ofx = 0.0f;
        float ofy = 0.0f;
        uint32_t zMask = 0xFFFFFFu;
        double invZMax = 1.0 / 16777215.0;
        GSDrawState state{};
        DrawCmdItem pass0{};
        DrawCmdItem pass1{};
    };

    static bool sameDrawState(const GSDrawState &a, const GSDrawState &b) noexcept
    {
        const GSContext &ac = a.context;
        const GSContext &bc = b.context;
        if (ac.frame.fbp != bc.frame.fbp ||
            ac.frame.fbw != bc.frame.fbw ||
            ac.frame.psm != bc.frame.psm ||
            ac.frame.fbmsk != bc.frame.fbmsk ||
            ac.scissor.x0 != bc.scissor.x0 ||
            ac.scissor.x1 != bc.scissor.x1 ||
            ac.scissor.y0 != bc.scissor.y0 ||
            ac.scissor.y1 != bc.scissor.y1 ||
            ac.zbuf.zbp != bc.zbuf.zbp ||
            ac.zbuf.psm != bc.zbuf.psm ||
            ac.zbuf.zmask != bc.zbuf.zmask ||
            ac.xyoffset.ofx != bc.xyoffset.ofx ||
            ac.xyoffset.ofy != bc.xyoffset.ofy ||
            ac.test != bc.test ||
            ac.alpha != bc.alpha ||
            ac.fba != bc.fba ||
            a.prim.type != b.prim.type ||
            a.prim.iip != b.prim.iip ||
            a.prim.tme != b.prim.tme ||
            a.prim.fge != b.prim.fge ||
            a.prim.abe != b.prim.abe ||
            a.prim.fst != b.prim.fst ||
            a.pabe != b.pabe ||
            a.fogR != b.fogR ||
            a.fogG != b.fogG ||
            a.fogB != b.fogB)
        {
            return false;
        }
        if (!a.prim.tme)
            return true;
        return ac.tex0.tbp0 == bc.tex0.tbp0 &&
               ac.tex0.tbw == bc.tex0.tbw &&
               ac.tex0.psm == bc.tex0.psm &&
               ac.tex0.tw == bc.tex0.tw &&
               ac.tex0.th == bc.tex0.th &&
               ac.tex0.tcc == bc.tex0.tcc &&
               ac.tex0.tfx == bc.tex0.tfx &&
               ac.tex0.cbp == bc.tex0.cbp &&
               ac.tex0.cpsm == bc.tex0.cpsm &&
               ac.tex0.csm == bc.tex0.csm &&
               ac.tex0.csa == bc.tex0.csa &&
               ac.tex0.cld == bc.tex0.cld &&
               ac.clamp == bc.clamp &&
               a.texa.ta0 == b.texa.ta0 &&
               a.texa.aem == b.texa.aem &&
               a.texa.ta1 == b.texa.ta1 &&
               a.texclut.cbw == b.texclut.cbw &&
               a.texclut.cou == b.texclut.cou &&
               a.texclut.cov == b.texclut.cov &&
               a.textureWidth == b.textureWidth &&
               a.textureHeight == b.textureHeight &&
               a.linearFilter == b.linearFilter;
    }

    std::mutex mutex;
    GSCpuBackend vramHost;
    uint8_t *vram = nullptr;
    uint32_t vramSize = 0u;
    uint32_t scale = 2u;
    uint32_t scaleX = 2u;
    float displayAspect = kNativeDisplayAspect;
    uint32_t requestedMsaaSamples = 4u;
    uint32_t activeMsaaSamples = 1u;
    uint32_t maxSupportedMsaaSamples = 1u;
    VkSampleCountFlags supportedMsaaMask = VK_SAMPLE_COUNT_1_BIT;

    bool ready = false;
    std::string deviceNameStr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties physProps{};
    VkPhysicalDeviceMemoryProperties memProps{};
    uint32_t queueFamilyIndex = 0u;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    bool hasAnisotropy = false;
    uint32_t requestedAnisoLevel = defaultRequestedAniso();
    uint32_t maxSupportedAniso = 1u;
    uint32_t activeAnisoLevel = 1u;
    bool supportsDepthBlit = false;
    bool supportsD32Sampled = false;
    bool supportsLinearBlit = false;
    bool mipmapsEnabledFlag = defaultMipmapsEnabled();
    bool flowGuideEnabledFlag = false;
    bool supportsWin32ExternalInterop = false;
#if defined(_WIN32)
    static constexpr uint32_t kSharedGlRingSize = GSVulkanBackend::SharedGlFrameExport::kSharedGlRingSize;
    struct SharedGlSlot
    {
        AllocatedImage img{};
        uint64_t memSize = 0u;
        HANDLE memHandle = nullptr;
        AllocatedImage guideImg{};
        uint64_t guideMemSize = 0u;
        HANDLE guideMemHandle = nullptr;
        VkSemaphore readySem = VK_NULL_HANDLE;
        HANDLE readySemHandle = nullptr;
        VkSemaphore doneSem = VK_NULL_HANDLE;
        HANDLE doneSemHandle = nullptr;
        bool waitForGlDone = false;
        bool hasContent = false;
    };
    PFN_vkGetMemoryWin32HandleKHR pfnGetMemoryWin32HandleKHR = nullptr;
    PFN_vkGetSemaphoreWin32HandleKHR pfnGetSemaphoreWin32HandleKHR = nullptr;
    std::array<SharedGlSlot, kSharedGlRingSize> sharedGlSlots{};
    uint64_t sharedGlGeneration = 0u;
    uint32_t sharedGlLastWriteSlot = 1u;
    uint32_t sharedGlPrevSlot = 0u;
    bool sharedGlHasPrev = false;
    bool sharedGlGlReleased = true;
#endif

    VkCommandPool cmdPool = VK_NULL_HANDLE;
    std::array<FrameSlot, kInFlightSlots> slots{};
    uint32_t curSlot = 0u;
    uint64_t submitSeqCounter = 1u;

    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    std::filesystem::path pipelineCachePath;
    size_t pipelineCacheLoadedBytes = 0u;
    uint32_t pipelineCacheNewPipelines = 0u;

    std::array<VkRenderPass, 3> renderPasses{};
    std::array<VkRenderPass, 3> clearColorRenderPasses{};
    std::array<VkRenderPass, 3> depthBlitRenderPasses{};
    std::array<VkRenderPass, 3> depthClearRenderPasses{};
    VkDescriptorSetLayout descSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorPool persistentDescPool = VK_NULL_HANDLE;
    uint32_t persistentDescAllocCount = 0u;
    VkDescriptorSet dummyWhiteDescSet = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> freePersistentDescSets;
    VkShaderModule vertModule = VK_NULL_HANDLE;
    VkShaderModule fragModule = VK_NULL_HANDLE;

    VkDescriptorSetLayout depthBlitDescSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout depthBlitPipelineLayout = VK_NULL_HANDLE;
    VkShaderModule depthBlitVertModule = VK_NULL_HANDLE;
    VkShaderModule depthBlitFragModule = VK_NULL_HANDLE;
    std::array<VkPipeline, 3> depthBlitPipelines{};

    // Lazy opt-in flow-guide Vulkan resources (zero allocation when flowGuideEnabledFlag == false)
    VkRenderPass flowGuideRenderPass = VK_NULL_HANDLE;
    VkShaderModule flowGuideDepth1xFragModule = VK_NULL_HANDLE;
    VkShaderModule flowGuideDepthMsFragModule = VK_NULL_HANDLE;
    VkShaderModule flowGuideHudFragModule = VK_NULL_HANDLE;
    VkPipeline flowGuideDepthPipeline1x = VK_NULL_HANDLE;
    VkPipeline flowGuideDepthPipelineMs = VK_NULL_HANDLE;
    VkPipeline flowGuideHudPipeline = VK_NULL_HANDLE;

    std::array<VkSampler, 128> samplers{};
    std::unordered_map<uint64_t, VkPipeline> pipelines;
    AllocatedImage dummyWhiteTex;
    AllocatedImage vramUploadTmp;
    AllocatedImage presentCompositeImg;
    AllocatedImage presentDepthImg;
    VkFramebuffer presentFb = VK_NULL_HANDLE;
    std::vector<uint32_t> linearScratch;

    VkBuffer vtxBuffer = VK_NULL_HANDLE;
    VkDeviceMemory vtxMemory = VK_NULL_HANDLE;
    uint8_t *vtxPtr = nullptr;

    VkBuffer stageBuffer = VK_NULL_HANDLE;
    VkDeviceMemory stageMemory = VK_NULL_HANDLE;
    uint8_t *stagePtr = nullptr;
    VkDeviceSize stageSlotBytes = kDefaultStageSlotBytes;

    VkBuffer readbackBuffer = VK_NULL_HANDLE;
    VkDeviceMemory readbackMemory = VK_NULL_HANDLE;
    uint8_t *readbackPtr = nullptr;

    static constexpr uint32_t kVramColumnCount = 65536u;
    std::unordered_map<uint64_t, ColorTarget> colorTargets;
    std::unordered_map<uint32_t, DepthTarget> depthTargets;
    std::array<ColorTarget *, 512> ctLut{};
    std::array<DepthTarget *, 512> dtLut{};
    std::array<uint64_t, 8> ctRangePages{};
    std::array<uint64_t, 8> dirtyCtPages{};
    std::array<uint64_t, 8> gpuOwnedPageBits{};
    std::array<uint64_t, 1024> gpuOwnedColBits{};
    bool hasDirtyCt = false;
    std::array<bool, 512> vramPopulatedPages{};
    std::array<uint64_t, kVramColumnCount> colCpuSeq{};
    std::array<uint64_t, kVramColumnCount> colWriteSeq{};
    ColorTarget *lastMarkedCt = nullptr;
    uint64_t globalCtWriteSeq = 0u;
    std::vector<ColWordMask> tmpColWords;
    std::vector<FramebufferEntry> framebuffers;
    static constexpr size_t kDecodeSeqCacheSize = 4096u;
    std::vector<TexCacheSlot> texCache;
    std::unordered_map<uint64_t, size_t> texCacheMap;
    std::array<DecodeSeqCacheEntry, kDecodeSeqCacheSize> texDecodeSeqCache{};
    size_t texEvictCursor = 0u;
    std::unordered_map<uint64_t, std::vector<AllocatedImage>> texImagePool;
    size_t texPoolCount = 0u;

    // Optional HD texture replacement & dump hooks (zero overhead when both paths are empty)
    std::string texPackDirStr;
    std::string texDumpDirStr;
    bool texPackActive = false;
    bool texDumpActive = false;
    uint64_t texPackGen = 0u;
    std::unordered_map<uint64_t, std::filesystem::path> texPackFiles;
    std::unordered_set<uint64_t> texPackLoadedHashes;
    std::unordered_set<uint64_t> texDumpedHashes;
    size_t texPackLoadedCountVal = 0u;
    std::atomic<size_t> texDumpedCountVal{0u};
    std::vector<uint8_t> texOverrideScratch;

    struct DecodedPackPngEntry
    {
        uint64_t contentHash = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        std::vector<uint8_t> rgba;
    };
    static constexpr size_t kTexPackRamCacheBudgetBytes = 128ull * 1024ull * 1024ull;
    std::list<DecodedPackPngEntry> texPackRamLru;
    std::unordered_map<uint64_t, std::list<DecodedPackPngEntry>::iterator> texPackRamMap;
    size_t texPackRamBytes = 0u;

    struct PendingPngDump
    {
        std::string path;
        uint32_t width = 0u;
        uint32_t height = 0u;
        std::vector<uint8_t> rgba;
    };
    static constexpr size_t kMaxPendingPngDumps = 128u;
    mutable std::mutex pngDumpMutex;
    mutable std::condition_variable pngDumpCv;
    mutable std::condition_variable pngDumpDoneCv;
    std::deque<PendingPngDump> pngDumpQueue;
    bool pngDumpInFlight = false;
    bool pngDumpStop = false;
    std::thread pngDumpThread;

    std::vector<VkGsVertex> pendingVerts;
    std::vector<DrawCmdItem> pendingDraws;
    std::vector<uint32_t> pendingTexArena;
    std::vector<PendingTexSpan> pendingTexSpans;
    std::unordered_map<uint64_t, uint32_t> pendingTexIndex;
    uint32_t pendingCachedTexTouches = 0u;
    std::array<uint64_t, 8> pendingWritePages{};
    std::array<uint64_t, 8> pendingReadPages{};
    std::array<uint64_t, 512> fbpPendingGen{};
    uint64_t pendingBatchGen = 1u;
    uint64_t opSeq = 1u;
    uint64_t texUseClock = 1u;
    uint64_t batchSeq = 1u;
    uint64_t vramMutationSeq = 1u;
    uint64_t recordingPendingCutoffSeq = UINT64_MAX;
    bool vramDirtySinceTexFlush = false;
    std::array<LastVramTexCache, 512> lastVramTexTable{};
    LastFastEnqueue lastFast{};
    bool hasDeferredHalfQuad = false;
    GSPrimitiveBatch deferredHalfQuad{};
    float deferredQuadX0 = 0.0f;
    float deferredQuadY0 = 0.0f;
    float deferredQuadX1 = 0.0f;
    float deferredQuadY1 = 0.0f;
    uint32_t deferredQuadCornerMask = 0u;

    struct PresentCacheKey
    {
        uint64_t opSeq = 0u;
        uint64_t vramMutationSeq = 0u;
        uint64_t disp1GpuSeq = 0u;
        uint64_t disp1CpuSeq = 0u;
        uint64_t disp2GpuSeq = 0u;
        uint64_t disp2CpuSeq = 0u;
        uint32_t scale = 0u;
        uint32_t scaleX = 0u;
        uint32_t msaaSamples = 1u;
        bool mipmapsEnabled = true;
        uint32_t anisotropyLevel = 16u;
        bool flowGuideEnabled = false;
        uint64_t texPackGen = 0u;
        uint64_t pmode = 0u;
        uint64_t dispfb1 = 0u;
        uint64_t dispfb2 = 0u;
        uint64_t display1 = 0u;
        uint64_t display2 = 0u;
        uint32_t bgcolor = 0u;
        bool hasPreferredSource = false;
        uint32_t preferredDestFbp = 0u;
        uint32_t prefFbp = 0u;
        uint32_t prefFbw = 0u;
        uint8_t prefPsm = 0u;
        uint32_t ctx0Fbp = 0u;
        uint32_t ctx0Fbw = 0u;
        uint8_t ctx0Psm = 0u;
        uint32_t ctx1Fbp = 0u;
        uint32_t ctx1Fbw = 0u;
        uint8_t ctx1Psm = 0u;

        bool operator==(const PresentCacheKey &o) const noexcept
        {
            return opSeq == o.opSeq &&
                   vramMutationSeq == o.vramMutationSeq &&
                   disp1GpuSeq == o.disp1GpuSeq &&
                   disp1CpuSeq == o.disp1CpuSeq &&
                   disp2GpuSeq == o.disp2GpuSeq &&
                   disp2CpuSeq == o.disp2CpuSeq &&
                   scale == o.scale &&
                   scaleX == o.scaleX &&
                   msaaSamples == o.msaaSamples &&
                   mipmapsEnabled == o.mipmapsEnabled &&
                   anisotropyLevel == o.anisotropyLevel &&
                   flowGuideEnabled == o.flowGuideEnabled &&
                   texPackGen == o.texPackGen &&
                   pmode == o.pmode &&
                   dispfb1 == o.dispfb1 &&
                   dispfb2 == o.dispfb2 &&
                   display1 == o.display1 &&
                   display2 == o.display2 &&
                   bgcolor == o.bgcolor &&
                   hasPreferredSource == o.hasPreferredSource &&
                   preferredDestFbp == o.preferredDestFbp &&
                   prefFbp == o.prefFbp &&
                   prefFbw == o.prefFbw &&
                   prefPsm == o.prefPsm &&
                   ctx0Fbp == o.ctx0Fbp &&
                   ctx0Fbw == o.ctx0Fbw &&
                   ctx0Psm == o.ctx0Psm &&
                   ctx1Fbp == o.ctx1Fbp &&
                   ctx1Fbw == o.ctx1Fbw &&
                   ctx1Psm == o.ctx1Psm;
        }
    };
    bool hasLastPresentCache = false;
    PresentCacheKey lastPresentKey{};
    PresentationFrame lastPresentFrame{};
#if defined(_WIN32)
    bool hasLastSharedGlCache = false;
    PresentCacheKey lastSharedGlKey{};
    GSVulkanBackend::SharedGlFrameExport lastSharedGlExport{};
#endif

    ColorTarget *findColorTargetUnlocked(uint32_t fbpPage, uint32_t fbw, uint8_t psm) noexcept
    {
        auto it = colorTargets.find(makeCtKey(fbpPage, fbw, psm));
        return (it != colorTargets.end()) ? &it->second : nullptr;
    }

    void resetLastTexCachesUnlocked() noexcept
    {
        for (LastVramTexCache &entry : lastVramTexTable)
        {
            entry.valid = false;
            entry.hasContentHash = false;
            entry.colWordsValid = false;
            entry.colWordsFailed = false;
            entry.clutColWordsValid = false;
            entry.clutColWordsFailed = false;
        }
    }

    void resetDecodeSeqCacheUnlocked() noexcept
    {
        for (DecodeSeqCacheEntry &entry : texDecodeSeqCache)
        {
            entry.decodeSeq = 0u;
            entry.slotIdx = SIZE_MAX;
        }
    }

    static void orPageRange(std::array<uint64_t, 8> &bits, uint32_t startPage, uint32_t count) noexcept
    {
        if (count == 0u)
            return;
        if (count >= 512u)
        {
            bits.fill(~0ull);
            return;
        }
        uint32_t s = startPage & 511u;
        uint32_t n = count;
        while (n > 0u)
        {
            const uint32_t w = s >> 6u;
            const uint32_t b = s & 63u;
            const uint32_t take = std::min<uint32_t>(n, 64u - b);
            const uint64_t mask = (take == 64u) ? ~0ull : (((1ull << take) - 1ull) << b);
            bits[w] |= mask;
            s = (s + take) & 511u;
            n -= take;
        }
    }

    static bool pageSpanHitsBits(const std::array<uint64_t, 8> &bits, uint32_t startPage, uint32_t endPage) noexcept
    {
        if (endPage <= startPage)
            return false;
        uint32_t n = endPage - startPage;
        if (n >= 512u)
        {
            for (uint64_t v : bits)
            {
                if (v != 0ull)
                    return true;
            }
            return false;
        }
        uint32_t s = startPage & 511u;
        while (n > 0u)
        {
            const uint32_t w = s >> 6u;
            const uint32_t b = s & 63u;
            const uint32_t take = std::min<uint32_t>(n, 64u - b);
            const uint64_t mask = (take == 64u) ? ~0ull : (((1ull << take) - 1ull) << b);
            if ((bits[w] & mask) != 0ull)
                return true;
            s = (s + take) & 511u;
            n -= take;
        }
        return false;
    }

    void markCtGpuOwnedRectUnlocked(ColorTarget &ct, uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh, bool canRetireOverlap = false) noexcept
    {
        if (ct.gpuSeq <= ct.syncedGpuSeq || rw == 0u || rh == 0u)
            return;

        if (lastMarkedCt != &ct)
        {
            ct.lastMarkedValid = false;
            lastMarkedCt = &ct;
        }
        ++globalCtWriteSeq;
        ct.checkedOverlapSeq = globalCtWriteSeq;

        const uint32_t newMaxY = std::clamp<uint32_t>(std::max<uint32_t>(ct.drawnMaxY, ry + rh), 32u, ct.logicalH);
        if (newMaxY > ct.drawnMaxY)
        {
            ct.drawnMaxY = newMaxY;
            ct.pageCount = computeTargetPageCount(ct.fbw, ct.drawnMaxY, ct.psm);
            orPageRange(ctRangePages, ct.fbpPages, ct.pageCount);
        }
        orPageRange(dirtyCtPages, ct.fbpPages, ct.pageCount);
        hasDirtyCt = true;

        std::vector<ColorTarget *> overlappingDirty;
        if (canRetireOverlap && pageSpanHitsBits(dirtyCtPages, ct.fbpPages, ct.fbpPages + ct.pageCount))
        {
            for (auto &kv : colorTargets)
            {
                ColorTarget &other = kv.second;
                if (&other != &ct && other.gpuSeq > other.syncedGpuSeq &&
                    pageSpansOverlap(ct.fbpPages, ct.fbpPages + ct.pageCount, other.fbpPages, other.fbpPages + other.pageCount))
                {
                    overlappingDirty.push_back(&other);
                }
            }
        }

        const uint32_t x1 = rx + rw;
        const uint32_t y1 = ry + rh;
        if (overlappingDirty.empty() &&
            ct.lastMarkedValid &&
            ct.lastMarkedFbw == ct.fbw &&
            ct.lastMarkedPsm == ct.psm &&
            rx >= ct.lastMarkedX0 && x1 <= ct.lastMarkedX1 &&
            ry >= ct.lastMarkedY0 && y1 <= ct.lastMarkedY1)
        {
            return;
        }

        std::array<uint64_t, 8> touchedPages{};
        auto markSpan = [&](uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh)
        {
            if (sw == 0u || sh == 0u)
                return;
            forEachRectColumn(ct.fbpPages << 5u, ct.fbw, ct.psm, sx, sy, sw, sh, [&](uint32_t col) -> bool {
                const uint32_t wIdx = col >> 6u;
                const uint64_t bit = 1ull << (col & 63u);
                const uint32_t p = col >> 7u;
                ct.ownedColBits[wIdx] |= bit;
                gpuOwnedColBits[wIdx] |= bit;
                ct.ownedPageBits[p >> 6u] |= (1ull << (p & 63u));
                gpuOwnedPageBits[p >> 6u] |= (1ull << (p & 63u));
                colWriteSeq[col] = ct.gpuSeq;
                if (!ct.partialCpuColByteMask.empty())
                    ct.partialCpuColByteMask.erase(col);
                if (!overlappingDirty.empty())
                {
                    touchedPages[p >> 6u] |= (1ull << (p & 63u));
                    for (ColorTarget *other : overlappingDirty)
                    {
                        other->ownedColBits[wIdx] &= ~bit;
                        if (!other->partialCpuColByteMask.empty())
                            other->partialCpuColByteMask.erase(col);
                    }
                }
                return true;
            });
        };

        uint32_t pw = 64u, ph = 32u;
        psmPageExtent(ct.psm, pw, ph);
        const uint32_t xPageFirst = (rx + pw - 1u) / pw;
        const uint32_t xPageEnd = x1 / pw;
        const uint32_t yPageFirst = (ry + ph - 1u) / ph;
        const uint32_t yPageEnd = y1 / ph;
        const bool hasInterior = (xPageEnd > xPageFirst) && (yPageEnd > yPageFirst) && ((ct.fbw * 64u) % pw == 0u);
        if (hasInterior)
        {
            const uint32_t pagesPerRow = std::max<uint32_t>((ct.fbw * 64u) / pw, 1u);
            for (uint32_t py = yPageFirst; py < yPageEnd; ++py)
            {
                const uint32_t rowBase = ct.fbpPages + py * pagesPerRow;
                for (uint32_t px = xPageFirst; px < xPageEnd; ++px)
                {
                    const uint32_t p = (rowBase + px) & 511u;
                    ct.ownedColBits[p * 2u] = ~0ull;
                    ct.ownedColBits[p * 2u + 1u] = ~0ull;
                    gpuOwnedColBits[p * 2u] = ~0ull;
                    gpuOwnedColBits[p * 2u + 1u] = ~0ull;
                    const uint64_t pBit = 1ull << (p & 63u);
                    ct.ownedPageBits[p >> 6u] |= pBit;
                    gpuOwnedPageBits[p >> 6u] |= pBit;
                    const uint32_t baseC = p << 7u;
                    for (uint32_t ci = 0u; ci < 128u; ++ci)
                    {
                        colWriteSeq[baseC + ci] = ct.gpuSeq;
                        if (!ct.partialCpuColByteMask.empty())
                            ct.partialCpuColByteMask.erase(baseC + ci);
                    }
                    if (!overlappingDirty.empty())
                    {
                        for (ColorTarget *other : overlappingDirty)
                        {
                            other->ownedColBits[p * 2u] = 0ull;
                            other->ownedColBits[p * 2u + 1u] = 0ull;
                            other->ownedPageBits[p >> 6u] &= ~pBit;
                            if (!other->partialCpuColByteMask.empty())
                            {
                                for (uint32_t ci = 0u; ci < 128u; ++ci)
                                    other->partialCpuColByteMask.erase(baseC + ci);
                            }
                        }
                    }
                }
            }
            const uint32_t ix0 = xPageFirst * pw;
            const uint32_t ix1 = xPageEnd * pw;
            const uint32_t iy0 = yPageFirst * ph;
            const uint32_t iy1 = yPageEnd * ph;
            markSpan(rx, ry, rw, iy0 - ry);
            markSpan(rx, iy1, rw, y1 - iy1);
            markSpan(rx, iy0, ix0 - rx, iy1 - iy0);
            markSpan(ix1, iy0, x1 - ix1, iy1 - iy0);
        }
        else
        {
            markSpan(rx, ry, rw, rh);
        }

        if (!overlappingDirty.empty())
        {
            bool anyRetired = false;
            for (ColorTarget *other : overlappingDirty)
            {
                other->allColsGpuOwned = false;
                other->lastMarkedValid = false;
                for (uint32_t w = 0u; w < 8u; ++w)
                {
                    uint64_t tMask = touchedPages[w];
                    while (tMask != 0ull)
                    {
#if defined(_MSC_VER)
                        unsigned long idx = 0ul;
                        _BitScanForward64(&idx, tMask);
                        const uint32_t b = static_cast<uint32_t>(idx);
#else
                        const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(tMask));
#endif
                        const uint32_t p = (w << 6u) + b;
                        if ((other->ownedColBits[p * 2u] | other->ownedColBits[p * 2u + 1u]) == 0ull)
                            other->ownedPageBits[w] &= ~(1ull << b);
                        tMask &= (tMask - 1ull);
                    }
                }
                if (!pageSpanHitsBits(other->ownedPageBits, other->fbpPages, other->fbpPages + other->pageCount))
                {
                    other->syncedGpuSeq = other->gpuSeq;
                    other->markedPageCount = 0u;
                    other->partialCpuColByteMask.clear();
                    anyRetired = true;
                }
            }
            if (anyRetired)
                recomputeDirtyCtPagesUnlocked();
        }

        if (!ct.lastMarkedValid || ct.lastMarkedFbw != ct.fbw || ct.lastMarkedPsm != ct.psm ||
            (rx <= ct.lastMarkedX0 && x1 >= ct.lastMarkedX1 && ry <= ct.lastMarkedY0 && y1 >= ct.lastMarkedY1))
        {
            ct.lastMarkedValid = true;
            ct.lastMarkedX0 = rx;
            ct.lastMarkedY0 = ry;
            ct.lastMarkedX1 = x1;
            ct.lastMarkedY1 = y1;
            ct.lastMarkedFbw = ct.fbw;
            ct.lastMarkedPsm = ct.psm;
        }
        ct.markedPageCount = ct.pageCount;
    }

    bool colWordsHitGpuOwnedUnlocked(const std::vector<ColWordMask> &words) const noexcept
    {
        for (const ColWordMask &cw : words)
        {
            if ((gpuOwnedColBits[cw.wordIdx] & cw.mask) != 0ull)
                return true;
        }
        return false;
    }

    void recomputeDirtyCtPagesUnlocked() noexcept
    {
        dirtyCtPages.fill(0ull);
        gpuOwnedPageBits.fill(0ull);
        gpuOwnedColBits.fill(0ull);
        hasDirtyCt = false;
        lastMarkedCt = nullptr;
        for (auto &kv : colorTargets)
        {
            ColorTarget &ct = kv.second;
            if (ct.gpuSeq > ct.syncedGpuSeq)
            {
                orPageRange(dirtyCtPages, ct.fbpPages, ct.pageCount);
                hasDirtyCt = true;
                for (uint32_t w = 0u; w < 8u; ++w)
                {
                    uint64_t pMask = ct.ownedPageBits[w];
                    while (pMask != 0ull)
                    {
#if defined(_MSC_VER)
                        unsigned long idx = 0ul;
                        _BitScanForward64(&idx, pMask);
                        const uint32_t b = static_cast<uint32_t>(idx);
#else
                        const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(pMask));
#endif
                        const uint32_t p = (w << 6u) + b;
                        const uint32_t baseC = p << 7u;
                        uint64_t lo = ct.ownedColBits[p * 2u];
                        uint64_t hi = ct.ownedColBits[p * 2u + 1u];
                        auto isFullCpuOverride = [&](uint32_t col) noexcept -> bool {
                            if (colCpuSeq[col] <= ct.gpuSeq)
                                return false;
                            if (!ct.partialCpuColByteMask.empty())
                            {
                                auto pit = ct.partialCpuColByteMask.find(col);
                                if (pit != ct.partialCpuColByteMask.end() && pit->second != ~0ull)
                                    return false;
                            }
                            return true;
                        };
                        for (uint32_t c = 0u; c < 64u; ++c)
                        {
                            if ((lo & (1ull << c)) != 0ull && isFullCpuOverride(baseC + c))
                                lo &= ~(1ull << c);
                            if ((hi & (1ull << c)) != 0ull && isFullCpuOverride(baseC + 64u + c))
                                hi &= ~(1ull << c);
                        }
                        ct.ownedColBits[p * 2u] = lo;
                        ct.ownedColBits[p * 2u + 1u] = hi;
                        if ((lo | hi) != 0ull)
                        {
                            gpuOwnedColBits[p * 2u] |= lo;
                            gpuOwnedColBits[p * 2u + 1u] |= hi;
                            gpuOwnedPageBits[w] |= (1ull << b);
                        }
                        else
                        {
                            ct.ownedPageBits[w] &= ~(1ull << b);
                        }
                        pMask &= (pMask - 1ull);
                    }
                }
                ct.markedPageCount = ct.pageCount;
            }
            else
            {
                ct.ownedPageBits.fill(0ull);
                ct.ownedColBits.fill(0ull);
                ct.partialCpuColByteMask.clear();
                ct.allColsGpuOwned = false;
                ct.lastMarkedValid = false;
                ct.markedPageCount = 0u;
            }
        }
    }

    void clearPendingBatchesUnlocked() noexcept
    {
        pendingDraws.clear();
        pendingVerts.clear();
        pendingTexArena.clear();
        pendingTexSpans.clear();
        pendingTexIndex.clear();
        pendingCachedTexTouches = 0u;
        pendingWritePages.fill(0ull);
        pendingReadPages.fill(0ull);
        lastFast.valid = false;
        if (++pendingBatchGen == 0ull)
        {
            fbpPendingGen.fill(0ull);
            for (TexCacheSlot &slot : texCache)
                slot.lastPendingBatchGen = 0u;
            pendingBatchGen = 1ull;
        }
    }

    void pngDumpWorkerLoop()
    {
        for (;;)
        {
            PendingPngDump job{};
            {
                std::unique_lock<std::mutex> lk(pngDumpMutex);
                pngDumpCv.wait(lk, [this]() { return pngDumpStop || !pngDumpQueue.empty(); });
                if (pngDumpQueue.empty())
                {
                    if (pngDumpStop)
                        break;
                    continue;
                }
                job = std::move(pngDumpQueue.front());
                pngDumpQueue.pop_front();
                pngDumpInFlight = true;
            }

            std::error_code ec;
            if (!std::filesystem::exists(job.path, ec) || ec)
            {
                if (ps2x_png::savePngRgba8(job.path.c_str(), job.width, job.height, job.rgba.data()))
                {
                    texDumpedCountVal.fetch_add(1u, std::memory_order_relaxed);
                }
            }

            {
                std::lock_guard<std::mutex> lk(pngDumpMutex);
                pngDumpInFlight = false;
                if (pngDumpQueue.empty())
                    pngDumpDoneCv.notify_all();
            }
        }
    }

    void ensurePngDumpWorkerStartedUnlocked()
    {
        if (!pngDumpThread.joinable())
        {
            {
                std::lock_guard<std::mutex> lk(pngDumpMutex);
                pngDumpStop = false;
            }
            pngDumpThread = std::thread([this]() { pngDumpWorkerLoop(); });
        }
    }

    bool enqueuePngDumpUnlocked(PendingPngDump &&job)
    {
        ensurePngDumpWorkerStartedUnlocked();
        bool enqueued = false;
        {
            std::lock_guard<std::mutex> lk(pngDumpMutex);
            if (!pngDumpStop && pngDumpQueue.size() < kMaxPendingPngDumps)
            {
                pngDumpQueue.push_back(std::move(job));
                enqueued = true;
            }
        }
        if (enqueued)
            pngDumpCv.notify_one();
        return enqueued;
    }

    void flushPngDumpQueue() const noexcept
    {
        try
        {
            std::unique_lock<std::mutex> lk(pngDumpMutex);
            pngDumpDoneCv.wait(lk, [this]() { return pngDumpQueue.empty() && !pngDumpInFlight; });
        }
        catch (...)
        {
        }
    }

    void stopAndJoinPngDumpWorker()
    {
        {
            std::lock_guard<std::mutex> lk(pngDumpMutex);
            pngDumpStop = true;
        }
        pngDumpCv.notify_all();
        if (pngDumpThread.joinable())
            pngDumpThread.join();
        {
            std::lock_guard<std::mutex> lk(pngDumpMutex);
            pngDumpStop = false;
            pngDumpInFlight = false;
        }
    }

    void clearTexPackRamCacheUnlocked()
    {
        texPackRamMap.clear();
        texPackRamLru.clear();
        texPackRamBytes = 0u;
    }

    void scanTexturePackDirUnlocked(const std::string &dir)
    {
        texPackDirStr = dir;
        texPackFiles.clear();
        texPackLoadedHashes.clear();
        texPackLoadedCountVal = 0u;
        clearTexPackRamCacheUnlocked();
        texPackActive = false;
        if (!dir.empty())
        {
            std::error_code ec;
            const std::filesystem::path root(dir);
            if (std::filesystem::exists(root, ec) && std::filesystem::is_directory(root, ec) && !ec)
            {
                std::filesystem::recursive_directory_iterator it(
                    root, std::filesystem::directory_options::skip_permission_denied, ec);
                std::filesystem::recursive_directory_iterator end;
                for (; !ec && it != end; it.increment(ec))
                {
                    std::error_code fileEc;
                    if (!it->is_regular_file(fileEc) || fileEc)
                        continue;
                    const std::filesystem::path p = it->path();
                    std::string ext = p.extension().string();
                    for (char &c : ext)
                        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (ext != ".png")
                        continue;
                    uint64_t hashVal = 0u;
                    if (parseHexHashPrefix16(p.stem().string(), hashVal))
                    {
                        texPackFiles[hashVal] = p;
                    }
                }
            }
            texPackActive = !texPackFiles.empty();
        }
        ++texPackGen;
        if (ready)
        {
            recordPendingDrawsUnlocked();
            submitAndWaitUnlocked();
            for (auto &slot : texCache)
            {
                if (slot.valid && slot.img.image != VK_NULL_HANDLE)
                {
                    if (texPoolCount < kTexPoolMaxImages)
                    {
                        texImagePool[packTexPoolKey(slot.img.width, slot.img.height, slot.img.mipLevels)].push_back(slot.img);
                        ++texPoolCount;
                    }
                    else
                    {
                        destroyAllocatedImage(slot.img);
                    }
                }
                slot = {};
            }
            texCacheMap.clear();
            texEvictCursor = 0u;
            resetPersistentTexDescsAfterWaitUnlocked();
        }
        resetDecodeSeqCacheUnlocked();
        resetLastTexCachesUnlocked();
        lastFast.valid = false;
        hasLastPresentCache = false;
#if defined(_WIN32)
        hasLastSharedGlCache = false;
        sharedGlHasPrev = false;
        for (SharedGlSlot &slot : sharedGlSlots)
            slot.hasContent = false;
#endif
    }

    void configureTextureDumpDirUnlocked(const std::string &dir)
    {
        flushPngDumpQueue();
        texDumpDirStr = dir;
        texDumpedHashes.clear();
        texDumpedCountVal.store(0u, std::memory_order_relaxed);
        texDumpActive = false;
        if (!dir.empty())
        {
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(dir), ec);
            if (!ec)
                texDumpActive = true;
        }
        if (texDumpActive && ready)
        {
            // Evict cached textures so textures already uploaded can be dumped cleanly on next use
            recordPendingDrawsUnlocked();
            submitAndWaitUnlocked();
            for (auto &slot : texCache)
            {
                if (slot.valid && slot.img.image != VK_NULL_HANDLE)
                {
                    if (texPoolCount < kTexPoolMaxImages)
                    {
                        texImagePool[packTexPoolKey(slot.img.width, slot.img.height, slot.img.mipLevels)].push_back(slot.img);
                        ++texPoolCount;
                    }
                    else
                    {
                        destroyAllocatedImage(slot.img);
                    }
                }
                slot = {};
            }
            texCacheMap.clear();
            texEvictCursor = 0u;
            resetPersistentTexDescsAfterWaitUnlocked();
            resetDecodeSeqCacheUnlocked();
            resetLastTexCachesUnlocked();
            lastFast.valid = false;
        }
    }

    explicit Impl(uint32_t initialScale, uint32_t initialMsaa)
        : scale(clampScaleFactor(initialScale)),
          scaleX(clampScaleFactor(initialScale)),
          requestedMsaaSamples(clampRequestedMsaa(initialMsaa))
    {
        initVulkan();
        if (const char *packEnv = std::getenv("DOTHACK_TEXTURE_PACK"); packEnv && packEnv[0] != '\0')
            scanTexturePackDirUnlocked(packEnv);
        if (const char *dumpEnv = std::getenv("DOTHACK_DUMP_TEXTURES"); dumpEnv && dumpEnv[0] != '\0')
            configureTextureDumpDirUnlocked(dumpEnv);
    }

    ~Impl()
    {
        destroyVulkan();
    }

    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) const
    {
        for (uint32_t i = 0u; i < memProps.memoryTypeCount; ++i)
        {
            if ((typeBits & (1u << i)) != 0u &&
                (memProps.memoryTypes[i].propertyFlags & (required | preferred)) == (required | preferred))
                return i;
        }
        for (uint32_t i = 0u; i < memProps.memoryTypeCount; ++i)
        {
            if ((typeBits & (1u << i)) != 0u &&
                (memProps.memoryTypes[i].propertyFlags & required) == required)
                return i;
        }
        return UINT32_MAX;
    }

    bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                      VkBuffer &outBuf, VkDeviceMemory &outMem, void **outMapped,
                      VkMemoryPropertyFlags preferredProps = 0u)
    {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = size;
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &bci, nullptr, &outBuf) != VK_SUCCESS)
            return false;

        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, outBuf, &req);
        const uint32_t memType = findMemoryType(req.memoryTypeBits, props, preferredProps);
        if (memType == UINT32_MAX)
        {
            vkDestroyBuffer(device, outBuf, nullptr);
            outBuf = VK_NULL_HANDLE;
            return false;
        }

        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = memType;
        if (vkAllocateMemory(device, &mai, nullptr, &outMem) != VK_SUCCESS)
        {
            vkDestroyBuffer(device, outBuf, nullptr);
            outBuf = VK_NULL_HANDLE;
            return false;
        }
        if (vkBindBufferMemory(device, outBuf, outMem, 0u) != VK_SUCCESS)
        {
            vkFreeMemory(device, outMem, nullptr);
            vkDestroyBuffer(device, outBuf, nullptr);
            outBuf = VK_NULL_HANDLE;
            outMem = VK_NULL_HANDLE;
            return false;
        }
        if (outMapped)
        {
            if (vkMapMemory(device, outMem, 0u, size, 0u, outMapped) != VK_SUCCESS)
            {
                vkFreeMemory(device, outMem, nullptr);
                vkDestroyBuffer(device, outBuf, nullptr);
                outBuf = VK_NULL_HANDLE;
                outMem = VK_NULL_HANDLE;
                return false;
            }
        }
        return true;
    }

    bool createImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                     VkImageAspectFlags aspect, AllocatedImage &out,
                     VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
                     uint32_t mipLevels = 1u)
    {
        const uint32_t effMips = (samples == VK_SAMPLE_COUNT_1_BIT && mipLevels > 1u) ? mipLevels : 1u;
        out = {};
        out.width = w;
        out.height = h;
        out.mipLevels = effMips;
        out.samples = samples;
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {w, h, 1u};
        ici.mipLevels = effMips;
        ici.arrayLayers = 1u;
        ici.samples = samples;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = usage | ((effMips > 1u) ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u);
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(device, &ici, nullptr, &out.image) != VK_SUCCESS)
            return false;

        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, out.image, &req);
        const uint32_t memType = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u);
        if (memType == UINT32_MAX)
        {
            destroyAllocatedImage(out);
            return false;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = memType;
        if (vkAllocateMemory(device, &mai, nullptr, &out.memory) != VK_SUCCESS ||
            vkBindImageMemory(device, out.image, out.memory, 0u) != VK_SUCCESS)
        {
            destroyAllocatedImage(out);
            return false;
        }

        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = out.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.subresourceRange.aspectMask = aspect;
        ivci.subresourceRange.levelCount = effMips;
        ivci.subresourceRange.layerCount = 1u;
        if (vkCreateImageView(device, &ivci, nullptr, &out.view) != VK_SUCCESS)
        {
            destroyAllocatedImage(out);
            return false;
        }
        return true;
    }

    void destroyAllocatedImage(AllocatedImage &img)
    {
        if (!device)
        {
            img = {};
            return;
        }
        if (img.view != VK_NULL_HANDLE && vkDestroyImageView)
            vkDestroyImageView(device, img.view, nullptr);
        if (img.image != VK_NULL_HANDLE && vkDestroyImage)
            vkDestroyImage(device, img.image, nullptr);
        if (img.memory != VK_NULL_HANDLE && vkFreeMemory)
            vkFreeMemory(device, img.memory, nullptr);
        img = {};
    }

    void initVulkan()
    {
        if (volkInitialize() != VK_SUCCESS)
            return;

        uint32_t requestedApiVersion = VK_API_VERSION_1_0;
#if defined(_WIN32)
        if (!isGlInteropDisabledByEnv() && vkEnumerateInstanceVersion != nullptr)
        {
            uint32_t loaderVer = VK_API_VERSION_1_0;
            if (vkEnumerateInstanceVersion(&loaderVer) == VK_SUCCESS && loaderVer >= VK_API_VERSION_1_1)
                requestedApiVersion = VK_API_VERSION_1_1;
        }
#endif
        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "PS2Recomp";
        appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.pEngineName = "PS2RecompGS";
        appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.apiVersion = requestedApiVersion;

        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &appInfo;
        if (!vkCreateInstance || vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE)
            return;
        volkLoadInstance(instance);

        uint32_t gpuCount = 0u;
        if (!vkEnumeratePhysicalDevices ||
            !vkGetPhysicalDeviceProperties ||
            !vkGetPhysicalDeviceFeatures ||
            !vkGetPhysicalDeviceQueueFamilyProperties ||
            !vkGetPhysicalDeviceMemoryProperties ||
            !vkGetPhysicalDeviceFormatProperties ||
            !vkCreateDevice ||
            !vkGetDeviceProcAddr ||
            vkEnumeratePhysicalDevices(instance, &gpuCount, nullptr) != VK_SUCCESS ||
            gpuCount == 0u)
        {
            destroyVulkan();
            return;
        }
        std::vector<VkPhysicalDevice> gpus(gpuCount);
        if (vkEnumeratePhysicalDevices(instance, &gpuCount, gpus.data()) != VK_SUCCESS || gpuCount == 0u)
        {
            destroyVulkan();
            return;
        }
        gpus.resize(gpuCount);

        int bestScore = -1;
        uint32_t bestQueue = 0u;
        VkPhysicalDevice bestGpu = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties bestProps{};
        VkPhysicalDeviceFeatures bestFeatures{};

        for (VkPhysicalDevice gpu : gpus)
        {
            VkPhysicalDeviceProperties props{};
            VkPhysicalDeviceFeatures feats{};
            vkGetPhysicalDeviceProperties(gpu, &props);
            vkGetPhysicalDeviceFeatures(gpu, &feats);
            if (!feats.dualSrcBlend)
                continue;

            uint32_t qfCount = 0u;
            vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qfCount, nullptr);
            std::vector<VkQueueFamilyProperties> qfs(qfCount);
            vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qfCount, qfs.data());
            uint32_t foundQ = UINT32_MAX;
            for (uint32_t qi = 0u; qi < qfCount; ++qi)
            {
                if ((qfs[qi].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT)) ==
                    (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT))
                {
                    foundQ = qi;
                    break;
                }
            }
            if (foundQ == UINT32_MAX)
                continue;

            int score = 10;
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
                score += 100;
            else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
                score += 60;
            else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU)
                score += 30;
            if (feats.samplerAnisotropy)
                score += 5;
            if (score > bestScore)
            {
                bestScore = score;
                bestQueue = foundQ;
                bestGpu = gpu;
                bestProps = props;
                bestFeatures = feats;
            }
        }

        if (bestGpu == VK_NULL_HANDLE)
        {
            destroyVulkan();
            return;
        }

        physicalDevice = bestGpu;
        physProps = bestProps;
        deviceNameStr = physProps.deviceName;
        queueFamilyIndex = bestQueue;
        vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
        hasAnisotropy = (bestFeatures.samplerAnisotropy == VK_TRUE && physProps.limits.maxSamplerAnisotropy >= 2.0f);
        maxSupportedAniso = computeMaxAnisoLevel(hasAnisotropy, physProps.limits.maxSamplerAnisotropy);
        activeAnisoLevel = std::min(requestedAnisoLevel, maxSupportedAniso);
        VkFormatProperties d32Props{};
        vkGetPhysicalDeviceFormatProperties(physicalDevice, VK_FORMAT_D32_SFLOAT, &d32Props);
        supportsDepthBlit = (d32Props.optimalTilingFeatures & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) ==
                            (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT);
        VkFormatProperties rgba8Props{};
        vkGetPhysicalDeviceFormatProperties(physicalDevice, VK_FORMAT_R8G8B8A8_UNORM, &rgba8Props);
        const VkFormatFeatureFlags mipFeat = VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                             VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                             VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        supportsLinearBlit = (rgba8Props.optimalTilingFeatures & mipFeat) == mipFeat;

        supportedMsaaMask = VK_SAMPLE_COUNT_1_BIT;
        const bool d32CanSample = (d32Props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0u;
        supportsD32Sampled = d32CanSample;
        if (d32CanSample && vkGetPhysicalDeviceImageFormatProperties)
        {
            VkImageFormatProperties colorImgProps{};
            VkImageFormatProperties depthImgProps{};
            const VkResult cr = vkGetPhysicalDeviceImageFormatProperties(
                physicalDevice, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                0u, &colorImgProps);
            const VkResult dr = vkGetPhysicalDeviceImageFormatProperties(
                physicalDevice, VK_FORMAT_D32_SFLOAT, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                0u, &depthImgProps);
            supportsD32Sampled = (dr == VK_SUCCESS) && ((depthImgProps.sampleCounts & VK_SAMPLE_COUNT_1_BIT) != 0u);
            if (cr == VK_SUCCESS && dr == VK_SUCCESS)
            {
                const VkSampleCountFlags common =
                    physProps.limits.framebufferColorSampleCounts &
                    physProps.limits.framebufferDepthSampleCounts &
                    colorImgProps.sampleCounts &
                    depthImgProps.sampleCounts;
                supportedMsaaMask = VK_SAMPLE_COUNT_1_BIT | (common & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT));
            }
        }
        scaleX = computeScaleX(scale, displayAspect, physProps.limits.maxImageDimension2D);

        const float queuePrio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = queueFamilyIndex;
        qci.queueCount = 1u;
        qci.pQueuePriorities = &queuePrio;

        VkPhysicalDeviceFeatures enabledFeats{};
        enabledFeats.dualSrcBlend = VK_TRUE;
        enabledFeats.samplerAnisotropy = hasAnisotropy ? VK_TRUE : VK_FALSE;

        std::vector<const char *> enabledDeviceExts;
        bool requestedWin32InteropExts = false;
#if defined(_WIN32)
        if (!isGlInteropDisabledByEnv() &&
            requestedApiVersion >= VK_API_VERSION_1_1 &&
            physProps.apiVersion >= VK_API_VERSION_1_1 &&
            vkEnumerateDeviceExtensionProperties != nullptr)
        {
            uint32_t extCount = 0u;
            if (vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0u)
            {
                std::vector<VkExtensionProperties> extProps(extCount);
                if (vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extCount, extProps.data()) == VK_SUCCESS)
                {
                    bool hasExtMemWin32 = false;
                    bool hasExtSemWin32 = false;
                    for (const VkExtensionProperties &ep : extProps)
                    {
                        if (std::strcmp(ep.extensionName, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) == 0)
                            hasExtMemWin32 = true;
                        else if (std::strcmp(ep.extensionName, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME) == 0)
                            hasExtSemWin32 = true;
                    }
                    if (hasExtMemWin32 && hasExtSemWin32)
                    {
                        enabledDeviceExts.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
                        enabledDeviceExts.push_back(VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);
                        requestedWin32InteropExts = true;
                    }
                }
            }
        }
#endif

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1u;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<uint32_t>(enabledDeviceExts.size());
        dci.ppEnabledExtensionNames = enabledDeviceExts.empty() ? nullptr : enabledDeviceExts.data();
        dci.pEnabledFeatures = &enabledFeats;
        if (vkCreateDevice(physicalDevice, &dci, nullptr, &device) != VK_SUCCESS || device == VK_NULL_HANDLE)
        {
            destroyVulkan();
            return;
        }
        volkLoadDevice(device);
#if defined(_WIN32)
        if (requestedWin32InteropExts)
        {
            pfnGetMemoryWin32HandleKHR = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(
                vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandleKHR"));
            pfnGetSemaphoreWin32HandleKHR = reinterpret_cast<PFN_vkGetSemaphoreWin32HandleKHR>(
                vkGetDeviceProcAddr(device, "vkGetSemaphoreWin32HandleKHR"));
            supportsWin32ExternalInterop =
                (pfnGetMemoryWin32HandleKHR != nullptr &&
                 pfnGetSemaphoreWin32HandleKHR != nullptr &&
                 vkCreateSemaphore != nullptr &&
                 vkDestroySemaphore != nullptr);
        }
#endif
        if (!vkGetDeviceQueue ||
            !vkDeviceWaitIdle ||
            !vkDestroyDevice ||
            !vkCreateCommandPool ||
            !vkDestroyCommandPool ||
            !vkAllocateCommandBuffers ||
            !vkResetCommandBuffer ||
            !vkBeginCommandBuffer ||
            !vkEndCommandBuffer ||
            !vkQueueSubmit ||
            !vkCreateFence ||
            !vkDestroyFence ||
            !vkWaitForFences ||
            !vkResetFences ||
            !vkCreateRenderPass ||
            !vkDestroyRenderPass ||
            !vkCreateDescriptorSetLayout ||
            !vkDestroyDescriptorSetLayout ||
            !vkCreatePipelineLayout ||
            !vkDestroyPipelineLayout ||
            !vkCreateDescriptorPool ||
            !vkDestroyDescriptorPool ||
            !vkResetDescriptorPool ||
            !vkAllocateDescriptorSets ||
            !vkUpdateDescriptorSets ||
            !vkCreateShaderModule ||
            !vkDestroyShaderModule ||
            !vkCreateGraphicsPipelines ||
            !vkDestroyPipeline ||
            !vkCreateSampler ||
            !vkDestroySampler ||
            !vkCreateFramebuffer ||
            !vkDestroyFramebuffer ||
            !vkCreateBuffer ||
            !vkDestroyBuffer ||
            !vkGetBufferMemoryRequirements ||
            !vkCreateImage ||
            !vkDestroyImage ||
            !vkGetImageMemoryRequirements ||
            !vkCreateImageView ||
            !vkDestroyImageView ||
            !vkAllocateMemory ||
            !vkFreeMemory ||
            !vkBindBufferMemory ||
            !vkBindImageMemory ||
            !vkMapMemory ||
            !vkCmdBeginRenderPass ||
            !vkCmdEndRenderPass ||
            !vkCmdBindPipeline ||
            !vkCmdBindDescriptorSets ||
            !vkCmdBindVertexBuffers ||
            !vkCmdPushConstants ||
            !vkCmdSetViewport ||
            !vkCmdSetScissor ||
            !vkCmdDraw ||
            !vkCmdPipelineBarrier ||
            !vkCmdCopyBufferToImage ||
            !vkCmdCopyImage ||
            !vkCmdCopyImageToBuffer ||
            !vkCmdBlitImage ||
            !vkCmdClearColorImage ||
            !vkCmdClearDepthStencilImage)
        {
            destroyVulkan();
            return;
        }
        vkGetDeviceQueue(device, queueFamilyIndex, 0u, &queue);
        if (queue == VK_NULL_HANDLE)
        {
            destroyVulkan();
            return;
        }

        if (!vkCmdResolveImage || !vkCmdClearAttachments)
            supportedMsaaMask = VK_SAMPLE_COUNT_1_BIT;
        maxSupportedMsaaSamples = resolveSupportedMsaa(4u, supportedMsaaMask);
        activeMsaaSamples = resolveSupportedMsaa(requestedMsaaSamples, supportedMsaaMask);

        // Load optional disk-backed VkPipelineCache (graceful degradation if unsupported or unreadable)
        if (vkCreatePipelineCache && vkDestroyPipelineCache)
        {
            pipelineCachePath = resolvePipelineCachePath();
            std::vector<uint8_t> initialData;
            if (!pipelineCachePath.empty())
            {
                std::error_code ec;
                if (std::filesystem::is_regular_file(pipelineCachePath, ec) && !ec)
                {
                    std::ifstream ifs(pipelineCachePath, std::ios::binary | std::ios::ate);
                    if (ifs)
                    {
                        const std::streamoff totalSz = ifs.tellg();
                        if (totalSz > static_cast<std::streamoff>(sizeof(AppPipeCacheHeader)) &&
                            totalSz <= static_cast<std::streamoff>(64 * 1024 * 1024))
                        {
                            ifs.seekg(0, std::ios::beg);
                            AppPipeCacheHeader hdr{};
                            ifs.read(reinterpret_cast<char *>(&hdr), sizeof(hdr));
                            const uint32_t expectedSig = computeShaderSignature();
                            if (ifs &&
                                hdr.magic == 0x5043564Bu &&
                                hdr.version == 1u &&
                                hdr.vendorID == physProps.vendorID &&
                                hdr.deviceID == physProps.deviceID &&
                                hdr.driverVersion == physProps.driverVersion &&
                                hdr.shaderSig == expectedSig &&
                                std::memcmp(hdr.pipelineCacheUUID, physProps.pipelineCacheUUID, VK_UUID_SIZE) == 0)
                            {
                                const size_t bodySz = static_cast<size_t>(totalSz) - sizeof(AppPipeCacheHeader);
                                initialData.resize(bodySz);
                                ifs.read(reinterpret_cast<char *>(initialData.data()), static_cast<std::streamsize>(bodySz));
                                if (!ifs)
                                    initialData.clear();
                            }
                        }
                    }
                }
            }
            VkPipelineCacheCreateInfo pcci{};
            pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
            pcci.initialDataSize = initialData.size();
            pcci.pInitialData = initialData.empty() ? nullptr : initialData.data();
            if (vkCreatePipelineCache(device, &pcci, nullptr, &pipelineCache) != VK_SUCCESS)
            {
                pipelineCache = VK_NULL_HANDLE;
                initialData.clear();
                pcci.initialDataSize = 0u;
                pcci.pInitialData = nullptr;
                vkCreatePipelineCache(device, &pcci, nullptr, &pipelineCache);
            }
            pipelineCacheLoadedBytes = initialData.size();
        }

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = queueFamilyIndex;
        if (vkCreateCommandPool(device, &cpci, nullptr, &cmdPool) != VK_SUCCESS)
        {
            destroyVulkan();
            return;
        }

        std::array<VkCommandBuffer, kInFlightSlots> cmds{};
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = static_cast<uint32_t>(kInFlightSlots);
        if (vkAllocateCommandBuffers(device, &cbai, cmds.data()) != VK_SUCCESS)
        {
            destroyVulkan();
            return;
        }

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        for (size_t si = 0u; si < kInFlightSlots; ++si)
        {
            slots[si].cmd = cmds[si];
            slots[si].vtxBase = static_cast<VkDeviceSize>(si) * kVtxSlotBytes;
            slots[si].stageBase = static_cast<VkDeviceSize>(si) * stageSlotBytes;
            if (vkCreateFence(device, &fci, nullptr, &slots[si].fence) != VK_SUCCESS)
            {
                destroyVulkan();
                return;
            }
        }

        // Render passes (Color + Depth, LOAD/STORE) for 1x and supported MSAA sample counts (2x, 4x)
        for (uint8_t mode = 0u; mode < 3u; ++mode)
        {
            const VkSampleCountFlagBits samples = sampleBitsFromMode(mode);
            if (mode > 0u && (supportedMsaaMask & samples) == 0u)
                continue;

            VkAttachmentDescription atts[2]{};
            atts[0].format = VK_FORMAT_R8G8B8A8_UNORM;
            atts[0].samples = samples;
            atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            atts[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            atts[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

            atts[1].format = VK_FORMAT_D32_SFLOAT;
            atts[1].samples = samples;
            atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            atts[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

            VkAttachmentReference colorRef{0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            VkAttachmentReference depthRef{1u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
            VkSubpassDescription sub{};
            sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            sub.colorAttachmentCount = 1u;
            sub.pColorAttachments = &colorRef;
            sub.pDepthStencilAttachment = &depthRef;

            VkRenderPassCreateInfo rpci{};
            rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
            rpci.attachmentCount = 2u;
            rpci.pAttachments = atts;
            rpci.subpassCount = 1u;
            rpci.pSubpasses = &sub;
            if (vkCreateRenderPass(device, &rpci, nullptr, &renderPasses[mode]) != VK_SUCCESS)
            {
                if (mode == 0u)
                {
                    destroyVulkan();
                    return;
                }
                supportedMsaaMask &= ~samples;
                continue;
            }

            // Render-pass-compatible variant with color LOAD_OP_CLEAR (avoids loading stale MSAA color tiles on clear)
            atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateRenderPass(device, &rpci, nullptr, &clearColorRenderPasses[mode]) != VK_SUCCESS)
            {
                clearColorRenderPasses[mode] = VK_NULL_HANDLE;
            }

            if (mode > 0u)
            {
                VkAttachmentDescription dAtt{};
                dAtt.format = VK_FORMAT_D32_SFLOAT;
                dAtt.samples = samples;
                dAtt.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                dAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                dAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                dAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                dAtt.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                dAtt.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

                VkAttachmentReference dOnlyRef{0u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
                VkSubpassDescription dSub{};
                dSub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                dSub.colorAttachmentCount = 0u;
                dSub.pDepthStencilAttachment = &dOnlyRef;

                VkRenderPassCreateInfo drpci{};
                drpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
                drpci.attachmentCount = 1u;
                drpci.pAttachments = &dAtt;
                drpci.subpassCount = 1u;
                drpci.pSubpasses = &dSub;
                if (vkCreateRenderPass(device, &drpci, nullptr, &depthBlitRenderPasses[mode]) != VK_SUCCESS)
                {
                    supportedMsaaMask &= ~samples;
                }
                else
                {
                    dAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    dAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                    if (vkCreateRenderPass(device, &drpci, nullptr, &depthClearRenderPasses[mode]) != VK_SUCCESS)
                    {
                        depthClearRenderPasses[mode] = VK_NULL_HANDLE;
                    }
                }
            }
        }
        maxSupportedMsaaSamples = resolveSupportedMsaa(4u, supportedMsaaMask);
        activeMsaaSamples = resolveSupportedMsaa(requestedMsaaSamples, supportedMsaaMask);

        // Descriptor layout + pipeline layout (binding 0 = u_tex, binding 1 = u_dst)
        VkDescriptorSetLayoutBinding binds[2]{};
        binds[0].binding = 0u;
        binds[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binds[0].descriptorCount = 1u;
        binds[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        binds[1].binding = 1u;
        binds[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        binds[1].descriptorCount = 1u;
        binds[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo dslci{};
        dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslci.bindingCount = 2u;
        dslci.pBindings = binds;
        if (vkCreateDescriptorSetLayout(device, &dslci, nullptr, &descSetLayout) != VK_SUCCESS)
        {
            destroyVulkan();
            return;
        }

        VkPushConstantRange pcr{};
        pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        pcr.offset = 0u;
        pcr.size = sizeof(VkGsPushConstants);

        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1u;
        plci.pSetLayouts = &descSetLayout;
        plci.pushConstantRangeCount = 1u;
        plci.pPushConstantRanges = &pcr;
        if (vkCreatePipelineLayout(device, &plci, nullptr, &pipelineLayout) != VK_SUCCESS)
        {
            destroyVulkan();
            return;
        }

        VkDescriptorPoolSize poolSzs[2]{};
        poolSzs[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        poolSzs[0].descriptorCount = kMaxDescriptorsPerSlot * 2u;
        poolSzs[1].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        poolSzs[1].descriptorCount = kMaxDepthDescriptorsPerSlot;
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = kMaxDescriptorsPerSlot + kMaxDepthDescriptorsPerSlot;
        dpci.poolSizeCount = 2u;
        dpci.pPoolSizes = poolSzs;
        for (size_t si = 0u; si < kInFlightSlots; ++si)
        {
            if (vkCreateDescriptorPool(device, &dpci, nullptr, &slots[si].descPool) != VK_SUCCESS)
            {
                destroyVulkan();
                return;
            }
        }

        // Persistent descriptor pool for cached TexCacheSlot textures + dummyWhiteDescSet
        // (eliminates hundreds of per-frame vkAllocateDescriptorSets / vkUpdateDescriptorSets calls)
        VkDescriptorPoolSize persistPoolSz{};
        persistPoolSz.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        persistPoolSz.descriptorCount = (kMaxPersistentTexDescSets + 1u) * 2u;
        VkDescriptorPoolCreateInfo pdpci{};
        pdpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pdpci.maxSets = kMaxPersistentTexDescSets + 1u;
        pdpci.poolSizeCount = 1u;
        pdpci.pPoolSizes = &persistPoolSz;
        if (vkCreateDescriptorPool(device, &pdpci, nullptr, &persistentDescPool) != VK_SUCCESS)
        {
            persistentDescPool = VK_NULL_HANDLE;
        }

        // Shader modules
        VkShaderModuleCreateInfo smci{};
        smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = sizeof(kGsVertSpv);
        smci.pCode = kGsVertSpv;
        if (vkCreateShaderModule(device, &smci, nullptr, &vertModule) != VK_SUCCESS)
        {
            destroyVulkan();
            return;
        }
        smci.codeSize = sizeof(kGsFragSpv);
        smci.pCode = kGsFragSpv;
        if (vkCreateShaderModule(device, &smci, nullptr, &fragModule) != VK_SUCCESS)
        {
            destroyVulkan();
            return;
        }

        // MSAA Z32 depth blit shaders & pipelines (2x / 4x)
        if (maxSupportedMsaaSamples > 1u)
        {
            bool depthBlitOk = true;
            VkDescriptorSetLayoutBinding dBind{};
            dBind.binding = 0u;
            dBind.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            dBind.descriptorCount = 1u;
            dBind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            VkDescriptorSetLayoutCreateInfo dDslci{};
            dDslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            dDslci.bindingCount = 1u;
            dDslci.pBindings = &dBind;
            if (vkCreateDescriptorSetLayout(device, &dDslci, nullptr, &depthBlitDescSetLayout) != VK_SUCCESS)
                depthBlitOk = false;

            VkPushConstantRange dPcr{};
            dPcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            dPcr.offset = 0u;
            dPcr.size = sizeof(DepthBlitPushConstants);
            VkPipelineLayoutCreateInfo dPlci{};
            dPlci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            dPlci.setLayoutCount = 1u;
            dPlci.pSetLayouts = &depthBlitDescSetLayout;
            dPlci.pushConstantRangeCount = 1u;
            dPlci.pPushConstantRanges = &dPcr;
            if (depthBlitOk && vkCreatePipelineLayout(device, &dPlci, nullptr, &depthBlitPipelineLayout) != VK_SUCCESS)
                depthBlitOk = false;

            if (depthBlitOk)
            {
                smci.codeSize = sizeof(kDepthBlitVertSpv);
                smci.pCode = kDepthBlitVertSpv;
                if (vkCreateShaderModule(device, &smci, nullptr, &depthBlitVertModule) != VK_SUCCESS)
                    depthBlitOk = false;
            }
            if (depthBlitOk)
            {
                smci.codeSize = sizeof(kDepthBlitFragSpv);
                smci.pCode = kDepthBlitFragSpv;
                if (vkCreateShaderModule(device, &smci, nullptr, &depthBlitFragModule) != VK_SUCCESS)
                    depthBlitOk = false;
            }

            if (depthBlitOk)
            {
                for (uint8_t mode = 1u; mode < 3u; ++mode)
                {
                    const VkSampleCountFlagBits samples = sampleBitsFromMode(mode);
                    if ((supportedMsaaMask & samples) == 0u || depthBlitRenderPasses[mode] == VK_NULL_HANDLE)
                        continue;

                    VkPipelineShaderStageCreateInfo dStages[2]{};
                    dStages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                    dStages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
                    dStages[0].module = depthBlitVertModule;
                    dStages[0].pName = "main";
                    dStages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                    dStages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                    dStages[1].module = depthBlitFragModule;
                    dStages[1].pName = "main";

                    VkPipelineVertexInputStateCreateInfo dVi{};
                    dVi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

                    VkPipelineInputAssemblyStateCreateInfo dIa{};
                    dIa.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                    dIa.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

                    VkPipelineViewportStateCreateInfo dVp{};
                    dVp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                    dVp.viewportCount = 1u;
                    dVp.scissorCount = 1u;

                    VkPipelineRasterizationStateCreateInfo dRs{};
                    dRs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                    dRs.polygonMode = VK_POLYGON_MODE_FILL;
                    dRs.cullMode = VK_CULL_MODE_NONE;
                    dRs.frontFace = VK_FRONT_FACE_CLOCKWISE;
                    dRs.lineWidth = 1.0f;

                    VkPipelineMultisampleStateCreateInfo dMs{};
                    dMs.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                    dMs.rasterizationSamples = samples;

                    VkPipelineDepthStencilStateCreateInfo dDs{};
                    dDs.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
                    dDs.depthTestEnable = VK_TRUE;
                    dDs.depthWriteEnable = VK_TRUE;
                    dDs.depthCompareOp = VK_COMPARE_OP_ALWAYS;

                    VkPipelineColorBlendStateCreateInfo dCb{};
                    dCb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                    dCb.attachmentCount = 0u;

                    static const VkDynamicState dDynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
                    VkPipelineDynamicStateCreateInfo dDyn{};
                    dDyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
                    dDyn.dynamicStateCount = 2u;
                    dDyn.pDynamicStates = dDynStates;

                    VkGraphicsPipelineCreateInfo dGpci{};
                    dGpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                    dGpci.stageCount = 2u;
                    dGpci.pStages = dStages;
                    dGpci.pVertexInputState = &dVi;
                    dGpci.pInputAssemblyState = &dIa;
                    dGpci.pViewportState = &dVp;
                    dGpci.pRasterizationState = &dRs;
                    dGpci.pMultisampleState = &dMs;
                    dGpci.pDepthStencilState = &dDs;
                    dGpci.pColorBlendState = &dCb;
                    dGpci.pDynamicState = &dDyn;
                    dGpci.layout = depthBlitPipelineLayout;
                    dGpci.renderPass = depthBlitRenderPasses[mode];
                    dGpci.subpass = 0u;

                    if (vkCreateGraphicsPipelines(device, pipelineCache, 1u, &dGpci, nullptr, &depthBlitPipelines[mode]) != VK_SUCCESS)
                    {
                        depthBlitPipelines[mode] = VK_NULL_HANDLE;
                        supportedMsaaMask &= ~samples;
                    }
                    else
                    {
                        ++pipelineCacheNewPipelines;
                    }
                }
            }
            else
            {
                supportedMsaaMask = VK_SAMPLE_COUNT_1_BIT;
            }
            maxSupportedMsaaSamples = resolveSupportedMsaa(4u, supportedMsaaMask);
            activeMsaaSamples = resolveSupportedMsaa(requestedMsaaSamples, supportedMsaaMask);
        }

        // Samplers: (anisoTier<<5) | (useMips?16:0) | (aniso?8:0) | (linear?4:0) | (repeatU?2:0) | (repeatV?1:0)
        // anisoTier 0..3 -> 2x / 4x / 8x / 16x (only created for linear+aniso indices >= 32)
        static constexpr float kAnisoTierMax[4] = {2.0f, 4.0f, 8.0f, 16.0f};
        const float safeMipLodBias = (physProps.limits.maxSamplerLodBias >= 0.25f) ? -0.25f : 0.0f;
        for (uint32_t i = 0u; i < 128u; ++i)
        {
            const bool useMips = ((i & 16u) != 0u) && supportsLinearBlit;
            const bool aniso = ((i & 8u) != 0u) && hasAnisotropy;
            const bool linear = ((i & 4u) != 0u);
            const bool repU = ((i & 2u) != 0u);
            const bool repV = ((i & 1u) != 0u);
            const uint32_t tier = (i >> 5u) & 3u;
            if (tier != 0u && (!(aniso && linear)))
            {
                samplers[i] = VK_NULL_HANDLE;
                continue;
            }

            VkSamplerCreateInfo sci{};
            sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            sci.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            sci.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            sci.mipmapMode = (useMips && linear) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sci.addressModeU = repU ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeV = repV ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.mipLodBias = (useMips && linear) ? safeMipLodBias : 0.0f;
            sci.anisotropyEnable = (aniso && linear) ? VK_TRUE : VK_FALSE;
            sci.maxAnisotropy = (aniso && linear) ? std::min(kAnisoTierMax[tier], physProps.limits.maxSamplerAnisotropy) : 1.0f;
            sci.minLod = 0.0f;
            sci.maxLod = (useMips && linear) ? VK_LOD_CLAMP_NONE : 0.0f;
            if (vkCreateSampler(device, &sci, nullptr, &samplers[i]) != VK_SUCCESS)
            {
                destroyVulkan();
                return;
            }
        }

        void *mapped = nullptr;
        if (!createBuffer(kVtxSlotBytes * kInFlightSlots, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          vtxBuffer, vtxMemory, &mapped))
        {
            destroyVulkan();
            return;
        }
        vtxPtr = static_cast<uint8_t *>(mapped);

        mapped = nullptr;
        stageSlotBytes = kDefaultStageSlotBytes;
        if (!createBuffer(stageSlotBytes * kInFlightSlots, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          stageBuffer, stageMemory, &mapped))
        {
            stageSlotBytes = kFallbackStageSlotBytes;
            if (!createBuffer(stageSlotBytes * kInFlightSlots, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              stageBuffer, stageMemory, &mapped))
            {
                destroyVulkan();
                return;
            }
        }
        stagePtr = static_cast<uint8_t *>(mapped);
        for (size_t si = 0u; si < kInFlightSlots; ++si)
            slots[si].stageBase = static_cast<VkDeviceSize>(si) * stageSlotBytes;

        mapped = nullptr;
        if (!createBuffer(kSafeReadbackBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          readbackBuffer, readbackMemory, &mapped, VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
        {
            destroyVulkan();
            return;
        }
        readbackPtr = static_cast<uint8_t *>(mapped);

        if (!createImage(1u, 1u, VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                         VK_IMAGE_ASPECT_COLOR_BIT, dummyWhiteTex))
        {
            destroyVulkan();
            return;
        }

        // Upload 1x1 white dummy texture
        texCache.resize(kTexCacheCapacity);
        if (!beginCommandBufferUnlocked())
        {
            destroyVulkan();
            return;
        }
        const uint32_t whitePx = 0xFFFFFFFFu;
        uploadBytesToImageUnlocked(dummyWhiteTex, &whitePx, 1u, 1u, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        submitAndWaitUnlocked();

        initDummyWhiteDescSetUnlocked();

        ready = true;
    }

    void initDummyWhiteDescSetUnlocked()
    {
        if (persistentDescPool == VK_NULL_HANDLE || descSetLayout == VK_NULL_HANDLE ||
            dummyWhiteTex.view == VK_NULL_HANDLE || samplers[0] == VK_NULL_HANDLE)
        {
            dummyWhiteDescSet = VK_NULL_HANDLE;
            return;
        }
        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = persistentDescPool;
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &descSetLayout;
        if (vkAllocateDescriptorSets(device, &dsai, &dummyWhiteDescSet) != VK_SUCCESS)
        {
            dummyWhiteDescSet = VK_NULL_HANDLE;
            return;
        }
        VkDescriptorImageInfo dii[2]{};
        dii[0].sampler = samplers[0];
        dii[0].imageView = dummyWhiteTex.view;
        dii[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dii[1].sampler = samplers[0];
        dii[1].imageView = dummyWhiteTex.view;
        dii[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet wds[2]{};
        wds[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[0].dstSet = dummyWhiteDescSet;
        wds[0].dstBinding = 0u;
        wds[0].descriptorCount = 1u;
        wds[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wds[0].pImageInfo = &dii[0];
        wds[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[1].dstSet = dummyWhiteDescSet;
        wds[1].dstBinding = 1u;
        wds[1].descriptorCount = 1u;
        wds[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wds[1].pImageInfo = &dii[1];
        vkUpdateDescriptorSets(device, 2u, wds, 0u, nullptr);
    }

    void retireTexSlotPersistentDescsUnlocked(TexCacheSlot &slot, uint32_t busyState)
    {
        if (slot.cachedDescCount == 0u)
            return;
        for (uint8_t i = 0u; i < slot.cachedDescCount; ++i)
        {
            const VkDescriptorSet set = slot.cachedDescs[i].set;
            if (set == VK_NULL_HANDLE)
                continue;
            if (busyState >= 3u)
                slots[curSlot].deferredFreePersistentDescs.push_back(set);
            else if (busyState == 2u && slot.lastSlotIdx < kInFlightSlots)
                slots[slot.lastSlotIdx].deferredFreePersistentDescs.push_back(set);
            else
                freePersistentDescSets.push_back(set);
            slot.cachedDescs[i] = {};
        }
        slot.cachedDescCount = 0u;
    }

    void resetPersistentTexDescsAfterWaitUnlocked()
    {
        for (FrameSlot &fs : slots)
            fs.deferredFreePersistentDescs.clear();
        freePersistentDescSets.clear();
        for (TexCacheSlot &slot : texCache)
        {
            slot.cachedDescs = {};
            slot.cachedDescCount = 0u;
        }
        dummyWhiteDescSet = VK_NULL_HANDLE;
        persistentDescAllocCount = 0u;
        if (device && persistentDescPool != VK_NULL_HANDLE && vkResetDescriptorPool)
        {
            vkResetDescriptorPool(device, persistentDescPool, 0u);
            initDummyWhiteDescSetUnlocked();
        }
    }

    VkDescriptorSet getOrAllocPersistentTexDescSetUnlocked(TexCacheSlot &slot, uint8_t samplerIdx)
    {
        for (uint8_t i = 0u; i < slot.cachedDescCount; ++i)
        {
            if (slot.cachedDescs[i].samplerIdx == samplerIdx)
                return slot.cachedDescs[i].set;
        }
        if (persistentDescPool != VK_NULL_HANDLE && slot.cachedDescCount < TexCacheSlot::kInlineDescCap)
        {
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (!freePersistentDescSets.empty())
            {
                set = freePersistentDescSets.back();
                freePersistentDescSets.pop_back();
            }
            else if (persistentDescAllocCount < kMaxPersistentTexDescSets)
            {
                VkDescriptorSetAllocateInfo dsai{};
                dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                dsai.descriptorPool = persistentDescPool;
                dsai.descriptorSetCount = 1u;
                dsai.pSetLayouts = &descSetLayout;
                if (vkAllocateDescriptorSets(device, &dsai, &set) == VK_SUCCESS && set != VK_NULL_HANDLE)
                    ++persistentDescAllocCount;
                else
                    set = VK_NULL_HANDLE;
            }
            if (set != VK_NULL_HANDLE)
            {
                const uint32_t resolvedSamplerIdx =
                    (samplerIdx < samplers.size() && samplers[samplerIdx] != VK_NULL_HANDLE)
                        ? static_cast<uint32_t>(samplerIdx)
                        : static_cast<uint32_t>(samplerIdx & 31u);
                VkDescriptorImageInfo dii[2]{};
                dii[0].sampler = samplers[resolvedSamplerIdx];
                dii[0].imageView = slot.img.view;
                dii[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                dii[1].sampler = samplers[0];
                dii[1].imageView = dummyWhiteTex.view;
                dii[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                VkWriteDescriptorSet wds[2]{};
                wds[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                wds[0].dstSet = set;
                wds[0].dstBinding = 0u;
                wds[0].descriptorCount = 1u;
                wds[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                wds[0].pImageInfo = &dii[0];
                wds[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                wds[1].dstSet = set;
                wds[1].dstBinding = 1u;
                wds[1].descriptorCount = 1u;
                wds[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                wds[1].pImageInfo = &dii[1];
                vkUpdateDescriptorSets(device, 2u, wds, 0u, nullptr);

                slot.cachedDescs[slot.cachedDescCount++] = {samplerIdx, set};
                return set;
            }
        }
        return VK_NULL_HANDLE;
    }

    bool hasFlowGuideResourcesAllocatedUnlocked() const noexcept
    {
        if (flowGuideRenderPass != VK_NULL_HANDLE ||
            flowGuideDepthPipeline1x != VK_NULL_HANDLE ||
            flowGuideDepthPipelineMs != VK_NULL_HANDLE ||
            flowGuideHudPipeline != VK_NULL_HANDLE ||
            flowGuideDepth1xFragModule != VK_NULL_HANDLE ||
            flowGuideDepthMsFragModule != VK_NULL_HANDLE ||
            flowGuideHudFragModule != VK_NULL_HANDLE)
        {
            return true;
        }
        for (const auto &kv : colorTargets)
        {
            if (kv.second.guideImg.image != VK_NULL_HANDLE || kv.second.guideFb != VK_NULL_HANDLE)
                return true;
        }
#if defined(_WIN32)
        for (const SharedGlSlot &s : sharedGlSlots)
        {
            if (s.guideImg.image != VK_NULL_HANDLE || s.guideMemHandle != nullptr)
                return true;
        }
#endif
        return false;
    }

    void destroyFlowGuidePipelinesUnlocked()
    {
        if (device)
        {
            if (flowGuideDepthPipeline1x != VK_NULL_HANDLE && vkDestroyPipeline)
                vkDestroyPipeline(device, flowGuideDepthPipeline1x, nullptr);
            if (flowGuideDepthPipelineMs != VK_NULL_HANDLE && vkDestroyPipeline)
                vkDestroyPipeline(device, flowGuideDepthPipelineMs, nullptr);
            if (flowGuideHudPipeline != VK_NULL_HANDLE && vkDestroyPipeline)
                vkDestroyPipeline(device, flowGuideHudPipeline, nullptr);
            if (flowGuideDepth1xFragModule != VK_NULL_HANDLE && vkDestroyShaderModule)
                vkDestroyShaderModule(device, flowGuideDepth1xFragModule, nullptr);
            if (flowGuideDepthMsFragModule != VK_NULL_HANDLE && vkDestroyShaderModule)
                vkDestroyShaderModule(device, flowGuideDepthMsFragModule, nullptr);
            if (flowGuideHudFragModule != VK_NULL_HANDLE && vkDestroyShaderModule)
                vkDestroyShaderModule(device, flowGuideHudFragModule, nullptr);
            if (flowGuideRenderPass != VK_NULL_HANDLE && vkDestroyRenderPass)
                vkDestroyRenderPass(device, flowGuideRenderPass, nullptr);
        }
        flowGuideDepthPipeline1x = VK_NULL_HANDLE;
        flowGuideDepthPipelineMs = VK_NULL_HANDLE;
        flowGuideHudPipeline = VK_NULL_HANDLE;
        flowGuideDepth1xFragModule = VK_NULL_HANDLE;
        flowGuideDepthMsFragModule = VK_NULL_HANDLE;
        flowGuideHudFragModule = VK_NULL_HANDLE;
        flowGuideRenderPass = VK_NULL_HANDLE;
    }

    void destroyColorTargetFlowGuidesUnlocked()
    {
        for (auto &kv : colorTargets)
        {
            ColorTarget &ct = kv.second;
            if (ct.guideFb != VK_NULL_HANDLE && device && vkDestroyFramebuffer)
                vkDestroyFramebuffer(device, ct.guideFb, nullptr);
            ct.guideFb = VK_NULL_HANDLE;
            destroyAllocatedImage(ct.guideImg);
            ct.last3dZbpPages = UINT32_MAX;
            ct.has3dDrawThisFrame = false;
            ct.guideDepthDirty = false;
            ct.guideNeedsClear = true;
            ct.guideHasData = false;
        }
        for (auto &kv : depthTargets)
        {
            kv.second.lastGuideOwnerCtKey = UINT64_MAX;
        }
    }

    bool ensureFlowGuidePipelinesUnlocked()
    {
        if (!flowGuideEnabledFlag || !ready || !device)
            return false;
        if (flowGuideRenderPass != VK_NULL_HANDLE &&
            flowGuideHudPipeline != VK_NULL_HANDLE &&
            (!supportsD32Sampled || flowGuideDepthPipeline1x != VK_NULL_HANDLE))
        {
            return true;
        }

        if (flowGuideRenderPass == VK_NULL_HANDLE)
        {
            VkAttachmentDescription att{};
            att.format = VK_FORMAT_R8G8B8A8_UNORM;
            att.samples = VK_SAMPLE_COUNT_1_BIT;
            att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

            VkAttachmentReference cRef{0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            VkSubpassDescription sub{};
            sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            sub.colorAttachmentCount = 1u;
            sub.pColorAttachments = &cRef;

            VkRenderPassCreateInfo rpci{};
            rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
            rpci.attachmentCount = 1u;
            rpci.pAttachments = &att;
            rpci.subpassCount = 1u;
            rpci.pSubpasses = &sub;
            if (vkCreateRenderPass(device, &rpci, nullptr, &flowGuideRenderPass) != VK_SUCCESS)
            {
                flowGuideRenderPass = VK_NULL_HANDLE;
                return false;
            }
        }

        // Ensure depth-sampling descriptor/pipeline layout & fullscreen vert shader exist even when MSAA==1
        if (supportsD32Sampled)
        {
            if (depthBlitDescSetLayout == VK_NULL_HANDLE)
            {
                VkDescriptorSetLayoutBinding dBind{};
                dBind.binding = 0u;
                dBind.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                dBind.descriptorCount = 1u;
                dBind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
                VkDescriptorSetLayoutCreateInfo dDslci{};
                dDslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                dDslci.bindingCount = 1u;
                dDslci.pBindings = &dBind;
                if (vkCreateDescriptorSetLayout(device, &dDslci, nullptr, &depthBlitDescSetLayout) != VK_SUCCESS)
                    depthBlitDescSetLayout = VK_NULL_HANDLE;
            }
            if (depthBlitDescSetLayout != VK_NULL_HANDLE && depthBlitPipelineLayout == VK_NULL_HANDLE)
            {
                VkPushConstantRange dPcr{};
                dPcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
                dPcr.offset = 0u;
                dPcr.size = sizeof(DepthBlitPushConstants);
                VkPipelineLayoutCreateInfo dPlci{};
                dPlci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                dPlci.setLayoutCount = 1u;
                dPlci.pSetLayouts = &depthBlitDescSetLayout;
                dPlci.pushConstantRangeCount = 1u;
                dPlci.pPushConstantRanges = &dPcr;
                if (vkCreatePipelineLayout(device, &dPlci, nullptr, &depthBlitPipelineLayout) != VK_SUCCESS)
                    depthBlitPipelineLayout = VK_NULL_HANDLE;
            }
            if (depthBlitVertModule == VK_NULL_HANDLE)
            {
                VkShaderModuleCreateInfo smci{};
                smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                smci.codeSize = sizeof(kDepthBlitVertSpv);
                smci.pCode = kDepthBlitVertSpv;
                if (vkCreateShaderModule(device, &smci, nullptr, &depthBlitVertModule) != VK_SUCCESS)
                    depthBlitVertModule = VK_NULL_HANDLE;
            }
            if (flowGuideDepth1xFragModule == VK_NULL_HANDLE)
            {
                VkShaderModuleCreateInfo smci{};
                smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                smci.codeSize = sizeof(kFlowGuideDepth1xFragSpv);
                smci.pCode = kFlowGuideDepth1xFragSpv;
                if (vkCreateShaderModule(device, &smci, nullptr, &flowGuideDepth1xFragModule) != VK_SUCCESS)
                    flowGuideDepth1xFragModule = VK_NULL_HANDLE;
            }
            if (maxSupportedMsaaSamples > 1u && flowGuideDepthMsFragModule == VK_NULL_HANDLE)
            {
                VkShaderModuleCreateInfo smci{};
                smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                smci.codeSize = sizeof(kFlowGuideDepthMsFragSpv);
                smci.pCode = kFlowGuideDepthMsFragSpv;
                if (vkCreateShaderModule(device, &smci, nullptr, &flowGuideDepthMsFragModule) != VK_SUCCESS)
                    flowGuideDepthMsFragModule = VK_NULL_HANDLE;
            }

            auto createGuideDepthPipe = [&](VkShaderModule fsMod, VkPipeline &outPipe)
            {
                if (outPipe != VK_NULL_HANDLE || fsMod == VK_NULL_HANDLE ||
                    depthBlitVertModule == VK_NULL_HANDLE || depthBlitPipelineLayout == VK_NULL_HANDLE)
                {
                    return;
                }
                VkPipelineShaderStageCreateInfo stages[2]{};
                stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
                stages[0].module = depthBlitVertModule;
                stages[0].pName = "main";
                stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                stages[1].module = fsMod;
                stages[1].pName = "main";

                VkPipelineVertexInputStateCreateInfo vi{};
                vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                VkPipelineInputAssemblyStateCreateInfo ia{};
                ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                VkPipelineViewportStateCreateInfo vp{};
                vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                vp.viewportCount = 1u;
                vp.scissorCount = 1u;
                VkPipelineRasterizationStateCreateInfo rs{};
                rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                rs.polygonMode = VK_POLYGON_MODE_FILL;
                rs.cullMode = VK_CULL_MODE_NONE;
                rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
                rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{};
                ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                VkPipelineDepthStencilStateCreateInfo ds{};
                ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
                VkPipelineColorBlendAttachmentState cba{};
                cba.blendEnable = VK_FALSE;
                // Write R (perceptual log-depth), B (hasDepth), A (1.0); preserve G (2D HUD mask)!
                cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                VkPipelineColorBlendStateCreateInfo cb{};
                cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                cb.attachmentCount = 1u;
                cb.pAttachments = &cba;
                static const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
                VkPipelineDynamicStateCreateInfo dyn{};
                dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
                dyn.dynamicStateCount = 2u;
                dyn.pDynamicStates = dynStates;

                VkGraphicsPipelineCreateInfo gpci{};
                gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                gpci.stageCount = 2u;
                gpci.pStages = stages;
                gpci.pVertexInputState = &vi;
                gpci.pInputAssemblyState = &ia;
                gpci.pViewportState = &vp;
                gpci.pRasterizationState = &rs;
                gpci.pMultisampleState = &ms;
                gpci.pDepthStencilState = &ds;
                gpci.pColorBlendState = &cb;
                gpci.pDynamicState = &dyn;
                gpci.layout = depthBlitPipelineLayout;
                gpci.renderPass = flowGuideRenderPass;
                gpci.subpass = 0u;
                if (vkCreateGraphicsPipelines(device, pipelineCache, 1u, &gpci, nullptr, &outPipe) == VK_SUCCESS)
                    ++pipelineCacheNewPipelines;
                else
                    outPipe = VK_NULL_HANDLE;
            };
            createGuideDepthPipe(flowGuideDepth1xFragModule, flowGuideDepthPipeline1x);
            if (maxSupportedMsaaSamples > 1u)
                createGuideDepthPipe(flowGuideDepthMsFragModule, flowGuideDepthPipelineMs);
        }

        if (flowGuideHudFragModule == VK_NULL_HANDLE)
        {
            VkShaderModuleCreateInfo smci{};
            smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            smci.codeSize = sizeof(kFlowGuideHudFragSpv);
            smci.pCode = kFlowGuideHudFragSpv;
            if (vkCreateShaderModule(device, &smci, nullptr, &flowGuideHudFragModule) != VK_SUCCESS)
            {
                flowGuideHudFragModule = VK_NULL_HANDLE;
                return false;
            }
        }
        if (flowGuideHudPipeline == VK_NULL_HANDLE && vertModule != VK_NULL_HANDLE && pipelineLayout != VK_NULL_HANDLE)
        {
            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vertModule;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = flowGuideHudFragModule;
            stages[1].pName = "main";

            VkVertexInputBindingDescription vbd{};
            vbd.binding = 0u;
            vbd.stride = sizeof(VkGsVertex);
            vbd.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
            VkVertexInputAttributeDescription attrs[5]{};
            attrs[0] = {0u, 0u, VK_FORMAT_R32G32_SFLOAT, offsetof(VkGsVertex, x)};
            attrs[1] = {1u, 0u, VK_FORMAT_R32_SFLOAT, offsetof(VkGsVertex, z)};
            attrs[2] = {2u, 0u, VK_FORMAT_R32_UINT, offsetof(VkGsVertex, rgba)};
            attrs[3] = {3u, 0u, VK_FORMAT_R32G32B32_SFLOAT, offsetof(VkGsVertex, s)};
            attrs[4] = {4u, 0u, VK_FORMAT_R32_SFLOAT, offsetof(VkGsVertex, fog)};

            VkPipelineVertexInputStateCreateInfo vi{};
            vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vi.vertexBindingDescriptionCount = 1u;
            vi.pVertexBindingDescriptions = &vbd;
            vi.vertexAttributeDescriptionCount = 5u;
            vi.pVertexAttributeDescriptions = attrs;

            VkPipelineInputAssemblyStateCreateInfo ia{};
            ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp{};
            vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            vp.viewportCount = 1u;
            vp.scissorCount = 1u;
            VkPipelineRasterizationStateCreateInfo rs{};
            rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{};
            ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo ds{};
            ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            VkPipelineColorBlendAttachmentState cba{};
            cba.blendEnable = VK_FALSE;
            // Write ONLY G (2D HUD mask); preserve R (depth), B (hasDepth), A (1.0)!
            cba.colorWriteMask = VK_COLOR_COMPONENT_G_BIT;
            VkPipelineColorBlendStateCreateInfo cb{};
            cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            cb.attachmentCount = 1u;
            cb.pAttachments = &cba;
            static const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dyn{};
            dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
            dyn.dynamicStateCount = 2u;
            dyn.pDynamicStates = dynStates;

            VkGraphicsPipelineCreateInfo gpci{};
            gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            gpci.stageCount = 2u;
            gpci.pStages = stages;
            gpci.pVertexInputState = &vi;
            gpci.pInputAssemblyState = &ia;
            gpci.pViewportState = &vp;
            gpci.pRasterizationState = &rs;
            gpci.pMultisampleState = &ms;
            gpci.pDepthStencilState = &ds;
            gpci.pColorBlendState = &cb;
            gpci.pDynamicState = &dyn;
            gpci.layout = pipelineLayout;
            gpci.renderPass = flowGuideRenderPass;
            gpci.subpass = 0u;
            if (vkCreateGraphicsPipelines(device, pipelineCache, 1u, &gpci, nullptr, &flowGuideHudPipeline) == VK_SUCCESS)
                ++pipelineCacheNewPipelines;
            else
                flowGuideHudPipeline = VK_NULL_HANDLE;
        }
        return flowGuideRenderPass != VK_NULL_HANDLE && flowGuideHudPipeline != VK_NULL_HANDLE;
    }

    bool ensureColorTargetFlowGuideUnlocked(ColorTarget &ct)
    {
        if (!flowGuideEnabledFlag || !ensureFlowGuidePipelinesUnlocked())
            return false;
        const uint32_t gw = std::max<uint32_t>(ct.allocW, 64u);
        const uint32_t gh = std::max<uint32_t>(ct.allocH, 64u);
        if (ct.guideImg.image != VK_NULL_HANDLE && ct.guideFb != VK_NULL_HANDLE &&
            ct.guideImg.width == gw && ct.guideImg.height == gh)
        {
            return true;
        }
        if (ct.guideFb != VK_NULL_HANDLE)
        {
            slots[curSlot].deferredDestroyFramebuffers.push_back(ct.guideFb);
            ct.guideFb = VK_NULL_HANDLE;
        }
        if (ct.guideImg.image != VK_NULL_HANDLE)
        {
            slots[curSlot].deferredDestroyImages.push_back(ct.guideImg);
            ct.guideImg = {};
        }
        if (!createImage(gw, gh, VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         VK_IMAGE_ASPECT_COLOR_BIT, ct.guideImg))
        {
            ct.guideImg = {};
            return false;
        }
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = flowGuideRenderPass;
        fci.attachmentCount = 1u;
        fci.pAttachments = &ct.guideImg.view;
        fci.width = gw;
        fci.height = gh;
        fci.layers = 1u;
        if (vkCreateFramebuffer(device, &fci, nullptr, &ct.guideFb) != VK_SUCCESS)
        {
            ct.guideFb = VK_NULL_HANDLE;
            destroyAllocatedImage(ct.guideImg);
            return false;
        }
        ct.guideNeedsClear = true;
        return true;
    }

    void clearColorTargetFlowGuideIfNeededUnlocked(ColorTarget &ct)
    {
        if (!ct.guideNeedsClear || ct.guideImg.image == VK_NULL_HANDLE)
            return;
        transitionImageUnlocked(ct.guideImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        VkClearColorValue zero{{0.0f, 0.0f, 0.0f, 1.0f}};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vkCmdClearColorImage(slots[curSlot].cmd, ct.guideImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &rng);
        ct.guideNeedsClear = false;
    }

    bool snapshotDepthToFlowGuideUnlocked(ColorTarget &ct, DepthTarget &dt)
    {
        if (!flowGuideEnabledFlag || !ct.guideDepthDirty || !supportsD32Sampled ||
            !dt.initializedOnGpu || !dt.supportsSampling || dt.depth.image == VK_NULL_HANDLE)
        {
            return false;
        }
        if (!beginCommandBufferUnlocked())
            return false;
        if (!ensureColorTargetFlowGuideUnlocked(ct))
            return false;
        const bool isMs = (dt.depth.samples != VK_SAMPLE_COUNT_1_BIT);
        const VkPipeline pipe = isMs ? flowGuideDepthPipelineMs : flowGuideDepthPipeline1x;
        if (pipe == VK_NULL_HANDLE || depthBlitPipelineLayout == VK_NULL_HANDLE)
            return false;
        if (slots[curSlot].depthDescAllocCount + 1u >= kMaxDepthDescriptorsPerSlot)
        {
            submitCurrentSlotUnlocked(false);
            if (!beginCommandBufferUnlocked())
                return false;
        }
        VkDescriptorSet set = getOrAllocDepthDescSetUnlocked(dt.depth.view);
        if (set == VK_NULL_HANDLE)
            return false;

        clearColorTargetFlowGuideIfNeededUnlocked(ct);
        transitionImageUnlocked(dt.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        transitionImageUnlocked(ct.guideImg, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

        VkRenderPassBeginInfo rpbi{};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = flowGuideRenderPass;
        rpbi.framebuffer = ct.guideFb;
        rpbi.renderArea.extent = {ct.guideImg.width, ct.guideImg.height};
        vkCmdBeginRenderPass(slots[curSlot].cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depthBlitPipelineLayout, 0u, 1u, &set, 0u, nullptr);

        VkViewport vp{0.0f, 0.0f, static_cast<float>(ct.guideImg.width), static_cast<float>(ct.guideImg.height), 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {ct.guideImg.width, ct.guideImg.height}};
        vkCmdSetViewport(slots[curSlot].cmd, 0u, 1u, &vp);
        vkCmdSetScissor(slots[curSlot].cmd, 0u, 1u, &sc);

        DepthBlitPushConstants dpc{};
        dpc.srcOffX = 0.0f;
        dpc.srcOffY = 0.0f;
        dpc.srcScaleX = static_cast<float>(dt.depth.width) / static_cast<float>(std::max<uint32_t>(1u, dt.logicalW));
        dpc.srcScaleY = static_cast<float>(dt.depth.height) / static_cast<float>(std::max<uint32_t>(1u, dt.logicalH));
        dpc.maxSrcX = static_cast<float>(dt.depth.width > 0u ? dt.depth.width - 1u : 0u);
        dpc.maxSrcY = static_cast<float>(dt.depth.height > 0u ? dt.depth.height - 1u : 0u);
        dpc.dstOffX = 0.0f;
        dpc.dstOffY = 0.0f;
        vkCmdPushConstants(slots[curSlot].cmd, depthBlitPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, sizeof(DepthBlitPushConstants), &dpc);
        vkCmdDraw(slots[curSlot].cmd, 3u, 1u, 0u, 0u);
        vkCmdEndRenderPass(slots[curSlot].cmd);

        ct.guideDepthDirty = false;
        ct.guideHasData = true;
        return true;
    }

    void snapshotDepthOwnerBeforeOverwriteUnlocked(DepthTarget &dt, uint64_t nextWriterCtKey, bool isUnconditionalZClear)
    {
        if (!flowGuideEnabledFlag || dt.lastGuideOwnerCtKey == UINT64_MAX)
            return;
        if (!isUnconditionalZClear && dt.lastGuideOwnerCtKey == nextWriterCtKey)
            return;
        auto it = colorTargets.find(dt.lastGuideOwnerCtKey);
        if (it != colorTargets.end() && it->second.guideDepthDirty)
        {
            snapshotDepthToFlowGuideUnlocked(it->second, dt);
        }
    }

    void flushFlowGuideDepthForTargetUnlocked(ColorTarget &ct)
    {
        if (!flowGuideEnabledFlag || !ct.guideDepthDirty || ct.last3dZbpPages >= 512u)
            return;
        if (DepthTarget *dt = dtLut[ct.last3dZbpPages])
        {
            if (dt->lastGuideOwnerCtKey == makeCtKey(ct.fbpPages, ct.fbw, ct.psm))
            {
                snapshotDepthToFlowGuideUnlocked(ct, *dt);
            }
        }
    }

    void destroyTargetsUnlocked()
    {
        for (const auto &fb : framebuffers)
        {
            if (fb.fb != VK_NULL_HANDLE && device && vkDestroyFramebuffer)
                vkDestroyFramebuffer(device, fb.fb, nullptr);
        }
        framebuffers.clear();
        for (auto &kv : colorTargets)
        {
            if (kv.second.guideFb != VK_NULL_HANDLE && device && vkDestroyFramebuffer)
                vkDestroyFramebuffer(device, kv.second.guideFb, nullptr);
            kv.second.guideFb = VK_NULL_HANDLE;
            destroyAllocatedImage(kv.second.guideImg);
            destroyAllocatedImage(kv.second.color);
            destroyAllocatedImage(kv.second.msaaColor);
            destroyAllocatedImage(kv.second.sampleCopy);
        }
        colorTargets.clear();
        ctLut.fill(nullptr);
        ctRangePages.fill(0ull);
        dirtyCtPages.fill(0ull);
        gpuOwnedPageBits.fill(0ull);
        gpuOwnedColBits.fill(0ull);
        hasDirtyCt = false;
        lastMarkedCt = nullptr;
        globalCtWriteSeq = 0u;
        recordingPendingCutoffSeq = UINT64_MAX;
        hasLastPresentCache = false;
        lastPresentFrame = {};
#if defined(_WIN32)
        hasLastSharedGlCache = false;
        sharedGlHasPrev = false;
        for (SharedGlSlot &slot : sharedGlSlots)
            slot.hasContent = false;
#endif
        for (auto &kv : depthTargets)
        {
            if (kv.second.depthOnlyFb != VK_NULL_HANDLE && device && vkDestroyFramebuffer)
                vkDestroyFramebuffer(device, kv.second.depthOnlyFb, nullptr);
            kv.second.depthOnlyFb = VK_NULL_HANDLE;
            destroyAllocatedImage(kv.second.depth);
        }
        depthTargets.clear();
        dtLut.fill(nullptr);
        destroyAllocatedImage(vramUploadTmp);
        if (presentFb != VK_NULL_HANDLE)
        {
            if (device && vkDestroyFramebuffer)
                vkDestroyFramebuffer(device, presentFb, nullptr);
            presentFb = VK_NULL_HANDLE;
        }
        destroyAllocatedImage(presentCompositeImg);
        destroyAllocatedImage(presentDepthImg);
    }

    void reclaimSlotResourcesUnlocked(uint32_t slotIdx, bool canFreeDeferred)
    {
        FrameSlot &fs = slots[slotIdx];
        if (fs.fenceSubmitted)
        {
            VkScopedProf pfWait(g_profVkWaitFenceUs, g_profVkWaitFenceCalls);
            const VkResult waitRes = vkWaitForFences(device, 1u, &fs.fence, VK_TRUE, UINT64_MAX);
            if (waitRes != VK_SUCCESS)
                std::cerr << "[vk-err] vkWaitForFences failed: " << waitRes << std::endl;
            vkResetFences(device, 1u, &fs.fence);
            fs.fenceSubmitted = false;
            canFreeDeferred = true;
        }
        if (fs.descPool != VK_NULL_HANDLE && (fs.descAllocCount > 0u || fs.depthDescAllocCount > 0u))
        {
            vkResetDescriptorPool(device, fs.descPool, 0u);
            fs.descAllocCount = 0u;
            fs.depthDescAllocCount = 0u;
            fs.descCache.clear();
            fs.depthDescCache.clear();
        }
        if (canFreeDeferred)
        {
            for (VkFramebuffer fb : fs.deferredDestroyFramebuffers)
            {
                if (fb != VK_NULL_HANDLE && device)
                    vkDestroyFramebuffer(device, fb, nullptr);
            }
            fs.deferredDestroyFramebuffers.clear();
            for (auto &img : fs.deferredDestroyImages)
                destroyAllocatedImage(img);
            fs.deferredDestroyImages.clear();
            for (DeferredBuffer &db : fs.deferredDestroyBuffers)
            {
                if (db.buffer != VK_NULL_HANDLE && device && vkDestroyBuffer)
                    vkDestroyBuffer(device, db.buffer, nullptr);
                if (db.memory != VK_NULL_HANDLE && device && vkFreeMemory)
                    vkFreeMemory(device, db.memory, nullptr);
            }
            fs.deferredDestroyBuffers.clear();
            for (auto &img : fs.deferredPoolImages)
            {
                if (texPoolCount < kTexPoolMaxImages && img.image != VK_NULL_HANDLE)
                {
                    const uint64_t poolKey = packTexPoolKey(img.width, img.height, img.mipLevels);
                    texImagePool[poolKey].push_back(img);
                    ++texPoolCount;
                }
                else
                {
                    destroyAllocatedImage(img);
                }
            }
            fs.deferredPoolImages.clear();
            if (!fs.deferredFreePersistentDescs.empty())
            {
                freePersistentDescSets.insert(freePersistentDescSets.end(),
                                              fs.deferredFreePersistentDescs.begin(),
                                              fs.deferredFreePersistentDescs.end());
                fs.deferredFreePersistentDescs.clear();
            }
        }
        fs.vtxOffset = 0u;
        fs.stageOffset = 0u;
    }

    void savePipelineCacheUnlocked()
    {
        if (!device || pipelineCache == VK_NULL_HANDLE || !vkGetPipelineCacheData || pipelineCachePath.empty())
            return;
        if (pipelineCacheNewPipelines == 0u && pipelineCacheLoadedBytes > 0u)
            return;

        size_t dataSz = 0u;
        if (vkGetPipelineCacheData(device, pipelineCache, &dataSz, nullptr) != VK_SUCCESS || dataSz == 0u)
            return;
        if (pipelineCacheLoadedBytes > 0u && dataSz == pipelineCacheLoadedBytes)
            return;

        std::vector<uint8_t> blob(dataSz);
        if (vkGetPipelineCacheData(device, pipelineCache, &dataSz, blob.data()) != VK_SUCCESS || dataSz == 0u)
            return;
        blob.resize(dataSz);

        std::error_code ec;
        std::filesystem::create_directories(pipelineCachePath.parent_path(), ec);
        if (ec)
            return;

        AppPipeCacheHeader hdr{};
        hdr.vendorID = physProps.vendorID;
        hdr.deviceID = physProps.deviceID;
        hdr.driverVersion = physProps.driverVersion;
        hdr.shaderSig = computeShaderSignature();
        std::memcpy(hdr.pipelineCacheUUID, physProps.pipelineCacheUUID, VK_UUID_SIZE);

        const std::filesystem::path tmpPath = pipelineCachePath.string() + ".tmp";
        {
            std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
            if (!ofs)
                return;
            ofs.write(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
            ofs.write(reinterpret_cast<const char *>(blob.data()), static_cast<std::streamsize>(blob.size()));
            if (!ofs)
            {
                ofs.close();
                std::filesystem::remove(tmpPath, ec);
                return;
            }
        }
        std::filesystem::rename(tmpPath, pipelineCachePath, ec);
        if (ec)
        {
            std::filesystem::remove(pipelineCachePath, ec);
            ec.clear();
            std::filesystem::rename(tmpPath, pipelineCachePath, ec);
            if (ec)
                std::filesystem::remove(tmpPath, ec);
        }
    }

    void destroySharedGlResourcesUnlocked()
    {
#if defined(_WIN32)
        bool anyAllocated = false;
        for (const SharedGlSlot &s : sharedGlSlots)
        {
            if (s.img.image != VK_NULL_HANDLE ||
                s.guideImg.image != VK_NULL_HANDLE ||
                s.readySem != VK_NULL_HANDLE ||
                s.doneSem != VK_NULL_HANDLE ||
                s.memHandle != nullptr ||
                s.guideMemHandle != nullptr ||
                s.readySemHandle != nullptr ||
                s.doneSemHandle != nullptr)
            {
                anyAllocated = true;
                break;
            }
        }
        if (!anyAllocated)
        {
            for (SharedGlSlot &slot : sharedGlSlots)
            {
                slot.waitForGlDone = false;
                slot.hasContent = false;
            }
            sharedGlLastWriteSlot = 1u;
            sharedGlPrevSlot = 0u;
            sharedGlHasPrev = false;
            hasLastSharedGlCache = false;
            lastSharedGlExport = {};
            return;
        }
        if (device && vkDeviceWaitIdle)
            vkDeviceWaitIdle(device);
        for (SharedGlSlot &slot : sharedGlSlots)
        {
            if (slot.memHandle != nullptr)
            {
                CloseHandle(slot.memHandle);
                slot.memHandle = nullptr;
            }
            if (slot.guideMemHandle != nullptr)
            {
                CloseHandle(slot.guideMemHandle);
                slot.guideMemHandle = nullptr;
            }
            if (slot.readySemHandle != nullptr)
            {
                CloseHandle(slot.readySemHandle);
                slot.readySemHandle = nullptr;
            }
            if (slot.doneSemHandle != nullptr)
            {
                CloseHandle(slot.doneSemHandle);
                slot.doneSemHandle = nullptr;
            }
            if (device && vkDestroySemaphore)
            {
                if (slot.readySem != VK_NULL_HANDLE)
                    vkDestroySemaphore(device, slot.readySem, nullptr);
                if (slot.doneSem != VK_NULL_HANDLE)
                    vkDestroySemaphore(device, slot.doneSem, nullptr);
            }
            slot.readySem = VK_NULL_HANDLE;
            slot.doneSem = VK_NULL_HANDLE;
            destroyAllocatedImage(slot.img);
            slot.memSize = 0u;
            destroyAllocatedImage(slot.guideImg);
            slot.guideMemSize = 0u;
            slot.waitForGlDone = false;
            slot.hasContent = false;
        }
        sharedGlLastWriteSlot = 1u;
        sharedGlPrevSlot = 0u;
        sharedGlHasPrev = false;
        sharedGlGlReleased = true;
        hasLastSharedGlCache = false;
        lastSharedGlExport = {};
#endif
    }

    void destroyVulkan()
    {
        stopAndJoinPngDumpWorker();
        clearTexPackRamCacheUnlocked();
        if (device && vkDeviceWaitIdle)
            vkDeviceWaitIdle(device);
        if (ready)
            savePipelineCacheUnlocked();
        ready = false;

        destroySharedGlResourcesUnlocked();
        destroyTargetsUnlocked();
        for (size_t si = 0u; si < kInFlightSlots; ++si)
        {
            FrameSlot &fs = slots[si];
            for (VkFramebuffer fb : fs.deferredDestroyFramebuffers)
            {
                if (fb != VK_NULL_HANDLE && device && vkDestroyFramebuffer)
                    vkDestroyFramebuffer(device, fb, nullptr);
            }
            fs.deferredDestroyFramebuffers.clear();
            for (auto &img : fs.deferredDestroyImages)
                destroyAllocatedImage(img);
            fs.deferredDestroyImages.clear();
            for (DeferredBuffer &db : fs.deferredDestroyBuffers)
            {
                if (db.buffer != VK_NULL_HANDLE && device && vkDestroyBuffer)
                    vkDestroyBuffer(device, db.buffer, nullptr);
                if (db.memory != VK_NULL_HANDLE && device && vkFreeMemory)
                    vkFreeMemory(device, db.memory, nullptr);
            }
            fs.deferredDestroyBuffers.clear();
            for (auto &img : fs.deferredPoolImages)
                destroyAllocatedImage(img);
            fs.deferredPoolImages.clear();
            fs.deferredFreePersistentDescs.clear();
            fs.descCache.clear();
            fs.depthDescCache.clear();
            fs.descAllocCount = 0u;
            fs.depthDescAllocCount = 0u;
            fs.cmdRecording = false;
            fs.fenceSubmitted = false;
            fs.vtxOffset = 0u;
            fs.stageOffset = 0u;
        }
        for (auto &kv : texImagePool)
        {
            for (auto &img : kv.second)
                destroyAllocatedImage(img);
        }
        texImagePool.clear();
        texPoolCount = 0u;
        for (auto &slot : texCache)
        {
            destroyAllocatedImage(slot.img);
            slot = {};
        }
        texCache.clear();
        texCacheMap.clear();
        resetDecodeSeqCacheUnlocked();
        destroyAllocatedImage(vramUploadTmp);
        if (presentFb != VK_NULL_HANDLE)
        {
            if (device && vkDestroyFramebuffer)
                vkDestroyFramebuffer(device, presentFb, nullptr);
            presentFb = VK_NULL_HANDLE;
        }
        destroyAllocatedImage(presentCompositeImg);
        destroyAllocatedImage(presentDepthImg);
        destroyAllocatedImage(dummyWhiteTex);

        if (device)
        {
            destroyFlowGuidePipelinesUnlocked();
            for (auto &kv : pipelines)
            {
                if (kv.second != VK_NULL_HANDLE && vkDestroyPipeline)
                    vkDestroyPipeline(device, kv.second, nullptr);
            }
            pipelines.clear();
            for (VkPipeline &dp : depthBlitPipelines)
            {
                if (dp != VK_NULL_HANDLE && vkDestroyPipeline)
                    vkDestroyPipeline(device, dp, nullptr);
                dp = VK_NULL_HANDLE;
            }
            if (pipelineCache != VK_NULL_HANDLE && vkDestroyPipelineCache)
                vkDestroyPipelineCache(device, pipelineCache, nullptr);
            for (VkSampler &s : samplers)
            {
                if (s != VK_NULL_HANDLE && vkDestroySampler)
                    vkDestroySampler(device, s, nullptr);
                s = VK_NULL_HANDLE;
            }
            if (vtxBuffer != VK_NULL_HANDLE && vkDestroyBuffer) vkDestroyBuffer(device, vtxBuffer, nullptr);
            if (vtxMemory != VK_NULL_HANDLE && vkFreeMemory) vkFreeMemory(device, vtxMemory, nullptr);
            if (stageBuffer != VK_NULL_HANDLE && vkDestroyBuffer) vkDestroyBuffer(device, stageBuffer, nullptr);
            if (stageMemory != VK_NULL_HANDLE && vkFreeMemory) vkFreeMemory(device, stageMemory, nullptr);
            if (readbackBuffer != VK_NULL_HANDLE && vkDestroyBuffer) vkDestroyBuffer(device, readbackBuffer, nullptr);
            if (readbackMemory != VK_NULL_HANDLE && vkFreeMemory) vkFreeMemory(device, readbackMemory, nullptr);
            if (vertModule != VK_NULL_HANDLE && vkDestroyShaderModule) vkDestroyShaderModule(device, vertModule, nullptr);
            if (fragModule != VK_NULL_HANDLE && vkDestroyShaderModule) vkDestroyShaderModule(device, fragModule, nullptr);
            if (depthBlitVertModule != VK_NULL_HANDLE && vkDestroyShaderModule) vkDestroyShaderModule(device, depthBlitVertModule, nullptr);
            if (depthBlitFragModule != VK_NULL_HANDLE && vkDestroyShaderModule) vkDestroyShaderModule(device, depthBlitFragModule, nullptr);
            if (persistentDescPool != VK_NULL_HANDLE && vkDestroyDescriptorPool)
                vkDestroyDescriptorPool(device, persistentDescPool, nullptr);
            for (size_t si = 0u; si < kInFlightSlots; ++si)
            {
                if (slots[si].descPool != VK_NULL_HANDLE && vkDestroyDescriptorPool) vkDestroyDescriptorPool(device, slots[si].descPool, nullptr);
                if (slots[si].fence != VK_NULL_HANDLE && vkDestroyFence) vkDestroyFence(device, slots[si].fence, nullptr);
                slots[si].descPool = VK_NULL_HANDLE;
                slots[si].fence = VK_NULL_HANDLE;
                slots[si].cmd = VK_NULL_HANDLE;
            }
            if (pipelineLayout != VK_NULL_HANDLE && vkDestroyPipelineLayout) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
            if (descSetLayout != VK_NULL_HANDLE && vkDestroyDescriptorSetLayout) vkDestroyDescriptorSetLayout(device, descSetLayout, nullptr);
            if (depthBlitPipelineLayout != VK_NULL_HANDLE && vkDestroyPipelineLayout) vkDestroyPipelineLayout(device, depthBlitPipelineLayout, nullptr);
            if (depthBlitDescSetLayout != VK_NULL_HANDLE && vkDestroyDescriptorSetLayout) vkDestroyDescriptorSetLayout(device, depthBlitDescSetLayout, nullptr);
            for (VkRenderPass &rp : renderPasses)
            {
                if (rp != VK_NULL_HANDLE && vkDestroyRenderPass)
                    vkDestroyRenderPass(device, rp, nullptr);
                rp = VK_NULL_HANDLE;
            }
            for (VkRenderPass &rp : clearColorRenderPasses)
            {
                if (rp != VK_NULL_HANDLE && vkDestroyRenderPass)
                    vkDestroyRenderPass(device, rp, nullptr);
                rp = VK_NULL_HANDLE;
            }
            for (VkRenderPass &rp : depthBlitRenderPasses)
            {
                if (rp != VK_NULL_HANDLE && vkDestroyRenderPass)
                    vkDestroyRenderPass(device, rp, nullptr);
                rp = VK_NULL_HANDLE;
            }
            for (VkRenderPass &rp : depthClearRenderPasses)
            {
                if (rp != VK_NULL_HANDLE && vkDestroyRenderPass)
                    vkDestroyRenderPass(device, rp, nullptr);
                rp = VK_NULL_HANDLE;
            }
            if (cmdPool != VK_NULL_HANDLE && vkDestroyCommandPool) vkDestroyCommandPool(device, cmdPool, nullptr);
            if (vkDestroyDevice) vkDestroyDevice(device, nullptr);
        }
        vtxBuffer = stageBuffer = readbackBuffer = VK_NULL_HANDLE;
        vtxMemory = stageMemory = readbackMemory = VK_NULL_HANDLE;
        vtxPtr = stagePtr = readbackPtr = nullptr;
        vertModule = fragModule = VK_NULL_HANDLE;
        depthBlitVertModule = depthBlitFragModule = VK_NULL_HANDLE;
        pipelineLayout = VK_NULL_HANDLE;
        descSetLayout = VK_NULL_HANDLE;
        persistentDescPool = VK_NULL_HANDLE;
        persistentDescAllocCount = 0u;
        dummyWhiteDescSet = VK_NULL_HANDLE;
        freePersistentDescSets.clear();
        depthBlitPipelineLayout = VK_NULL_HANDLE;
        depthBlitDescSetLayout = VK_NULL_HANDLE;
        pipelineCache = VK_NULL_HANDLE;
        pipelineCacheLoadedBytes = 0u;
        pipelineCacheNewPipelines = 0u;
        renderPasses.fill(VK_NULL_HANDLE);
        clearColorRenderPasses.fill(VK_NULL_HANDLE);
        depthBlitRenderPasses.fill(VK_NULL_HANDLE);
        depthClearRenderPasses.fill(VK_NULL_HANDLE);
        depthBlitPipelines.fill(VK_NULL_HANDLE);
        cmdPool = VK_NULL_HANDLE;
        curSlot = 0u;
        device = VK_NULL_HANDLE;

        if (instance != VK_NULL_HANDLE)
        {
            if (vkDestroyInstance)
                vkDestroyInstance(instance, nullptr);
            instance = VK_NULL_HANDLE;
        }
        physicalDevice = VK_NULL_HANDLE;
    }

    static VkPipelineStageFlags stageForLayout(VkImageLayout layout)
    {
        switch (layout)
        {
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            return VK_PIPELINE_STAGE_TRANSFER_BIT;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            return VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        default:
            return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        }
    }

    static VkAccessFlags accessForLayout(VkImageLayout layout)
    {
        switch (layout)
        {
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            return VK_ACCESS_TRANSFER_READ_BIT;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            return VK_ACCESS_TRANSFER_WRITE_BIT;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            return VK_ACCESS_SHADER_READ_BIT;
        default:
            return 0u;
        }
    }

    void transitionImageUnlocked(AllocatedImage &img, VkImageLayout newLayout, VkImageAspectFlags aspect)
    {
        if (img.layout == newLayout)
            return;
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = accessForLayout(img.layout);
        b.dstAccessMask = accessForLayout(newLayout);
        b.oldLayout = img.layout;
        b.newLayout = newLayout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img.image;
        b.subresourceRange.aspectMask = aspect;
        b.subresourceRange.levelCount = std::max<uint32_t>(img.mipLevels, 1u);
        b.subresourceRange.layerCount = 1u;
        vkCmdPipelineBarrier(slots[curSlot].cmd, stageForLayout(img.layout), stageForLayout(newLayout),
                             0u, 0u, nullptr, 0u, nullptr, 1u, &b);
        img.layout = newLayout;
    }

    bool beginCommandBufferUnlocked()
    {
        FrameSlot &fs = slots[curSlot];
        if (fs.cmdRecording)
            return true;
        reclaimSlotResourcesUnlocked(curSlot, false);
        vkResetCommandBuffer(fs.cmd, 0u);
        VkCommandBufferBeginInfo cbbi{};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(fs.cmd, &cbbi) != VK_SUCCESS)
            return false;
        fs.cmdRecording = true;
        fs.submitSeq = ++submitSeqCounter;
        return true;
    }

    void submitCurrentSlotUnlocked(bool waitAll)
    {
        FrameSlot &fs = slots[curSlot];
        if (fs.cmdRecording)
        {
            const VkResult endRes = vkEndCommandBuffer(fs.cmd);
            fs.cmdRecording = false;
            if (endRes != VK_SUCCESS)
                std::cerr << "[vk-err] vkEndCommandBuffer failed: " << endRes << std::endl;
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &fs.cmd;
            const VkResult subRes = vkQueueSubmit(queue, 1u, &si, fs.fence);
            if (subRes != VK_SUCCESS)
                std::cerr << "[vk-err] vkQueueSubmit failed: " << subRes << std::endl;
            fs.fenceSubmitted = true;
            ++batchSeq;
            curSlot = (curSlot + 1u) % static_cast<uint32_t>(kInFlightSlots);
        }
        if (waitAll)
        {
            for (size_t k = 0u; k < kInFlightSlots; ++k)
            {
                const uint32_t si = (curSlot + static_cast<uint32_t>(k)) % static_cast<uint32_t>(kInFlightSlots);
                if (!slots[si].cmdRecording)
                    reclaimSlotResourcesUnlocked(si, true);
            }
        }
    }

    void submitAndWaitUnlocked()
    {
        submitCurrentSlotUnlocked(true);
    }

    bool uploadBytesToImageUnlocked(AllocatedImage &dst, const void *rgba, uint32_t w, uint32_t h, VkImageLayout finalLayout)
    {
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * 4u;
        if (bytes == 0u || !rgba)
            return false;

        VkBuffer srcBuffer = stageBuffer;
        VkDeviceSize srcOffset = 0u;
        if (bytes > stageSlotBytes)
        {
            VkBuffer tmpBuf = VK_NULL_HANDLE;
            VkDeviceMemory tmpMem = VK_NULL_HANDLE;
            void *tmpMapped = nullptr;
            if (!createBuffer(bytes,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              tmpBuf, tmpMem, &tmpMapped))
            {
                return false;
            }
            std::memcpy(tmpMapped, rgba, static_cast<size_t>(bytes));
            if (vkUnmapMemory)
                vkUnmapMemory(device, tmpMem);
            if (!slots[curSlot].cmdRecording && !beginCommandBufferUnlocked())
            {
                if (vkDestroyBuffer)
                    vkDestroyBuffer(device, tmpBuf, nullptr);
                if (vkFreeMemory)
                    vkFreeMemory(device, tmpMem, nullptr);
                return false;
            }
            slots[curSlot].deferredDestroyBuffers.push_back({tmpBuf, tmpMem});
            srcBuffer = tmpBuf;
            srcOffset = 0u;
        }
        else
        {
            if (slots[curSlot].stageOffset + bytes > stageSlotBytes)
            {
                submitCurrentSlotUnlocked(false);
                if (!beginCommandBufferUnlocked())
                    return false;
            }
            FrameSlot &fsStage = slots[curSlot];
            std::memcpy(stagePtr + fsStage.stageBase + fsStage.stageOffset, rgba, static_cast<size_t>(bytes));
            srcOffset = fsStage.stageBase + fsStage.stageOffset;
            fsStage.stageOffset = (fsStage.stageOffset + bytes + 15ull) & ~15ull;
        }

        FrameSlot &fs = slots[curSlot];
        transitionImageUnlocked(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        VkBufferImageCopy bic{};
        bic.bufferOffset = srcOffset;
        bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bic.imageSubresource.mipLevel = 0u;
        bic.imageSubresource.layerCount = 1u;
        bic.imageExtent = {w, h, 1u};
        vkCmdCopyBufferToImage(fs.cmd, srcBuffer, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);

        if (dst.mipLevels <= 1u)
        {
            transitionImageUnlocked(dst, finalLayout, VK_IMAGE_ASPECT_COLOR_BIT);
            return true;
        }

        const VkPipelineStageFlags finalStage = stageForLayout(finalLayout);
        const VkAccessFlags finalAccess = accessForLayout(finalLayout);
        int32_t mipW = static_cast<int32_t>(w);
        int32_t mipH = static_cast<int32_t>(h);
        for (uint32_t mip = 1u; mip < dst.mipLevels; ++mip)
        {
            VkImageMemoryBarrier toSrc{};
            toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            toSrc.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            toSrc.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toSrc.image = dst.image;
            toSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip - 1u, 1u, 0u, 1u};
            vkCmdPipelineBarrier(fs.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &toSrc);

            const int32_t nextW = std::max<int32_t>(1, mipW >> 1);
            const int32_t nextH = std::max<int32_t>(1, mipH >> 1);
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip - 1u, 0u, 1u};
            blit.srcOffsets[0] = {0, 0, 0};
            blit.srcOffsets[1] = {mipW, mipH, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0u, 1u};
            blit.dstOffsets[0] = {0, 0, 0};
            blit.dstOffsets[1] = {nextW, nextH, 1};
            vkCmdBlitImage(fs.cmd,
                           dst.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1u, &blit, VK_FILTER_LINEAR);

            VkImageMemoryBarrier toFinal{};
            toFinal.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            toFinal.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            toFinal.dstAccessMask = finalAccess;
            toFinal.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            toFinal.newLayout = finalLayout;
            toFinal.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toFinal.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toFinal.image = dst.image;
            toFinal.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip - 1u, 1u, 0u, 1u};
            vkCmdPipelineBarrier(fs.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, finalStage,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &toFinal);

            mipW = nextW;
            mipH = nextH;
        }

        VkImageMemoryBarrier lastToFinal{};
        lastToFinal.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        lastToFinal.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        lastToFinal.dstAccessMask = finalAccess;
        lastToFinal.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        lastToFinal.newLayout = finalLayout;
        lastToFinal.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        lastToFinal.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        lastToFinal.image = dst.image;
        lastToFinal.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, dst.mipLevels - 1u, 1u, 0u, 1u};
        vkCmdPipelineBarrier(fs.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, finalStage,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &lastToFinal);
        dst.layout = finalLayout;
        return true;
    }

    VkPipeline getOrCreatePipelineUnlocked(const PipelineKey &key)
    {
        const uint64_t packed = key.pack();
        auto it = pipelines.find(packed);
        if (it != pipelines.end())
            return it->second;

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertModule;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragModule;
        stages[1].pName = "main";

        VkVertexInputBindingDescription vbd{};
        vbd.binding = 0u;
        vbd.stride = sizeof(VkGsVertex);
        vbd.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

        VkVertexInputAttributeDescription attrs[5]{};
        attrs[0] = {0u, 0u, VK_FORMAT_R32G32_SFLOAT, offsetof(VkGsVertex, x)};
        attrs[1] = {1u, 0u, VK_FORMAT_R32_SFLOAT, offsetof(VkGsVertex, z)};
        attrs[2] = {2u, 0u, VK_FORMAT_R32_UINT, offsetof(VkGsVertex, rgba)};
        attrs[3] = {3u, 0u, VK_FORMAT_R32G32B32_SFLOAT, offsetof(VkGsVertex, s)};
        attrs[4] = {4u, 0u, VK_FORMAT_R32_SFLOAT, offsetof(VkGsVertex, fog)};

        VkPipelineVertexInputStateCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vi.vertexBindingDescriptionCount = 1u;
        vi.pVertexBindingDescriptions = &vbd;
        vi.vertexAttributeDescriptionCount = 5u;
        vi.pVertexAttributeDescriptions = attrs;

        VkPipelineInputAssemblyStateCreateInfo ia{};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = key.isLineTopology ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkPipelineViewportStateCreateInfo vp{};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1u;
        vp.scissorCount = 1u;

        VkPipelineRasterizationStateCreateInfo rs{};
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;

        const uint8_t sMode = (key.sampleMode < 3u && renderPasses[key.sampleMode] != VK_NULL_HANDLE) ? key.sampleMode : 0u;
        VkPipelineMultisampleStateCreateInfo ms{};
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = sampleBitsFromMode(sMode);

        VkPipelineDepthStencilStateCreateInfo ds{};
        ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        ds.depthTestEnable = key.depthTestEnable ? VK_TRUE : VK_FALSE;
        ds.depthWriteEnable = key.depthWriteEnable ? VK_TRUE : VK_FALSE;
        ds.depthCompareOp = static_cast<VkCompareOp>(key.depthCompareOp);

        VkPipelineColorBlendAttachmentState cba{};
        cba.blendEnable = key.blendEnable ? VK_TRUE : VK_FALSE;
        cba.srcColorBlendFactor = static_cast<VkBlendFactor>(key.srcColorFactor);
        cba.dstColorBlendFactor = static_cast<VkBlendFactor>(key.dstColorFactor);
        cba.colorBlendOp = static_cast<VkBlendOp>(key.colorBlendOp);
        cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
        cba.colorWriteMask = static_cast<VkColorComponentFlags>(key.colorMask);

        VkPipelineColorBlendStateCreateInfo cb{};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1u;
        cb.pAttachments = &cba;

        static const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dyn{};
        dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dyn.dynamicStateCount = 2u;
        dyn.pDynamicStates = dynStates;

        VkGraphicsPipelineCreateInfo gpci{};
        gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gpci.stageCount = 2u;
        gpci.pStages = stages;
        gpci.pVertexInputState = &vi;
        gpci.pInputAssemblyState = &ia;
        gpci.pViewportState = &vp;
        gpci.pRasterizationState = &rs;
        gpci.pMultisampleState = &ms;
        gpci.pDepthStencilState = &ds;
        gpci.pColorBlendState = &cb;
        gpci.pDynamicState = &dyn;
        gpci.layout = pipelineLayout;
        gpci.renderPass = renderPasses[sMode];
        gpci.subpass = 0u;

        VkPipeline pipe = VK_NULL_HANDLE;
        const VkResult pipeRes = vkCreateGraphicsPipelines(device, pipelineCache, 1u, &gpci, nullptr, &pipe);
        if (pipeRes != VK_SUCCESS)
        {
            std::cerr << "[vk-err] vkCreateGraphicsPipelines failed: " << pipeRes << " key=0x" << std::hex << packed << std::dec << std::endl;
            return VK_NULL_HANDLE;
        }
        ++pipelineCacheNewPipelines;
        pipelines.emplace(packed, pipe);
        return pipe;
    }

    static uint32_t computeTargetPageCount(uint32_t fbw, uint32_t drawnMaxY, uint8_t psm) noexcept
    {
        uint32_t pw = 64u, ph = 32u;
        psmPageExtent(psm, pw, ph);
        const uint32_t effFbw = std::max<uint32_t>(fbw, 1u);
        const uint32_t effH = std::max<uint32_t>(drawnMaxY, ph);
        return effFbw * ((effH + ph - 1u) / ph);
    }

    static bool getColumnLayoutForPsm(uint8_t psm, uint32_t &colW, uint32_t &colH,
                                      uint32_t &unpackedBits, bool &fullPixelBits) noexcept
    {
        switch (static_cast<GSMem::PixelStorageMode>(psm & 0x3Fu))
        {
        case GSMem::C32:
        case GSMem::Z32:
        case GSMem::Z24:
            colW = 8u; colH = 2u; unpackedBits = 32u; fullPixelBits = true; return true;
        case GSMem::C24:
        case GSMem::P8H:
        case GSMem::P4HL:
        case GSMem::P4HH:
            colW = 8u; colH = 2u; unpackedBits = 32u; fullPixelBits = false; return true;
        case GSMem::C16:
        case GSMem::C16S:
        case GSMem::Z16:
        case GSMem::Z16S:
            colW = 16u; colH = 2u; unpackedBits = 16u; fullPixelBits = true; return true;
        case GSMem::P8:
            colW = 16u; colH = 4u; unpackedBits = 8u; fullPixelBits = true; return true;
        case GSMem::P4:
            colW = 32u; colH = 4u; unpackedBits = 4u; fullPixelBits = true; return true;
        default:
            colW = 0u; colH = 0u; unpackedBits = 0u; fullPixelBits = false; return false;
        }
    }

    static bool isWholeColumnWriteRect(uint8_t psm, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) noexcept
    {
        uint32_t colW = 0u, colH = 0u, unpackedBits = 0u;
        bool fullBits = false;
        if (!getColumnLayoutForPsm(psm, colW, colH, unpackedBits, fullBits) || !fullBits || w == 0u || h == 0u)
            return false;
        return (x0 % colW == 0u) && (y0 % colH == 0u) && (w % colW == 0u) && (h % colH == 0u);
    }

    template <typename Fn>
    static bool forEachRectColumn(uint32_t bpBlocks, uint32_t bw, uint8_t psm,
                                  uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, Fn &&fn)
    {
        if (w == 0u || h == 0u)
            return true;
        uint32_t colW = 0u, colH = 0u, unpackedBits = 0u;
        bool fullBits = false;
        if (!getColumnLayoutForPsm(psm, colW, colH, unpackedBits, fullBits))
            return false;
        const uint32_t effBw = std::max<uint32_t>(bw, 1u);
        const uint32_t xEnd = x0 + w;
        const uint32_t yEnd = y0 + h;
        for (uint32_t y = y0; y < yEnd;)
        {
            const uint32_t nextY = std::min<uint32_t>(yEnd, ((y / colH) + 1u) * colH);
            for (uint32_t x = x0; x < xEnd;)
            {
                const GSMem::PageSpanInfo span = GSMem::GetPageSpan(psm, bpBlocks, effBw, x, y);
                if (!span.rowOff || span.pageW == 0u)
                    return false;
                const uint32_t pageBoundaryX = ((x / span.pageW) + 1u) * span.pageW;
                const uint32_t chunkXEnd = std::min<uint32_t>(xEnd, pageBoundaryX);
                for (uint32_t px = x; px < chunkXEnd;)
                {
                    const uint32_t nextX = std::min<uint32_t>(chunkXEnd, ((px / colW) + 1u) * colW);
                    const uint32_t pixAddr = span.pagePixelBase + span.rowOff[px & (span.pageW - 1u)];
                    const uint32_t col = ((pixAddr * unpackedBits) >> 9u) & (kVramColumnCount - 1u);
                    if (!fn(col))
                        return true;
                    px = nextX;
                }
                x = chunkXEnd;
            }
            y = nextY;
        }
        return true;
    }

    static bool buildColWordsForRectUnlocked(uint32_t bpBlocks, uint32_t bw, uint8_t psm,
                                             uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                             std::vector<ColWordMask> &out)
    {
        out.clear();
        uint32_t curWord = UINT32_MAX;
        uint64_t curMask = 0ull;
        const bool ok = forEachRectColumn(bpBlocks, bw, psm, x0, y0, w, h, [&](uint32_t col) -> bool {
            const uint32_t wIdx = col >> 6u;
            const uint64_t bit = 1ull << (col & 63u);
            if (wIdx == curWord)
            {
                curMask |= bit;
            }
            else
            {
                if (curWord != UINT32_MAX)
                    out.push_back({curWord, curMask});
                curWord = wIdx;
                curMask = bit;
            }
            return true;
        });
        if (!ok)
        {
            out.clear();
            return false;
        }
        if (curWord != UINT32_MAX)
            out.push_back({curWord, curMask});
        if (out.size() > 1u)
        {
            std::sort(out.begin(), out.end(), [](const ColWordMask &a, const ColWordMask &b) noexcept {
                return a.wordIdx < b.wordIdx;
            });
            size_t dst = 0u;
            for (size_t i = 1u; i < out.size(); ++i)
            {
                if (out[dst].wordIdx == out[i].wordIdx)
                    out[dst].mask |= out[i].mask;
                else
                    out[++dst] = out[i];
            }
            out.resize(dst + 1u);
        }
        return true;
    }

    static bool supportsPartialColByteTracking(uint8_t psm, uint32_t &unpackedBytes,
                                               uint32_t &byteOff, uint64_t &pixByteMask) noexcept
    {
        switch (static_cast<GSMem::PixelStorageMode>(psm & 0x3Fu))
        {
        case GSMem::C32:
        case GSMem::Z32:
            unpackedBytes = 4u; byteOff = 0u; pixByteMask = 0xFull; return true;
        case GSMem::C24:
        case GSMem::Z24:
            unpackedBytes = 4u; byteOff = 0u; pixByteMask = 0x7ull; return true;
        case GSMem::P8H:
            unpackedBytes = 4u; byteOff = 3u; pixByteMask = 0x1ull; return true;
        case GSMem::C16:
        case GSMem::C16S:
        case GSMem::Z16:
        case GSMem::Z16S:
            unpackedBytes = 2u; byteOff = 0u; pixByteMask = 0x3ull; return true;
        case GSMem::P8:
            unpackedBytes = 1u; byteOff = 0u; pixByteMask = 0x1ull; return true;
        default:
            unpackedBytes = 0u; byteOff = 0u; pixByteMask = 0ull; return false;
        }
    }

    static bool computeRectColByteMasks(uint32_t bpBlocks, uint32_t bw, uint8_t psm,
                                        uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                        std::unordered_map<uint32_t, uint64_t> &outColMasks)
    {
        outColMasks.clear();
        if (w == 0u || h == 0u)
            return true;
        uint32_t unpackedBytes = 0u, byteOff = 0u;
        uint64_t pixMask = 0ull;
        if (!supportsPartialColByteTracking(psm, unpackedBytes, byteOff, pixMask))
            return false;
        const uint32_t effBw = std::max<uint32_t>(bw, 1u);
        const uint32_t xEnd = x0 + w;
        const uint32_t yEnd = y0 + h;
        for (uint32_t y = y0; y < yEnd; ++y)
        {
            for (uint32_t x = x0; x < xEnd;)
            {
                const GSMem::PageSpanInfo span = GSMem::GetPageSpan(psm, bpBlocks, effBw, x, y);
                if (!span.rowOff || span.pageW == 0u)
                {
                    outColMasks.clear();
                    return false;
                }
                const uint32_t pageBoundaryX = ((x / span.pageW) + 1u) * span.pageW;
                const uint32_t chunkXEnd = std::min<uint32_t>(xEnd, pageBoundaryX);
                const uint32_t pageMask = span.pageW - 1u;
                for (uint32_t px = x; px < chunkXEnd; ++px)
                {
                    const uint32_t pixAddr = span.pagePixelBase + span.rowOff[px & pageMask];
                    const uint32_t byteAddr = (pixAddr * unpackedBytes + byteOff) & (static_cast<uint32_t>(GSMem::MEMORY_SIZE) - 1u);
                    const uint32_t col = (byteAddr >> 6u) & (kVramColumnCount - 1u);
                    outColMasks[col] |= (pixMask << (byteAddr & 63u));
                }
                x = chunkXEnd;
            }
        }
        return true;
    }

    bool rectHasGpuOwnedColumnUnlocked(const ColorTarget &ct, uint32_t bpBlocks, uint32_t bw, uint8_t psm,
                                       uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) const
    {
        if (ct.gpuSeq <= ct.syncedGpuSeq)
            return false;
        if (!pageSpanHitsBits(ct.ownedPageBits, ct.fbpPages, ct.fbpPages + ct.pageCount))
            return false;
        bool foundGpuOwned = false;
        bool needPartialByteCheck = false;
        const bool hasPartial = !ct.partialCpuColByteMask.empty();
        const bool ok = forEachRectColumn(bpBlocks, bw, psm, x0, y0, w, h, [&](uint32_t col) -> bool {
            if ((ct.ownedColBits[col >> 6u] & (1ull << (col & 63u))) == 0ull)
                return true;
            if (colWriteSeq[col] <= ct.gpuSeq)
            {
                if (hasPartial)
                {
                    auto pit = ct.partialCpuColByteMask.find(col);
                    if (pit != ct.partialCpuColByteMask.end() && pit->second != 0ull)
                    {
                        needPartialByteCheck = true;
                        return true;
                    }
                }
                foundGpuOwned = true;
                return false;
            }
            return true;
        });
        if (!ok || foundGpuOwned)
            return true;
        if (!needPartialByteCheck)
            return false;
        std::unordered_map<uint32_t, uint64_t> readMasks;
        if (!computeRectColByteMasks(bpBlocks, bw, psm, x0, y0, w, h, readMasks))
            return true;
        for (const auto &kv : readMasks)
        {
            const uint32_t col = kv.first;
            if ((ct.ownedColBits[col >> 6u] & (1ull << (col & 63u))) == 0ull || colWriteSeq[col] > ct.gpuSeq)
                continue;
            uint64_t cpuMask = 0ull;
            auto pit = ct.partialCpuColByteMask.find(col);
            if (pit != ct.partialCpuColByteMask.end())
                cpuMask = pit->second;
            if ((kv.second & ~cpuMask) != 0ull)
                return true;
        }
        return false;
    }

    ColorTarget *getOrCreateColorTargetUnlocked(uint32_t fbpPages, uint32_t fbw, uint8_t psm, uint32_t minW, uint32_t minH, uint32_t drawnEndY = 0u)
    {
        const uint32_t effPage = fbpPages & 0x1FFu;
        const uint32_t effFbw = std::max<uint32_t>(fbw, 1u);
        const uint32_t wantW = std::clamp<uint32_t>(std::max<uint32_t>(minW, effFbw * 64u), 64u, kMaxRenderTargetW);
        const uint32_t wantH = std::clamp<uint32_t>(minH, kDefaultHostH, kMaxRenderTargetH);
        const uint32_t clampedDrawnY = std::clamp<uint32_t>(drawnEndY > 0u ? drawnEndY : wantH, 32u, wantH);
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                        VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const VkImageUsageFlags msaaUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const VkSampleCountFlagBits activeSamples = sampleBitsFromMode(sampleModeFromCount(activeMsaaSamples));
        const bool useMsaa = (activeMsaaSamples > 1u);

        const uint64_t ctKey = makeCtKey(effPage, effFbw, psm);
        auto existingIt = colorTargets.find(ctKey);
        if (existingIt != colorTargets.end())
        {
            ColorTarget &ct = existingIt->second;
            ctLut[effPage] = &ct;
            const uint32_t needPhysW = ct.allocW * scaleX;
            const uint32_t needPhysH = ct.allocH * scale;
            const bool needMsaaMismatch = useMsaa
                ? (ct.msaaColor.image == VK_NULL_HANDLE || ct.msaaColor.width != needPhysW ||
                   ct.msaaColor.height != needPhysH || ct.msaaColor.samples != activeSamples)
                : (ct.msaaColor.image != VK_NULL_HANDLE);
            const bool needResize = (wantW > ct.allocW || wantH > ct.allocH ||
                                     ct.color.width != needPhysW || ct.color.height != needPhysH ||
                                     needMsaaMismatch);

            if (needResize)
            {
                const bool hadGpuContents = (ct.initializedOnGpu && ct.color.image != VK_NULL_HANDLE);
                const uint32_t oldPageCount = ct.pageCount;
                const uint32_t newAllocW = std::max<uint32_t>(ct.allocW, wantW);
                const uint32_t newAllocH = std::max<uint32_t>(ct.allocH, wantH);
                const uint32_t physW = newAllocW * scaleX;
                const uint32_t physH = newAllocH * scale;

                AllocatedImage newColor{};
                if (!createImage(physW, physH, VK_FORMAT_R8G8B8A8_UNORM, usage, VK_IMAGE_ASPECT_COLOR_BIT, newColor))
                    return nullptr;
                AllocatedImage newMsaaColor{};
                if (useMsaa &&
                    !createImage(physW, physH, VK_FORMAT_R8G8B8A8_UNORM, msaaUsage, VK_IMAGE_ASPECT_COLOR_BIT, newMsaaColor, activeSamples))
                {
                    destroyAllocatedImage(newColor);
                    return nullptr;
                }

                if (hadGpuContents && beginCommandBufferUnlocked())
                {
                    resolveMsaaColorIfDirtyUnlocked(ct);
                    transitionImageUnlocked(newColor, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                    VkClearColorValue zero{{0.0f, 0.0f, 0.0f, 0.0f}};
                    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                    vkCmdClearColorImage(slots[curSlot].cmd, newColor.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &rng);

                    const uint32_t copyW = std::min(ct.color.width, physW);
                    const uint32_t copyH = std::min(ct.color.height, physH);
                    if (copyW > 0u && copyH > 0u)
                    {
                        transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                        VkImageCopy cp{};
                        cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                        cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                        cp.extent = {copyW, copyH, 1u};
                        vkCmdCopyImage(slots[curSlot].cmd, ct.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       newColor.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &cp);
                    }
                }

                const VkImageView oldView = ct.color.view;
                const VkImageView oldMsaaView = ct.msaaColor.view;
                for (size_t i = 0u; i < framebuffers.size();)
                {
                    if (framebuffers[i].colorView == oldView ||
                        (oldMsaaView != VK_NULL_HANDLE && framebuffers[i].colorView == oldMsaaView))
                    {
                        if (framebuffers[i].fb != VK_NULL_HANDLE)
                            slots[curSlot].deferredDestroyFramebuffers.push_back(framebuffers[i].fb);
                        framebuffers.erase(framebuffers.begin() + static_cast<ptrdiff_t>(i));
                    }
                    else
                    {
                        ++i;
                    }
                }
                if (ct.color.image != VK_NULL_HANDLE)
                    slots[curSlot].deferredDestroyImages.push_back(ct.color);
                if (ct.msaaColor.image != VK_NULL_HANDLE)
                    slots[curSlot].deferredDestroyImages.push_back(ct.msaaColor);
                if (ct.sampleCopy.image != VK_NULL_HANDLE)
                    slots[curSlot].deferredDestroyImages.push_back(ct.sampleCopy);
                if (ct.guideFb != VK_NULL_HANDLE)
                {
                    slots[curSlot].deferredDestroyFramebuffers.push_back(ct.guideFb);
                    ct.guideFb = VK_NULL_HANDLE;
                }
                if (ct.guideImg.image != VK_NULL_HANDLE)
                {
                    slots[curSlot].deferredDestroyImages.push_back(ct.guideImg);
                    ct.guideImg = {};
                }
                ct.guideNeedsClear = true;
                ct.guideDepthDirty = false;
                ct.guideHasData = false;

                if (newAllocH > ct.allocH)
                    ct.lastVramUploadSeq = 0u;
                ct.color = newColor;
                ct.msaaColor = newMsaaColor;
                ct.sampleCopy = {};
                ct.msaaDirty = false;
                ct.msaaNeedsClear = false;
                ct.msaaNeedsSyncFromColor = (useMsaa && hadGpuContents);
                ct.allocW = newAllocW;
                ct.allocH = newAllocH;
                ct.logicalW = wantW;
                ct.logicalH = wantH;

                if (hadGpuContents)
                {
                    ct.drawnMaxY = std::clamp<uint32_t>(std::max<uint32_t>(ct.drawnMaxY, clampedDrawnY), 32u, ct.logicalH);
                    ct.pageCount = computeTargetPageCount(ct.fbw, ct.drawnMaxY, ct.psm);
                    ct.initializedOnGpu = true;
                    ct.lastMarkedValid = false;
                    for (uint32_t p = oldPageCount; p < ct.pageCount; ++p)
                    {
                        if (vramPopulatedPages[(effPage + p) & 511u])
                        {
                            ct.needsVramUpload = true;
                            ct.vramUploadMinY = 0u;
                            break;
                        }
                    }
                }
                else
                {
                    ct.drawnMaxY = clampedDrawnY;
                    ct.pageCount = computeTargetPageCount(ct.fbw, ct.drawnMaxY, ct.psm);
                    ct.initializedOnGpu = false;
                    ct.needsVramUpload = false;
                    ct.vramUploadMinY = 0u;
                    ct.gpuSeq = 0u;
                    ct.executedGpuSeq = 0u;
                    ct.cpuSeq = 0u;
                    ct.syncedGpuSeq = 0u;
                    ct.lastVramUploadSeq = 0u;
                    ct.clearedMaxY = 0u;
                    ct.maxAlpha = 0u;
                    ct.allColsGpuOwned = false;
                    ct.lastMarkedValid = false;
                    ct.markedPageCount = 0u;
                    ct.ownedPageBits.fill(0ull);
                    ct.ownedColBits.fill(0ull);
                    ct.partialCpuColByteMask.clear();
                    for (uint32_t p = 0u; p < ct.pageCount; ++p)
                    {
                        if (vramPopulatedPages[(effPage + p) & 511u])
                        {
                            ct.needsVramUpload = true;
                            break;
                        }
                    }
                    recomputeDirtyCtPagesUnlocked();
                }
                orPageRange(ctRangePages, effPage, ct.pageCount);
            }
            else
            {
                const uint32_t oldPageCount = ct.pageCount;
                ct.logicalW = wantW;
                ct.logicalH = wantH;
                ct.drawnMaxY = std::clamp<uint32_t>(std::max<uint32_t>(ct.drawnMaxY, clampedDrawnY), 32u, ct.logicalH);
                ct.pageCount = computeTargetPageCount(ct.fbw, ct.drawnMaxY, ct.psm);
                orPageRange(ctRangePages, effPage, ct.pageCount);
                if (ct.clearedMaxY > 0u && ct.drawnMaxY > ct.clearedMaxY)
                {
                    ct.clearedMaxY = 0u;
                    for (uint32_t p = oldPageCount; p < ct.pageCount; ++p)
                    {
                        const uint32_t pg = (effPage + p) & 511u;
                        if (vramPopulatedPages[pg] ||
                            (hasDirtyCt && pageSpanHitsBits(dirtyCtPages, pg, pg + 1u)))
                        {
                            ct.needsVramUpload = true;
                            ct.vramUploadMinY = 0u;
                            break;
                        }
                    }
                }
            }

            if (ct.checkedOverlapSeq != globalCtWriteSeq)
            {
                const uint64_t ctFreshSeq = std::max(ct.gpuSeq, ct.lastVramUploadSeq);
                for (const auto &kv : colorTargets)
                {
                    const ColorTarget &other = kv.second;
                    if (&other != &ct && other.gpuSeq > ctFreshSeq && other.gpuSeq >= other.cpuSeq &&
                        pageSpansOverlap(ct.fbpPages, ct.fbpPages + ct.pageCount, other.fbpPages, other.fbpPages + other.pageCount))
                    {
                        ct.needsVramUpload = true;
                        ct.vramUploadMinY = 0u;
                        break;
                    }
                }
                ct.checkedOverlapSeq = globalCtWriteSeq;
            }
            return &ct;
        }

        if (colorTargets.size() >= 64u)
        {
            uint64_t victimKey = 0u;
            uint64_t bestSeq = UINT64_MAX;
            bool foundVictim = false;
            for (const auto &kv : colorTargets)
            {
                const ColorTarget &cand = kv.second;
                if (cand.gpuSeq > cand.syncedGpuSeq)
                    continue;
                if (lastFast.valid && lastFast.ct == &cand)
                    continue;
                bool inPending = false;
                for (const DrawCmdItem &d : pendingDraws)
                {
                    if ((d.fbpPages == cand.fbpPages && d.fbw == cand.fbw && d.fpsm == cand.psm) ||
                        (d.hasTex && d.texFromTarget && d.texSrcFbpPages == cand.fbpPages && d.texSrcFbw == cand.fbw && d.texSrcPsm == cand.psm))
                    {
                        inPending = true;
                        break;
                    }
                }
                if (inPending)
                    continue;
                if (cand.gpuSeq <= bestSeq)
                {
                    bestSeq = cand.gpuSeq;
                    victimKey = kv.first;
                    foundVictim = true;
                }
            }
            if (foundVictim)
            {
                auto vit = colorTargets.find(victimKey);
                if (vit != colorTargets.end())
                {
                    ColorTarget &vct = vit->second;
                    const VkImageView oldView = vct.color.view;
                    const VkImageView oldMsaaView = vct.msaaColor.view;
                    for (size_t fi = 0u; fi < framebuffers.size();)
                    {
                        if (framebuffers[fi].colorView == oldView ||
                            (oldMsaaView != VK_NULL_HANDLE && framebuffers[fi].colorView == oldMsaaView))
                        {
                            if (framebuffers[fi].fb != VK_NULL_HANDLE)
                                slots[curSlot].deferredDestroyFramebuffers.push_back(framebuffers[fi].fb);
                            framebuffers.erase(framebuffers.begin() + static_cast<ptrdiff_t>(fi));
                        }
                        else
                        {
                            ++fi;
                        }
                    }
                    if (vct.color.image != VK_NULL_HANDLE)
                        slots[curSlot].deferredDestroyImages.push_back(vct.color);
                    if (vct.msaaColor.image != VK_NULL_HANDLE)
                        slots[curSlot].deferredDestroyImages.push_back(vct.msaaColor);
                    if (vct.sampleCopy.image != VK_NULL_HANDLE)
                        slots[curSlot].deferredDestroyImages.push_back(vct.sampleCopy);
                    if (vct.guideFb != VK_NULL_HANDLE)
                        slots[curSlot].deferredDestroyFramebuffers.push_back(vct.guideFb);
                    if (vct.guideImg.image != VK_NULL_HANDLE)
                        slots[curSlot].deferredDestroyImages.push_back(vct.guideImg);
                    if (lastMarkedCt == &vct)
                        lastMarkedCt = nullptr;
                    const uint32_t vPage = vct.fbpPages & 0x1FFu;
                    if (ctLut[vPage] == &vct)
                        ctLut[vPage] = nullptr;
                    colorTargets.erase(vit);
                    if (ctLut[vPage] == nullptr)
                    {
                        for (auto &kv : colorTargets)
                        {
                            if (kv.second.fbpPages == vPage && (!ctLut[vPage] || kv.second.gpuSeq >= ctLut[vPage]->gpuSeq))
                                ctLut[vPage] = &kv.second;
                        }
                    }
                    ctRangePages.fill(0ull);
                    for (const auto &kv : colorTargets)
                        orPageRange(ctRangePages, kv.second.fbpPages, kv.second.pageCount);
                    recomputeDirtyCtPagesUnlocked();
                }
            }
        }

        ColorTarget ct{};
        ct.fbpPages = effPage;
        ct.fbw = effFbw;
        ct.psm = psm;
        ct.allocW = wantW;
        ct.allocH = wantH;
        ct.logicalW = wantW;
        ct.logicalH = wantH;
        ct.drawnMaxY = clampedDrawnY;
        ct.pageCount = computeTargetPageCount(ct.fbw, ct.drawnMaxY, ct.psm);
        ct.checkedOverlapSeq = globalCtWriteSeq;
        for (uint32_t p = 0u; p < ct.pageCount; ++p)
        {
            if (vramPopulatedPages[(effPage + p) & 511u])
            {
                ct.needsVramUpload = true;
                break;
            }
        }
        if (!ct.needsVramUpload)
        {
            for (const auto &kv : colorTargets)
            {
                const ColorTarget &other = kv.second;
                if (other.gpuSeq > 0u && other.gpuSeq >= other.cpuSeq &&
                    pageSpansOverlap(effPage, effPage + ct.pageCount, other.fbpPages, other.fbpPages + other.pageCount))
                {
                    ct.needsVramUpload = true;
                    break;
                }
            }
        }

        const uint32_t physW = ct.allocW * scaleX;
        const uint32_t physH = ct.allocH * scale;
        if (!createImage(physW, physH, VK_FORMAT_R8G8B8A8_UNORM, usage, VK_IMAGE_ASPECT_COLOR_BIT, ct.color))
            return nullptr;
        if (useMsaa &&
            !createImage(physW, physH, VK_FORMAT_R8G8B8A8_UNORM, msaaUsage, VK_IMAGE_ASPECT_COLOR_BIT, ct.msaaColor, activeSamples))
        {
            destroyAllocatedImage(ct.color);
            return nullptr;
        }

        auto inserted = colorTargets.emplace(ctKey, std::move(ct));
        ColorTarget *ptr = &inserted.first->second;
        ctLut[effPage] = ptr;
        orPageRange(ctRangePages, effPage, ptr->pageCount);
        return ptr;
    }

    DepthTarget *getOrCreateDepthTargetUnlocked(uint32_t zbpPages, uint32_t logicalW, uint32_t logicalH)
    {
        const uint32_t effZbp = zbpPages & 0x1FFu;
        const VkSampleCountFlagBits activeSamples = sampleBitsFromMode(sampleModeFromCount(activeMsaaSamples));
        const bool useMsaa = (activeMsaaSamples > 1u);
        const bool wantSampled = useMsaa || (flowGuideEnabledFlag && supportsD32Sampled);
        if (DepthTarget *existing = dtLut[effZbp])
        {
            if (existing->logicalW >= logicalW && existing->logicalH >= logicalH &&
                existing->depth.width >= logicalW * scaleX && existing->depth.height >= logicalH * scale &&
                existing->depth.samples == activeSamples &&
                (!wantSampled || existing->supportsSampling))
            {
                return existing;
            }
            // Recreate larger or sampled depth target safely via deferred destruction
            for (size_t i = 0u; i < framebuffers.size();)
            {
                if (framebuffers[i].depthView == existing->depth.view)
                {
                    if (framebuffers[i].fb != VK_NULL_HANDLE)
                        slots[curSlot].deferredDestroyFramebuffers.push_back(framebuffers[i].fb);
                    framebuffers.erase(framebuffers.begin() + static_cast<ptrdiff_t>(i));
                }
                else
                    ++i;
            }
            if (existing->depthOnlyFb != VK_NULL_HANDLE)
            {
                slots[curSlot].deferredDestroyFramebuffers.push_back(existing->depthOnlyFb);
                existing->depthOnlyFb = VK_NULL_HANDLE;
            }
            if (existing->depth.image != VK_NULL_HANDLE)
                slots[curSlot].deferredDestroyImages.push_back(existing->depth);
            dtLut[effZbp] = nullptr;
            depthTargets.erase(effZbp);
        }

        DepthTarget dt{};
        dt.zbpPages = effZbp;
        dt.logicalW = logicalW;
        dt.logicalH = logicalH;
        dt.supportsSampling = wantSampled;
        const VkImageUsageFlags depthUsage = useMsaa
            ? (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
            : (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               (wantSampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0u));
        if (!createImage(logicalW * scaleX, logicalH * scale, VK_FORMAT_D32_SFLOAT,
                         depthUsage, VK_IMAGE_ASPECT_DEPTH_BIT, dt.depth, activeSamples))
        {
            return nullptr;
        }
        auto inserted = depthTargets.emplace(effZbp, std::move(dt));
        dtLut[effZbp] = &inserted.first->second;
        return dtLut[effZbp];
    }

    VkFramebuffer ensureDepthOnlyFramebufferUnlocked(DepthTarget &dt)
    {
        if (dt.depthOnlyFb != VK_NULL_HANDLE)
            return dt.depthOnlyFb;
        const uint8_t sMode = sampleModeFromCount(activeMsaaSamples);
        if (sMode == 0u || depthBlitRenderPasses[sMode] == VK_NULL_HANDLE || dt.depth.view == VK_NULL_HANDLE)
            return VK_NULL_HANDLE;
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = depthBlitRenderPasses[sMode];
        fci.attachmentCount = 1u;
        fci.pAttachments = &dt.depth.view;
        fci.width = dt.depth.width;
        fci.height = dt.depth.height;
        fci.layers = 1u;
        if (vkCreateFramebuffer(device, &fci, nullptr, &dt.depthOnlyFb) != VK_SUCCESS)
        {
            dt.depthOnlyFb = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
        return dt.depthOnlyFb;
    }

    void resolveMsaaColorIfDirtyUnlocked(ColorTarget &ct)
    {
        if (activeMsaaSamples <= 1u || !ct.msaaDirty ||
            ct.msaaColor.image == VK_NULL_HANDLE || ct.color.image == VK_NULL_HANDLE)
        {
            return;
        }
        if (!beginCommandBufferUnlocked())
            return;
        transitionImageUnlocked(ct.msaaColor, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageResolve r{};
        r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        r.extent = {ct.color.width, ct.color.height, 1u};
        vkCmdResolveImage(slots[curSlot].cmd,
                          ct.msaaColor.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          ct.color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          1u, &r);
        ct.msaaDirty = false;
    }

    void syncColorToMsaaUnlocked(ColorTarget &ct, DepthTarget &dt)
    {
        if (activeMsaaSamples <= 1u || !ct.msaaNeedsSyncFromColor ||
            ct.msaaColor.image == VK_NULL_HANDLE || ct.color.image == VK_NULL_HANDLE)
        {
            return;
        }
        if (!beginCommandBufferUnlocked())
            return;
        if (slots[curSlot].vtxOffset + 256u > kVtxSlotBytes ||
            slots[curSlot].descAllocCount + 4u >= kMaxDescriptorsPerSlot)
        {
            submitCurrentSlotUnlocked(false);
            if (!beginCommandBufferUnlocked())
                return;
        }

        const uint32_t physW = ct.msaaColor.width;
        const uint32_t physH = ct.msaaColor.height;
        const float fw = static_cast<float>(physW);
        const float fh = static_cast<float>(physH);
        const VkGsVertex qv[6] = {
            {0.0f, 0.0f, 0.0f, 0x80808080u, 0.0f, 0.0f, 1.0f, 0.0f},
            {fw,   0.0f, 0.0f, 0x80808080u, 1.0f, 0.0f, 1.0f, 0.0f},
            {fw,   fh,   0.0f, 0x80808080u, 1.0f, 1.0f, 1.0f, 0.0f},
            {0.0f, 0.0f, 0.0f, 0x80808080u, 0.0f, 0.0f, 1.0f, 0.0f},
            {fw,   fh,   0.0f, 0x80808080u, 1.0f, 1.0f, 1.0f, 0.0f},
            {0.0f, fh,   0.0f, 0x80808080u, 0.0f, 1.0f, 1.0f, 0.0f},
        };
        const VkDeviceSize vOff = slots[curSlot].vtxBase + slots[curSlot].vtxOffset;
        std::memcpy(vtxPtr + vOff, qv, sizeof(qv));
        slots[curSlot].vtxOffset += (sizeof(qv) + 15ull) & ~15ull;

        transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        transitionImageUnlocked(ct.msaaColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        transitionImageUnlocked(dt.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);

        const uint8_t sMode = sampleModeFromCount(activeMsaaSamples);
        VkFramebuffer fb = getOrCreateFramebufferUnlocked(ct, dt);
        PipelineKey pk{};
        pk.colorMask = 0xFu;
        pk.blendEnable = false;
        pk.srcColorFactor = VK_BLEND_FACTOR_ONE;
        pk.dstColorFactor = VK_BLEND_FACTOR_ZERO;
        pk.colorBlendOp = VK_BLEND_OP_ADD;
        pk.depthTestEnable = false;
        pk.depthWriteEnable = false;
        pk.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        pk.sampleMode = sMode;
        VkPipeline pipe = getOrCreatePipelineUnlocked(pk);
        VkDescriptorSet set = getOrAllocDescSetUnlocked(ct.color.view, 0u, dummyWhiteTex.view);
        if (fb == VK_NULL_HANDLE || pipe == VK_NULL_HANDLE || set == VK_NULL_HANDLE)
            return;

        VkRenderPassBeginInfo rpbi{};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = renderPasses[sMode];
        rpbi.framebuffer = fb;
        rpbi.renderArea.extent = {physW, physH};
        vkCmdBeginRenderPass(slots[curSlot].cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindVertexBuffers(slots[curSlot].cmd, 0u, 1u, &vtxBuffer, &vOff);
        vkCmdBindPipeline(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0u, 1u, &set, 0u, nullptr);
        VkViewport vp{0.0f, 0.0f, fw, fh, 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {physW, physH}};
        vkCmdSetViewport(slots[curSlot].cmd, 0u, 1u, &vp);
        vkCmdSetScissor(slots[curSlot].cmd, 0u, 1u, &sc);

        VkGsPushConstants pc{};
        pc.invRtW = 1.0f / fw;
        pc.invRtH = 1.0f / fh;
        pc.uvScaleX = 1.0f;
        pc.uvScaleY = 1.0f;
        pc.flags = (1u << 0u) | (1u << 2u) | (1u << 3u); // tme=1, tcc=1, tfx=1 (DECAL)
        pc.ateAndAlpha = 1u;
        vkCmdPushConstants(slots[curSlot].cmd, pipelineLayout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, sizeof(VkGsPushConstants), &pc);
        vkCmdDraw(slots[curSlot].cmd, 6u, 1u, 0u, 0u);
        vkCmdEndRenderPass(slots[curSlot].cmd);

        ct.msaaNeedsSyncFromColor = false;
        ct.msaaNeedsClear = false;
        ct.msaaDirty = false;
    }

    VkDescriptorSet getOrAllocDepthDescSetUnlocked(VkImageView depthView)
    {
        FrameSlot &fs = slots[curSlot];
        const uint64_t k = reinterpret_cast<uintptr_t>(depthView);
        auto it = fs.depthDescCache.find(k);
        if (it != fs.depthDescCache.end())
            return it->second;

        if (fs.depthDescAllocCount >= kMaxDepthDescriptorsPerSlot)
            return VK_NULL_HANDLE;

        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = fs.descPool;
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &depthBlitDescSetLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(device, &dsai, &set) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        ++fs.depthDescAllocCount;

        VkDescriptorImageInfo dii{};
        dii.imageView = depthView;
        dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet wds{};
        wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds.dstSet = set;
        wds.dstBinding = 0u;
        wds.descriptorCount = 1u;
        wds.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        wds.pImageInfo = &dii;
        vkUpdateDescriptorSets(device, 1u, &wds, 0u, nullptr);

        fs.depthDescCache.emplace(k, set);
        return set;
    }

    void blitMsaaDepthUnlocked(DepthTarget &srcDt, DepthTarget &dstDt,
                               int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                               int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1)
    {
        const uint8_t sMode = sampleModeFromCount(activeMsaaSamples);
        if (sMode == 0u || depthBlitRenderPasses[sMode] == VK_NULL_HANDLE || depthBlitPipelines[sMode] == VK_NULL_HANDLE)
            return;
        if (!dstDt.initializedOnGpu)
            ensureDepthTargetInitializedUnlocked(dstDt);
        if (slots[curSlot].depthDescAllocCount + 1u >= kMaxDepthDescriptorsPerSlot)
        {
            submitCurrentSlotUnlocked(false);
            if (!beginCommandBufferUnlocked())
                return;
        }
        VkFramebuffer dstFb = ensureDepthOnlyFramebufferUnlocked(dstDt);
        VkDescriptorSet set = getOrAllocDepthDescSetUnlocked(srcDt.depth.view);
        if (dstFb == VK_NULL_HANDLE || set == VK_NULL_HANDLE)
            return;

        transitionImageUnlocked(srcDt.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        transitionImageUnlocked(dstDt.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);

        VkRenderPassBeginInfo rpbi{};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = depthBlitRenderPasses[sMode];
        rpbi.framebuffer = dstFb;
        rpbi.renderArea.extent = {dstDt.depth.width, dstDt.depth.height};
        vkCmdBeginRenderPass(slots[curSlot].cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depthBlitPipelines[sMode]);
        vkCmdBindDescriptorSets(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depthBlitPipelineLayout, 0u, 1u, &set, 0u, nullptr);

        VkViewport vp{0.0f, 0.0f, static_cast<float>(dstDt.depth.width), static_cast<float>(dstDt.depth.height), 0.0f, 1.0f};
        VkRect2D sc{{dx0, dy0}, {static_cast<uint32_t>(dx1 - dx0), static_cast<uint32_t>(dy1 - dy0)}};
        vkCmdSetViewport(slots[curSlot].cmd, 0u, 1u, &vp);
        vkCmdSetScissor(slots[curSlot].cmd, 0u, 1u, &sc);

        DepthBlitPushConstants dpc{};
        dpc.srcOffX = static_cast<float>(sx0);
        dpc.srcOffY = static_cast<float>(sy0);
        dpc.srcScaleX = static_cast<float>(sx1 - sx0) / static_cast<float>(std::max<int32_t>(1, dx1 - dx0));
        dpc.srcScaleY = static_cast<float>(sy1 - sy0) / static_cast<float>(std::max<int32_t>(1, dy1 - dy0));
        dpc.maxSrcX = static_cast<float>(srcDt.depth.width > 0u ? srcDt.depth.width - 1u : 0u);
        dpc.maxSrcY = static_cast<float>(srcDt.depth.height > 0u ? srcDt.depth.height - 1u : 0u);
        dpc.dstOffX = static_cast<float>(dx0);
        dpc.dstOffY = static_cast<float>(dy0);
        vkCmdPushConstants(slots[curSlot].cmd, depthBlitPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, sizeof(DepthBlitPushConstants), &dpc);
        vkCmdDraw(slots[curSlot].cmd, 3u, 1u, 0u, 0u);
        vkCmdEndRenderPass(slots[curSlot].cmd);
        dstDt.initializedOnGpu = true;
    }

    bool ensureVramTmpImageUnlocked(uint32_t minW, uint32_t minH)
    {
        if (vramUploadTmp.image != VK_NULL_HANDLE &&
            vramUploadTmp.width >= minW && vramUploadTmp.height >= minH)
        {
            return true;
        }
        if (vramUploadTmp.image != VK_NULL_HANDLE)
        {
            slots[curSlot].deferredDestroyImages.push_back(vramUploadTmp);
            vramUploadTmp = {};
        }
        return createImage(std::max<uint32_t>(kMaxRenderTargetW, minW),
                           std::max<uint32_t>(kMaxRenderTargetH, minH),
                           VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, vramUploadTmp);
    }

    void ensureColorTargetInitializedUnlocked(ColorTarget &ct)
    {
        if (ct.initializedOnGpu && (!ct.needsVramUpload || ct.vramUploadMinY > 0u))
            return;
        if (!beginCommandBufferUnlocked())
            return;
        if (!ct.initializedOnGpu && !ct.needsVramUpload)
        {
            transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            VkClearColorValue zero{{0.0f, 0.0f, 0.0f, 0.0f}};
            VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            vkCmdClearColorImage(slots[curSlot].cmd, ct.color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &rng);
            ct.initializedOnGpu = true;
            ct.msaaDirty = false;
            ct.msaaNeedsSyncFromColor = false;
            ct.msaaNeedsClear = (activeMsaaSamples > 1u);
            return;
        }

        // Upload 1x local VRAM contents into scaled ColorTarget
        {
            std::vector<ColorTarget *> syncTargets;
            if (ct.initializedOnGpu && ct.executedGpuSeq > ct.syncedGpuSeq)
                syncTargets.push_back(&ct);
            if (hasDirtyCt && pageSpanHitsBits(dirtyCtPages, ct.fbpPages, ct.fbpPages + ct.pageCount))
            {
                for (auto &kv : colorTargets)
                {
                    ColorTarget &other = kv.second;
                    if (&other != &ct && other.executedGpuSeq > other.syncedGpuSeq &&
                        pageSpansOverlap(ct.fbpPages, ct.fbpPages + ct.pageCount, other.fbpPages, other.fbpPages + other.pageCount))
                    {
                        syncTargets.push_back(&other);
                    }
                }
            }
            if (!syncTargets.empty())
            {
                std::sort(syncTargets.begin(), syncTargets.end(), [](const ColorTarget *a, const ColorTarget *b) noexcept {
                    return a->executedGpuSeq < b->executedGpuSeq;
                });
                for (ColorTarget *t : syncTargets)
                    readTargetRegionToVramUnlocked(*t);
                if (!beginCommandBufferUnlocked())
                    return;
            }
        }
        ct.needsVramUpload = false;
        ct.vramUploadMinY = 0u;
        ct.initializedOnGpu = true;
        if (!vram)
            return;

        const size_t pxCount = static_cast<size_t>(ct.logicalW) * ct.logicalH;
        linearScratch.resize(pxCount);
        vramHost.readLinearRgbaFromLocalMemory(ct.fbpPages, ct.fbw, ct.psm, ct.logicalW, ct.logicalH, linearScratch.data());
        ct.lastVramUploadSeq = opSeq;
        if (ct.psm == GS_PSM_CT32)
        {
            uint8_t uploadMaxA = 0u;
            for (size_t i = 0u; i < pxCount; ++i)
                uploadMaxA = std::max<uint8_t>(uploadMaxA, static_cast<uint8_t>(linearScratch[i] >> 24u));
            ct.maxAlpha = uploadMaxA;
        }
        else if (ct.psm == GS_PSM_CT16 || ct.psm == GS_PSM_CT16S)
        {
            ct.maxAlpha = 0x80u;
        }
        else
        {
            ct.maxAlpha = 255u;
        }
        if (scale == 1u && scaleX == 1u)
        {
            uploadBytesToImageUnlocked(ct.color, linearScratch.data(), ct.logicalW, ct.logicalH, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        }
        else if (ensureVramTmpImageUnlocked(ct.logicalW, ct.logicalH))
        {
            uploadBytesToImageUnlocked(vramUploadTmp, linearScratch.data(), ct.logicalW, ct.logicalH, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            blit.srcOffsets[1] = {static_cast<int32_t>(ct.logicalW), static_cast<int32_t>(ct.logicalH), 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            blit.dstOffsets[1] = {static_cast<int32_t>(std::min<uint32_t>(ct.logicalW * scaleX, ct.color.width)),
                                  static_cast<int32_t>(std::min<uint32_t>(ct.logicalH * scale, ct.color.height)), 1};
            vkCmdBlitImage(slots[curSlot].cmd, vramUploadTmp.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           ct.color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit, VK_FILTER_NEAREST);
        }
        ct.msaaDirty = false;
        ct.msaaNeedsClear = false;
        ct.msaaNeedsSyncFromColor = (activeMsaaSamples > 1u);
    }

    void ensureDepthTargetInitializedUnlocked(DepthTarget &dt)
    {
        if (dt.initializedOnGpu)
            return;
        if (activeMsaaSamples <= 1u)
        {
            transitionImageUnlocked(dt.depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
            VkClearDepthStencilValue dsv{0.0f, 0u};
            VkImageSubresourceRange rng{VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, 0u, 1u};
            vkCmdClearDepthStencilImage(slots[curSlot].cmd, dt.depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dsv, 1u, &rng);
            dt.initializedOnGpu = true;
            return;
        }
        const uint8_t sMode = sampleModeFromCount(activeMsaaSamples);
        VkFramebuffer dFb = ensureDepthOnlyFramebufferUnlocked(dt);
        if (dFb == VK_NULL_HANDLE)
            return;
        if (depthClearRenderPasses[sMode] != VK_NULL_HANDLE)
        {
            VkClearValue clearVal{};
            clearVal.depthStencil = {0.0f, 0u};
            VkRenderPassBeginInfo rpbi{};
            rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rpbi.renderPass = depthClearRenderPasses[sMode];
            rpbi.framebuffer = dFb;
            rpbi.renderArea.extent = {dt.depth.width, dt.depth.height};
            rpbi.clearValueCount = 1u;
            rpbi.pClearValues = &clearVal;
            vkCmdBeginRenderPass(slots[curSlot].cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdEndRenderPass(slots[curSlot].cmd);
            dt.depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            dt.initializedOnGpu = true;
            return;
        }
        if (depthBlitRenderPasses[sMode] == VK_NULL_HANDLE)
            return;
        transitionImageUnlocked(dt.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkRenderPassBeginInfo rpbi{};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = depthBlitRenderPasses[sMode];
        rpbi.framebuffer = dFb;
        rpbi.renderArea.extent = {dt.depth.width, dt.depth.height};
        vkCmdBeginRenderPass(slots[curSlot].cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment ca{};
        ca.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        ca.clearValue.depthStencil = {0.0f, 0u};
        VkClearRect cr{{{0, 0}, {dt.depth.width, dt.depth.height}}, 0u, 1u};
        vkCmdClearAttachments(slots[curSlot].cmd, 1u, &ca, 1u, &cr);
        vkCmdEndRenderPass(slots[curSlot].cmd);
        dt.initializedOnGpu = true;
    }

    VkFramebuffer getOrCreateFramebufferUnlocked(const ColorTarget &ct, const DepthTarget &dt)
    {
        const bool useMsaa = (activeMsaaSamples > 1u && ct.msaaColor.view != VK_NULL_HANDLE);
        const VkImageView colorView = useMsaa ? ct.msaaColor.view : ct.color.view;
        const uint32_t fbW = useMsaa ? ct.msaaColor.width : ct.color.width;
        const uint32_t fbH = useMsaa ? ct.msaaColor.height : ct.color.height;
        const uint8_t sMode = useMsaa ? sampleModeFromCount(activeMsaaSamples) : 0u;
        for (const auto &fb : framebuffers)
        {
            if (fb.colorView == colorView && fb.depthView == dt.depth.view &&
                fb.width == fbW && fb.height == fbH)
                return fb.fb;
        }
        VkImageView views[2] = {colorView, dt.depth.view};
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = renderPasses[sMode];
        fci.attachmentCount = 2u;
        fci.pAttachments = views;
        fci.width = fbW;
        fci.height = fbH;
        fci.layers = 1u;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (vkCreateFramebuffer(device, &fci, nullptr, &fb) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        framebuffers.push_back({fb, colorView, dt.depth.view, fbW, fbH});
        return fb;
    }

    AllocatedImage *uploadOrGetTexUnlocked(const DrawCmdItem &d, uint32_t *outSlotIdx = nullptr)
    {
        const bool wantMips = ((d.samplerIdx & 16u) != 0u) && supportsLinearBlit && d.texW >= 16 && d.texH >= 16;
        const uint32_t wantW = static_cast<uint32_t>(std::max<int>(1, d.texW));
        const uint32_t wantH = static_cast<uint32_t>(std::max<int>(1, d.texH));

        const void *pxPtr = nullptr;
        uint8_t knownMinAlpha = 0u;
        uint8_t knownMaxAlpha = 255u;
        bool hasKnownMaxAlpha = false;
        if (d.pendingTexIdx < pendingTexSpans.size())
        {
            const PendingTexSpan &sp = pendingTexSpans[d.pendingTexIdx];
            if (sp.count > 0u && sp.offset + sp.count <= pendingTexArena.size())
            {
                pxPtr = static_cast<const void *>(pendingTexArena.data() + sp.offset);
                knownMinAlpha = sp.minAlpha;
                knownMaxAlpha = sp.maxAlpha;
                hasKnownMaxAlpha = true;
            }
        }
        if (!pxPtr)
            pxPtr = static_cast<const void *>(d.texPixels);

        uint64_t contentHashLo = d.texContentHashLo;
        uint64_t contentHashHi = d.texContentHashHi;
        const uint64_t effPackGen = d.hasTexContentHash ? d.texPackGen : texPackGen;
        bool hasContentHash = d.hasTexContentHash;

        // Level 1: O(1) lookup by unchanged (decodeSeq, regHash64) if DrawCmdItem lacked precomputed hash
        if (!hasContentHash && d.texDecodeSeq != 0u)
        {
            const size_t dsIdx = static_cast<size_t>(makeDecodeSeqKey(d.texDecodeSeq, d.texHash64)) & (kDecodeSeqCacheSize - 1u);
            const DecodeSeqCacheEntry &dsEntry = texDecodeSeqCache[dsIdx];
            if (dsEntry.decodeSeq == d.texDecodeSeq &&
                dsEntry.regHash64 == d.texHash64 &&
                dsEntry.width == wantW &&
                dsEntry.height == wantH &&
                dsEntry.packGen == effPackGen)
            {
                contentHashLo = dsEntry.contentHashLo;
                contentHashHi = dsEntry.contentHashHi;
                if (!hasKnownMaxAlpha)
                {
                    knownMinAlpha = dsEntry.minAlpha;
                    knownMaxAlpha = dsEntry.maxAlpha;
                    hasKnownMaxAlpha = true;
                }
                hasContentHash = true;
            }
        }
        if (!hasContentHash && pxPtr && d.texW > 0 && d.texH > 0)
        {
            const FastTexContentHash fh = computeFastTexContentHashAndMaxAlpha(
                wantW, wantH, static_cast<const uint32_t *>(pxPtr));
            contentHashLo = fh.lo;
            contentHashHi = fh.hi;
            if (!hasKnownMaxAlpha)
            {
                knownMinAlpha = fh.minAlpha;
                knownMaxAlpha = fh.maxAlpha;
                hasKnownMaxAlpha = true;
            }
            hasContentHash = true;
        }
        if (!hasContentHash)
            return &dummyWhiteTex;

        auto bindDecodeSeqEntry = [&](size_t slotIdx, uint8_t minAlphaVal, uint8_t maxAlphaVal) noexcept {
            if (d.texDecodeSeq == 0u)
                return;
            const size_t dsIdx = static_cast<size_t>(makeDecodeSeqKey(d.texDecodeSeq, d.texHash64)) & (kDecodeSeqCacheSize - 1u);
            DecodeSeqCacheEntry &dsEntry = texDecodeSeqCache[dsIdx];
            dsEntry.decodeSeq = d.texDecodeSeq;
            dsEntry.regHash64 = d.texHash64;
            dsEntry.contentHashLo = contentHashLo;
            dsEntry.contentHashHi = contentHashHi;
            dsEntry.packGen = effPackGen;
            dsEntry.width = wantW;
            dsEntry.height = wantH;
            dsEntry.minAlpha = minAlphaVal;
            dsEntry.maxAlpha = maxAlphaVal;
            dsEntry.slotIdx = slotIdx;
        };

        // Level 2: Content-addressed lookup (survives dynamic VRAM re-streaming with zero vkCreateImage!)
        const uint64_t key = makeTexContentMapKey(contentHashLo, contentHashHi, wantW, wantH, effPackGen);
        size_t upgradeSlotIdx = SIZE_MAX;
        auto it = texCacheMap.find(key);
        if (it != texCacheMap.end())
        {
            TexCacheSlot &slot = texCache[it->second];
            if (slot.valid &&
                slot.contentHashLo == contentHashLo &&
                slot.contentHashHi == contentHashHi &&
                slot.packGen == effPackGen &&
                slot.width == wantW && slot.height == wantH)
            {
                const bool mipsSatisfied = !wantMips || slot.img.mipLevels > 1u ||
                                           (slot.img.width < 2u && slot.img.height < 2u);
                if (mipsSatisfied)
                {
                    if (outSlotIdx)
                        *outSlotIdx = static_cast<uint32_t>(it->second);
                    slot.lastUse = ++texUseClock;
                    slot.lastBatchSeq = batchSeq;
                    slot.lastPendingBatchGen = pendingBatchGen;
                    slot.lastSubmitSeq = slots[curSlot].submitSeq;
                    slot.lastSlotIdx = curSlot;
                    bindDecodeSeqEntry(it->second, slot.minAlpha, slot.maxAlpha);
                    return &slot.img;
                }
                upgradeSlotIdx = it->second;
            }
        }

        if (!pxPtr || d.texW <= 0 || d.texH <= 0)
        {
            if (upgradeSlotIdx < texCache.size() && texCache[upgradeSlotIdx].valid &&
                texCache[upgradeSlotIdx].img.image != VK_NULL_HANDLE)
            {
                TexCacheSlot &slot = texCache[upgradeSlotIdx];
                if (outSlotIdx)
                    *outSlotIdx = static_cast<uint32_t>(upgradeSlotIdx);
                slot.lastUse = ++texUseClock;
                slot.lastBatchSeq = batchSeq;
                slot.lastPendingBatchGen = pendingBatchGen;
                slot.lastSubmitSeq = slots[curSlot].submitSeq;
                slot.lastSlotIdx = curSlot;
                bindDecodeSeqEntry(upgradeSlotIdx, slot.minAlpha, slot.maxAlpha);
                return &slot.img;
            }
            return &dummyWhiteTex;
        }

        VkScopedProf pfTex(g_profVkTexUpUs);
        uint32_t uploadW = wantW;
        uint32_t uploadH = wantH;
        const void *uploadPxPtr = pxPtr;
        bool replacedWithHd = false;
        if (texDumpActive || texPackActive)
        {
            const uint32_t *srcRgba32 = static_cast<const uint32_t *>(pxPtr);
            const uint64_t contentHash = GSVulkanBackend::computeTextureContentHash(wantW, wantH, srcRgba32);
            if (texDumpActive && texDumpedHashes.insert(contentHash).second)
            {
                const std::string fname = formatHash16Hex(contentHash) + "_" +
                                          std::to_string(wantW) + "x" + std::to_string(wantH) + ".png";
                const std::filesystem::path outPath = std::filesystem::path(texDumpDirStr) / fname;
                const size_t pxCount = static_cast<size_t>(wantW) * static_cast<size_t>(wantH);
                PendingPngDump job{};
                job.path = outPath.string();
                job.width = wantW;
                job.height = wantH;
                job.rgba.resize(pxCount * 4u);
                for (size_t pi = 0u; pi < pxCount; ++pi)
                {
                    const uint32_t p = srcRgba32[pi];
                    const uint8_t ps2A = static_cast<uint8_t>(p >> 24u);
                    const uint8_t pngA = (ps2A >= 128u)
                                             ? 255u
                                             : static_cast<uint8_t>((static_cast<uint32_t>(ps2A) * 255u + 64u) / 128u);
                    job.rgba[pi * 4u + 0u] = static_cast<uint8_t>(p & 0xFFu);
                    job.rgba[pi * 4u + 1u] = static_cast<uint8_t>((p >> 8u) & 0xFFu);
                    job.rgba[pi * 4u + 2u] = static_cast<uint8_t>((p >> 16u) & 0xFFu);
                    job.rgba[pi * 4u + 3u] = pngA;
                }
                if (!enqueuePngDumpUnlocked(std::move(job)))
                    texDumpedHashes.erase(contentHash);
            }
            if (texPackActive)
            {
                auto packIt = texPackFiles.find(contentHash);
                if (packIt != texPackFiles.end())
                {
                    auto ramIt = texPackRamMap.find(contentHash);
                    if (ramIt != texPackRamMap.end())
                    {
                        texPackRamLru.splice(texPackRamLru.begin(), texPackRamLru, ramIt->second);
                        const DecodedPackPngEntry &cached = *ramIt->second;
                        uploadW = cached.width;
                        uploadH = cached.height;
                        uploadPxPtr = static_cast<const void *>(cached.rgba.data());
                        replacedWithHd = true;
                        if (texPackLoadedHashes.insert(contentHash).second)
                            ++texPackLoadedCountVal;
                    }
                    else
                    {
                        uint32_t hdW = 0u;
                        uint32_t hdH = 0u;
                        std::vector<uint8_t> decodedRgba;
                        if (ps2x_png::loadPngRgba8(packIt->second.string().c_str(), hdW, hdH, decodedRgba))
                        {
                            const uint32_t maxDim = physProps.limits.maxImageDimension2D > 0u ? physProps.limits.maxImageDimension2D : 8192u;
                            const uint64_t hdBytes = static_cast<uint64_t>(hdW) * static_cast<uint64_t>(hdH) * 4ull;
                            if (hdW > 0u && hdH > 0u && hdW <= maxDim && hdH <= maxDim &&
                                hdBytes > 0ull && hdBytes <= static_cast<uint64_t>(std::numeric_limits<size_t>::max()) &&
                                decodedRgba.size() >= static_cast<size_t>(hdBytes))
                            {
                                decodedRgba.resize(static_cast<size_t>(hdBytes));
                                // Convert standard PNG alpha [0..255] into PS2 GS alpha [0..128]
                                const size_t hdPxCount = static_cast<size_t>(hdW) * static_cast<size_t>(hdH);
                                for (size_t pi = 0u; pi < hdPxCount; ++pi)
                                {
                                    const uint8_t pngA = decodedRgba[pi * 4u + 3u];
                                    decodedRgba[pi * 4u + 3u] =
                                        static_cast<uint8_t>((static_cast<uint32_t>(pngA) * 128u + 127u) / 255u);
                                }
                                const size_t entryBytes = decodedRgba.size();
                                if (entryBytes <= kTexPackRamCacheBudgetBytes)
                                {
                                    while (!texPackRamLru.empty() &&
                                           texPackRamBytes + entryBytes > kTexPackRamCacheBudgetBytes)
                                    {
                                        const DecodedPackPngEntry &evict = texPackRamLru.back();
                                        texPackRamBytes -= evict.rgba.size();
                                        texPackRamMap.erase(evict.contentHash);
                                        texPackRamLru.pop_back();
                                    }
                                    texPackRamLru.push_front(DecodedPackPngEntry{contentHash, hdW, hdH, std::move(decodedRgba)});
                                    texPackRamMap[contentHash] = texPackRamLru.begin();
                                    texPackRamBytes += entryBytes;
                                    uploadPxPtr = static_cast<const void *>(texPackRamLru.front().rgba.data());
                                }
                                else
                                {
                                    texOverrideScratch = std::move(decodedRgba);
                                    uploadPxPtr = static_cast<const void *>(texOverrideScratch.data());
                                }
                                uploadW = hdW;
                                uploadH = hdH;
                                replacedWithHd = true;
                                if (texPackLoadedHashes.insert(contentHash).second)
                                    ++texPackLoadedCountVal;
                            }
                        }
                    }
                }
            }
        }
        const uint32_t uploadMipsCount = wantMips ? computeMipLevels(uploadW, uploadH) : 1u;

        auto slotBusyState = [&](const TexCacheSlot &s) -> uint32_t {
            if (!s.valid || s.img.image == VK_NULL_HANDLE)
                return 0u;
            if (s.lastPendingBatchGen == pendingBatchGen)
                return 4u;
            if (s.lastBatchSeq == batchSeq ||
                (slots[curSlot].cmdRecording && s.lastSubmitSeq == slots[curSlot].submitSeq))
                return 3u;
            if (s.lastSlotIdx < kInFlightSlots &&
                slots[s.lastSlotIdx].fenceSubmitted &&
                slots[s.lastSlotIdx].submitSeq == s.lastSubmitSeq)
                return 2u;
            return 0u;
        };

        // Pick existing slot (for mipmap upgrade) or empty/idle LRU slot across bounded probes
        const size_t cap = texCache.size();
        size_t victim = (upgradeSlotIdx < cap) ? upgradeSlotIdx : (texEvictCursor % cap);
        if (upgradeSlotIdx >= cap)
        {
            uint64_t minUse = UINT64_MAX;
            const size_t probes = std::min<size_t>(cap, 128u);
            for (size_t k = 0u; k < cap; ++k)
            {
                const size_t idx = (texEvictCursor + k) % cap;
                if (!texCache[idx].valid)
                {
                    victim = idx;
                    minUse = 0u;
                    break;
                }
                const uint32_t busy = slotBusyState(texCache[idx]);
                uint64_t score = texCache[idx].lastUse & ((1ull << 60u) - 1ull);
                if (busy == 0u && texCache[idx].img.width == uploadW && texCache[idx].img.height == uploadH &&
                    texCache[idx].img.mipLevels == uploadMipsCount)
                    score >>= 1u;
                score |= (static_cast<uint64_t>(busy) << 61u);
                if (score < minUse)
                {
                    minUse = score;
                    victim = idx;
                }
                if (k + 1u >= probes && (minUse >> 61u) == 0u)
                    break;
            }
            texEvictCursor = (victim + 1u) % cap;
        }

        TexCacheSlot &slot = texCache[victim];
        if (slot.valid)
        {
            auto eraseIt = texCacheMap.find(slot.contentMapKey);
            if (eraseIt != texCacheMap.end() && eraseIt->second == victim)
                texCacheMap.erase(eraseIt);
            const uint32_t busy = slotBusyState(slot);
            if (busy >= 3u && slot.img.image != VK_NULL_HANDLE)
            {
                retireTexSlotPersistentDescsUnlocked(slot, busy);
                slots[curSlot].deferredPoolImages.push_back(slot.img);
                slot.img = {};
            }
            else if (busy == 2u && slot.img.image != VK_NULL_HANDLE)
            {
                retireTexSlotPersistentDescsUnlocked(slot, busy);
                slots[slot.lastSlotIdx].deferredPoolImages.push_back(slot.img);
                slot.img = {};
            }
        }

        if (slot.img.image != VK_NULL_HANDLE &&
            (slot.img.width != uploadW || slot.img.height != uploadH || slot.img.mipLevels != uploadMipsCount))
        {
            retireTexSlotPersistentDescsUnlocked(slot, 0u);
            if (texPoolCount < kTexPoolMaxImages)
            {
                texImagePool[packTexPoolKey(slot.img.width, slot.img.height, slot.img.mipLevels)].push_back(slot.img);
                ++texPoolCount;
            }
            else
            {
                destroyAllocatedImage(slot.img);
            }
            slot.img = {};
        }

        if (slot.img.image == VK_NULL_HANDLE)
        {
            retireTexSlotPersistentDescsUnlocked(slot, 0u);
            auto poolIt = texImagePool.find(packTexPoolKey(uploadW, uploadH, uploadMipsCount));
            if (poolIt != texImagePool.end() && !poolIt->second.empty())
            {
                slot.img = poolIt->second.back();
                poolIt->second.pop_back();
                --texPoolCount;
            }
            else
            {
                VkScopedProf pfCreate(g_profVkTexCreateUs, g_profVkTexCreateCalls);
                if (!createImage(uploadW, uploadH,
                                 VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                 VK_IMAGE_ASPECT_COLOR_BIT, slot.img, VK_SAMPLE_COUNT_1_BIT, uploadMipsCount))
                {
                    slot = {};
                    return &dummyWhiteTex;
                }
            }
        }
        slot.valid = true;
        slot.contentHashLo = contentHashLo;
        slot.contentHashHi = contentHashHi;
        slot.contentMapKey = key;
        slot.packGen = effPackGen;
        slot.width = wantW;
        slot.height = wantH;
        if (replacedWithHd)
        {
            slot.minAlpha = 0u;
            slot.maxAlpha = 0x80u;
        }
        else if (hasKnownMaxAlpha)
        {
            slot.minAlpha = knownMinAlpha;
            slot.maxAlpha = knownMaxAlpha;
        }
        else
        {
            slot.minAlpha = 0u;
            slot.maxAlpha = 255u;
        }
        slot.lastUse = ++texUseClock;
        texCacheMap[key] = victim;

        if (!uploadBytesToImageUnlocked(slot.img, uploadPxPtr, uploadW, uploadH, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
        {
            auto eraseIt = texCacheMap.find(key);
            if (eraseIt != texCacheMap.end() && eraseIt->second == victim)
                texCacheMap.erase(eraseIt);
            slot.valid = false;
            return &dummyWhiteTex;
        }
        slot.lastBatchSeq = batchSeq;
        slot.lastPendingBatchGen = pendingBatchGen;
        slot.lastSubmitSeq = slots[curSlot].submitSeq;
        slot.lastSlotIdx = curSlot;
        bindDecodeSeqEntry(victim, slot.minAlpha, slot.maxAlpha);
        if (outSlotIdx)
            *outSlotIdx = static_cast<uint32_t>(victim);
        return &slot.img;
    }

    VkDescriptorSet getOrAllocDescSetUnlocked(VkImageView view, uint8_t samplerIdx, VkImageView dstView)
    {
        FrameSlot &fs = slots[curSlot];
        const VkImageView effDstView = (dstView != VK_NULL_HANDLE) ? dstView : dummyWhiteTex.view;
        const uint64_t k = (reinterpret_cast<uintptr_t>(view) * 1315423911ull) ^
                           (reinterpret_cast<uintptr_t>(effDstView) * 2654435761ull) ^
                           static_cast<uint64_t>(samplerIdx);
        auto it = fs.descCache.find(k);
        if (it != fs.descCache.end())
            return it->second;

        if (fs.descAllocCount >= kMaxDescriptorsPerSlot)
            return VK_NULL_HANDLE;

        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = fs.descPool;
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &descSetLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(device, &dsai, &set) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        ++fs.descAllocCount;

        VkDescriptorImageInfo dii[2]{};
        const uint32_t resolvedSamplerIdx =
            (samplerIdx < samplers.size() && samplers[samplerIdx] != VK_NULL_HANDLE)
                ? static_cast<uint32_t>(samplerIdx)
                : static_cast<uint32_t>(samplerIdx & 31u);
        dii[0].sampler = samplers[resolvedSamplerIdx];
        dii[0].imageView = view;
        dii[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dii[1].sampler = samplers[0];
        dii[1].imageView = effDstView;
        dii[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet wds[2]{};
        wds[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[0].dstSet = set;
        wds[0].dstBinding = 0u;
        wds[0].descriptorCount = 1u;
        wds[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wds[0].pImageInfo = &dii[0];
        wds[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[1].dstSet = set;
        wds[1].dstBinding = 1u;
        wds[1].descriptorCount = 1u;
        wds[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wds[1].pImageInfo = &dii[1];
        vkUpdateDescriptorSets(device, 2u, wds, 0u, nullptr);

        fs.descCache.emplace(k, set);
        return set;
    }

    bool ensureSampleCopyUpdatedUnlocked(ColorTarget &ct)
    {
        if (ct.color.image == VK_NULL_HANDLE || ct.color.width == 0u || ct.color.height == 0u)
            return false;
        resolveMsaaColorIfDirtyUnlocked(ct);
        if (ct.sampleCopy.image == VK_NULL_HANDLE ||
            ct.sampleCopy.width != ct.color.width ||
            ct.sampleCopy.height != ct.color.height)
        {
            if (ct.sampleCopy.image != VK_NULL_HANDLE)
            {
                slots[curSlot].deferredDestroyImages.push_back(ct.sampleCopy);
                ct.sampleCopy = {};
            }
            if (!createImage(ct.color.width, ct.color.height, VK_FORMAT_R8G8B8A8_UNORM,
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             VK_IMAGE_ASPECT_COLOR_BIT, ct.sampleCopy))
            {
                ct.sampleCopy = {};
                return false;
            }
        }
        transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        transitionImageUnlocked(ct.sampleCopy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageCopy cp{};
        cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        cp.extent = {ct.color.width, ct.color.height, 1u};
        vkCmdCopyImage(slots[curSlot].cmd, ct.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       ct.sampleCopy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &cp);
        transitionImageUnlocked(ct.sampleCopy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        return true;
    }

    ColorTarget *findActiveRenderTargetForTexUnlocked(uint32_t tbp0Blocks, uint32_t tbw, uint8_t tpsm, int texW, int texH,
                                                      uint32_t sampX = 0u, uint32_t sampY = 0u, int sampW = -1, int sampH = -1)
    {
        const uint32_t effTbw = std::max<uint32_t>(tbw, 1u);
        const uint32_t fullW = static_cast<uint32_t>(std::max(1, texW));
        const uint32_t fullH = static_cast<uint32_t>(std::max(1, texH));
        const uint32_t sw = (sampW > 0) ? static_cast<uint32_t>(sampW) : fullW;
        const uint32_t sh = (sampH > 0) ? static_cast<uint32_t>(sampH) : fullH;
        const uint32_t chkMaxY = sampY + sh;
        const CpuWriteSpan texSp = computeCpuWriteSpan(tbp0Blocks, effTbw, sw, sh, tpsm, sampX, sampY);
        if (!texSp.valid || !pageSpanHitsBits(ctRangePages, texSp.startPage, texSp.endPage))
            return nullptr;

        const uint32_t basePage = (tbp0Blocks >> 5u) & 0x1FFu;
        if ((tbp0Blocks & 31u) == 0u)
        {
            ColorTarget *exactCt = findColorTargetUnlocked(basePage, effTbw, tpsm);
            if (!exactCt && (tpsm == GS_PSM_CT32 || tpsm == GS_PSM_CT24))
                exactCt = findColorTargetUnlocked(basePage, effTbw, (tpsm == GS_PSM_CT32) ? GS_PSM_CT24 : GS_PSM_CT32);
            if (!exactCt)
                exactCt = ctLut[basePage];
            if (exactCt)
            {
                const bool fmtOk = (tpsm == GS_PSM_CT32 || tpsm == GS_PSM_CT24) &&
                                   (exactCt->psm == GS_PSM_CT32 || exactCt->psm == GS_PSM_CT24);
                const bool heightOk = (chkMaxY <= exactCt->drawnMaxY) ||
                                      (exactCt->drawnMaxY >= kDefaultHostH && chkMaxY <= exactCt->allocH);
                if (fmtOk && exactCt->fbw == effTbw && heightOk &&
                    exactCt->gpuSeq > 0u && exactCt->gpuSeq >= exactCt->cpuSeq)
                {
                    const uint32_t chkStart = (chkMaxY <= exactCt->drawnMaxY) ? texSp.startPage : std::min(texSp.startPage, exactCt->fbpPages);
                    const uint32_t chkEnd = (chkMaxY <= exactCt->drawnMaxY) ? texSp.endPage : std::max(texSp.endPage, exactCt->fbpPages + exactCt->pageCount);
                    bool hasUndrawnSp = false;
                    CpuWriteSpan undrawnSp{};
                    bool overlappedByOther = (exactCt->needsVramUpload && exactCt->vramUploadMinY > 0u &&
                                              chkMaxY > exactCt->vramUploadMinY);
                    if (!overlappedByOther && chkMaxY > exactCt->drawnMaxY)
                    {
                        const uint32_t undrawnY0 = std::max(sampY, exactCt->drawnMaxY);
                        undrawnSp = computeCpuWriteSpan(tbp0Blocks, effTbw, sw, chkMaxY - undrawnY0, tpsm, sampX, undrawnY0);
                        hasUndrawnSp = undrawnSp.valid;
                        bool cpuWriteInUndrawn = false;
                        const bool mapped = forEachRectColumn(tbp0Blocks, effTbw, tpsm, sampX, undrawnY0, sw, chkMaxY - undrawnY0,
                                                              [&](uint32_t col) -> bool {
                                                                  if (colCpuSeq[col] > exactCt->lastVramUploadSeq)
                                                                  {
                                                                      cpuWriteInUndrawn = true;
                                                                      return false;
                                                                  }
                                                                  return true;
                                                              });
                        if (cpuWriteInUndrawn)
                        {
                            overlappedByOther = true;
                        }
                        else if (!mapped)
                        {
                            if (!hasUndrawnSp)
                            {
                                overlappedByOther = true;
                            }
                            else
                            {
                                const uint32_t uSpan = std::min<uint32_t>(undrawnSp.endPage - undrawnSp.startPage, 512u);
                                for (uint32_t i = 0u; i < uSpan && !overlappedByOther; ++i)
                                {
                                    const uint32_t p = (undrawnSp.startPage + i) & 511u;
                                    if (!vramPopulatedPages[p])
                                        continue;
                                    if (exactCt->lastVramUploadSeq == 0u)
                                    {
                                        overlappedByOther = true;
                                        break;
                                    }
                                    const uint32_t baseC = p << 7u;
                                    for (uint32_t c = 0u; c < 128u; ++c)
                                    {
                                        if (colCpuSeq[baseC + c] > exactCt->lastVramUploadSeq)
                                        {
                                            overlappedByOther = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (!overlappedByOther)
                    {
                        for (const auto &kv : colorTargets)
                        {
                            const ColorTarget &otherCt = kv.second;
                            if (&otherCt == exactCt || otherCt.gpuSeq == 0u || otherCt.gpuSeq < otherCt.cpuSeq)
                                continue;
                            const bool inUndrawn = (chkMaxY > exactCt->drawnMaxY) &&
                                (!hasUndrawnSp || pageSpansOverlap(undrawnSp.startPage, undrawnSp.endPage,
                                                                   otherCt.fbpPages, otherCt.fbpPages + otherCt.pageCount));
                            if (!inUndrawn && otherCt.gpuSeq <= exactCt->gpuSeq &&
                                (otherCt.gpuSeq <= otherCt.syncedGpuSeq ||
                                 !rectHasGpuOwnedColumnUnlocked(otherCt, tbp0Blocks, effTbw, tpsm, sampX, sampY, sw, sh)))
                            {
                                continue;
                            }
                            if (pageSpansOverlap(chkStart, chkEnd, otherCt.fbpPages, otherCt.fbpPages + otherCt.pageCount))
                            {
                                overlappedByOther = true;
                                break;
                            }
                        }
                    }
                    if (!overlappedByOther)
                        return exactCt;
                }
            }
        }

        std::vector<ColorTarget *> syncTargets;
        for (auto &kv : colorTargets)
        {
            ColorTarget &ct = kv.second;
            if (ct.gpuSeq == 0u || ct.gpuSeq < ct.cpuSeq)
                continue;
            if (!pageSpansOverlap(texSp.startPage, texSp.endPage, ct.fbpPages, ct.fbpPages + ct.pageCount))
                continue;
            if (ct.gpuSeq > ct.syncedGpuSeq &&
                rectHasGpuOwnedColumnUnlocked(ct, tbp0Blocks, effTbw, tpsm, sampX, sampY, sw, sh))
            {
                syncTargets.push_back(&ct);
            }
        }
        if (!syncTargets.empty())
        {
            std::sort(syncTargets.begin(), syncTargets.end(), [](const ColorTarget *a, const ColorTarget *b) noexcept {
                return a->gpuSeq < b->gpuSeq;
            });
            recordPendingDrawsUnlocked();
            const bool nonColor = (tpsm != GS_PSM_CT32 && tpsm != GS_PSM_CT24);
            for (ColorTarget *t : syncTargets)
                readTargetRegionToVramUnlocked(*t, nonColor);
        }
        return nullptr;
    }

    void recordPendingDrawsUnlocked()
    {
        flushDeferredHalfQuadUnlocked();
        if (pendingDraws.empty())
            return;

        VkScopedProf pfRec(g_profVkRecordDrawsUs, g_profVkRecordDrawsCalls);
        if (!beginCommandBufferUnlocked())
        {
            clearPendingBatchesUnlocked();
            return;
        }

        // Pre-upload batch textures outside any render pass so cache misses don't split VkRenderPass mid-batch
        bool hasLastPreTex = false;
        uint64_t lastPreHashLo = 0u;
        uint64_t lastPreHashHi = 0u;
        uint64_t lastPrePackGen = 0u;
        int lastPreW = 0;
        int lastPreH = 0;
        uint32_t lastPreSlot = UINT32_MAX;
        for (size_t di = 0u; di < pendingDraws.size(); ++di)
        {
            DrawCmdItem &d = pendingDraws[di];
            if (d.hasTex && !d.texFromTarget)
            {
                const bool wantMips = ((d.samplerIdx & 16u) != 0u) && supportsLinearBlit && d.texW >= 16 && d.texH >= 16;
                if (hasLastPreTex &&
                    d.hasTexContentHash &&
                    d.texContentHashLo == lastPreHashLo &&
                    d.texContentHashHi == lastPreHashHi &&
                    d.texPackGen == lastPrePackGen &&
                    d.texW == lastPreW &&
                    d.texH == lastPreH &&
                    lastPreSlot < texCache.size())
                {
                    TexCacheSlot &ts = texCache[lastPreSlot];
                    if (ts.valid &&
                        ts.contentHashLo == d.texContentHashLo &&
                        ts.contentHashHi == d.texContentHashHi &&
                        ts.packGen == d.texPackGen &&
                        ts.width == static_cast<uint32_t>(d.texW) &&
                        ts.height == static_cast<uint32_t>(d.texH) &&
                        (!wantMips || ts.img.mipLevels > 1u || (ts.img.width < 2u && ts.img.height < 2u)) &&
                        ts.img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                    {
                        ts.lastUse = ++texUseClock;
                        ts.lastBatchSeq = batchSeq;
                        ts.lastPendingBatchGen = pendingBatchGen;
                        ts.lastSubmitSeq = slots[curSlot].submitSeq;
                        ts.lastSlotIdx = curSlot;
                        d.resolvedTexSlot = lastPreSlot;
                        d.resolvedTexBatchSeq = batchSeq;
                        continue;
                    }
                }
                uint32_t slotIdx = UINT32_MAX;
                uploadOrGetTexUnlocked(d, &slotIdx);
                d.resolvedTexSlot = slotIdx;
                d.resolvedTexBatchSeq = batchSeq;
                if (slotIdx < texCache.size() && d.hasTexContentHash)
                {
                    hasLastPreTex = true;
                    lastPreHashLo = d.texContentHashLo;
                    lastPreHashHi = d.texContentHashHi;
                    lastPrePackGen = d.texPackGen;
                    lastPreW = d.texW;
                    lastPreH = d.texH;
                    lastPreSlot = slotIdx;
                }
                else
                {
                    hasLastPreTex = false;
                }
            }
        }

        const VkDeviceSize vBytes = static_cast<VkDeviceSize>(pendingVerts.size()) * sizeof(VkGsVertex);
        const VkDeviceSize alignedVBytes = (vBytes + 15ull) & ~15ull;
        if (alignedVBytes > kVtxSlotBytes)
        {
            clearPendingBatchesUnlocked();
            return;
        }
        if (slots[curSlot].vtxOffset + alignedVBytes > kVtxSlotBytes ||
            slots[curSlot].descAllocCount + 1024u >= kMaxDescriptorsPerSlot)
        {
            submitCurrentSlotUnlocked(false);
            if (!beginCommandBufferUnlocked())
            {
                clearPendingBatchesUnlocked();
                return;
            }
        }
        VkDeviceSize baseVtxOffset = slots[curSlot].vtxBase + slots[curSlot].vtxOffset;
        if (vBytes > 0u)
            std::memcpy(vtxPtr + baseVtxOffset, pendingVerts.data(), static_cast<size_t>(vBytes));
        slots[curSlot].vtxOffset += alignedVBytes;
        uint64_t vertsSubmitSeq = slots[curSlot].submitSeq;

        auto ensureVertsOnCurrentCmd = [&]()
        {
            if (vertsSubmitSeq != slots[curSlot].submitSeq && vBytes > 0u)
            {
                if (slots[curSlot].vtxOffset + alignedVBytes > kVtxSlotBytes)
                {
                    submitCurrentSlotUnlocked(false);
                    beginCommandBufferUnlocked();
                }
                baseVtxOffset = slots[curSlot].vtxBase + slots[curSlot].vtxOffset;
                std::memcpy(vtxPtr + baseVtxOffset, pendingVerts.data(), static_cast<size_t>(vBytes));
                slots[curSlot].vtxOffset += alignedVBytes;
                vertsSubmitSeq = slots[curSlot].submitSeq;
            }
        };

        struct RenderPassCmdState
        {
            VkPipeline boundPipeline = VK_NULL_HANDLE;
            uint64_t boundPipeKey = UINT64_MAX;
            VkDescriptorSet boundSet = VK_NULL_HANDLE;
            VkBuffer boundVtxBuf = VK_NULL_HANDLE;
            VkDeviceSize boundVtxOffset = UINT64_MAX;
            bool hasLastVp = false;
            VkViewport lastVp{};
            bool hasLastSc = false;
            VkRect2D lastSc{};
            bool hasLastPc = false;
            VkGsPushConstants lastPc{};
            bool hasDrawRun = false;
            uint32_t runFirstVertex = 0u;
            uint32_t runVertexCount = 0u;

            void reset() noexcept
            {
                boundPipeline = VK_NULL_HANDLE;
                boundPipeKey = UINT64_MAX;
                boundSet = VK_NULL_HANDLE;
                boundVtxBuf = VK_NULL_HANDLE;
                boundVtxOffset = UINT64_MAX;
                hasLastVp = false;
                hasLastSc = false;
                hasLastPc = false;
                hasDrawRun = false;
                runFirstVertex = 0u;
                runVertexCount = 0u;
            }
        };

        struct HudGuideDrawEntry
        {
            size_t drawIdx = 0u;
            VkDescriptorSet set = VK_NULL_HANDLE;
            uint64_t setSubmitSeq = 0u;
            VkImageView texView = VK_NULL_HANDLE;
            VkImageView dstView = VK_NULL_HANDLE;
            uint64_t ctKey = 0u;
            uint64_t srcCtKey = UINT64_MAX;
            bool isTexFromTarget = false;
            bool isPersistentSet = false;
        };

        bool inRenderPass = false;
        ColorTarget *activeCt = nullptr;
        DepthTarget *activeDt = nullptr;
        uint32_t activeFbp = UINT32_MAX;
        uint32_t activeFbw = UINT32_MAX;
        uint8_t activeFpsm = 0xFFu;
        uint32_t activeZbp = UINT32_MAX;
        uint32_t activeRtW = 0u;
        uint32_t activeRtH = 0u;
        uint32_t activePhysW = 1u;
        uint32_t activePhysH = 1u;
        RenderPassCmdState cmdState{};
        std::vector<HudGuideDrawEntry> hudGuideDraws;

        auto flushDrawRun = [&]()
        {
            if (cmdState.hasDrawRun)
            {
                vkCmdDraw(slots[curSlot].cmd, cmdState.runVertexCount, 1u, cmdState.runFirstVertex, 0u);
                cmdState.hasDrawRun = false;
                cmdState.runFirstVertex = 0u;
                cmdState.runVertexCount = 0u;
            }
        };

        auto endPassIfOpen = [&]()
        {
            if (inRenderPass)
            {
                flushDrawRun();
                vkCmdEndRenderPass(slots[curSlot].cmd);
                inRenderPass = false;
                activeCt = nullptr;
                activeDt = nullptr;
                activeFbp = UINT32_MAX;
                activeFbw = UINT32_MAX;
                activeFpsm = 0xFFu;
                activeZbp = UINT32_MAX;
                activeRtW = 0u;
                activeRtH = 0u;
                cmdState.reset();
            }
        };

        auto flushHudGuideDraws = [&]()
        {
            if (!flowGuideEnabledFlag || hudGuideDraws.empty())
            {
                hudGuideDraws.clear();
                return;
            }
            if (!ensureFlowGuidePipelinesUnlocked() || flowGuideHudPipeline == VK_NULL_HANDLE)
            {
                hudGuideDraws.clear();
                return;
            }
            ensureVertsOnCurrentCmd();

            size_t hi = 0u;
            while (hi < hudGuideDraws.size())
            {
                const uint64_t targetKey = hudGuideDraws[hi].ctKey;
                size_t hEnd = hi + 1u;
                while (hEnd < hudGuideDraws.size() && hudGuideDraws[hEnd].ctKey == targetKey)
                    ++hEnd;

                auto ctIt = colorTargets.find(targetKey);
                if (ctIt == colorTargets.end())
                {
                    hi = hEnd;
                    continue;
                }
                ColorTarget &gCt = ctIt->second;
                if (!ensureColorTargetFlowGuideUnlocked(gCt))
                {
                    hi = hEnd;
                    continue;
                }
                clearColorTargetFlowGuideIfNeededUnlocked(gCt);

                // Ensure any non-self-sampled texFromTarget HUD textures are in SHADER_READ_ONLY_OPTIMAL
                for (size_t k = hi; k < hEnd; ++k)
                {
                    const HudGuideDrawEntry &he = hudGuideDraws[k];
                    if (he.isTexFromTarget && he.srcCtKey != UINT64_MAX && he.srcCtKey != targetKey)
                    {
                        auto srcIt = colorTargets.find(he.srcCtKey);
                        if (srcIt != colorTargets.end() && srcIt->second.color.image != VK_NULL_HANDLE)
                        {
                            resolveMsaaColorIfDirtyUnlocked(srcIt->second);
                            transitionImageUnlocked(srcIt->second.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                        }
                    }
                }

                transitionImageUnlocked(gCt.guideImg, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

                VkRenderPassBeginInfo grpbi{};
                grpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                grpbi.renderPass = flowGuideRenderPass;
                grpbi.framebuffer = gCt.guideFb;
                grpbi.renderArea.extent = {gCt.guideImg.width, gCt.guideImg.height};
                vkCmdBeginRenderPass(slots[curSlot].cmd, &grpbi, VK_SUBPASS_CONTENTS_INLINE);
                vkCmdBindPipeline(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, flowGuideHudPipeline);
                const VkDeviceSize vOff = baseVtxOffset;
                vkCmdBindVertexBuffers(slots[curSlot].cmd, 0u, 1u, &vtxBuffer, &vOff);

                VkDescriptorSet gBoundSet = VK_NULL_HANDLE;
                bool gHasVp = false;
                VkViewport gLastVp{};
                bool gHasSc = false;
                VkRect2D gLastSc{};
                bool gHasPc = false;
                VkGsPushConstants gLastPc{};

                for (size_t k = hi; k < hEnd; ++k)
                {
                    const HudGuideDrawEntry &he = hudGuideDraws[k];
                    const DrawCmdItem &hd = pendingDraws[he.drawIdx];
                    if (hd.vertexCount == 0u)
                        continue;

                    VkDescriptorSet gSet = he.set;
                    if (gSet == VK_NULL_HANDLE || (!he.isPersistentSet && he.setSubmitSeq != slots[curSlot].submitSeq))
                    {
                        if (!hd.hasTex && !hd.needsDstRead && dummyWhiteDescSet != VK_NULL_HANDLE)
                            gSet = dummyWhiteDescSet;
                        else
                            gSet = getOrAllocDescSetUnlocked(he.texView, hd.samplerIdx, he.dstView);
                    }
                    if (gSet == VK_NULL_HANDLE)
                        continue;

                    const float vpW = static_cast<float>(std::min<uint32_t>(hd.rtLogicalW, gCt.guideImg.width));
                    const float vpH = static_cast<float>(std::min<uint32_t>(hd.rtLogicalH, gCt.guideImg.height));
                    VkViewport gvp{0.0f, 0.0f, std::max(1.0f, vpW), std::max(1.0f, vpH), 0.0f, 1.0f};
                    if (!gHasVp || gvp.width != gLastVp.width || gvp.height != gLastVp.height)
                    {
                        vkCmdSetViewport(slots[curSlot].cmd, 0u, 1u, &gvp);
                        gLastVp = gvp;
                        gHasVp = true;
                    }

                    const uint32_t gClX = static_cast<uint32_t>(std::max<int32_t>(0, hd.scX));
                    const uint32_t gClY = static_cast<uint32_t>(std::max<int32_t>(0, hd.scY));
                    const uint32_t gMaxW = std::min<uint32_t>(hd.rtLogicalW, gCt.guideImg.width);
                    const uint32_t gMaxH = std::min<uint32_t>(hd.rtLogicalH, gCt.guideImg.height);
                    const uint32_t gClW = std::min<uint32_t>(hd.scW, gMaxW > gClX ? gMaxW - gClX : 0u);
                    const uint32_t gClH = std::min<uint32_t>(hd.scH, gMaxH > gClY ? gMaxH - gClY : 0u);
                    VkRect2D gsc{{static_cast<int32_t>(gClX), static_cast<int32_t>(gClY)}, {gClW, gClH}};
                    if (!gHasSc ||
                        gsc.offset.x != gLastSc.offset.x || gsc.offset.y != gLastSc.offset.y ||
                        gsc.extent.width != gLastSc.extent.width || gsc.extent.height != gLastSc.extent.height)
                    {
                        vkCmdSetScissor(slots[curSlot].cmd, 0u, 1u, &gsc);
                        gLastSc = gsc;
                        gHasSc = true;
                    }

                    if (gSet != gBoundSet)
                    {
                        vkCmdBindDescriptorSets(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0u, 1u, &gSet, 0u, nullptr);
                        gBoundSet = gSet;
                    }

                    VkGsPushConstants gpc = hd.pc;
                    gpc.invRtW = 1.0f / std::max(1.0f, vpW);
                    gpc.invRtH = 1.0f / std::max(1.0f, vpH);
                    if (!gHasPc || std::memcmp(&gLastPc, &gpc, sizeof(VkGsPushConstants)) != 0)
                    {
                        vkCmdPushConstants(slots[curSlot].cmd, pipelineLayout,
                                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                           0u, sizeof(VkGsPushConstants), &gpc);
                        gLastPc = gpc;
                        gHasPc = true;
                    }

                    vkCmdDraw(slots[curSlot].cmd, hd.vertexCount, 1u, hd.firstVertex, 0u);
                }

                vkCmdEndRenderPass(slots[curSlot].cmd);
                gCt.guideHasData = true;
                hi = hEnd;
            }
            hudGuideDraws.clear();
        };

        size_t nextNonZeroSeqIdx = 0u;
        for (size_t di = 0u; di < pendingDraws.size(); ++di)
        {
            DrawCmdItem &d = pendingDraws[di];
            if (nextNonZeroSeqIdx < di)
                nextNonZeroSeqIdx = di;
            while (nextNonZeroSeqIdx < pendingDraws.size() && pendingDraws[nextNonZeroSeqIdx].drawOpSeq == 0u)
                ++nextNonZeroSeqIdx;
            recordingPendingCutoffSeq = (nextNonZeroSeqIdx < pendingDraws.size())
                ? pendingDraws[nextNonZeroSeqIdx].drawOpSeq
                : UINT64_MAX;

            // Prepare texture outside render pass if needed
            VkImageView texView = dummyWhiteTex.view;
            VkImageView dstView = dummyWhiteTex.view;
            bool copiedSelfSample = false;
            ColorTarget *texFromTargetSrcCt = nullptr;
            uint32_t persistentTexSlot = UINT32_MAX;
            if (d.hasTex)
            {
                if (d.texFromTarget)
                {
                    if (ColorTarget *srcCtPtr = findColorTargetUnlocked(d.texSrcFbpPages, d.texSrcFbw, d.texSrcPsm))
                    {
                        ColorTarget &srcCt = *srcCtPtr;
                        texFromTargetSrcCt = srcCtPtr;
                        const bool isSelfSample = (srcCt.fbpPages == d.fbpPages && srcCt.fbw == d.fbw && srcCt.psm == d.fpsm);
                        const bool srcReadyInPass = !isSelfSample &&
                                                    srcCtPtr != activeCt &&
                                                    srcCt.initializedOnGpu &&
                                                    !srcCt.needsVramUpload &&
                                                    !(activeMsaaSamples > 1u && srcCt.msaaDirty) &&
                                                    srcCt.color.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        if (isSelfSample)
                        {
                            endPassIfOpen();
                            ensureColorTargetInitializedUnlocked(srcCt);
                            ensureVertsOnCurrentCmd();
                            if (ensureSampleCopyUpdatedUnlocked(srcCt) && srcCt.sampleCopy.view != VK_NULL_HANDLE)
                            {
                                texView = srcCt.sampleCopy.view;
                                copiedSelfSample = true;
                            }
                            else
                            {
                                texView = dummyWhiteTex.view;
                            }
                        }
                        else if (srcReadyInPass)
                        {
                            texView = srcCt.color.view;
                        }
                        else
                        {
                            endPassIfOpen();
                            ensureColorTargetInitializedUnlocked(srcCt);
                            ensureVertsOnCurrentCmd();
                            resolveMsaaColorIfDirtyUnlocked(srcCt);
                            transitionImageUnlocked(srcCt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                            texView = srcCt.color.view;
                        }
                        d.pc.uvScaleX = (d.pc.flags & 2u) ? (1.0f / static_cast<float>(srcCt.allocW))
                                                          : (static_cast<float>(d.texW) / static_cast<float>(srcCt.allocW));
                        d.pc.uvScaleY = (d.pc.flags & 2u) ? (1.0f / static_cast<float>(srcCt.allocH))
                                                          : (static_cast<float>(d.texH) / static_cast<float>(srcCt.allocH));
                        if (static_cast<uint32_t>(d.texW) < srcCt.allocW)
                        {
                            const uint32_t wu = d.pc.texSizeFlags & 3u;
                            if (wu == 0u)
                            {
                                d.pc.texSizeFlags = (d.pc.texSizeFlags & ~3u) | 3u;
                                d.pc.clampMinMaxU = static_cast<uint32_t>(std::max(0, d.texW - 1)) & 0x3FFu;
                                if ((d.samplerIdx & 4u) != 0u)
                                    d.pc.flags |= (1u << 25u);
                                d.samplerIdx &= static_cast<uint8_t>(~2u);
                            }
                            else if (wu == 1u)
                            {
                                d.pc.texSizeFlags = (d.pc.texSizeFlags & ~3u) | 2u;
                                d.pc.clampMinMaxU = (static_cast<uint32_t>(std::max(0, d.texW - 1)) & 0x3FFu) << 16u;
                            }
                        }
                        if (static_cast<uint32_t>(d.texH) < srcCt.allocH)
                        {
                            const uint32_t wv = (d.pc.texSizeFlags >> 2u) & 3u;
                            if (wv == 0u)
                            {
                                d.pc.texSizeFlags = (d.pc.texSizeFlags & ~(3u << 2u)) | (3u << 2u);
                                d.pc.clampMinMaxV = static_cast<uint32_t>(std::max(0, d.texH - 1)) & 0x3FFu;
                                if ((d.samplerIdx & 4u) != 0u)
                                    d.pc.flags |= (1u << 26u);
                                d.samplerIdx &= static_cast<uint8_t>(~1u);
                            }
                            else if (wv == 1u)
                            {
                                d.pc.texSizeFlags = (d.pc.texSizeFlags & ~(3u << 2u)) | (2u << 2u);
                                d.pc.clampMinMaxV = (static_cast<uint32_t>(std::max(0, d.texH - 1)) & 0x3FFu) << 16u;
                            }
                        }
                        d.pc.texSizeFlags = (d.pc.texSizeFlags & 0xFu) |
                                            ((std::min<uint32_t>(srcCt.allocW, 4095u) & 0xFFFu) << 4u) |
                                            ((std::min<uint32_t>(srcCt.allocH, 4095u) & 0xFFFu) << 16u) |
                                            ((scale & 0xFu) << 28u);
                        d.pc.flags = (d.pc.flags & 0x0FFFFFFFu) | ((scaleX & 0xFu) << 28u);
                    }
                }
                else
                {
                    const bool wantMips = ((d.samplerIdx & 16u) != 0u) && supportsLinearBlit && d.texW >= 16 && d.texH >= 16;
                    VkImageView fastView = VK_NULL_HANDLE;
                    uint32_t resolvedTexImgW = static_cast<uint32_t>(std::max<int>(1, d.texW));
                    uint32_t resolvedTexImgH = static_cast<uint32_t>(std::max<int>(1, d.texH));
                    if (d.resolvedTexSlot < texCache.size() && d.hasTexContentHash)
                    {
                        TexCacheSlot &ts = texCache[d.resolvedTexSlot];
                        if (ts.valid &&
                            ts.contentHashLo == d.texContentHashLo &&
                            ts.contentHashHi == d.texContentHashHi &&
                            ts.packGen == d.texPackGen &&
                            ts.width == static_cast<uint32_t>(d.texW) &&
                            ts.height == static_cast<uint32_t>(d.texH) &&
                            (!wantMips || ts.img.mipLevels > 1u || (ts.img.width < 2u && ts.img.height < 2u)) &&
                            ts.img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                        {
                            ts.lastUse = ++texUseClock;
                            ts.lastBatchSeq = batchSeq;
                            ts.lastPendingBatchGen = pendingBatchGen;
                            ts.lastSubmitSeq = slots[curSlot].submitSeq;
                            ts.lastSlotIdx = curSlot;
                            fastView = ts.img.view;
                            resolvedTexImgW = ts.img.width;
                            resolvedTexImgH = ts.img.height;
                            persistentTexSlot = d.resolvedTexSlot;
                        }
                    }
                    if (fastView != VK_NULL_HANDLE)
                    {
                        texView = fastView;
                    }
                    else
                    {
                        if (inRenderPass)
                        {
                            bool cacheReady = false;
                            if (d.hasTexContentHash)
                            {
                                const uint64_t tKey = d.contentMapKey();
                                auto cacheIt = texCacheMap.find(tKey);
                                if (cacheIt != texCacheMap.end())
                                {
                                    const TexCacheSlot &ts = texCache[cacheIt->second];
                                    cacheReady = ts.valid &&
                                                 ts.contentHashLo == d.texContentHashLo &&
                                                 ts.contentHashHi == d.texContentHashHi &&
                                                 ts.packGen == d.texPackGen &&
                                                 ts.width == static_cast<uint32_t>(d.texW) &&
                                                 ts.height == static_cast<uint32_t>(d.texH) &&
                                                 (!wantMips || ts.img.mipLevels > 1u || (ts.img.width < 2u && ts.img.height < 2u)) &&
                                                 ts.img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                                }
                            }
                            if (!cacheReady)
                                endPassIfOpen();
                        }
                        uint32_t fallbackSlot = UINT32_MAX;
                        AllocatedImage *texImg = uploadOrGetTexUnlocked(d, &fallbackSlot);
                        ensureVertsOnCurrentCmd();
                        texView = texImg->view;
                        resolvedTexImgW = texImg->width;
                        resolvedTexImgH = texImg->height;
                        if (fallbackSlot < texCache.size() && texCache[fallbackSlot].img.view == texView)
                            persistentTexSlot = fallbackSlot;
                    }
                    if (d.texW > 0 && d.texH > 0 &&
                        (resolvedTexImgW > static_cast<uint32_t>(d.texW) ||
                         resolvedTexImgH > static_cast<uint32_t>(d.texH)))
                    {
                        const uint32_t hdScaleX = std::clamp<uint32_t>(resolvedTexImgW / static_cast<uint32_t>(d.texW), 1u, 15u);
                        const uint32_t hdScaleY = std::clamp<uint32_t>(resolvedTexImgH / static_cast<uint32_t>(d.texH), 1u, 15u);
                        d.pc.texSizeFlags = (d.pc.texSizeFlags & 0x0FFFFFFFu) | ((hdScaleY & 0xFu) << 28u);
                        d.pc.flags = (d.pc.flags & 0x0FFFFFFFu) | ((hdScaleX & 0xFu) << 28u);
                    }
                }
            }

            if (d.needsDstRead)
            {
                endPassIfOpen();
                ColorTarget *dstCt = getOrCreateColorTargetUnlocked(d.fbpPages, d.fbw, d.fpsm, d.rtLogicalW, d.rtLogicalH, d.drawMaxY);
                if (!dstCt)
                    continue;
                ensureColorTargetInitializedUnlocked(*dstCt);
                ensureVertsOnCurrentCmd();
                if (!copiedSelfSample)
                    ensureSampleCopyUpdatedUnlocked(*dstCt);
                if (texFromTargetSrcCt && !copiedSelfSample && texFromTargetSrcCt->color.image != VK_NULL_HANDLE)
                    transitionImageUnlocked(texFromTargetSrcCt->color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                dstView = (dstCt->sampleCopy.view != VK_NULL_HANDLE) ? dstCt->sampleCopy.view : dummyWhiteTex.view;
            }

            // If flow guide is enabled and an unconditional depth clear hits a dirty depth owner mid-pass,
            // close the render pass and snapshot depth before it gets overwritten.
            if (flowGuideEnabledFlag && (d.guideDrawFlags & kGuideDrawDepthClear) != 0u &&
                inRenderPass && activeDt && activeZbp == d.zbpPages)
            {
                DepthTarget *prevDt = activeDt;
                const uint64_t curCtKey = makeCtKey(d.fbpPages, d.fbw, d.fpsm);
                auto ownerIt = (prevDt->lastGuideOwnerCtKey != UINT64_MAX)
                    ? colorTargets.find(prevDt->lastGuideOwnerCtKey)
                    : colorTargets.end();
                if (ownerIt != colorTargets.end() && ownerIt->second.guideDepthDirty)
                {
                    endPassIfOpen();
                    snapshotDepthOwnerBeforeOverwriteUnlocked(*prevDt, curCtKey, true);
                    ensureVertsOnCurrentCmd();
                }
            }

            // Resolve descriptor set (fast O(1) persistent path for untextured & TexCacheSlot draws)
            VkDescriptorSet resolvedSet = VK_NULL_HANDLE;
            bool resolvedSetIsPersistent = false;
            if (!d.hasTex && !d.needsDstRead && dummyWhiteDescSet != VK_NULL_HANDLE)
            {
                resolvedSet = dummyWhiteDescSet;
                resolvedSetIsPersistent = true;
            }
            else if (persistentTexSlot < texCache.size() && !d.needsDstRead)
            {
                resolvedSet = getOrAllocPersistentTexDescSetUnlocked(texCache[persistentTexSlot], d.samplerIdx);
                resolvedSetIsPersistent = (resolvedSet != VK_NULL_HANDLE);
            }

            if (resolvedSet == VK_NULL_HANDLE && slots[curSlot].descAllocCount >= kMaxDescriptorsPerSlot)
            {
                const uint64_t dk = (reinterpret_cast<uintptr_t>(texView) * 1315423911ull) ^
                                    (reinterpret_cast<uintptr_t>(dstView) * 2654435761ull) ^
                                    static_cast<uint64_t>(d.samplerIdx);
                if (slots[curSlot].descCache.find(dk) == slots[curSlot].descCache.end())
                {
                    endPassIfOpen();
                    flushHudGuideDraws();
                    submitCurrentSlotUnlocked(false);
                    beginCommandBufferUnlocked();
                    ensureVertsOnCurrentCmd();
                }
            }

            if (!inRenderPass || activeFbp != d.fbpPages || activeFbw != d.fbw || activeFpsm != d.fpsm || activeZbp != d.zbpPages)
            {
                endPassIfOpen();
                ColorTarget *ct = getOrCreateColorTargetUnlocked(d.fbpPages, d.fbw, d.fpsm, d.rtLogicalW, d.rtLogicalH, d.drawMaxY);
                if (!ct)
                    continue;
                DepthTarget *dt = getOrCreateDepthTargetUnlocked(d.zbpPages, ct->allocW, ct->allocH);
                if (!dt)
                    continue;

                if (flowGuideEnabledFlag && dt->lastGuideOwnerCtKey != UINT64_MAX)
                {
                    const uint64_t curCtKey = makeCtKey(ct->fbpPages, ct->fbw, ct->psm);
                    const bool isUncondClear = (d.guideDrawFlags & kGuideDrawDepthClear) != 0u;
                    bool passWritesDepth = d.pipe.depthWriteEnable;
                    if (!passWritesDepth && dt->lastGuideOwnerCtKey != curCtKey)
                    {
                        for (size_t dj = di + 1u; dj < pendingDraws.size(); ++dj)
                        {
                            const DrawCmdItem &nd = pendingDraws[dj];
                            if (nd.fbpPages != d.fbpPages || nd.fbw != d.fbw || nd.fpsm != d.fpsm || nd.zbpPages != d.zbpPages)
                                break;
                            if (nd.pipe.depthWriteEnable)
                            {
                                passWritesDepth = true;
                                break;
                            }
                        }
                    }
                    if (isUncondClear || (passWritesDepth && dt->lastGuideOwnerCtKey != curCtKey))
                    {
                        snapshotDepthOwnerBeforeOverwriteUnlocked(*dt, curCtKey, isUncondClear);
                    }
                }

                ensureColorTargetInitializedUnlocked(*ct);
                ensureDepthTargetInitializedUnlocked(*dt);
                const bool useMsaa = (activeMsaaSamples > 1u && ct->msaaColor.image != VK_NULL_HANDLE);
                if (useMsaa && ct->msaaNeedsSyncFromColor)
                    syncColorToMsaaUnlocked(*ct, *dt);
                ensureVertsOnCurrentCmd();
                if (texFromTargetSrcCt && !copiedSelfSample && texFromTargetSrcCt != ct && texFromTargetSrcCt->color.image != VK_NULL_HANDLE)
                    transitionImageUnlocked(texFromTargetSrcCt->color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                AllocatedImage &drawColorImg = useMsaa ? ct->msaaColor : ct->color;
                transitionImageUnlocked(dt->depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);

                VkFramebuffer fb = getOrCreateFramebufferUnlocked(*ct, *dt);
                if (fb == VK_NULL_HANDLE)
                    continue;

                const uint8_t sMode = useMsaa ? sampleModeFromCount(activeMsaaSamples) : 0u;
                const bool useClearColorRp = useMsaa && ct->msaaNeedsClear && (clearColorRenderPasses[sMode] != VK_NULL_HANDLE);
                if (!useClearColorRp)
                    transitionImageUnlocked(drawColorImg, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

                // Compute tight renderArea across contiguous draws in this pass to reduce tile load/store bandwidth at 4x
                VkRect2D passRenderArea{{0, 0}, {drawColorImg.width, drawColorImg.height}};
                if (!useClearColorRp && !(useMsaa && ct->msaaNeedsClear))
                {
                    uint32_t minX = drawColorImg.width;
                    uint32_t minY = drawColorImg.height;
                    uint32_t maxX = 0u;
                    uint32_t maxY = 0u;
                    for (size_t dj = di; dj < pendingDraws.size(); ++dj)
                    {
                        const DrawCmdItem &nd = pendingDraws[dj];
                        if (dj > di &&
                            (nd.fbpPages != d.fbpPages || nd.fbw != d.fbw || nd.fpsm != d.fpsm ||
                             nd.zbpPages != d.zbpPages || nd.needsDstRead))
                        {
                            break;
                        }
                        const uint32_t nClX = static_cast<uint32_t>(std::max<int32_t>(0, nd.scX));
                        const uint32_t nClY = static_cast<uint32_t>(std::max<int32_t>(0, nd.scY));
                        const uint32_t nClW = std::min<uint32_t>(nd.scW, nd.rtLogicalW > nClX ? nd.rtLogicalW - nClX : 0u);
                        const uint32_t nClH = std::min<uint32_t>(nd.scH, nd.rtLogicalH > nClY ? nd.rtLogicalH - nClY : 0u);
                        const uint32_t px0 = std::min<uint32_t>(nClX * scaleX, drawColorImg.width);
                        const uint32_t py0 = std::min<uint32_t>(nClY * scale, drawColorImg.height);
                        const uint32_t px1 = std::min<uint32_t>((nClX + nClW) * scaleX, drawColorImg.width);
                        const uint32_t py1 = std::min<uint32_t>((nClY + nClH) * scale, drawColorImg.height);
                        if (px1 > px0 && py1 > py0)
                        {
                            minX = std::min(minX, px0);
                            minY = std::min(minY, py0);
                            maxX = std::max(maxX, px1);
                            maxY = std::max(maxY, py1);
                        }
                    }
                    if (maxX > minX && maxY > minY)
                    {
                        passRenderArea = {{static_cast<int32_t>(minX), static_cast<int32_t>(minY)},
                                          {maxX - minX, maxY - minY}};
                    }
                }

                VkClearValue clearVals[2]{};
                clearVals[0].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
                VkRenderPassBeginInfo rpbi{};
                rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                rpbi.renderPass = useClearColorRp ? clearColorRenderPasses[sMode] : renderPasses[sMode];
                rpbi.framebuffer = fb;
                rpbi.renderArea = passRenderArea;
                if (useClearColorRp)
                {
                    rpbi.clearValueCount = 1u;
                    rpbi.pClearValues = clearVals;
                }
                vkCmdBeginRenderPass(slots[curSlot].cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

                if (useClearColorRp)
                {
                    drawColorImg.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    ct->msaaNeedsClear = false;
                }
                else if (useMsaa && ct->msaaNeedsClear)
                {
                    VkClearAttachment ca{};
                    ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    ca.colorAttachment = 0u;
                    ca.clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
                    VkClearRect cr{{{0, 0}, {drawColorImg.width, drawColorImg.height}}, 0u, 1u};
                    vkCmdClearAttachments(slots[curSlot].cmd, 1u, &ca, 1u, &cr);
                    ct->msaaNeedsClear = false;
                }

                cmdState.reset();
                inRenderPass = true;
                activeCt = ct;
                activeDt = dt;
                activeFbp = d.fbpPages;
                activeFbw = d.fbw;
                activeFpsm = d.fpsm;
                activeZbp = d.zbpPages;
                activeRtW = 0u;
                activeRtH = 0u;
                activePhysW = std::max<uint32_t>(drawColorImg.width, 1u);
                activePhysH = std::max<uint32_t>(drawColorImg.height, 1u);
            }

            if (d.vertexCount == 0u)
                continue;

            const VkViewport vp{0.0f, 0.0f,
                                static_cast<float>(d.rtLogicalW * scaleX),
                                static_cast<float>(d.rtLogicalH * scale),
                                0.0f, 1.0f};
            const bool needVp = !cmdState.hasLastVp ||
                                vp.width != cmdState.lastVp.width ||
                                vp.height != cmdState.lastVp.height;
            activeRtW = d.rtLogicalW;
            activeRtH = d.rtLogicalH;

            // Ensure push constant invRt reflects active target viewport W/H & physical RT dims
            d.pc.invRtW = 1.0f / static_cast<float>(activeRtW);
            d.pc.invRtH = 1.0f / static_cast<float>(activeRtH);
            d.pc.invPhysRtW = 1.0f / static_cast<float>(activePhysW);
            d.pc.invPhysRtH = 1.0f / static_cast<float>(activePhysH);

            d.pipe.sampleMode = (activeMsaaSamples > 1u && activeCt && activeCt->msaaColor.image != VK_NULL_HANDLE)
                ? sampleModeFromCount(activeMsaaSamples)
                : 0u;
            const uint64_t pKey = d.pipe.pack();
            const bool needPipe = (pKey != cmdState.boundPipeKey);
            VkPipeline nextPipe = cmdState.boundPipeline;
            if (needPipe)
            {
                nextPipe = getOrCreatePipelineUnlocked(d.pipe);
                if (nextPipe == VK_NULL_HANDLE)
                    continue;
            }

            VkDescriptorSet nextSet = resolvedSet;
            if (nextSet == VK_NULL_HANDLE)
            {
                nextSet = getOrAllocDescSetUnlocked(texView, d.samplerIdx, dstView);
                if (nextSet == VK_NULL_HANDLE)
                    continue;
            }
            const bool needSet = (nextSet != cmdState.boundSet);

            const uint32_t clX = static_cast<uint32_t>(std::max<int32_t>(0, d.scX));
            const uint32_t clY = static_cast<uint32_t>(std::max<int32_t>(0, d.scY));
            const uint32_t clW = std::min<uint32_t>(d.scW, activeRtW > clX ? activeRtW - clX : 0u);
            const uint32_t clH = std::min<uint32_t>(d.scH, activeRtH > clY ? activeRtH - clY : 0u);
            const VkRect2D sc{{static_cast<int32_t>(clX * scaleX), static_cast<int32_t>(clY * scale)},
                              {clW * scaleX, clH * scale}};
            const bool needSc = !cmdState.hasLastSc ||
                                sc.offset.x != cmdState.lastSc.offset.x || sc.offset.y != cmdState.lastSc.offset.y ||
                                sc.extent.width != cmdState.lastSc.extent.width || sc.extent.height != cmdState.lastSc.extent.height;

            const bool needVtx = (cmdState.boundVtxBuf != vtxBuffer || cmdState.boundVtxOffset != baseVtxOffset);
            const bool needPc = !cmdState.hasLastPc ||
                                std::memcmp(&cmdState.lastPc, &d.pc, sizeof(VkGsPushConstants)) != 0;

            const bool anyStateChanged = needVtx || needVp || needPipe || needSet || needSc || needPc;
            const bool canCoalesceRun = !anyStateChanged &&
                                        !d.needsDstRead &&
                                        !copiedSelfSample &&
                                        cmdState.hasDrawRun &&
                                        (d.firstVertex == cmdState.runFirstVertex + cmdState.runVertexCount);
            if (canCoalesceRun)
            {
                cmdState.runVertexCount += d.vertexCount;
            }
            else
            {
                flushDrawRun();
                if (needVtx)
                {
                    const VkDeviceSize vOff = baseVtxOffset;
                    vkCmdBindVertexBuffers(slots[curSlot].cmd, 0u, 1u, &vtxBuffer, &vOff);
                    cmdState.boundVtxBuf = vtxBuffer;
                    cmdState.boundVtxOffset = baseVtxOffset;
                }
                if (needVp)
                {
                    vkCmdSetViewport(slots[curSlot].cmd, 0u, 1u, &vp);
                    cmdState.lastVp = vp;
                    cmdState.hasLastVp = true;
                }
                if (needPipe)
                {
                    vkCmdBindPipeline(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, nextPipe);
                    cmdState.boundPipeline = nextPipe;
                    cmdState.boundPipeKey = pKey;
                }
                if (needSet)
                {
                    vkCmdBindDescriptorSets(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0u, 1u, &nextSet, 0u, nullptr);
                    cmdState.boundSet = nextSet;
                }
                if (needSc)
                {
                    vkCmdSetScissor(slots[curSlot].cmd, 0u, 1u, &sc);
                    cmdState.lastSc = sc;
                    cmdState.hasLastSc = true;
                }
                if (needPc)
                {
                    vkCmdPushConstants(slots[curSlot].cmd, pipelineLayout,
                                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                       0u, sizeof(VkGsPushConstants), &d.pc);
                    cmdState.lastPc = d.pc;
                    cmdState.hasLastPc = true;
                }
                if (d.needsDstRead || copiedSelfSample)
                {
                    vkCmdDraw(slots[curSlot].cmd, d.vertexCount, 1u, d.firstVertex, 0u);
                }
                else
                {
                    cmdState.hasDrawRun = true;
                    cmdState.runFirstVertex = d.firstVertex;
                    cmdState.runVertexCount = d.vertexCount;
                }
            }

            if (activeMsaaSamples > 1u && activeCt)
                activeCt->msaaDirty = true;
            if (d.drawOpSeq != 0u && activeCt)
                activeCt->executedGpuSeq = std::max(activeCt->executedGpuSeq, d.drawOpSeq);

            // Opt-in flow-guide tracking (zero work when flowGuideEnabledFlag == false)
            if (flowGuideEnabledFlag && activeCt)
            {
                const uint64_t ctKey = makeCtKey(activeCt->fbpPages, activeCt->fbw, activeCt->psm);
                if ((d.guideDrawFlags & kGuideDrawFullClear) != 0u)
                {
                    activeCt->has3dDrawThisFrame = false;
                    activeCt->guideNeedsClear = true;
                    activeCt->guideDepthDirty = false;
                    activeCt->guideHasData = false;
                    if (!hudGuideDraws.empty())
                    {
                        hudGuideDraws.erase(
                            std::remove_if(hudGuideDraws.begin(), hudGuideDraws.end(),
                                           [ctKey](const HudGuideDrawEntry &e) noexcept { return e.ctKey == ctKey; }),
                            hudGuideDraws.end());
                    }
                }
                else if ((d.guideDrawFlags & kGuideDraw3dDepth) != 0u)
                {
                    activeCt->has3dDrawThisFrame = true;
                    if (d.pipe.depthWriteEnable && activeDt)
                    {
                        activeCt->guideDepthDirty = true;
                        activeCt->last3dZbpPages = d.zbpPages;
                        activeDt->lastGuideOwnerCtKey = ctKey;
                    }
                }
                else if ((d.guideDrawFlags & kGuideDraw2dHudCandidate) != 0u && activeCt->has3dDrawThisFrame)
                {
                    HudGuideDrawEntry he{};
                    he.drawIdx = di;
                    he.set = nextSet;
                    he.setSubmitSeq = slots[curSlot].submitSeq;
                    he.texView = texView;
                    he.dstView = dstView;
                    he.ctKey = ctKey;
                    he.isTexFromTarget = d.hasTex && d.texFromTarget;
                    he.isPersistentSet = resolvedSetIsPersistent;
                    if (he.isTexFromTarget && texFromTargetSrcCt)
                        he.srcCtKey = makeCtKey(texFromTargetSrcCt->fbpPages, texFromTargetSrcCt->fbw, texFromTargetSrcCt->psm);
                    hudGuideDraws.push_back(he);
                }
            }
        }

        recordingPendingCutoffSeq = UINT64_MAX;
        endPassIfOpen();
        flushHudGuideDraws();
        clearPendingBatchesUnlocked();
    }

    bool readTargetRegionToVramUnlocked(ColorTarget &ct, bool nearestFilter = false)
    {
        if (!vram || !ct.initializedOnGpu || ct.gpuSeq == 0u || ct.gpuSeq <= ct.syncedGpuSeq)
            return false;

        VkScopedProf pfRb(g_profVkReadbackUs, g_profVkReadbackCalls);
        if (!beginCommandBufferUnlocked())
            return false;

        const uint32_t dstW = ct.logicalW;
        const uint32_t dstH = std::clamp<uint32_t>(ct.drawnMaxY, 32u, ct.logicalH);
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(dstW) * static_cast<VkDeviceSize>(dstH) * 4u;
        if (bytes == 0u || bytes > kSafeReadbackBytes)
            return false;

        struct SavedVramColumn
        {
            uint32_t colIdx = 0u;
            uint64_t restoreByteMask = ~0ull;
            std::array<uint8_t, 64u> data{};
        };
        std::vector<SavedVramColumn> savedCols;
        bool hasNewerCpuCol = false;
        const bool hasPartialCols = !ct.partialCpuColByteMask.empty();
        const uint32_t totalCols = std::min<uint32_t>(ct.pageCount * 128u, kVramColumnCount);
        const uint32_t baseCol = (ct.fbpPages & 511u) << 7u;
        for (uint32_t ci = 0u; ci < totalCols; ++ci)
        {
            const uint32_t col = (baseCol + ci) & (kVramColumnCount - 1u);
            if ((static_cast<uint64_t>(col) * 64ull + 64ull) > vramSize)
                continue;
            uint64_t partialMask = 0ull;
            if (hasPartialCols)
            {
                auto pit = ct.partialCpuColByteMask.find(col);
                if (pit != ct.partialCpuColByteMask.end())
                    partialMask = pit->second;
            }
            const bool newerCpu = (colCpuSeq[col] > ct.gpuSeq);
            const bool newerOwner = (colWriteSeq[col] > ct.gpuSeq) && (colWriteSeq[col] < recordingPendingCutoffSeq);
            const bool ctOwnsCol = ((ct.ownedColBits[col >> 6u] & (1ull << (col & 63u))) != 0ull) && !newerOwner;
            if (newerCpu)
                hasNewerCpuCol = true;
            const uint64_t saveMask = (newerOwner || !ctOwnsCol) ? ~0ull : partialMask;
            if (saveMask != 0ull)
            {
                SavedVramColumn sc{};
                sc.colIdx = col;
                sc.restoreByteMask = saveMask;
                std::memcpy(sc.data.data(), vram + static_cast<size_t>(col) * 64u, 64u);
                savedCols.push_back(sc);
            }
        }

        resolveMsaaColorIfDirtyUnlocked(ct);
        if (scale == 1u && scaleX == 1u && ct.color.width >= dstW && ct.color.height >= dstH)
        {
            transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            VkBufferImageCopy bic{};
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            bic.imageExtent = {dstW, dstH, 1u};
            vkCmdCopyImageToBuffer(slots[curSlot].cmd, ct.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer, 1u, &bic);
            submitAndWaitUnlocked();
        }
        else
        {
            if (!ensureVramTmpImageUnlocked(dstW, dstH))
                return false;
            transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            transitionImageUnlocked(vramUploadTmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            blit.srcOffsets[1] = {static_cast<int32_t>(std::min<uint32_t>(dstW * scaleX, ct.color.width)),
                                  static_cast<int32_t>(std::min<uint32_t>(dstH * scale, ct.color.height)), 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            blit.dstOffsets[1] = {static_cast<int32_t>(dstW), static_cast<int32_t>(dstH), 1};
            vkCmdBlitImage(slots[curSlot].cmd, ct.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           vramUploadTmp.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit,
                           nearestFilter ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
            transitionImageUnlocked(vramUploadTmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            VkBufferImageCopy bic{};
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            bic.imageExtent = {dstW, dstH, 1u};
            vkCmdCopyImageToBuffer(slots[curSlot].cmd, vramUploadTmp.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer, 1u, &bic);
            submitAndWaitUnlocked();
        }

        linearScratch.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH));
        std::memcpy(linearScratch.data(), readbackPtr, static_cast<size_t>(bytes));
        vramHost.writeLinearRgbaToLocalMemory(ct.fbpPages, ct.fbw, ct.psm, dstW, dstH,
                                              reinterpret_cast<const uint8_t *>(linearScratch.data()));
        for (const SavedVramColumn &sc : savedCols)
        {
            uint8_t *dstCol = vram + static_cast<size_t>(sc.colIdx) * 64u;
            if (sc.restoreByteMask == ~0ull)
            {
                std::memcpy(dstCol, sc.data.data(), 64u);
            }
            else
            {
                uint64_t m = sc.restoreByteMask;
                while (m != 0ull)
                {
#if defined(_MSC_VER)
                    unsigned long bIdx = 0ul;
                    _BitScanForward64(&bIdx, m);
                    const uint32_t b = static_cast<uint32_t>(bIdx);
#else
                    const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(m));
#endif
                    dstCol[b] = sc.data[b];
                    m &= (m - 1ull);
                }
            }
        }
        vramHost.TextureFlush();
        for (uint32_t p = 0u; p < ct.pageCount; ++p)
        {
            const uint32_t pg = (ct.fbpPages + p) & 511u;
            if ((ct.ownedPageBits[pg >> 6u] & (1ull << (pg & 63u))) != 0ull)
                vramPopulatedPages[pg] = true;
        }
        const uint64_t syncedSeq = (ct.executedGpuSeq > 0u) ? std::min(ct.gpuSeq, ct.executedGpuSeq) : ct.gpuSeq;
        ct.syncedGpuSeq = syncedSeq;
        if (syncedSeq >= ct.gpuSeq)
        {
            ct.ownedPageBits.fill(0ull);
            ct.ownedColBits.fill(0ull);
            ct.partialCpuColByteMask.clear();
            ct.allColsGpuOwned = false;
            ct.lastMarkedValid = false;
            ct.markedPageCount = 0u;
            recomputeDirtyCtPagesUnlocked();
        }
        ++vramMutationSeq;
        if (!hasNewerCpuCol && ct.cpuSeq <= syncedSeq && syncedSeq >= ct.gpuSeq && ct.vramUploadMinY == 0u)
        {
            ct.cpuSeq = syncedSeq;
            ct.needsVramUpload = false;
        }
        else if (ct.vramUploadMinY > 0u)
        {
            ct.vramUploadMinY = 0u;
        }
        return true;
    }

    void syncAllDirtyTargetsToVramUnlocked()
    {
        recordPendingDrawsUnlocked();
        if (hasDirtyCt)
        {
            std::vector<ColorTarget *> dirtyTargets;
            for (auto &kv : colorTargets)
            {
                if (kv.second.gpuSeq > kv.second.syncedGpuSeq)
                    dirtyTargets.push_back(&kv.second);
            }
            std::sort(dirtyTargets.begin(), dirtyTargets.end(), [](const ColorTarget *a, const ColorTarget *b) noexcept {
                return a->gpuSeq < b->gpuSeq;
            });
            for (ColorTarget *ct : dirtyTargets)
                readTargetRegionToVramUnlocked(*ct);
        }
        submitAndWaitUnlocked();
    }

    struct CpuWriteSpan
    {
        bool valid = false;
        bool fullPageRect = false;
        uint32_t startPage = 0u;
        uint32_t endPage = 0u;
        uint32_t startBlock = 0u;
        uint32_t bw = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t dsax = 0u;
        uint32_t dsay = 0u;
        uint8_t psm = 0u;
    };

    static bool pageSpansOverlap(uint32_t aStart, uint32_t aEnd, uint32_t bStart, uint32_t bEnd) noexcept
    {
        if (aEnd > bStart && aStart < bEnd)
            return true;
        if (aEnd > 512u && (aEnd - 512u) > bStart && 0u < bEnd)
            return true;
        if (bEnd > 512u && aEnd > 0u && aStart < (bEnd - 512u))
            return true;
        return false;
    }

    static CpuWriteSpan computeCpuWriteSpan(uint32_t startBlock, uint32_t bw, uint32_t width, uint32_t height,
                                            uint8_t psm, uint32_t dsax, uint32_t dsay) noexcept
    {
        CpuWriteSpan sp{};
        if (bw == 0u || width == 0u || height == 0u)
            return sp;
        uint32_t pageW = 64u, pageH = 32u;
        psmPageExtent(psm, pageW, pageH);
        const uint32_t basePage = startBlock >> 5u;
        const uint32_t pagesPerRow = std::max<uint32_t>((bw * 64u + pageW - 1u) / pageW, 1u);
        const uint32_t firstRow = dsay / pageH;
        const uint32_t lastRow = (dsay + height - 1u) / pageH;
        const uint32_t firstCol = dsax / pageW;
        const uint32_t lastCol = (dsax + width - 1u) / pageW;
        sp.startPage = basePage + firstRow * pagesPerRow + (firstRow == lastRow ? firstCol : 0u);
        sp.endPage = basePage + lastRow * pagesPerRow + lastCol + 1u;
        sp.valid = true;
        sp.fullPageRect = ((startBlock & 31u) == 0u) &&
                          dsax == 0u && dsay == 0u &&
                          psm != GS_PSM_CT24 && psm != GS_PSM_T8H && psm != GS_PSM_T4HL && psm != GS_PSM_T4HH &&
                          ((bw * 64u) % pageW == 0u) &&
                          width == bw * 64u &&
                          ((height % pageH) == 0u);
        sp.startBlock = startBlock;
        sp.bw = bw;
        sp.width = width;
        sp.height = height;
        sp.dsax = dsax;
        sp.dsay = dsay;
        sp.psm = psm;
        return sp;
    }

    static bool canTrackPartialBytesForSpan(const CpuWriteSpan &sp, bool singleShotComplete) noexcept
    {
        if (!singleShotComplete || !sp.valid)
            return false;
        if (static_cast<uint64_t>(sp.width) * static_cast<uint64_t>(sp.height) > 65536ull)
            return false;
        uint32_t unpackedBytes = 0u, byteOff = 0u;
        uint64_t pixMask = 0ull;
        return supportsPartialColByteTracking(sp.psm, unpackedBytes, byteOff, pixMask);
    }

    void prepareCpuVramWriteUnlocked(const CpuWriteSpan &sp, bool wholeTransferRect, bool singleShotComplete = false)
    {
        flushDeferredHalfQuadUnlocked();
        if (!sp.valid)
            return;

        if (!pendingDraws.empty())
        {
            if (pageSpanHitsBits(pendingWritePages, sp.startPage, sp.endPage) ||
                pageSpanHitsBits(pendingReadPages, sp.startPage, sp.endPage))
            {
                recordPendingDrawsUnlocked();
            }
        }

        if (!hasDirtyCt || !pageSpanHitsBits(gpuOwnedPageBits, sp.startPage, sp.endPage))
            return;

        const bool wholeColumns = wholeTransferRect && isWholeColumnWriteRect(sp.psm, sp.dsax, sp.dsay, sp.width, sp.height);
        const bool ct24Aligned = wholeTransferRect && (sp.psm == GS_PSM_CT24) &&
                                 ((sp.dsax & 7u) == 0u) && ((sp.dsay & 1u) == 0u) &&
                                 ((sp.width & 7u) == 0u) && ((sp.height & 1u) == 0u);
        const bool deferPartialCols = !wholeColumns && canTrackPartialBytesForSpan(sp, singleShotComplete);

        for (auto &kv : colorTargets)
        {
            ColorTarget &ct = kv.second;
            const uint32_t ctStart = ct.fbpPages;
            const uint32_t ctEnd = ct.fbpPages + ct.pageCount;
            if (ct.gpuSeq > ct.syncedGpuSeq && pageSpansOverlap(sp.startPage, sp.endPage, ctStart, ctEnd))
            {
                const bool fullyCoversCt = wholeTransferRect && sp.fullPageRect &&
                                           sp.endPage <= 512u && ctEnd <= 512u &&
                                           sp.startPage <= ctStart && sp.endPage >= ctEnd;
                if (fullyCoversCt)
                {
                    ct.syncedGpuSeq = ct.gpuSeq;
                    ct.ownedPageBits.fill(0ull);
                    ct.ownedColBits.fill(0ull);
                    ct.partialCpuColByteMask.clear();
                    ct.allColsGpuOwned = false;
                    ct.lastMarkedValid = false;
                    ct.markedPageCount = 0u;
                    recomputeDirtyCtPagesUnlocked();
                    continue;
                }

                if (wholeColumns || (ct24Aligned && ct.psm == GS_PSM_CT24) || deferPartialCols)
                {
                    // Whole 64B columns or byte-exact sub-column masks will be tracked on CPU; defer/skip readback.
                    continue;
                }

                if (!rectHasGpuOwnedColumnUnlocked(ct, sp.startBlock, sp.bw, sp.psm, sp.dsax, sp.dsay, sp.width, sp.height))
                    continue;

                readTargetRegionToVramUnlocked(ct);
            }
        }
    }

    void finishCpuVramWriteUnlocked(const CpuWriteSpan &sp, bool wholeTransferRect = true, bool singleShotComplete = false)
    {
        if (!sp.valid)
            return;
        const uint64_t seq = ++opSeq;
        const uint32_t clampedSpan = std::min<uint32_t>(sp.endPage - sp.startPage, 512u);

        for (uint32_t i = 0u; i < clampedSpan; ++i)
            vramPopulatedPages[(sp.startPage + i) & 511u] = true;

        const bool clearGpuBits = hasDirtyCt && pageSpanHitsBits(gpuOwnedPageBits, sp.startPage, sp.endPage);
        const bool wholeColumns = wholeTransferRect && isWholeColumnWriteRect(sp.psm, sp.dsax, sp.dsay, sp.width, sp.height);
        const bool trackPartialCols = clearGpuBits && !wholeColumns && canTrackPartialBytesForSpan(sp, singleShotComplete);

        std::unordered_map<uint32_t, uint64_t> partialColMasks;
        if (trackPartialCols && computeRectColByteMasks(sp.startBlock, sp.bw, sp.psm, sp.dsax, sp.dsay, sp.width, sp.height, partialColMasks))
        {
            std::vector<ColorTarget *> overlappingDirty;
            for (auto &kv : colorTargets)
            {
                ColorTarget &ct = kv.second;
                if (ct.gpuSeq > ct.syncedGpuSeq &&
                    pageSpansOverlap(sp.startPage, sp.endPage, ct.fbpPages, ct.fbpPages + ct.pageCount))
                {
                    overlappingDirty.push_back(&ct);
                }
            }

            for (const auto &kv : partialColMasks)
            {
                const uint32_t col = kv.first;
                const uint64_t byteMask = kv.second;
                const uint32_t wIdx = col >> 6u;
                const uint64_t bit = 1ull << (col & 63u);
                colCpuSeq[col] = seq;

                bool anyCtStillOwnsCol = false;
                for (ColorTarget *ct : overlappingDirty)
                {
                    if ((ct->ownedColBits[wIdx] & bit) == 0ull)
                        continue;
                    if (byteMask == ~0ull)
                    {
                        ct->ownedColBits[wIdx] &= ~bit;
                        ct->partialCpuColByteMask.erase(col);
                    }
                    else
                    {
                        uint64_t &m = ct->partialCpuColByteMask[col];
                        m |= byteMask;
                        if (m == ~0ull)
                        {
                            ct->ownedColBits[wIdx] &= ~bit;
                            ct->partialCpuColByteMask.erase(col);
                        }
                        else
                        {
                            anyCtStillOwnsCol = true;
                        }
                    }
                }
                if (!anyCtStillOwnsCol)
                {
                    colWriteSeq[col] = seq;
                    gpuOwnedColBits[wIdx] &= ~bit;
                }
            }

            for (uint32_t i = 0u; i < clampedSpan; ++i)
            {
                const uint32_t p = (sp.startPage + i) & 511u;
                if ((gpuOwnedColBits[p * 2u] | gpuOwnedColBits[p * 2u + 1u]) == 0ull)
                    gpuOwnedPageBits[p >> 6u] &= ~(1ull << (p & 63u));
            }

            bool anyRetired = false;
            for (ColorTarget *ct : overlappingDirty)
            {
                ct->allColsGpuOwned = false;
                ct->lastMarkedValid = false;
                for (uint32_t i = 0u; i < clampedSpan; ++i)
                {
                    const uint32_t p = (sp.startPage + i) & 511u;
                    if ((ct->ownedColBits[p * 2u] | ct->ownedColBits[p * 2u + 1u]) == 0ull)
                        ct->ownedPageBits[p >> 6u] &= ~(1ull << (p & 63u));
                }
                if (!pageSpanHitsBits(ct->ownedPageBits, ct->fbpPages, ct->fbpPages + ct->pageCount))
                {
                    ct->syncedGpuSeq = ct->gpuSeq;
                    ct->markedPageCount = 0u;
                    ct->partialCpuColByteMask.clear();
                    anyRetired = true;
                }
            }
            if (anyRetired)
            {
                dirtyCtPages.fill(0ull);
                hasDirtyCt = false;
                for (const auto &kv : colorTargets)
                {
                    if (kv.second.gpuSeq > kv.second.syncedGpuSeq)
                    {
                        orPageRange(dirtyCtPages, kv.second.fbpPages, kv.second.pageCount);
                        hasDirtyCt = true;
                    }
                }
            }
        }
        else
        {
            const bool mapped = forEachRectColumn(sp.startBlock, sp.bw, sp.psm, sp.dsax, sp.dsay, sp.width, sp.height,
                                                  [&](uint32_t col) -> bool {
                                                      colCpuSeq[col] = seq;
                                                      colWriteSeq[col] = seq;
                                                      if (clearGpuBits)
                                                          gpuOwnedColBits[col >> 6u] &= ~(1ull << (col & 63u));
                                                      return true;
                                                  });
            if (!mapped)
            {
                for (uint32_t i = 0u; i < clampedSpan; ++i)
                {
                    const uint32_t p = (sp.startPage + i) & 511u;
                    const uint32_t baseC = p << 7u;
                    for (uint32_t c = 0u; c < 128u; ++c)
                    {
                        colCpuSeq[baseC + c] = seq;
                        colWriteSeq[baseC + c] = seq;
                    }
                    if (clearGpuBits)
                    {
                        gpuOwnedColBits[p * 2u] = 0ull;
                        gpuOwnedColBits[p * 2u + 1u] = 0ull;
                    }
                }
            }

            if (clearGpuBits)
            {
                for (uint32_t i = 0u; i < clampedSpan; ++i)
                {
                    const uint32_t p = (sp.startPage + i) & 511u;
                    if ((gpuOwnedColBits[p * 2u] | gpuOwnedColBits[p * 2u + 1u]) == 0ull)
                        gpuOwnedPageBits[p >> 6u] &= ~(1ull << (p & 63u));
                }
                bool anyRetired = false;
                for (auto &kv : colorTargets)
                {
                    ColorTarget &ct = kv.second;
                    if (ct.gpuSeq > ct.syncedGpuSeq &&
                        pageSpansOverlap(sp.startPage, sp.endPage, ct.fbpPages, ct.fbpPages + ct.pageCount))
                    {
                        ct.allColsGpuOwned = false;
                        ct.lastMarkedValid = false;
                        if (mapped)
                        {
                            forEachRectColumn(sp.startBlock, sp.bw, sp.psm, sp.dsax, sp.dsay, sp.width, sp.height,
                                              [&](uint32_t col) -> bool {
                                                  ct.ownedColBits[col >> 6u] &= ~(1ull << (col & 63u));
                                                  if (!ct.partialCpuColByteMask.empty())
                                                      ct.partialCpuColByteMask.erase(col);
                                                  return true;
                                              });
                        }
                        else
                        {
                            for (uint32_t i = 0u; i < clampedSpan; ++i)
                            {
                                const uint32_t p = (sp.startPage + i) & 511u;
                                ct.ownedColBits[p * 2u] = 0ull;
                                ct.ownedColBits[p * 2u + 1u] = 0ull;
                                ct.ownedPageBits[p >> 6u] &= ~(1ull << (p & 63u));
                                if (!ct.partialCpuColByteMask.empty())
                                {
                                    const uint32_t baseC = p << 7u;
                                    for (uint32_t c = 0u; c < 128u; ++c)
                                        ct.partialCpuColByteMask.erase(baseC + c);
                                }
                            }
                        }
                        for (uint32_t i = 0u; i < clampedSpan; ++i)
                        {
                            const uint32_t p = (sp.startPage + i) & 511u;
                            if ((ct.ownedColBits[p * 2u] | ct.ownedColBits[p * 2u + 1u]) == 0ull)
                                ct.ownedPageBits[p >> 6u] &= ~(1ull << (p & 63u));
                        }
                        if (!pageSpanHitsBits(ct.ownedPageBits, ct.fbpPages, ct.fbpPages + ct.pageCount))
                        {
                            ct.syncedGpuSeq = ct.gpuSeq;
                            ct.markedPageCount = 0u;
                            ct.partialCpuColByteMask.clear();
                            anyRetired = true;
                        }
                    }
                }
                if (anyRetired)
                {
                    dirtyCtPages.fill(0ull);
                    hasDirtyCt = false;
                    for (const auto &kv : colorTargets)
                    {
                        if (kv.second.gpuSeq > kv.second.syncedGpuSeq)
                        {
                            orPageRange(dirtyCtPages, kv.second.fbpPages, kv.second.pageCount);
                            hasDirtyCt = true;
                        }
                    }
                }
            }
        }

        if (pageSpanHitsBits(ctRangePages, sp.startPage, sp.endPage))
        {
            const bool isFbColorPsm = (sp.psm == GS_PSM_CT32 || sp.psm == GS_PSM_CT24 ||
                                       sp.psm == GS_PSM_CT16 || sp.psm == GS_PSM_CT16S);
            for (auto &kv : colorTargets)
            {
                ColorTarget &ct = kv.second;
                const uint32_t ctStart = ct.fbpPages;
                const uint32_t ctEnd = ct.fbpPages + ct.pageCount;
                if (pageSpansOverlap(sp.startPage, sp.endPage, ctStart, ctEnd) &&
                    (isFbColorPsm || pageSpanHitsBits(ct.ownedPageBits, sp.startPage, sp.endPage) || !ct.initializedOnGpu))
                {
                    ct.cpuSeq = seq;
                    ct.needsVramUpload = true;
                    ct.vramUploadMinY = 0u;
                }
            }
        }
    }

    static bool computeClutSpanIfIndexed(const GSTex0Reg &tex0, const GSTexClutReg &texclut, CpuWriteSpan &outSp) noexcept
    {
        const bool isIndexed = (tex0.psm == GS_PSM_T8 || tex0.psm == GS_PSM_T4 ||
                                tex0.psm == GS_PSM_T8H || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH);
        if (!isIndexed)
        {
            outSp = {};
            return false;
        }
        const bool fourBit = (tex0.psm == GS_PSM_T4 || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH);
        const uint32_t cbw = (tex0.csm == 0u) ? 1u : (texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u);
        const uint32_t cx0 = (tex0.csm == 0u) ? 0u : (static_cast<uint32_t>(texclut.cou) << 4u);
        const uint32_t cy0 = (tex0.csm == 0u) ? 0u : static_cast<uint32_t>(texclut.cov);
        const uint32_t cw = (tex0.csm == 0u) ? (fourBit ? 8u : 16u) : (fourBit ? 16u : 256u);
        const uint32_t ch = (tex0.csm == 0u) ? (fourBit ? 2u : 16u) : 1u;
        outSp = computeCpuWriteSpan(tex0.cbp, cbw, cw, ch, tex0.cpsm, cx0, cy0);
        return outSp.valid;
    }

    static bool extractAxisAlignedRightTriCornerMask(const GSVertex *v, float ofx, float ofy,
                                                     float &qx0, float &qy0, float &qx1, float &qy1,
                                                     uint32_t &cornerMask) noexcept
    {
        const float x[3] = {v[0].x - ofx, v[1].x - ofx, v[2].x - ofx};
        const float y[3] = {v[0].y - ofy, v[1].y - ofy, v[2].y - ofy};
        qx0 = std::min({x[0], x[1], x[2]});
        qx1 = std::max({x[0], x[1], x[2]});
        qy0 = std::min({y[0], y[1], y[2]});
        qy1 = std::max({y[0], y[1], y[2]});
        if (!(qx1 > qx0) || !(qy1 > qy0))
            return false;
        cornerMask = 0u;
        for (int i = 0; i < 3; ++i)
        {
            const bool isLeft = (x[i] == qx0);
            const bool isRight = (x[i] == qx1);
            const bool isTop = (y[i] == qy0);
            const bool isBot = (y[i] == qy1);
            if ((!isLeft && !isRight) || (!isTop && !isBot))
                return false;
            const uint32_t bit = 1u << ((isRight ? 1u : 0u) | (isBot ? 2u : 0u));
            if ((cornerMask & bit) != 0u)
                return false;
            cornerMask |= bit;
        }
        return true;
    }

    void flushDeferredHalfQuadUnlocked()
    {
        if (!hasDeferredHalfQuad)
            return;
        const GSPrimitiveBatch saved = deferredHalfQuad;
        hasDeferredHalfQuad = false;
        enqueueBatchUnlocked(saved, nullptr, false);
    }

    void submitOrPairHalfQuadUnlocked(const GSPrimitiveBatch &batch)
    {
        if (hasDeferredHalfQuad)
        {
            if (batch.vertexCount == 3u && sameDrawState(batch.state, deferredHalfQuad.state))
            {
                const float ofx = static_cast<float>(batch.state.context.xyoffset.ofx) * (1.0f / 16.0f);
                const float ofy = static_cast<float>(batch.state.context.xyoffset.ofy) * (1.0f / 16.0f);
                float qx0 = 0.0f, qy0 = 0.0f, qx1 = 0.0f, qy1 = 0.0f;
                uint32_t mask2 = 0u;
                if (extractAxisAlignedRightTriCornerMask(batch.vertices.data(), ofx, ofy, qx0, qy0, qx1, qy1, mask2) &&
                    qx0 == deferredQuadX0 && qy0 == deferredQuadY0 &&
                    qx1 == deferredQuadX1 && qy1 == deferredQuadY1)
                {
                    const uint32_t m1 = (~deferredQuadCornerMask) & 0xFu;
                    const uint32_t m2 = (~mask2) & 0xFu;
                    if ((m1 | m2) == 0x9u || (m1 | m2) == 0x6u)
                    {
                        const GSPrimitiveBatch first = deferredHalfQuad;
                        hasDeferredHalfQuad = false;
                        enqueueBatchUnlocked(first, &batch, false);
                        return;
                    }
                }
            }
            flushDeferredHalfQuadUnlocked();
        }
        enqueueBatchUnlocked(batch, nullptr, true);
    }

    void enqueueBatchUnlocked(const GSPrimitiveBatch &batch,
                              const GSPrimitiveBatch *pairedTriBatch = nullptr,
                              bool allowDeferHalfQuad = false)
    {
        if (batch.vertexCount == 0u)
            return;

        const GSDrawState &st = batch.state;
        auto lastFastAllowsBatch = [&]() -> bool
        {
            if (pairedTriBatch != nullptr ||
                !lastFast.valid ||
                lastFast.batchGen != pendingBatchGen ||
                lastFast.mutationSeq != vramMutationSeq ||
                pendingDraws.empty() ||
                !sameDrawState(st, lastFast.state) ||
                !(lastFast.isSprite ? (batch.vertexCount >= 2u) : (batch.vertexCount >= 3u)))
            {
                return false;
            }
            if (lastFast.checkAlphaOver80 || lastFast.checkVertAlphaRange)
            {
                uint8_t fastVertMinA = 255u;
                uint8_t fastVertMaxA = 0u;
                if (lastFast.isSprite)
                {
                    fastVertMinA = fastVertMaxA = batch.vertices[1].a;
                }
                else if (lastFast.state.prim.iip)
                {
                    fastVertMinA = std::min({batch.vertices[0].a, batch.vertices[1].a, batch.vertices[2].a});
                    fastVertMaxA = std::max({batch.vertices[0].a, batch.vertices[1].a, batch.vertices[2].a});
                }
                else
                {
                    fastVertMinA = fastVertMaxA = batch.vertices[2].a;
                }
                if (fastVertMinA < lastFast.minAllowedVertA || fastVertMaxA > lastFast.maxAllowedVertA)
                    return false;
            }
            if (lastFast.checkUvBounds && hasDirtyCt)
            {
                const uint32_t vc = lastFast.isSprite ? 2u : 3u;
                const float tw = static_cast<float>(std::max<int>(1, st.textureWidth));
                const float th = static_cast<float>(std::max<int>(1, st.textureHeight));
                const float pad = st.linearFilter ? 1.0f : 0.0f;
                const float xLo = static_cast<float>(lastFast.sampX);
                const float xHi = static_cast<float>(lastFast.sampX + lastFast.sampW);
                const float yLo = static_cast<float>(lastFast.sampY);
                const float yHi = static_cast<float>(lastFast.sampY + lastFast.sampH);
                const uint32_t wrapU = static_cast<uint32_t>(st.context.clamp & 3u);
                const uint32_t wrapV = static_cast<uint32_t>((st.context.clamp >> 2u) & 3u);
                const uint32_t minU = static_cast<uint32_t>((st.context.clamp >> 4u) & 0x3FFu);
                const uint32_t maxU = static_cast<uint32_t>((st.context.clamp >> 14u) & 0x3FFu);
                const uint32_t minV = static_cast<uint32_t>((st.context.clamp >> 24u) & 0x3FFu);
                const uint32_t maxV = static_cast<uint32_t>((st.context.clamp >> 34u) & 0x3FFu);
                const uint32_t texMaxX = static_cast<uint32_t>(std::max<int>(1, st.textureWidth) - 1);
                const uint32_t texMaxY = static_cast<uint32_t>(std::max<int>(1, st.textureHeight) - 1);
                const uint32_t rcMinU = std::min(minU, texMaxX);
                const uint32_t rcMaxU = std::clamp(maxU, rcMinU, texMaxX);
                const uint32_t rcMinV = std::min(minV, texMaxY);
                const uint32_t rcMaxV = std::clamp(maxV, rcMinV, texMaxY);
                for (uint32_t vi = 0u; vi < vc; ++vi)
                {
                    const GSVertex &vx = batch.vertices[vi];
                    float u = 0.0f, v = 0.0f;
                    if (st.prim.fst)
                    {
                        u = static_cast<float>(vx.u) * (1.0f / 16.0f);
                        v = static_cast<float>(vx.v) * (1.0f / 16.0f);
                    }
                    else
                    {
                        if (vx.q <= 1.0e-6f)
                            return false;
                        u = (vx.s / vx.q) * tw;
                        v = (vx.t / vx.q) * th;
                    }
                    if (!std::isfinite(u) || !std::isfinite(v))
                        return false;
                    float uMin = u - pad, uMax = u + pad;
                    float vMin = v - pad, vMax = v + pad;
                    if (wrapU == 1u)
                    {
                        uMin = std::clamp(uMin, 0.0f, tw);
                        uMax = std::clamp(uMax, 0.0f, tw);
                    }
                    else if (wrapU == 2u)
                    {
                        if (minU > maxU)
                            return false;
                        uMin = std::clamp(uMin, static_cast<float>(rcMinU), static_cast<float>(rcMaxU));
                        uMax = std::clamp(uMax, uMin, static_cast<float>(rcMaxU + 1u));
                    }
                    if (wrapV == 1u)
                    {
                        vMin = std::clamp(vMin, 0.0f, th);
                        vMax = std::clamp(vMax, 0.0f, th);
                    }
                    else if (wrapV == 2u)
                    {
                        if (minV > maxV)
                            return false;
                        vMin = std::clamp(vMin, static_cast<float>(rcMinV), static_cast<float>(rcMaxV));
                        vMax = std::clamp(vMax, vMin, static_cast<float>(rcMaxV + 1u));
                    }
                    if (uMin < xLo || uMax > xHi || vMin < yLo || vMax > yHi)
                        return false;
                }
            }
            if (lastFast.writesFb && lastFast.ct && lastFast.hasTex && lastFast.texPagesValid)
            {
                const int32_t scX0 = std::max<int32_t>(0, lastFast.state.context.scissor.x0);
                const int32_t scY0 = std::max<int32_t>(0, lastFast.state.context.scissor.y0);
                const int32_t scX1 = std::min<int32_t>(static_cast<int32_t>(lastFast.rtW) - 1, lastFast.state.context.scissor.x1);
                const int32_t scY1 = std::min<int32_t>(static_cast<int32_t>(lastFast.rtH) - 1, lastFast.state.context.scissor.y1);
                if (static_cast<int32_t>(lastFast.ct->drawnMaxY) <= scY1 && scX1 >= scX0 && scY1 >= scY0)
                {
                    float minX = 0.0f, maxX = 0.0f, minY = 0.0f, maxY = 0.0f;
                    if (lastFast.isSprite)
                    {
                        float x0f = batch.vertices[0].x - lastFast.ofx;
                        float y0f = batch.vertices[0].y - lastFast.ofy;
                        float x1f = batch.vertices[1].x - lastFast.ofx;
                        float y1f = batch.vertices[1].y - lastFast.ofy;
                        if (x0f > x1f)
                            std::swap(x0f, x1f);
                        if (y0f > y1f)
                            std::swap(y0f, y1f);
                        snapSubpixelSpriteBounds(x0f, x1f);
                        snapSubpixelSpriteBounds(y0f, y1f);
                        minX = x0f;
                        maxX = x1f;
                        minY = y0f;
                        maxY = y1f;
                    }
                    else
                    {
                        const float x0f = batch.vertices[0].x - lastFast.ofx;
                        const float x1f = batch.vertices[1].x - lastFast.ofx;
                        const float x2f = batch.vertices[2].x - lastFast.ofx;
                        const float y0f = batch.vertices[0].y - lastFast.ofy;
                        const float y1f = batch.vertices[1].y - lastFast.ofy;
                        const float y2f = batch.vertices[2].y - lastFast.ofy;
                        minX = std::min({x0f, x1f, x2f});
                        maxX = std::max({x0f, x1f, x2f});
                        minY = std::min({y0f, y1f, y2f});
                        maxY = std::max({y0f, y1f, y2f});
                    }
                    if (maxX > static_cast<float>(scX0) && minX < static_cast<float>(scX1 + 1) &&
                        maxY > static_cast<float>(scY0) && minY < static_cast<float>(scY1 + 1))
                    {
                        const int32_t py0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(minY)), scY0, scY1);
                        const int32_t py1 = std::clamp<int32_t>(std::max<int32_t>(py0, static_cast<int32_t>(std::ceil(maxY)) - 1), scY0, scY1);
                        const uint32_t newMaxY = std::clamp<uint32_t>(
                            std::max<uint32_t>(lastFast.ct->drawnMaxY, static_cast<uint32_t>(py1 + 1)),
                            32u, lastFast.ct->logicalH);
                        if (newMaxY > lastFast.ct->drawnMaxY)
                        {
                            const uint32_t newPageCount = computeTargetPageCount(lastFast.ct->fbw, newMaxY, lastFast.ct->psm);
                            if (newPageCount > lastFast.ct->pageCount &&
                                pageSpansOverlap(lastFast.ct->fbpPages, lastFast.ct->fbpPages + newPageCount,
                                                 lastFast.texStartPage, lastFast.texEndPage))
                            {
                                lastFast.valid = false;
                                return false;
                            }
                        }
                    }
                }
            }
            return true;
        };
        if (lastFastAllowsBatch())
        {
            const uint32_t vCount = lastFast.isSprite ? 6u : 3u;
            const size_t oldSz = pendingVerts.size();
            pendingVerts.resize(oldSz + vCount);
            VkGsVertex *dst = pendingVerts.data() + oldSz;
            const float ofx = lastFast.ofx;
            const float ofy = lastFast.ofy;
            const uint32_t zMask = lastFast.zMask;
            const double invZMax = lastFast.invZMax;
            const uint8_t fastVertA = lastFast.isSprite
                ? batch.vertices[1].a
                : (lastFast.state.prim.iip
                       ? std::max({batch.vertices[0].a, batch.vertices[1].a, batch.vertices[2].a})
                       : batch.vertices[2].a);
            float minX = 0.0f, maxX = 0.0f, minY = 0.0f, maxY = 0.0f;
            if (lastFast.isSprite)
            {
                const GSVertex &v0 = batch.vertices[0];
                const GSVertex &v1 = batch.vertices[1];
                float x0f = v0.x - ofx;
                float y0f = v0.y - ofy;
                float x1f = v1.x - ofx;
                float y1f = v1.y - ofy;
                const double zVal = static_cast<double>(static_cast<uint32_t>(std::max(0.0, v1.z)) & zMask);
                const float zf = static_cast<float>(std::clamp(zVal * invZMax, 0.0, 1.0));
                const uint32_t rgba = packVertexRgba(v1.r, v1.g, v1.b, v1.a);
                const float fogf = static_cast<float>(v1.fog) * (1.0f / 255.0f);
                float s0 = 0.0f, t0 = 0.0f;
                float s1 = 0.0f, t1 = 0.0f;
                if (st.prim.tme)
                {
                    if (st.prim.fst)
                    {
                        s0 = static_cast<float>(v0.u) * (1.0f / 16.0f);
                        t0 = static_cast<float>(v0.v) * (1.0f / 16.0f);
                        s1 = static_cast<float>(v1.u) * (1.0f / 16.0f);
                        t1 = static_cast<float>(v1.v) * (1.0f / 16.0f);
                    }
                    else
                    {
                        const float q0 = (std::fabs(v0.q) > 1.0e-20f) ? v0.q : 1.0f;
                        const float q1 = (std::fabs(v1.q) > 1.0e-20f) ? v1.q : 1.0f;
                        s0 = v0.s / q0;
                        t0 = v0.t / q0;
                        s1 = v1.s / q1;
                        t1 = v1.t / q1;
                    }
                }
                if (x0f > x1f)
                {
                    std::swap(x0f, x1f);
                    std::swap(s0, s1);
                }
                if (y0f > y1f)
                {
                    std::swap(y0f, y1f);
                    std::swap(t0, t1);
                }
                snapSubpixelSpriteBounds(x0f, x1f);
                snapSubpixelSpriteBounds(y0f, y1f);
                if (st.prim.tme && st.prim.fst)
                {
                    if (!st.linearFilter)
                    {
                        adjustNearestFstSpriteAxis(x0f, x1f, s0, s1);
                        adjustNearestFstSpriteAxis(y0f, y1f, t0, t1);
                    }
                    else
                    {
                        adjustLinearFstSpriteAxis(x0f, x1f, s0, s1, static_cast<float>(std::max<uint32_t>(scaleX, 1u)));
                        adjustLinearFstSpriteAxis(y0f, y1f, t0, t1, static_cast<float>(std::max<uint32_t>(scale, 1u)));
                    }
                }
                dst[0] = {x0f, y0f, zf, rgba, s0, t0, 1.0f, fogf};
                dst[1] = {x1f, y0f, zf, rgba, s1, t0, 1.0f, fogf};
                dst[2] = {x1f, y1f, zf, rgba, s1, t1, 1.0f, fogf};
                dst[3] = dst[0];
                dst[4] = dst[2];
                dst[5] = {x0f, y1f, zf, rgba, s0, t1, 1.0f, fogf};
                minX = x0f; maxX = x1f;
                minY = y0f; maxY = y1f;
            }
            else
            {
                const GSVertex &v0 = batch.vertices[0];
                const GSVertex &v1 = batch.vertices[1];
                const GSVertex &v2 = batch.vertices[2];
                const bool iip = st.prim.iip;
                const bool tme = st.prim.tme;
                const bool fst = st.prim.fst;
                auto fillVert = [&](VkGsVertex &out, const GSVertex &src, const GSVertex &colorSrc) noexcept
                {
                    out.x = src.x - ofx;
                    out.y = src.y - ofy;
                    const double zVal = static_cast<double>(static_cast<uint32_t>(std::max(0.0, src.z)) & zMask);
                    out.z = static_cast<float>(std::clamp(zVal * invZMax, 0.0, 1.0));
                    out.rgba = packVertexRgba(colorSrc.r, colorSrc.g, colorSrc.b, colorSrc.a);
                    if (tme)
                    {
                        if (fst)
                        {
                            out.s = static_cast<float>(src.u) * (1.0f / 16.0f);
                            out.t = static_cast<float>(src.v) * (1.0f / 16.0f);
                            out.q = 1.0f;
                        }
                        else
                        {
                            out.s = src.s;
                            out.t = src.t;
                            out.q = src.q;
                        }
                    }
                    else
                    {
                        out.s = 0.0f;
                        out.t = 0.0f;
                        out.q = 1.0f;
                    }
                    out.fog = static_cast<float>(src.fog) * (1.0f / 255.0f);
                };
                fillVert(dst[0], v0, iip ? v0 : v2);
                fillVert(dst[1], v1, iip ? v1 : v2);
                fillVert(dst[2], v2, v2);
                minX = std::min({dst[0].x, dst[1].x, dst[2].x});
                maxX = std::max({dst[0].x, dst[1].x, dst[2].x});
                minY = std::min({dst[0].y, dst[1].y, dst[2].y});
                maxY = std::max({dst[0].y, dst[1].y, dst[2].y});
            }
            if (!lastFast.twoPass)
            {
                pendingDraws.back().vertexCount += vCount;
            }
            else
            {
                DrawCmdItem d0 = lastFast.pass0;
                d0.firstVertex = static_cast<uint32_t>(oldSz);
                d0.vertexCount = vCount;
                DrawCmdItem d1 = lastFast.pass1;
                d1.firstVertex = static_cast<uint32_t>(oldSz);
                d1.vertexCount = vCount;
                pendingDraws.push_back(std::move(d0));
                pendingDraws.push_back(std::move(d1));
            }
            if (lastFast.writesFb && lastFast.ct)
            {
                const int32_t scX0 = std::max<int32_t>(0, lastFast.state.context.scissor.x0);
                const int32_t scY0 = std::max<int32_t>(0, lastFast.state.context.scissor.y0);
                const int32_t scX1 = std::min<int32_t>(static_cast<int32_t>(lastFast.rtW) - 1, lastFast.state.context.scissor.x1);
                const int32_t scY1 = std::min<int32_t>(static_cast<int32_t>(lastFast.rtH) - 1, lastFast.state.context.scissor.y1);
                if (scX1 >= scX0 && scY1 >= scY0 &&
                    maxX > static_cast<float>(scX0) && minX < static_cast<float>(scX1 + 1) &&
                    maxY > static_cast<float>(scY0) && minY < static_cast<float>(scY1 + 1))
                {
                    const int32_t px0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(minX)), scX0, scX1);
                    const int32_t py0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(minY)), scY0, scY1);
                    const int32_t px1 = std::clamp<int32_t>(std::max<int32_t>(px0, static_cast<int32_t>(std::ceil(maxX)) - 1), scX0, scX1);
                    const int32_t py1 = std::clamp<int32_t>(std::max<int32_t>(py0, static_cast<int32_t>(std::ceil(maxY)) - 1), scY0, scY1);
                    lastFast.ct->gpuSeq = ++opSeq;
                    if (lastFast.twoPass && pendingDraws.size() >= 2u)
                    {
                        pendingDraws[pendingDraws.size() - 2u].drawOpSeq = lastFast.ct->gpuSeq;
                        pendingDraws.back().drawOpSeq = lastFast.ct->gpuSeq;
                    }
                    else if (!lastFast.twoPass && !pendingDraws.empty())
                    {
                        pendingDraws.back().drawOpSeq = std::max(pendingDraws.back().drawOpSeq, lastFast.ct->gpuSeq);
                    }
                    if (lastFast.ctAlphaWritable)
                    {
                        uint8_t fastSrcMaxA = fastVertA;
                        if (lastFast.hasTex && lastFast.tcc != 0u)
                        {
                            switch (lastFast.tfx & 3u)
                            {
                            case 0u:
                                fastSrcMaxA = static_cast<uint8_t>(std::min<uint32_t>(
                                    (static_cast<uint32_t>(lastFast.fixedTexMaxA) * static_cast<uint32_t>(fastVertA)) >> 7u, 255u));
                                break;
                            case 1u:
                            case 3u:
                                fastSrcMaxA = lastFast.fixedTexMaxA;
                                break;
                            case 2u:
                                fastSrcMaxA = static_cast<uint8_t>(std::min<uint32_t>(
                                    static_cast<uint32_t>(lastFast.fixedTexMaxA) + static_cast<uint32_t>(fastVertA), 255u));
                                break;
                            }
                        }
                        const uint8_t effOutA = lastFast.fbaOn ? static_cast<uint8_t>(fastSrcMaxA > 0u ? 0xFFu : 0x80u) : fastSrcMaxA;
                        lastFast.ct->maxAlpha = std::max(lastFast.ct->maxAlpha, effOutA);
                    }
                    markCtGpuOwnedRectUnlocked(*lastFast.ct, static_cast<uint32_t>(px0), static_cast<uint32_t>(py0),
                                               static_cast<uint32_t>(px1 - px0 + 1), static_cast<uint32_t>(py1 - py0 + 1));
                    const uint32_t newDrawMaxY = static_cast<uint32_t>(py1 + 1);
                    if (lastFast.twoPass && pendingDraws.size() >= 2u)
                    {
                        DrawCmdItem &d0 = pendingDraws[pendingDraws.size() - 2u];
                        DrawCmdItem &d1 = pendingDraws.back();
                        d0.drawMaxY = std::max(d0.drawMaxY, newDrawMaxY);
                        d1.drawMaxY = std::max(d1.drawMaxY, newDrawMaxY);
                        orPageRange(pendingWritePages, d1.fbpPages,
                                    computeTargetPageCount(d1.fbw, d1.drawMaxY, d1.fpsm));
                    }
                    else if (!lastFast.twoPass && !pendingDraws.empty())
                    {
                        pendingDraws.back().drawMaxY = std::max(pendingDraws.back().drawMaxY, newDrawMaxY);
                        orPageRange(pendingWritePages, pendingDraws.back().fbpPages,
                                    computeTargetPageCount(pendingDraws.back().fbw, pendingDraws.back().drawMaxY, pendingDraws.back().fpsm));
                    }
                }
            }
            if (pendingVerts.size() >= 262144u || pendingDraws.size() >= 8192u)
            {
                recordPendingDrawsUnlocked();
                lastFast.valid = false;
            }
            return;
        }

        const GSContext &ctx = st.context;
        if (ctx.frame.fbw == 0u)
            return;

        const uint64_t testReg = ctx.test;
        const bool zte = ((testReg >> 16u) & 1ull) != 0ull;
        const uint32_t ztest = zte ? static_cast<uint32_t>((testReg >> 17u) & 3u) : 1u;
        if (ztest == 0u)
            return; // Z NEVER discards everything

        const bool ate = (testReg & 1ull) != 0ull;
        const uint32_t atst = static_cast<uint32_t>((testReg >> 1u) & 7u);
        const uint32_t aref = static_cast<uint32_t>((testReg >> 4u) & 0xFFu);
        const uint32_t afail = static_cast<uint32_t>((testReg >> 12u) & 3u);
        if (ate && atst == 0u && afail == 0u)
            return; // ATE NEVER + AFAIL KEEP discards everything

        const float ofx = static_cast<float>(ctx.xyoffset.ofx) * (1.0f / 16.0f);
        const float ofy = static_cast<float>(ctx.xyoffset.ofy) * (1.0f / 16.0f);
        const uint32_t zMask = zMaskForPsm(ctx.zbuf.psm);
        const double invZMax = 1.0 / zMaxForPsm(ctx.zbuf.psm);

        VkGsVertex verts[6];
        uint32_t vCount = 0u;
        const bool iip = st.prim.iip;
        const bool isSprite = (st.prim.type == GS_PRIM_SPRITE);
        const bool isLine = (st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP);
        const bool isPoint = (st.prim.type == GS_PRIM_POINT);

        if (allowDeferHalfQuad && pairedTriBatch == nullptr &&
            !isSprite && !isLine && !isPoint && batch.vertexCount == 3u &&
            ctx.frame.fbmsk == 0u && ctx.frame.psm != GS_PSM_CT24 &&
            ctx.frame.psm != GS_PSM_Z32 && ctx.frame.psm != GS_PSM_Z24 &&
            ctx.frame.psm != GS_PSM_Z16 && ctx.frame.psm != GS_PSM_Z16S &&
            !st.prim.abe && (!ate || atst == 1u) && ztest == 1u)
        {
            const uint32_t candFbp = ctx.frame.fbp & 0x1FFu;
            const uint32_t candFbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
            const uint32_t candRtW = std::clamp<uint32_t>(candFbw * 64u, 64u, kMaxRenderTargetW);
            const int32_t candScX0 = std::max<int32_t>(0, ctx.scissor.x0);
            const int32_t candScY0 = std::max<int32_t>(0, ctx.scissor.y0);
            const int32_t candScX1 = std::min<int32_t>(static_cast<int32_t>(candRtW) - 1, ctx.scissor.x1);
            const int32_t candScY1 = std::min<int32_t>(static_cast<int32_t>(kMaxRenderTargetH) - 1, ctx.scissor.y1);
            if (candScX0 == 0 && candScY0 == 0 && candScX1 >= static_cast<int32_t>(candRtW) - 1 && candScY1 >= 31)
            {
                ColorTarget *candCt = findColorTargetUnlocked(candFbp, candFbw, ctx.frame.psm);
                const bool candHasPriorPending = (candCt != nullptr && candCt->pendingBatchGen == pendingBatchGen);
                if (!candHasPriorPending)
                {
                    const uint32_t candPages = computeTargetPageCount(candFbw, static_cast<uint32_t>(candScY1 + 1), ctx.frame.psm);
                    const bool worthDefer = !candCt || candCt->needsVramUpload ||
                                            (hasDirtyCt && pageSpanHitsBits(dirtyCtPages, candFbp, candFbp + candPages));
                    float qx0 = 0.0f, qy0 = 0.0f, qx1 = 0.0f, qy1 = 0.0f;
                    uint32_t mask1 = 0u;
                    if (worthDefer &&
                        extractAxisAlignedRightTriCornerMask(batch.vertices.data(), ofx, ofy, qx0, qy0, qx1, qy1, mask1) &&
                        qx0 <= 0.0f && qy0 <= 0.0f &&
                        qx1 >= static_cast<float>(candRtW) - 0.5f &&
                        qy1 >= static_cast<float>(candScY1 + 1) - 0.5f)
                    {
                        hasDeferredHalfQuad = true;
                        deferredHalfQuad = batch;
                        deferredQuadX0 = qx0;
                        deferredQuadY0 = qy0;
                        deferredQuadX1 = qx1;
                        deferredQuadY1 = qy1;
                        deferredQuadCornerMask = mask1;
                        return;
                    }
                }
            }
        }

        auto toVkVert = [&](const GSVertex &src, const GSVertex &colorSrc, const GSVertex &zFogSrc) -> VkGsVertex
        {
            VkGsVertex out;
            out.x = src.x - ofx;
            out.y = src.y - ofy;
            const double zVal = static_cast<double>(static_cast<uint32_t>(std::max(0.0, zFogSrc.z)) & zMask);
            out.z = static_cast<float>(std::clamp(zVal * invZMax, 0.0, 1.0));
            out.rgba = packVertexRgba(colorSrc.r, colorSrc.g, colorSrc.b, colorSrc.a);
            if (st.prim.tme)
            {
                if (st.prim.fst)
                {
                    out.s = static_cast<float>(src.u) * (1.0f / 16.0f);
                    out.t = static_cast<float>(src.v) * (1.0f / 16.0f);
                    out.q = 1.0f;
                }
                else
                {
                    out.s = src.s;
                    out.t = src.t;
                    out.q = src.q;
                }
            }
            else
            {
                out.s = 0.0f;
                out.t = 0.0f;
                out.q = 1.0f;
            }
            out.fog = static_cast<float>(zFogSrc.fog) * (1.0f / 255.0f);
            return out;
        };

        if (isSprite && batch.vertexCount >= 2u)
        {
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            float x0f = v0.x - ofx;
            float y0f = v0.y - ofy;
            float x1f = v1.x - ofx;
            float y1f = v1.y - ofy;
            const double zVal = static_cast<double>(static_cast<uint32_t>(std::max(0.0, v1.z)) & zMask);
            const float zf = static_cast<float>(std::clamp(zVal * invZMax, 0.0, 1.0));
            const uint32_t rgba = packVertexRgba(v1.r, v1.g, v1.b, v1.a);
            const float fogf = static_cast<float>(v1.fog) * (1.0f / 255.0f);
            float s0 = 0.0f, t0 = 0.0f;
            float s1 = 0.0f, t1 = 0.0f;
            if (st.prim.tme)
            {
                if (st.prim.fst)
                {
                    s0 = static_cast<float>(v0.u) * (1.0f / 16.0f);
                    t0 = static_cast<float>(v0.v) * (1.0f / 16.0f);
                    s1 = static_cast<float>(v1.u) * (1.0f / 16.0f);
                    t1 = static_cast<float>(v1.v) * (1.0f / 16.0f);
                }
                else
                {
                    const float q0 = (std::fabs(v0.q) > 1.0e-20f) ? v0.q : 1.0f;
                    const float q1 = (std::fabs(v1.q) > 1.0e-20f) ? v1.q : 1.0f;
                    s0 = v0.s / q0;
                    t0 = v0.t / q0;
                    s1 = v1.s / q1;
                    t1 = v1.t / q1;
                }
            }
            if (x0f > x1f)
            {
                std::swap(x0f, x1f);
                std::swap(s0, s1);
            }
            if (y0f > y1f)
            {
                std::swap(y0f, y1f);
                std::swap(t0, t1);
            }
            snapSubpixelSpriteBounds(x0f, x1f);
            snapSubpixelSpriteBounds(y0f, y1f);
            if (st.prim.tme && st.prim.fst)
            {
                if (!st.linearFilter)
                {
                    adjustNearestFstSpriteAxis(x0f, x1f, s0, s1);
                    adjustNearestFstSpriteAxis(y0f, y1f, t0, t1);
                }
                else
                {
                    adjustLinearFstSpriteAxis(x0f, x1f, s0, s1, static_cast<float>(std::max<uint32_t>(scaleX, 1u)));
                    adjustLinearFstSpriteAxis(y0f, y1f, t0, t1, static_cast<float>(std::max<uint32_t>(scale, 1u)));
                }
            }

            verts[0] = {x0f, y0f, zf, rgba, s0, t0, 1.0f, fogf};
            verts[1] = {x1f, y0f, zf, rgba, s1, t0, 1.0f, fogf};
            verts[2] = {x1f, y1f, zf, rgba, s1, t1, 1.0f, fogf};
            verts[3] = verts[0];
            verts[4] = verts[2];
            verts[5] = {x0f, y1f, zf, rgba, s0, t1, 1.0f, fogf};
            vCount = 6u;
        }
        else if (isPoint && batch.vertexCount >= 1u)
        {
            const GSVertex &v0 = batch.vertices[0];
            GSVertex p0 = v0;
            GSVertex p1 = v0;
            p1.x += 1.0f;
            p1.y += 1.0f;
            p1.u += 16u;
            p1.v += 16u;
            GSVertex tr = p0;
            tr.x = p1.x;
            tr.u = p1.u;
            GSVertex bl = p0;
            bl.y = p1.y;
            bl.v = p1.v;
            verts[0] = toVkVert(p0, v0, v0);
            verts[1] = toVkVert(tr, v0, v0);
            verts[2] = toVkVert(p1, v0, v0);
            verts[3] = verts[0];
            verts[4] = verts[2];
            verts[5] = toVkVert(bl, v0, v0);
            vCount = 6u;
        }
        else if (isLine && batch.vertexCount >= 2u)
        {
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const GSVertex &c0 = iip ? v0 : v1;
            const float dx = (v1.x - v0.x);
            const float dy = (v1.y - v0.y);
            const float len = std::hypot(dx, dy);
            const float nx = (len > 0.001f) ? (-dy / len) * 0.5f : 0.0f;
            const float ny = (len > 0.001f) ? (dx / len) * 0.5f : 0.5f;
            VkGsVertex a0 = toVkVert(v0, c0, v0);
            VkGsVertex a1 = a0;
            a0.x -= nx; a0.y -= ny;
            a1.x += nx; a1.y += ny;
            VkGsVertex b0 = toVkVert(v1, v1, v1);
            VkGsVertex b1 = b0;
            b0.x -= nx; b0.y -= ny;
            b1.x += nx; b1.y += ny;
            verts[0] = a0; verts[1] = b0; verts[2] = b1;
            verts[3] = a0; verts[4] = b1; verts[5] = a1;
            vCount = 6u;
        }
        else if (batch.vertexCount >= 3u)
        {
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const GSVertex &v2 = batch.vertices[2];
            verts[0] = toVkVert(v0, iip ? v0 : v2, v0);
            verts[1] = toVkVert(v1, iip ? v1 : v2, v1);
            verts[2] = toVkVert(v2, v2, v2);
            vCount = 3u;
            if (pairedTriBatch != nullptr && pairedTriBatch->vertexCount >= 3u)
            {
                const GSVertex &p0 = pairedTriBatch->vertices[0];
                const GSVertex &p1 = pairedTriBatch->vertices[1];
                const GSVertex &p2 = pairedTriBatch->vertices[2];
                verts[3] = toVkVert(p0, iip ? p0 : p2, p0);
                verts[4] = toVkVert(p1, iip ? p1 : p2, p1);
                verts[5] = toVkVert(p2, p2, p2);
                vCount = 6u;
            }
        }
        else
        {
            return;
        }

        const uint32_t rtW = std::clamp<uint32_t>(std::max<uint32_t>(ctx.frame.fbw, 1u) * 64u, 64u, kMaxRenderTargetW);
        const uint32_t rtH = kMaxRenderTargetH;
        const int32_t scX0 = std::max<int32_t>(0, ctx.scissor.x0);
        const int32_t scY0 = std::max<int32_t>(0, ctx.scissor.y0);
        const int32_t scX1 = std::min<int32_t>(static_cast<int32_t>(rtW) - 1, ctx.scissor.x1);
        const int32_t scY1 = std::min<int32_t>(static_cast<int32_t>(rtH) - 1, ctx.scissor.y1);
        if (scX1 < scX0 || scY1 < scY0)
            return;

        const uint32_t batchFbp = ctx.frame.fbp & 0x1FFu;
        auto isDepthPsm = [](uint8_t psm) -> bool {
            return psm == GS_PSM_Z32 || psm == GS_PSM_Z24 || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S;
        };
        if (isDepthPsm(ctx.frame.psm))
        {
            recordPendingDrawsUnlocked();
            DepthTarget *dstDt = getOrCreateDepthTargetUnlocked(batchFbp, rtW, rtH);
            const bool canBlitDepth = (activeMsaaSamples > 1u) || supportsDepthBlit;
            if (dstDt && canBlitDepth && isSprite && batch.vertexCount >= 2u &&
                st.prim.tme && isDepthPsm(ctx.tex0.psm) && (ctx.tex0.tbp0 & 31u) == 0u)
            {
                const uint32_t srcZbp = (ctx.tex0.tbp0 >> 5u) & 0x1FFu;
                auto srcIt = depthTargets.find(srcZbp);
                if (srcIt != depthTargets.end() && &srcIt->second != dstDt && beginCommandBufferUnlocked())
                {
                    DepthTarget &srcDt = srcIt->second;
                    ensureDepthTargetInitializedUnlocked(srcDt);
                    const int tw = std::max<int>(1, st.textureWidth);
                    const int th = std::max<int>(1, st.textureHeight);
                    const float sx0f = st.prim.fst ? verts[0].s : (verts[0].s * static_cast<float>(tw));
                    const float sy0f = st.prim.fst ? verts[0].t : (verts[0].t * static_cast<float>(th));
                    const float sx1f = st.prim.fst ? verts[2].s : (verts[2].s * static_cast<float>(tw));
                    const float sy1f = st.prim.fst ? verts[2].t : (verts[2].t * static_cast<float>(th));
                    const int32_t sx0 = std::clamp<int32_t>(static_cast<int32_t>(sx0f * scaleX), 0, static_cast<int32_t>(srcDt.depth.width) - 1);
                    const int32_t sy0 = std::clamp<int32_t>(static_cast<int32_t>(sy0f * scale), 0, static_cast<int32_t>(srcDt.depth.height) - 1);
                    const int32_t sx1 = std::clamp<int32_t>(static_cast<int32_t>(sx1f * scaleX), sx0 + 1, static_cast<int32_t>(srcDt.depth.width));
                    const int32_t sy1 = std::clamp<int32_t>(static_cast<int32_t>(sy1f * scale), sy0 + 1, static_cast<int32_t>(srcDt.depth.height));
                    const int32_t dx0 = std::clamp<int32_t>(static_cast<int32_t>(verts[0].x * scaleX), 0, static_cast<int32_t>(dstDt->depth.width) - 1);
                    const int32_t dy0 = std::clamp<int32_t>(static_cast<int32_t>(verts[0].y * scale), 0, static_cast<int32_t>(dstDt->depth.height) - 1);
                    const int32_t dx1 = std::clamp<int32_t>(static_cast<int32_t>(verts[2].x * scaleX), dx0 + 1, static_cast<int32_t>(dstDt->depth.width));
                    const int32_t dy1 = std::clamp<int32_t>(static_cast<int32_t>(verts[2].y * scale), dy0 + 1, static_cast<int32_t>(dstDt->depth.height));

                    if (flowGuideEnabledFlag)
                        snapshotDepthOwnerBeforeOverwriteUnlocked(*dstDt, UINT64_MAX, true);

                    if (activeMsaaSamples > 1u)
                    {
                        blitMsaaDepthUnlocked(srcDt, *dstDt, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1);
                    }
                    else
                    {
                        if (!dstDt->initializedOnGpu)
                            ensureDepthTargetInitializedUnlocked(*dstDt);
                        transitionImageUnlocked(srcDt.depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
                        transitionImageUnlocked(dstDt->depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
                        VkImageBlit blit{};
                        blit.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
                        blit.srcOffsets[0] = {sx0, sy0, 0};
                        blit.srcOffsets[1] = {sx1, sy1, 1};
                        blit.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
                        blit.dstOffsets[0] = {dx0, dy0, 0};
                        blit.dstOffsets[1] = {dx1, dy1, 1};
                        vkCmdBlitImage(slots[curSlot].cmd, srcDt.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       dstDt->depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit, VK_FILTER_NEAREST);
                        dstDt->initializedOnGpu = true;
                    }
                }
            }
            return;
        }

        if (!pendingDraws.empty())
        {
            const uint32_t effFbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
            if (ColorTarget *existCt = findColorTargetUnlocked(batchFbp, effFbw, ctx.frame.psm))
            {
                if (rtW > existCt->allocW || rtH > existCt->allocH)
                    recordPendingDrawsUnlocked();
            }
        }

        float primMinX = verts[0].x, primMaxX = verts[0].x;
        float primMinY = verts[0].y, primMaxY = verts[0].y;
        for (uint32_t vi = 1u; vi < vCount; ++vi)
        {
            primMinX = std::min(primMinX, verts[vi].x);
            primMaxX = std::max(primMaxX, verts[vi].x);
            primMinY = std::min(primMinY, verts[vi].y);
            primMaxY = std::max(primMaxY, verts[vi].y);
        }
        if (primMaxX <= static_cast<float>(scX0) || primMinX >= static_cast<float>(scX1 + 1) ||
            primMaxY <= static_cast<float>(scY0) || primMinY >= static_cast<float>(scY1 + 1))
        {
            return;
        }
        const int32_t drawX0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(primMinX)), scX0, scX1);
        const int32_t drawY0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(primMinY)), scY0, scY1);
        const int32_t drawX1 = std::clamp<int32_t>(std::max<int32_t>(drawX0, static_cast<int32_t>(std::ceil(primMaxX)) - 1), scX0, scX1);
        const int32_t drawY1 = std::clamp<int32_t>(std::max<int32_t>(drawY0, static_cast<int32_t>(std::ceil(primMaxY)) - 1), scY0, scY1);

        DrawCmdItem base{};
        base.fbpPages = ctx.frame.fbp & 0x1FFu;
        base.fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        base.fpsm = ctx.frame.psm;
        base.zbpPages = ctx.zbuf.zbp & 0x1FFu;
        base.rtLogicalW = rtW;
        base.rtLogicalH = rtH;
        base.scX = scX0;
        base.scY = scY0;
        base.scW = static_cast<uint32_t>(scX1 - scX0 + 1);
        base.scH = static_cast<uint32_t>(scY1 - scY0 + 1);
        base.drawMaxY = static_cast<uint32_t>(drawY1 + 1);

        // Setup push constants + texture
        const uint64_t clampReg = ctx.clamp;
        uint32_t effWrapU = static_cast<uint32_t>(clampReg & 3u);
        uint32_t effWrapV = static_cast<uint32_t>((clampReg >> 2u) & 3u);
        uint32_t effMinU = static_cast<uint32_t>((clampReg >> 4u) & 0x3FFu);
        uint32_t effMaxU = static_cast<uint32_t>((clampReg >> 14u) & 0x3FFu);
        uint32_t effMinV = static_cast<uint32_t>((clampReg >> 24u) & 0x3FFu);
        uint32_t effMaxV = static_cast<uint32_t>((clampReg >> 34u) & 0x3FFu);
        bool clampTargetEdgeU = false;
        bool clampTargetEdgeV = false;

        int texW = std::max<int>(1, st.textureWidth);
        int texH = std::max<int>(1, st.textureHeight);
        uint32_t texFlagsW = static_cast<uint32_t>(texW);
        uint32_t texFlagsH = static_cast<uint32_t>(texH);
        bool texSpValid = false;
        uint32_t texSpStartPage = 0u;
        uint32_t texSpEndPage = 0u;
        bool texSrcPagesValid = false;
        uint32_t texSrcStartPage = 0u;
        uint32_t texSrcEndPage = 0u;
        uint32_t sampX = 0u;
        uint32_t sampY = 0u;
        uint32_t sampW = static_cast<uint32_t>(texW);
        uint32_t sampH = static_cast<uint32_t>(texH);
        uint8_t minTexAlpha = 0u;
        uint8_t maxTexAlpha = 255u;
        if (st.prim.tme)
        {
            base.hasTex = true;
            // Only compute tight per-primitive UV sub-rect clipping and check render-target aliasing
            // when the texture's full VRAM page span actually intersects a dirty GPU target or an
            // active CT32/CT24 render target (gpuSeq >= cpuSeq). Stale/overwritten ColorTargets in
            // ctRangePages (and indexed T8/T4 textures disjoint from gpuOwnedPageBits) keep full
            // [0..texW, 0..texH], eliminating per-triangle lastFast UV-bound misses.
            const CpuWriteSpan fullTexSp = computeCpuWriteSpan(
                ctx.tex0.tbp0, std::max<uint32_t>(ctx.tex0.tbw, 1u),
                static_cast<uint32_t>(texW), static_cast<uint32_t>(texH),
                ctx.tex0.psm, 0u, 0u);
            const bool isColorTexFmt = (ctx.tex0.psm == GS_PSM_CT32 || ctx.tex0.psm == GS_PSM_CT24);
            bool fullTexNeedsUvClip =
                !fullTexSp.valid ||
                (hasDirtyCt && pageSpanHitsBits(gpuOwnedPageBits, fullTexSp.startPage, fullTexSp.endPage));
            if (!fullTexNeedsUvClip && isColorTexFmt &&
                pageSpanHitsBits(ctRangePages, fullTexSp.startPage, fullTexSp.endPage))
            {
                for (const auto &kv : colorTargets)
                {
                    const ColorTarget &tct = kv.second;
                    if (tct.gpuSeq > 0u && tct.gpuSeq >= tct.cpuSeq &&
                        (tct.psm == GS_PSM_CT32 || tct.psm == GS_PSM_CT24) &&
                        pageSpansOverlap(fullTexSp.startPage, fullTexSp.endPage, tct.fbpPages, tct.fbpPages + tct.pageCount))
                    {
                        fullTexNeedsUvClip = true;
                        break;
                    }
                }
            }
            if (fullTexNeedsUvClip)
            {
                bool uvFinite = true;
                float uvMinU = 0.0f, uvMaxU = 0.0f, uvMinV = 0.0f, uvMaxV = 0.0f;
                for (uint32_t vi = 0u; vi < vCount; ++vi)
                {
                    float u = 0.0f, v = 0.0f;
                    if (st.prim.fst)
                    {
                        u = verts[vi].s;
                        v = verts[vi].t;
                    }
                    else
                    {
                        if (verts[vi].q <= 1.0e-6f)
                        {
                            uvFinite = false;
                            break;
                        }
                        u = (verts[vi].s / verts[vi].q) * static_cast<float>(texW);
                        v = (verts[vi].t / verts[vi].q) * static_cast<float>(texH);
                    }
                    if (!std::isfinite(u) || !std::isfinite(v))
                    {
                        uvFinite = false;
                        break;
                    }
                    if (vi == 0u)
                    {
                        uvMinU = uvMaxU = u;
                        uvMinV = uvMaxV = v;
                    }
                    else
                    {
                        uvMinU = std::min(uvMinU, u);
                        uvMaxU = std::max(uvMaxU, u);
                        uvMinV = std::min(uvMinV, v);
                        uvMaxV = std::max(uvMaxV, v);
                    }
                }
                if (uvFinite)
                {
                    const float pad = st.linearFilter ? 0.5f : 0.0f;
                    const float uLo = uvMinU - pad;
                    const float uHi = uvMaxU + pad;
                    const float vLo = uvMinV - pad;
                    const float vHi = uvMaxV + pad;
                    const bool uBounded = (effWrapU == 1u) ||
                                          (effWrapU == 2u && effMinU <= effMaxU) ||
                                          (effWrapU == 0u && uLo >= 0.0f && uHi <= static_cast<float>(texW));
                    const bool vBounded = (effWrapV == 1u) ||
                                          (effWrapV == 2u && effMinV <= effMaxV) ||
                                          (effWrapV == 0u && vLo >= 0.0f && vHi <= static_cast<float>(texH));
                    if (uBounded)
                    {
                        int32_t ix0 = static_cast<int32_t>(std::floor(uLo));
                        int32_t ix1 = st.linearFilter ? (static_cast<int32_t>(std::floor(uHi)) + 1) : static_cast<int32_t>(std::ceil(uHi));
                        if (effWrapU == 2u)
                        {
                            const int32_t minBound = std::clamp<int32_t>(static_cast<int32_t>(effMinU), 0, texW - 1);
                            const int32_t maxBound = std::clamp<int32_t>(static_cast<int32_t>(effMaxU), minBound, texW - 1);
                            ix0 = std::clamp<int32_t>(ix0, minBound, maxBound);
                            ix1 = std::clamp<int32_t>(ix1, ix0 + 1, maxBound + 1);
                        }
                        else
                        {
                            ix0 = std::clamp<int32_t>(ix0, 0, texW - 1);
                            ix1 = std::clamp<int32_t>(ix1, ix0 + 1, texW);
                        }
                        sampX = static_cast<uint32_t>(ix0);
                        sampW = static_cast<uint32_t>(ix1 - ix0);
                    }
                    if (vBounded)
                    {
                        int32_t iy0 = static_cast<int32_t>(std::floor(vLo));
                        int32_t iy1 = st.linearFilter ? (static_cast<int32_t>(std::floor(vHi)) + 1) : static_cast<int32_t>(std::ceil(vHi));
                        if (effWrapV == 2u)
                        {
                            const int32_t minBound = std::clamp<int32_t>(static_cast<int32_t>(effMinV), 0, texH - 1);
                            const int32_t maxBound = std::clamp<int32_t>(static_cast<int32_t>(effMaxV), minBound, texH - 1);
                            iy0 = std::clamp<int32_t>(iy0, minBound, maxBound);
                            iy1 = std::clamp<int32_t>(iy1, iy0 + 1, maxBound + 1);
                        }
                        else
                        {
                            iy0 = std::clamp<int32_t>(iy0, 0, texH - 1);
                            iy1 = std::clamp<int32_t>(iy1, iy0 + 1, texH);
                        }
                        sampY = static_cast<uint32_t>(iy0);
                        sampH = static_cast<uint32_t>(iy1 - iy0);
                    }
                }
            }
            ColorTarget *srcCt = fullTexNeedsUvClip
                ? findActiveRenderTargetForTexUnlocked(ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, texW, texH,
                                                       sampX, sampY, static_cast<int>(sampW), static_cast<int>(sampH))
                : nullptr;
            if (srcCt != nullptr)
            {
                base.texFromTarget = true;
                base.texSrcFbpPages = srcCt->fbpPages;
                base.texSrcFbw = srcCt->fbw;
                base.texSrcPsm = srcCt->psm;
                texSrcPagesValid = true;
                texSrcStartPage = srcCt->fbpPages;
                texSrcEndPage = srcCt->fbpPages + srcCt->pageCount;
                minTexAlpha = (ctx.tex0.psm == GS_PSM_CT24) ? st.texa.ta0 : 0u;
                maxTexAlpha = (ctx.tex0.psm == GS_PSM_CT24) ? st.texa.ta0 : (srcCt->needsVramUpload ? 255u : srcCt->maxAlpha);
                base.texW = texW;
                base.texH = texH;
                texFlagsW = srcCt->allocW;
                texFlagsH = srcCt->allocH;
                base.pc.uvScaleX = st.prim.fst ? (1.0f / static_cast<float>(srcCt->allocW))
                                               : (static_cast<float>(texW) / static_cast<float>(srcCt->allocW));
                base.pc.uvScaleY = st.prim.fst ? (1.0f / static_cast<float>(srcCt->allocH))
                                               : (static_cast<float>(texH) / static_cast<float>(srcCt->allocH));
                if (static_cast<uint32_t>(texW) < srcCt->allocW)
                {
                    if (effWrapU == 0u)
                    {
                        effWrapU = 3u;
                        effMinU = static_cast<uint32_t>(texW - 1) & 0x3FFu;
                        effMaxU = 0u;
                        clampTargetEdgeU = st.linearFilter;
                    }
                    else if (effWrapU == 1u)
                    {
                        effWrapU = 2u;
                        effMinU = 0u;
                        effMaxU = static_cast<uint32_t>(texW - 1) & 0x3FFu;
                    }
                }
                if (static_cast<uint32_t>(texH) < srcCt->allocH)
                {
                    if (effWrapV == 0u)
                    {
                        effWrapV = 3u;
                        effMinV = static_cast<uint32_t>(texH - 1) & 0x3FFu;
                        effMaxV = 0u;
                        clampTargetEdgeV = st.linearFilter;
                    }
                    else if (effWrapV == 1u)
                    {
                        effWrapV = 2u;
                        effMinV = 0u;
                        effMaxV = static_cast<uint32_t>(texH - 1) & 0x3FFu;
                    }
                }
            }
            else
            {
                const uint32_t lvtIdx = ((ctx.tex0.tbp0 * 2654435761u) ^
                                         (ctx.tex0.cbp * 40503u) ^
                                         (static_cast<uint32_t>(ctx.tex0.csa) * 2246822519u) ^
                                         (static_cast<uint32_t>(ctx.tex0.psm) * 3266489917u) ^
                                         (static_cast<uint32_t>(texW) << 11u) ^
                                         (static_cast<uint32_t>(texH) << 17u)) & 511u;
                LastVramTexCache &lvt = lastVramTexTable[lvtIdx];
                const bool lvtSameRect = lvt.valid &&
                    lvt.texW == texW && lvt.texH == texH &&
                    lvt.tbp0 == ctx.tex0.tbp0 && lvt.tbw == ctx.tex0.tbw &&
                    lvt.tpsm == ctx.tex0.psm;
                const bool lvtCoversSamp = !hasDirtyCt ||
                    (sampX >= lvt.sampX && sampY >= lvt.sampY &&
                     (sampX + sampW) <= (lvt.sampX + lvt.sampW) &&
                     (sampY + sampH) <= (lvt.sampY + lvt.sampH));
                const bool lvtSameClut = lvtSameRect &&
                    lvt.cbp == ctx.tex0.cbp &&
                    lvt.cpsm == ctx.tex0.cpsm && lvt.csm == ctx.tex0.csm &&
                    lvt.csa == ctx.tex0.csa &&
                    lvt.cbw == st.texclut.cbw && lvt.cou == st.texclut.cou &&
                    lvt.cov == st.texclut.cov;
                bool overlapsDirtyGpu = false;
                bool builtTmpColWords = false;
                bool tmpColWordsFailed = false;
                bool builtTmpClutColWords = false;
                bool tmpClutColWordsFailed = false;
                std::vector<ColWordMask> tmpClutColWords;
                if (vram && lvtSameClut && lvtCoversSamp &&
                    lvt.mutationSeq == vramMutationSeq &&
                    lvt.cld == ctx.tex0.cld &&
                    lvt.ta0 == st.texa.ta0 && lvt.ta1 == st.texa.ta1 &&
                    lvt.aem == st.texa.aem)
                {
                    if (hasDirtyCt && lvt.spValid && pageSpanHitsBits(gpuOwnedPageBits, lvt.spStartPage, lvt.spEndPage))
                    {
                        if (!lvt.colWordsValid)
                        {
                            lvt.colWordsFailed = !buildColWordsForRectUnlocked(
                                ctx.tex0.tbp0, std::max<uint32_t>(ctx.tex0.tbw, 1u), ctx.tex0.psm,
                                lvt.sampX, lvt.sampY, lvt.sampW, lvt.sampH, lvt.colWords);
                            lvt.colWordsValid = true;
                        }
                        overlapsDirtyGpu = lvt.colWordsFailed || colWordsHitGpuOwnedUnlocked(lvt.colWords);
                    }
                    if (!overlapsDirtyGpu && hasDirtyCt && lvt.clutSpValid &&
                        pageSpanHitsBits(gpuOwnedPageBits, lvt.clutSpStartPage, lvt.clutSpEndPage))
                    {
                        if (!lvt.clutColWordsValid)
                        {
                            CpuWriteSpan csp{};
                            if (computeClutSpanIfIndexed(ctx.tex0, st.texclut, csp))
                            {
                                lvt.clutColWordsFailed = !buildColWordsForRectUnlocked(
                                    csp.startBlock, csp.bw, csp.psm, csp.dsax, csp.dsay, csp.width, csp.height, lvt.clutColWords);
                            }
                            else
                            {
                                lvt.clutColWords.clear();
                                lvt.clutColWordsFailed = false;
                            }
                            lvt.clutColWordsValid = true;
                        }
                        overlapsDirtyGpu = lvt.clutColWordsFailed || colWordsHitGpuOwnedUnlocked(lvt.clutColWords);
                    }
                    bool hitLastVram = false;
                    if (!overlapsDirtyGpu)
                    {
                        texW = lvt.decW;
                        texH = lvt.decH;
                        texFlagsW = static_cast<uint32_t>(texW);
                        texFlagsH = static_cast<uint32_t>(texH);
                        texSpValid = lvt.spValid;
                        texSpStartPage = lvt.spStartPage;
                        texSpEndPage = lvt.spEndPage;
                        minTexAlpha = lvt.minAlpha;
                        maxTexAlpha = lvt.maxAlpha;
                        base.texDecodeSeq = lvt.decodeSeq;
                        base.texHash64 = lvt.hash64;
                        base.texContentHashLo = lvt.contentHashLo;
                        base.texContentHashHi = lvt.contentHashHi;
                        base.texPackGen = lvt.packGen;
                        base.hasTexContentHash = lvt.hasContentHash;
                        base.texW = texW;
                        base.texH = texH;
                        const bool wantMipsHere = mipmapsEnabledFlag && supportsLinearBlit &&
                                                  !isSprite && !isPoint && !isLine &&
                                                  !st.prim.fst && st.linearFilter &&
                                                  effWrapU < 2u && effWrapV < 2u &&
                                                  texW >= 16 && texH >= 16;
                        if (lvt.hasContentHash && lvt.packGen == texPackGen && lvt.texCacheIdx < texCache.size())
                        {
                            TexCacheSlot &ts = texCache[lvt.texCacheIdx];
                            if (ts.valid &&
                                ts.contentHashLo == lvt.contentHashLo &&
                                ts.contentHashHi == lvt.contentHashHi &&
                                ts.packGen == texPackGen &&
                                ts.width == static_cast<uint32_t>(texW) &&
                                ts.height == static_cast<uint32_t>(texH) &&
                                (!wantMipsHere || ts.img.mipLevels > 1u || (ts.img.width < 2u && ts.img.height < 2u)))
                            {
                                ts.lastUse = ++texUseClock;
                                ts.lastBatchSeq = batchSeq;
                                if (ts.lastPendingBatchGen != pendingBatchGen)
                                {
                                    ts.lastPendingBatchGen = pendingBatchGen;
                                    ++pendingCachedTexTouches;
                                }
                                hitLastVram = true;
                            }
                        }
                        if (!hitLastVram && lvt.hasContentHash && lvt.packGen == texPackGen &&
                            lvt.pendingBatchGen == pendingBatchGen &&
                            lvt.pendingTexIdx < pendingTexSpans.size())
                        {
                            base.pendingTexIdx = lvt.pendingTexIdx;
                            hitLastVram = true;
                        }
                        if (!hitLastVram && lvt.hasContentHash && lvt.packGen == texPackGen)
                        {
                            const uint64_t tk = makeTexContentMapKey(
                                lvt.contentHashLo, lvt.contentHashHi,
                                static_cast<uint32_t>(texW), static_cast<uint32_t>(texH),
                                texPackGen);
                            auto cit = texCacheMap.find(tk);
                            if (cit != texCacheMap.end())
                            {
                                TexCacheSlot &ts = texCache[cit->second];
                                if (ts.valid &&
                                    ts.contentHashLo == lvt.contentHashLo &&
                                    ts.contentHashHi == lvt.contentHashHi &&
                                    ts.packGen == texPackGen &&
                                    ts.width == static_cast<uint32_t>(texW) &&
                                    ts.height == static_cast<uint32_t>(texH) &&
                                    (!wantMipsHere || ts.img.mipLevels > 1u || (ts.img.width < 2u && ts.img.height < 2u)))
                                {
                                    lvt.texCacheIdx = cit->second;
                                    ts.lastUse = ++texUseClock;
                                    ts.lastBatchSeq = batchSeq;
                                    if (ts.lastPendingBatchGen != pendingBatchGen)
                                    {
                                        ts.lastPendingBatchGen = pendingBatchGen;
                                        ++pendingCachedTexTouches;
                                    }
                                    hitLastVram = true;
                                }
                            }
                        }
                    }
                    if (!hitLastVram)
                        goto slow_tex_decode;
                }
                else
                {
                slow_tex_decode:
                    CpuWriteSpan texSp{};
                    CpuWriteSpan clutSp{};
                    bool clutSpValid = false;
                    if (vram)
                    {
                        texSp = computeCpuWriteSpan(ctx.tex0.tbp0, std::max<uint32_t>(ctx.tex0.tbw, 1u),
                                                    sampW, sampH, ctx.tex0.psm, sampX, sampY);
                        texSpValid = texSp.valid;
                        texSpStartPage = texSp.startPage;
                        texSpEndPage = texSp.endPage;
                        clutSpValid = computeClutSpanIfIndexed(ctx.tex0, st.texclut, clutSp);
                        const bool isNonColorOrIndexed = (ctx.tex0.psm != GS_PSM_CT32 && ctx.tex0.psm != GS_PSM_CT24);

                        if (hasDirtyCt && texSp.valid && pageSpanHitsBits(gpuOwnedPageBits, texSp.startPage, texSp.endPage))
                        {
                            bool checkTargets = true;
                            if (lvtSameRect && lvtCoversSamp && lvt.colWordsValid)
                            {
                                checkTargets = lvt.colWordsFailed || colWordsHitGpuOwnedUnlocked(lvt.colWords);
                            }
                            else
                            {
                                const bool builtOk = buildColWordsForRectUnlocked(
                                    texSp.startBlock, texSp.bw, texSp.psm, texSp.dsax, texSp.dsay, texSp.width, texSp.height, tmpColWords);
                                builtTmpColWords = true;
                                tmpColWordsFailed = !builtOk;
                                checkTargets = tmpColWordsFailed || colWordsHitGpuOwnedUnlocked(tmpColWords);
                            }
                            if (checkTargets)
                            {
                                std::vector<ColorTarget *> syncTexTargets;
                                for (auto &kv : colorTargets)
                                {
                                    ColorTarget &tct = kv.second;
                                    if (tct.gpuSeq > tct.syncedGpuSeq &&
                                        pageSpansOverlap(texSp.startPage, texSp.endPage, tct.fbpPages, tct.fbpPages + tct.pageCount) &&
                                        rectHasGpuOwnedColumnUnlocked(tct, texSp.startBlock, texSp.bw, texSp.psm,
                                                                      texSp.dsax, texSp.dsay, texSp.width, texSp.height))
                                    {
                                        syncTexTargets.push_back(&tct);
                                    }
                                }
                                if (!syncTexTargets.empty())
                                {
                                    std::sort(syncTexTargets.begin(), syncTexTargets.end(), [](const ColorTarget *a, const ColorTarget *b) noexcept {
                                        return a->gpuSeq < b->gpuSeq;
                                    });
                                    recordPendingDrawsUnlocked();
                                    for (ColorTarget *t : syncTexTargets)
                                        readTargetRegionToVramUnlocked(*t, isNonColorOrIndexed);
                                }
                            }
                        }

                        if (hasDirtyCt && clutSpValid && pageSpanHitsBits(gpuOwnedPageBits, clutSp.startPage, clutSp.endPage))
                        {
                            bool checkClutTargets = true;
                            if (lvtSameClut && lvt.clutColWordsValid)
                            {
                                checkClutTargets = lvt.clutColWordsFailed || colWordsHitGpuOwnedUnlocked(lvt.clutColWords);
                            }
                            else
                            {
                                const bool builtOk = buildColWordsForRectUnlocked(
                                    clutSp.startBlock, clutSp.bw, clutSp.psm, clutSp.dsax, clutSp.dsay,
                                    clutSp.width, clutSp.height, tmpClutColWords);
                                builtTmpClutColWords = true;
                                tmpClutColWordsFailed = !builtOk;
                                checkClutTargets = tmpClutColWordsFailed || colWordsHitGpuOwnedUnlocked(tmpClutColWords);
                            }
                            if (checkClutTargets)
                            {
                                std::vector<ColorTarget *> syncClutTargets;
                                for (auto &kv : colorTargets)
                                {
                                    ColorTarget &tct = kv.second;
                                    if (tct.gpuSeq > tct.syncedGpuSeq &&
                                        pageSpansOverlap(clutSp.startPage, clutSp.endPage, tct.fbpPages, tct.fbpPages + tct.pageCount) &&
                                        rectHasGpuOwnedColumnUnlocked(tct, clutSp.startBlock, clutSp.bw, clutSp.psm,
                                                                      clutSp.dsax, clutSp.dsay, clutSp.width, clutSp.height))
                                    {
                                        syncClutTargets.push_back(&tct);
                                    }
                                }
                                if (!syncClutTargets.empty())
                                {
                                    std::sort(syncClutTargets.begin(), syncClutTargets.end(), [](const ColorTarget *a, const ColorTarget *b) noexcept {
                                        return a->gpuSeq < b->gpuSeq;
                                    });
                                    recordPendingDrawsUnlocked();
                                    for (ColorTarget *t : syncClutTargets)
                                        readTargetRegionToVramUnlocked(*t, true);
                                    if (ctx.tex0.cld != 0u && ctx.tex0.cld < 6u)
                                    {
                                        vramHost.LoadClut(ctx.tex0, st.texclut);
                                        ++vramMutationSeq;
                                    }
                                }
                            }
                        }
                    }
                    uint64_t decSeq = 0u, h64 = 0u;
                    int decW = texW, decH = texH;
                    const uint32_t *px = vramHost.resolveDecodedTextureRgba(st, decSeq, h64, decW, decH);
                    if (px && decW > 0 && decH > 0)
                    {
                        if (builtTmpColWords)
                        {
                            lvt.colWords.swap(tmpColWords);
                            lvt.colWordsFailed = tmpColWordsFailed;
                            lvt.colWordsValid = true;
                        }
                        else if (!lvtSameRect || !lvtCoversSamp)
                        {
                            lvt.colWordsValid = false;
                            lvt.colWordsFailed = false;
                        }
                        if (builtTmpClutColWords)
                        {
                            lvt.clutColWords.swap(tmpClutColWords);
                            lvt.clutColWordsFailed = tmpClutColWordsFailed;
                            lvt.clutColWordsValid = true;
                        }
                        else if (!lvtSameClut)
                        {
                            lvt.clutColWordsValid = false;
                            lvt.clutColWordsFailed = false;
                        }
                        lvt.valid = true;
                        lvt.mutationSeq = vramMutationSeq;
                        lvt.texW = texW;
                        lvt.texH = texH;
                        lvt.decW = decW;
                        lvt.decH = decH;
                        lvt.sampX = sampX;
                        lvt.sampY = sampY;
                        lvt.sampW = sampW;
                        lvt.sampH = sampH;
                        lvt.decodeSeq = decSeq;
                        lvt.hash64 = h64;
                        lvt.spValid = texSp.valid;
                        lvt.spStartPage = texSp.startPage;
                        lvt.spEndPage = texSp.endPage;
                        lvt.clutSpValid = clutSpValid;
                        lvt.clutSpStartPage = clutSp.startPage;
                        lvt.clutSpEndPage = clutSp.endPage;
                        lvt.tbp0 = ctx.tex0.tbp0;
                        lvt.tbw = ctx.tex0.tbw;
                        lvt.tpsm = ctx.tex0.psm;
                        lvt.cbp = ctx.tex0.cbp;
                        lvt.cpsm = ctx.tex0.cpsm;
                        lvt.csm = ctx.tex0.csm;
                        lvt.csa = ctx.tex0.csa;
                        lvt.cld = ctx.tex0.cld;
                        lvt.cbw = st.texclut.cbw;
                        lvt.cou = st.texclut.cou;
                        lvt.cov = st.texclut.cov;
                        lvt.ta0 = st.texa.ta0;
                        lvt.ta1 = st.texa.ta1;
                        lvt.aem = st.texa.aem;
                        lvt.texCacheIdx = SIZE_MAX;
                        lvt.pendingTexIdx = UINT32_MAX;
                        lvt.pendingBatchGen = 0u;

                        texW = decW;
                        texH = decH;
                        texFlagsW = static_cast<uint32_t>(decW);
                        texFlagsH = static_cast<uint32_t>(decH);
                        base.texDecodeSeq = decSeq;
                        base.texHash64 = h64;
                        base.texW = decW;
                        base.texH = decH;
                        const uint32_t uDecW = static_cast<uint32_t>(decW);
                        const uint32_t uDecH = static_cast<uint32_t>(decH);
                        const bool wantMipsSlow = mipmapsEnabledFlag && supportsLinearBlit &&
                                                  !isSprite && !isPoint && !isLine &&
                                                  !st.prim.fst && st.linearFilter &&
                                                  effWrapU < 2u && effWrapV < 2u &&
                                                  decW >= 16 && decH >= 16;

                        uint64_t contentHashLo = 0u;
                        uint64_t contentHashHi = 0u;
                        uint8_t scannedMinAlpha = 0u;
                        uint8_t scannedMaxAlpha = 255u;
                        bool haveContentHash = false;
                        size_t hitSlotIdx = SIZE_MAX;

                        // Level 1: O(1) lookup by unchanged (decSeq, h64) — zero pixel hashing
                        const size_t dsIdx = static_cast<size_t>(makeDecodeSeqKey(decSeq, h64)) & (kDecodeSeqCacheSize - 1u);
                        DecodeSeqCacheEntry &dsEntry = texDecodeSeqCache[dsIdx];
                        if (decSeq != 0u &&
                            dsEntry.decodeSeq == decSeq &&
                            dsEntry.regHash64 == h64 &&
                            dsEntry.width == uDecW &&
                            dsEntry.height == uDecH &&
                            dsEntry.packGen == texPackGen)
                        {
                            contentHashLo = dsEntry.contentHashLo;
                            contentHashHi = dsEntry.contentHashHi;
                            scannedMinAlpha = dsEntry.minAlpha;
                            scannedMaxAlpha = dsEntry.maxAlpha;
                            haveContentHash = true;

                            if (dsEntry.slotIdx < texCache.size())
                            {
                                TexCacheSlot &ts = texCache[dsEntry.slotIdx];
                                if (ts.valid &&
                                    ts.contentHashLo == contentHashLo &&
                                    ts.contentHashHi == contentHashHi &&
                                    ts.packGen == texPackGen &&
                                    ts.width == uDecW && ts.height == uDecH &&
                                    (!wantMipsSlow || ts.img.mipLevels > 1u || (ts.img.width < 2u && ts.img.height < 2u)))
                                {
                                    hitSlotIdx = dsEntry.slotIdx;
                                }
                            }
                        }

                        // Level 2: On new decodeSeq (e.g. VRAM re-stream), compute fast 128-bit content hash
                        // + min/maxAlpha in one pass and probe texCacheMap to reuse existing VkImage + mip chain
                        if (!haveContentHash)
                        {
                            const FastTexContentHash fh = computeFastTexContentHashAndMaxAlpha(uDecW, uDecH, px);
                            contentHashLo = fh.lo;
                            contentHashHi = fh.hi;
                            scannedMinAlpha = fh.minAlpha;
                            scannedMaxAlpha = fh.maxAlpha;
                            haveContentHash = true;
                        }

                        lvt.contentHashLo = contentHashLo;
                        lvt.contentHashHi = contentHashHi;
                        lvt.packGen = texPackGen;
                        lvt.hasContentHash = true;
                        base.texContentHashLo = contentHashLo;
                        base.texContentHashHi = contentHashHi;
                        base.texPackGen = texPackGen;
                        base.hasTexContentHash = true;

                        const uint64_t contentKey = makeTexContentMapKey(contentHashLo, contentHashHi, uDecW, uDecH, texPackGen);
                        if (hitSlotIdx == SIZE_MAX)
                        {
                            auto cit = texCacheMap.find(contentKey);
                            if (cit != texCacheMap.end())
                            {
                                TexCacheSlot &ts = texCache[cit->second];
                                if (ts.valid &&
                                    ts.contentHashLo == contentHashLo &&
                                    ts.contentHashHi == contentHashHi &&
                                    ts.packGen == texPackGen &&
                                    ts.width == uDecW && ts.height == uDecH &&
                                    (!wantMipsSlow || ts.img.mipLevels > 1u || (ts.img.width < 2u && ts.img.height < 2u)))
                                {
                                    hitSlotIdx = cit->second;
                                }
                            }
                        }

                        if (hitSlotIdx != SIZE_MAX)
                        {
                            TexCacheSlot &ts = texCache[hitSlotIdx];
                            ts.lastUse = ++texUseClock;
                            ts.lastBatchSeq = batchSeq;
                            if (ts.lastPendingBatchGen != pendingBatchGen)
                            {
                                ts.lastPendingBatchGen = pendingBatchGen;
                                ++pendingCachedTexTouches;
                            }
                            lvt.texCacheIdx = hitSlotIdx;
                            minTexAlpha = ts.minAlpha;
                            maxTexAlpha = ts.maxAlpha;
                            if (decSeq != 0u)
                            {
                                dsEntry.decodeSeq = decSeq;
                                dsEntry.regHash64 = h64;
                                dsEntry.contentHashLo = contentHashLo;
                                dsEntry.contentHashHi = contentHashHi;
                                dsEntry.packGen = texPackGen;
                                dsEntry.width = uDecW;
                                dsEntry.height = uDecH;
                                dsEntry.minAlpha = ts.minAlpha;
                                dsEntry.maxAlpha = ts.maxAlpha;
                                dsEntry.slotIdx = hitSlotIdx;
                            }
                        }
                        else
                        {
                            auto [itP, inserted] = pendingTexIndex.emplace(contentKey, static_cast<uint32_t>(pendingTexSpans.size()));
                            if (inserted)
                            {
                                const uint32_t pxCount = uDecW * uDecH;
                                const uint32_t pxOff = static_cast<uint32_t>(pendingTexArena.size());
                                pendingTexArena.insert(pendingTexArena.end(), px, px + pxCount);
                                pendingTexSpans.push_back({pxOff, pxCount, scannedMinAlpha, scannedMaxAlpha, contentHashLo, contentHashHi, uDecW, uDecH});
                                minTexAlpha = scannedMinAlpha;
                                maxTexAlpha = scannedMaxAlpha;
                            }
                            else
                            {
                                const PendingTexSpan &existing = pendingTexSpans[itP->second];
                                if (existing.contentHashLo == contentHashLo && existing.contentHashHi == contentHashHi &&
                                    existing.width == uDecW && existing.height == uDecH)
                                {
                                    minTexAlpha = existing.minAlpha;
                                    maxTexAlpha = existing.maxAlpha;
                                }
                                else
                                {
                                    const uint32_t pxCount = uDecW * uDecH;
                                    const uint32_t pxOff = static_cast<uint32_t>(pendingTexArena.size());
                                    const uint32_t newIdx = static_cast<uint32_t>(pendingTexSpans.size());
                                    pendingTexArena.insert(pendingTexArena.end(), px, px + pxCount);
                                    pendingTexSpans.push_back({pxOff, pxCount, scannedMinAlpha, scannedMaxAlpha, contentHashLo, contentHashHi, uDecW, uDecH});
                                    itP->second = newIdx;
                                    minTexAlpha = scannedMinAlpha;
                                    maxTexAlpha = scannedMaxAlpha;
                                }
                            }
                            base.pendingTexIdx = itP->second;
                            lvt.pendingTexIdx = itP->second;
                            lvt.pendingBatchGen = pendingBatchGen;
                        }
                        lvt.minAlpha = minTexAlpha;
                        lvt.maxAlpha = maxTexAlpha;
                        base.texPixels = px;
                    }
                    else
                    {
                        lvt.valid = false;
                        lvt.hasContentHash = false;
                        lvt.colWordsValid = false;
                        lvt.colWordsFailed = false;
                        lvt.clutColWordsValid = false;
                        lvt.clutColWordsFailed = false;
                        base.hasTex = false;
                    }
                }
                base.pc.uvScaleX = st.prim.fst ? (1.0f / static_cast<float>(texW)) : 1.0f;
                base.pc.uvScaleY = st.prim.fst ? (1.0f / static_cast<float>(texH)) : 1.0f;
            }
        }

        const uint8_t fixByte = static_cast<uint8_t>((ctx.alpha >> 32u) & 0xFFu);
        base.pc.fogR = static_cast<float>(st.fogR) * (1.0f / 255.0f);
        base.pc.fogG = static_cast<float>(st.fogG) * (1.0f / 255.0f);
        base.pc.fogB = static_cast<float>(st.fogB) * (1.0f / 255.0f);
        base.pc.fixAlphaNorm = static_cast<float>(fixByte) * (1.0f / 128.0f);

        const bool allowMipmaps = mipmapsEnabledFlag && supportsLinearBlit &&
                                  base.hasTex && !base.texFromTarget &&
                                  !isSprite && !isPoint && !isLine &&
                                  !st.prim.fst && st.linearFilter &&
                                  effWrapU < 2u && effWrapV < 2u &&
                                  base.texW >= 16 && base.texH >= 16;
        const bool useAniso = hasAnisotropy && activeAnisoLevel >= 2u &&
                              !st.prim.fst && st.linearFilter && !base.texFromTarget;
        const uint32_t anisoTier = (activeAnisoLevel >= 16u) ? 3u
                                 : (activeAnisoLevel >= 8u)  ? 2u
                                 : (activeAnisoLevel >= 4u)  ? 1u
                                                             : 0u;
        base.samplerIdx = static_cast<uint8_t>(
            (useAniso ? ((anisoTier << 5u) | 8u) : 0u) |
            (allowMipmaps ? 16u : 0u) |
            (st.linearFilter ? 4u : 0u) |
            ((effWrapU == 0u) ? 2u : 0u) |
            ((effWrapV == 0u) ? 1u : 0u));

        const uint32_t texSampleScaleY = base.texFromTarget ? scale : 1u;
        const uint32_t texSampleScaleX = base.texFromTarget ? scaleX : 1u;
        base.pc.texSizeFlags = (effWrapU & 3u) |
                               ((effWrapV & 3u) << 2u) |
                               ((texFlagsW & 0xFFFu) << 4u) |
                               ((texFlagsH & 0xFFFu) << 16u) |
                               ((texSampleScaleY & 0xFu) << 28u);
        base.pc.clampMinMaxU = (effMinU & 0xFFFFu) | ((effMaxU & 0xFFFFu) << 16u);
        base.pc.clampMinMaxV = (effMinV & 0xFFFFu) | ((effMaxV & 0xFFFFu) << 16u);

        const bool ct24TexFromTarget = (base.hasTex && base.texFromTarget && ctx.tex0.psm == GS_PSM_CT24);
        const uint32_t baseFlags =
            (base.hasTex ? (1u << 0u) : 0u) |
            (st.prim.fst ? (1u << 1u) : 0u) |
            (ctx.tex0.tcc ? (1u << 2u) : 0u) |
            ((static_cast<uint32_t>(ctx.tex0.tfx) & 3u) << 3u) |
            (st.prim.fge ? (1u << 5u) : 0u) |
            (ate ? (1u << 6u) : 0u) |
            (((ctx.fba & 1ull) != 0ull) ? (1u << 7u) : 0u) |
            ((ctx.frame.psm == GS_PSM_CT24) ? (1u << 8u) : 0u) |
            (st.pabe ? (1u << 9u) : 0u) |
            (ct24TexFromTarget ? (1u << 11u) : 0u) |
            ((ct24TexFromTarget && st.texa.aem != 0u) ? (1u << 12u) : 0u) |
            (ct24TexFromTarget ? (static_cast<uint32_t>(st.texa.ta0) << 16u) : 0u) |
            (clampTargetEdgeU ? (1u << 25u) : 0u) |
            (clampTargetEdgeV ? (1u << 26u) : 0u) |
            ((texSampleScaleX & 0xFu) << 28u);

        auto setupDepthPipe = [&](PipelineKey &pk, bool forceNoZWrite)
        {
            pk.depthTestEnable = (ztest != 1u || !ctx.zbuf.zmask);
            pk.depthWriteEnable = !forceNoZWrite && !ctx.zbuf.zmask;
            switch (ztest)
            {
            case 0u: pk.depthCompareOp = VK_COMPARE_OP_NEVER; break;
            case 1u: pk.depthCompareOp = VK_COMPARE_OP_ALWAYS; break;
            case 2u: pk.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL; break;
            case 3u: pk.depthCompareOp = VK_COMPARE_OP_GREATER; break;
            default: pk.depthCompareOp = VK_COMPARE_OP_ALWAYS; break;
            }
            pk.isLineTopology = false;
        };

        uint8_t minVertA = 255u;
        uint8_t maxVertA = 0u;
        if (isSprite && batch.vertexCount >= 2u)
        {
            minVertA = maxVertA = batch.vertices[1].a;
        }
        else if (isPoint && batch.vertexCount >= 1u)
        {
            minVertA = maxVertA = batch.vertices[0].a;
        }
        else if (isLine && batch.vertexCount >= 2u)
        {
            minVertA = iip ? std::min(batch.vertices[0].a, batch.vertices[1].a) : batch.vertices[1].a;
            maxVertA = iip ? std::max(batch.vertices[0].a, batch.vertices[1].a) : batch.vertices[1].a;
        }
        else
        {
            minVertA = iip ? std::min({batch.vertices[0].a, batch.vertices[1].a, batch.vertices[2].a}) : batch.vertices[2].a;
            maxVertA = iip ? std::max({batch.vertices[0].a, batch.vertices[1].a, batch.vertices[2].a}) : batch.vertices[2].a;
            if (pairedTriBatch != nullptr && pairedTriBatch->vertexCount >= 3u)
            {
                const uint8_t pairMinA = iip
                    ? std::min({pairedTriBatch->vertices[0].a, pairedTriBatch->vertices[1].a, pairedTriBatch->vertices[2].a})
                    : pairedTriBatch->vertices[2].a;
                const uint8_t pairMaxA = iip
                    ? std::max({pairedTriBatch->vertices[0].a, pairedTriBatch->vertices[1].a, pairedTriBatch->vertices[2].a})
                    : pairedTriBatch->vertices[2].a;
                minVertA = std::min(minVertA, pairMinA);
                maxVertA = std::max(maxVertA, pairMaxA);
            }
        }

        uint8_t srcMinA = minVertA;
        uint8_t srcMaxA = maxVertA;
        if (base.hasTex && ctx.tex0.tcc)
        {
            switch (ctx.tex0.tfx & 3u)
            {
            case 0u:
                srcMinA = static_cast<uint8_t>(std::min<uint32_t>(
                    (static_cast<uint32_t>(minTexAlpha) * static_cast<uint32_t>(minVertA)) >> 7u, 255u));
                srcMaxA = static_cast<uint8_t>(std::min<uint32_t>(
                    (static_cast<uint32_t>(maxTexAlpha) * static_cast<uint32_t>(maxVertA)) >> 7u, 255u));
                break;
            case 1u:
            case 3u:
                srcMinA = minTexAlpha;
                srcMaxA = maxTexAlpha;
                break;
            case 2u:
                srcMinA = static_cast<uint8_t>(std::min<uint32_t>(
                    static_cast<uint32_t>(minTexAlpha) + static_cast<uint32_t>(minVertA), 255u));
                srcMaxA = static_cast<uint8_t>(std::min<uint32_t>(
                    static_cast<uint32_t>(maxTexAlpha) + static_cast<uint32_t>(maxVertA), 255u));
                break;
            }
        }
        const bool srcAlphaOver80 = (srcMaxA > 0x80u);

        bool emittedDraw = false;
        bool anyNeedsDstRead = false;
        DrawCmdItem emittedItems[2]{};
        uint32_t emittedCount = 0u;
        bool texOverlapsOwnCt = false;
        std::array<size_t, 2> touchedDrawIndices{};
        uint32_t touchedDrawCount = 0u;
        const bool isFullQuadPrim = isSprite || (pairedTriBatch != nullptr);
        const float primW = primMaxX - primMinX;
        const float primH = primMaxY - primMinY;
        const float refClearH = static_cast<float>(std::min<uint32_t>(
            std::max<uint32_t>(static_cast<uint32_t>(scY1 + 1), 1u), kDefaultHostH));
        const bool coversMostViewport = (primW >= static_cast<float>(rtW) * 0.75f &&
                                         primH >= refClearH * 0.75f);
        auto emitPass = [&](uint32_t passAtst, bool passAte, bool forceNoColor, bool forceNoAlpha, bool forceNoZWrite)
        {
            DrawCmdItem item = base;
            ResolvedBlendParams bp{};
            resolveBlendAndMask(ctx.alpha, st.prim.abe, st.pabe, ctx.frame.psm, ctx.frame.fbmsk,
                                forceNoColor, forceNoAlpha, item.pipe, bp, srcAlphaOver80);
            setupDepthPipe(item.pipe, forceNoZWrite);
            if (item.pipe.colorMask == 0u && !item.pipe.depthWriteEnable)
                return;

            item.needsDstRead = bp.needsDstRead;
            if (bp.overrideFixAlpha)
                item.pc.fixAlphaNorm = bp.fixAlphaOverride;
            item.pc.flags = (baseFlags & ~(1u << 6u)) |
                            (passAte ? (1u << 6u) : 0u) |
                            ((static_cast<uint32_t>(bp.srcBlendMode) & 7u) << 13u);
            item.pc.ateAndAlpha = (passAte ? ((passAtst & 7u) | ((aref & 0xFFu) << 8u)) : 1u) |
                                  ((static_cast<uint32_t>(bp.effAsel) & 3u) << 16u) |
                                  ((static_cast<uint32_t>(bp.effBsel) & 3u) << 18u) |
                                  ((static_cast<uint32_t>(bp.effDsel) & 3u) << 20u) |
                                  (st.prim.abe ? (1u << 22u) : 0u) |
                                  ((static_cast<uint32_t>(bp.effCsel) & 3u) << 24u);
            item.pc.fbmsk = bp.effFbmsk;

            // Classify draw for opt-in depth + 2D-HUD flow guide (cheap bit logic even when disabled)
            {
                const bool isZAlways = (!item.pipe.depthTestEnable || item.pipe.depthCompareOp == VK_COMPARE_OP_ALWAYS);
                const bool writesRgb = ((item.pipe.colorMask & 0x7u) != 0u);
                const bool isGuideFullClear =
                    !base.hasTex && !st.prim.abe && (!passAte || passAtst == 1u) && isZAlways &&
                    ((item.pipe.colorMask & 0x7u) == 0x7u) && coversMostViewport &&
                    (isFullQuadPrim && vCount >= 6u);
                const bool isGuideDepthClear =
                    item.pipe.depthWriteEnable && isZAlways &&
                    (coversMostViewport || !writesRgb);
                uint8_t gFlags = 0u;
                if (isGuideFullClear)
                    gFlags |= kGuideDrawFullClear;
                if (isGuideDepthClear)
                    gFlags |= kGuideDrawDepthClear;
                if (gFlags == 0u)
                {
                    if (!isZAlways || item.pipe.depthWriteEnable)
                    {
                        gFlags = kGuideDraw3dDepth;
                    }
                    else if (writesRgb &&
                             !(item.texFromTarget && coversMostViewport) &&
                             !(!item.hasTex && item.pipe.blendEnable && coversMostViewport))
                    {
                        gFlags = kGuideDraw2dHudCandidate;
                    }
                }
                item.guideDrawFlags = gFlags;
            }

            emittedDraw = true;
            if (item.needsDstRead)
                anyNeedsDstRead = true;
            if (emittedCount < 2u)
                emittedItems[emittedCount] = item;
            ++emittedCount;

            // Coalesce with previous draw if state identical (disabled when needsDstRead or self-sampled texFromTarget requires fresh sampleCopy)
            const bool selfSampledTexFromTarget = item.hasTex && item.texFromTarget && texOverlapsOwnCt;
            if (!item.needsDstRead && !selfSampledTexFromTarget && !pendingDraws.empty())
            {
                DrawCmdItem &prev = pendingDraws.back();
                if (!prev.needsDstRead &&
                    prev.fbpPages == item.fbpPages &&
                    prev.fbw == item.fbw &&
                    prev.fpsm == item.fpsm &&
                    prev.zbpPages == item.zbpPages &&
                    prev.rtLogicalW == item.rtLogicalW &&
                    prev.rtLogicalH == item.rtLogicalH &&
                    prev.scX == item.scX && prev.scY == item.scY &&
                    prev.scW == item.scW && prev.scH == item.scH &&
                    prev.pipe.pack() == item.pipe.pack() &&
                    prev.guideDrawFlags == item.guideDrawFlags &&
                    prev.hasTex == item.hasTex &&
                    prev.texFromTarget == item.texFromTarget &&
                    prev.texSrcFbpPages == item.texSrcFbpPages &&
                    prev.texSrcFbw == item.texSrcFbw &&
                    prev.texSrcPsm == item.texSrcPsm &&
                    prev.hasTexContentHash == item.hasTexContentHash &&
                    (item.hasTexContentHash
                         ? (prev.texContentHashLo == item.texContentHashLo &&
                            prev.texContentHashHi == item.texContentHashHi &&
                            prev.texPackGen == item.texPackGen &&
                            prev.texW == item.texW &&
                            prev.texH == item.texH)
                         : (prev.texDecodeSeq == item.texDecodeSeq &&
                            prev.texHash64 == item.texHash64)) &&
                    prev.samplerIdx == item.samplerIdx &&
                    std::memcmp(&prev.pc, &item.pc, sizeof(VkGsPushConstants)) == 0)
                {
                    pendingVerts.insert(pendingVerts.end(), verts, verts + vCount);
                    prev.vertexCount += vCount;
                    prev.drawMaxY = std::max(prev.drawMaxY, item.drawMaxY);
                    orPageRange(pendingWritePages, prev.fbpPages,
                                computeTargetPageCount(prev.fbw, prev.drawMaxY, prev.fpsm));
                    if (touchedDrawCount < touchedDrawIndices.size())
                        touchedDrawIndices[touchedDrawCount++] = pendingDraws.size() - 1u;
                    return;
                }
            }

            item.firstVertex = static_cast<uint32_t>(pendingVerts.size());
            item.vertexCount = vCount;
            pendingVerts.insert(pendingVerts.end(), verts, verts + vCount);
            fbpPendingGen[item.fbpPages] = pendingBatchGen;
            orPageRange(pendingWritePages, item.fbpPages,
                        computeTargetPageCount(item.fbw, item.drawMaxY, item.fpsm));
            if (item.hasTex && item.texFromTarget)
            {
                const ColorTarget *sCt = findColorTargetUnlocked(item.texSrcFbpPages, item.texSrcFbw, item.texSrcPsm);
                orPageRange(pendingReadPages, item.texSrcFbpPages, sCt ? sCt->pageCount : 160u);
            }
            if (touchedDrawCount < touchedDrawIndices.size())
                touchedDrawIndices[touchedDrawCount++] = pendingDraws.size();
            pendingDraws.push_back(std::move(item));
        };

        ColorTarget *priorCt = findColorTargetUnlocked(base.fbpPages, base.fbw, base.fpsm);
        bool hasPriorPendingForTarget = (priorCt != nullptr && priorCt->pendingBatchGen == pendingBatchGen);
        if (hasPriorPendingForTarget &&
            (priorCt->checkedOverlapSeq != globalCtWriteSeq ||
             (priorCt->needsVramUpload && priorCt->vramUploadMinY > 0u &&
              static_cast<uint32_t>(drawY1 + 1) > priorCt->vramUploadMinY)))
        {
            recordPendingDrawsUnlocked();
            hasPriorPendingForTarget = false;
        }
        bool isOpaqueFullRect = false;
        if (isFullQuadPrim && vCount >= 6u &&
            ctx.frame.fbmsk == 0u && ctx.frame.psm != GS_PSM_CT24 &&
            !st.prim.abe && (!ate || atst == 1u) && ztest == 1u &&
            !(base.hasTex && base.texFromTarget && base.texSrcFbpPages == base.fbpPages) &&
            scX0 == 0 && scY0 == 0 && scX1 >= static_cast<int32_t>(rtW) - 1)
        {
            const float edgeTol = (pairedTriBatch != nullptr) ? 0.5f : 0.0f;
            if (primMinX <= 0.0f && primMinY <= 0.0f &&
                primMaxX >= static_cast<float>(rtW) - edgeTol &&
                primMaxY >= static_cast<float>(scY1 + 1) - edgeTol)
            {
                isOpaqueFullRect = true;
            }
        }
        bool isFullTargetOverwrite = !hasPriorPendingForTarget && isOpaqueFullRect;

        const bool fbaOn = ((ctx.fba & 1ull) != 0ull);
        ColorTarget *ct = getOrCreateColorTargetUnlocked(base.fbpPages, base.fbw, base.fpsm, base.rtLogicalW, base.rtLogicalH,
                                                         static_cast<uint32_t>(drawY1 + 1));
        if (ct && !hasPriorPendingForTarget)
        {
            const uint32_t coverH = std::clamp<uint32_t>(static_cast<uint32_t>(scY1 + 1), 32u, ct->logicalH);
            bool canResetWholeTarget =
                isFullTargetOverwrite &&
                (coverH >= ct->drawnMaxY || (ct->gpuSeq <= ct->syncedGpuSeq && coverH >= 32u));
            bool remainderCleanOnGpu = false;
            bool deferRemainderUpload = false;
            if (!canResetWholeTarget && isFullTargetOverwrite && coverH < ct->drawnMaxY)
            {
                uint32_t pw = 64u, ph = 32u;
                psmPageExtent(ct->psm, pw, ph);
                if (ph > 0u && (coverH % ph) == 0u)
                {
                    const uint32_t coverPages = computeTargetPageCount(ct->fbw, coverH, ct->psm);
                    if (coverPages < ct->pageCount)
                    {
                        const uint32_t remStart = ct->fbpPages + coverPages;
                        const uint32_t remEnd = ct->fbpPages + ct->pageCount;
                        if (!pageSpanHitsBits(ct->ownedPageBits, remStart, remEnd))
                        {
                            canResetWholeTarget = true;
                        }
                        else if (ct->initializedOnGpu && ct->needsVramUpload)
                        {
                            const uint64_t ctFreshSeq = std::max(ct->gpuSeq, ct->lastVramUploadSeq);
                            bool clean = true;
                            for (const auto &kv : colorTargets)
                            {
                                const ColorTarget &other = kv.second;
                                if (&other != ct && other.gpuSeq > ctFreshSeq && other.gpuSeq >= other.cpuSeq &&
                                    pageSpansOverlap(remStart, remEnd, other.fbpPages, other.fbpPages + other.pageCount))
                                {
                                    clean = false;
                                    break;
                                }
                            }
                            for (uint32_t p = coverPages; p < ct->pageCount && clean; ++p)
                            {
                                const uint32_t pg = (ct->fbpPages + p) & 511u;
                                const uint64_t ownLo = ct->ownedColBits[pg * 2u];
                                const uint64_t ownHi = ct->ownedColBits[pg * 2u + 1u];
                                const bool allOwned = (ownLo == ~0ull && ownHi == ~0ull);
                                if (!allOwned && vramPopulatedPages[pg] && ct->lastVramUploadSeq == 0u)
                                {
                                    clean = false;
                                    break;
                                }
                                const uint32_t baseC = pg << 7u;
                                for (uint32_t c = 0u; c < 128u; ++c)
                                {
                                    const bool colOwned = (((c < 64u) ? ownLo : ownHi) & (1ull << (c & 63u))) != 0ull;
                                    const uint64_t validSeq = colOwned ? ct->gpuSeq : ct->lastVramUploadSeq;
                                    if (colCpuSeq[baseC + c] > validSeq)
                                    {
                                        clean = false;
                                        break;
                                    }
                                }
                            }
                            if (clean)
                                remainderCleanOnGpu = true;
                            else if (static_cast<uint32_t>(drawY1 + 1) <= coverH)
                                deferRemainderUpload = true;
                        }
                    }
                }
            }
            if (canResetWholeTarget)
            {
                ct->drawnMaxY = coverH;
                ct->pageCount = computeTargetPageCount(ct->fbw, ct->drawnMaxY, ct->psm);
                ct->clearedMaxY = coverH;
                ct->needsVramUpload = false;
                ct->vramUploadMinY = 0u;
                ct->syncedGpuSeq = ct->gpuSeq;
                ct->maxAlpha = fbaOn ? static_cast<uint8_t>(srcMaxA > 0u ? 0xFFu : 0x80u) : srcMaxA;
                ct->ownedPageBits.fill(0ull);
                ct->ownedColBits.fill(0ull);
                ct->partialCpuColByteMask.clear();
                ct->allColsGpuOwned = false;
                ct->lastMarkedValid = false;
                ct->markedPageCount = 0u;
                recomputeDirtyCtPagesUnlocked();
            }
            else if (remainderCleanOnGpu)
            {
                ct->needsVramUpload = false;
                ct->vramUploadMinY = 0u;
            }
            else if (deferRemainderUpload)
            {
                ct->vramUploadMinY = coverH;
            }
            else if (ct->needsVramUpload &&
                     (ct->vramUploadMinY == 0u || static_cast<uint32_t>(drawY1 + 1) > ct->vramUploadMinY))
            {
                ct->vramUploadMinY = 0u;
                if (ct->initializedOnGpu && ct->gpuSeq > ct->syncedGpuSeq)
                {
                    recordPendingDrawsUnlocked();
                    readTargetRegionToVramUnlocked(*ct);
                }
            }
        }
        else if (ct && hasPriorPendingForTarget && ct->needsVramUpload && ct->vramUploadMinY > 0u &&
                 static_cast<uint32_t>(drawY1 + 1) > ct->vramUploadMinY)
        {
            const uint32_t coverH = std::clamp<uint32_t>(static_cast<uint32_t>(scY1 + 1), 32u, ct->logicalH);
            // Flush prior draws in [0, vramUploadMinY) FIRST while vramUploadMinY is still active
            // so they don't spuriously read back or upload VRAM before executing.
            recordPendingDrawsUnlocked();
            if (isOpaqueFullRect && coverH >= ct->drawnMaxY)
            {
                isFullTargetOverwrite = true;
                ct->drawnMaxY = coverH;
                ct->pageCount = computeTargetPageCount(ct->fbw, ct->drawnMaxY, ct->psm);
                ct->clearedMaxY = coverH;
                ct->needsVramUpload = false;
                ct->vramUploadMinY = 0u;
                ct->syncedGpuSeq = ct->gpuSeq;
                ct->maxAlpha = fbaOn ? static_cast<uint8_t>(srcMaxA > 0u ? 0xFFu : 0x80u) : srcMaxA;
                ct->ownedPageBits.fill(0ull);
                ct->ownedColBits.fill(0ull);
                ct->partialCpuColByteMask.clear();
                ct->allColsGpuOwned = false;
                ct->lastMarkedValid = false;
                ct->markedPageCount = 0u;
                recomputeDirtyCtPagesUnlocked();
            }
            else
            {
                ct->vramUploadMinY = 0u;
                if (ct->initializedOnGpu && ct->gpuSeq > ct->syncedGpuSeq)
                    readTargetRegionToVramUnlocked(*ct);
            }
        }

        if (base.hasTex)
        {
            if (base.texFromTarget)
            {
                const ColorTarget *sCt = findColorTargetUnlocked(base.texSrcFbpPages, base.texSrcFbw, base.texSrcPsm);
                texOverlapsOwnCt = (sCt && ct)
                    ? pageSpansOverlap(sCt->fbpPages, sCt->fbpPages + sCt->pageCount, ct->fbpPages, ct->fbpPages + ct->pageCount)
                    : (base.texSrcFbpPages == base.fbpPages);
            }
            else if (ct)
            {
                texOverlapsOwnCt = texSpValid &&
                    pageSpansOverlap(texSpStartPage, texSpEndPage, ct->fbpPages, ct->fbpPages + ct->pageCount);
            }
        }

        const uint32_t effAtst = ate ? atst : 1u;
        const bool alphaMaskNoWrite = (ctx.frame.psm == GS_PSM_CT24) || ((ctx.frame.fbmsk & 0xFF000000u) == 0xFF000000u);

        // Exact alpha-test range prover: if every possible pixel alpha in [srcMinA, srcMaxA]
        // (with ±1 LSB margin when non-constant for linear filtering quantization) provably
        // passes or provably fails ATST, collapse two-pass AFAIL (e.g. FB_ONLY on opaque 3D
        // meshes) into a single coalescable pass with Early-Z!
        const uint32_t safeMinA = (srcMinA > 0u && srcMinA < srcMaxA) ? (static_cast<uint32_t>(srcMinA) - 1u) : static_cast<uint32_t>(srcMinA);
        const uint32_t safeMaxA = (srcMaxA < 255u && srcMinA < srcMaxA) ? (static_cast<uint32_t>(srcMaxA) + 1u) : static_cast<uint32_t>(srcMaxA);
        bool ateProvablyAlwaysPass = !ate || effAtst == 1u || (effAtst == 5u && aref == 0u);
        bool ateProvablyAlwaysFail = ate && (effAtst == 0u || (effAtst == 2u && aref == 0u));
        bool usedRangeProofForAte = false;
        if (ate && !ateProvablyAlwaysPass && !ateProvablyAlwaysFail)
        {
            switch (effAtst)
            {
            case 2u: // LESS
                if (safeMaxA < aref) ateProvablyAlwaysPass = true;
                else if (safeMinA >= aref) ateProvablyAlwaysFail = true;
                break;
            case 3u: // LEQUAL
                if (safeMaxA <= aref) ateProvablyAlwaysPass = true;
                else if (safeMinA > aref) ateProvablyAlwaysFail = true;
                break;
            case 4u: // EQUAL
                if (safeMinA == aref && safeMaxA == aref) ateProvablyAlwaysPass = true;
                else if (safeMaxA < aref || safeMinA > aref) ateProvablyAlwaysFail = true;
                break;
            case 5u: // GEQUAL
                if (safeMinA >= aref) ateProvablyAlwaysPass = true;
                else if (safeMaxA < aref) ateProvablyAlwaysFail = true;
                break;
            case 6u: // GREATER
                if (safeMinA > aref) ateProvablyAlwaysPass = true;
                else if (safeMaxA <= aref) ateProvablyAlwaysFail = true;
                break;
            case 7u: // NOTEQUAL
                if (safeMaxA < aref || safeMinA > aref) ateProvablyAlwaysPass = true;
                else if (safeMinA == aref && safeMaxA == aref) ateProvablyAlwaysFail = true;
                break;
            default:
                break;
            }
            usedRangeProofForAte = (ateProvablyAlwaysPass || ateProvablyAlwaysFail);
        }

        const bool collapsedSinglePass =
            ateProvablyAlwaysPass ||
            (!ateProvablyAlwaysFail &&
             (afail == 0u ||
              (afail == 1u && ctx.zbuf.zmask) ||
              (afail == 3u && alphaMaskNoWrite) ||
              (afail == 2u && ctx.frame.fbmsk == 0xFFFFFFFFu)));
        const bool alwaysFailAte = ateProvablyAlwaysFail && (afail != 0u);
        const size_t firstNewDrawIdx = pendingDraws.size();

        if (ateProvablyAlwaysFail && afail == 0u)
        {
            // KEEP: every pixel fails alpha test -> zero pixels written.
        }
        else if (collapsedSinglePass)
        {
            const bool needAte = ate && !ateProvablyAlwaysPass;
            emitPass(effAtst, needAte, false, false, false);
        }
        else if (alwaysFailAte)
        {
            if (afail == 1u)
                emitPass(1u, false, false, false, true);
            else if (afail == 2u)
                emitPass(1u, false, true, true, false);
            else
                emitPass(1u, false, false, true, false);
        }
        else if (afail == 1u) // FB_ONLY: failed pixels write FB only (no Z)
        {
            emitPass(atst, true, false, false, false);
            emitPass(invertAlphaTest(atst), true, false, false, true);
        }
        else if (afail == 2u) // ZBUF_ONLY: failed pixels write Z only (no FB)
        {
            emitPass(atst, true, false, false, false);
            emitPass(invertAlphaTest(atst), true, true, true, false);
        }
        else // RGB_ONLY: failed pixels write RGB+Z without Alpha
        {
            emitPass(atst, true, false, false, false);
            emitPass(invertAlphaTest(atst), true, false, true, false);
        }

        const bool writesFb = (ctx.frame.psm == GS_PSM_CT24)
                                  ? ((ctx.frame.fbmsk & 0x00FFFFFFu) != 0x00FFFFFFu)
                                  : ((ctx.frame.psm == GS_PSM_CT16 || ctx.frame.psm == GS_PSM_CT16S)
                                         ? ((ctx.frame.fbmsk & 0xFFFFu) != 0xFFFFu)
                                         : (ctx.frame.fbmsk != 0xFFFFFFFFu));
        const bool ctAlphaWritable = (ctx.frame.psm != GS_PSM_CT24) && ((ctx.frame.fbmsk & 0xFF000000u) != 0xFF000000u);
        if (ct && emittedDraw)
            ct->pendingBatchGen = pendingBatchGen;
        if (ct && writesFb && emittedDraw)
        {
            ct->gpuSeq = ++opSeq;
            for (size_t pi = firstNewDrawIdx; pi < pendingDraws.size(); ++pi)
                pendingDraws[pi].drawOpSeq = std::max(pendingDraws[pi].drawOpSeq, ct->gpuSeq);
            for (uint32_t ti = 0u; ti < touchedDrawCount; ++ti)
            {
                const size_t pi = touchedDrawIndices[ti];
                if (pi < pendingDraws.size())
                    pendingDraws[pi].drawOpSeq = std::max(pendingDraws[pi].drawOpSeq, ct->gpuSeq);
            }
            if (ctAlphaWritable)
            {
                const uint8_t effOutA = fbaOn ? static_cast<uint8_t>(srcMaxA > 0u ? 0xFFu : 0x80u) : srcMaxA;
                ct->maxAlpha = std::max(ct->maxAlpha, effOutA);
            }
            markCtGpuOwnedRectUnlocked(*ct,
                                       static_cast<uint32_t>(drawX0),
                                       static_cast<uint32_t>(drawY0),
                                       static_cast<uint32_t>(drawX1 - drawX0 + 1),
                                       static_cast<uint32_t>(drawY1 - drawY0 + 1),
                                       isFullTargetOverwrite);
        }

        if (emittedDraw && ct && !pendingDraws.empty() && (emittedCount == 1u || emittedCount == 2u) &&
            pairedTriBatch == nullptr && ct->vramUploadMinY == 0u &&
            !isFullTargetOverwrite &&
            (emittedItems[0].guideDrawFlags & (kGuideDrawFullClear | kGuideDrawDepthClear)) == 0u &&
            !texOverlapsOwnCt && !anyNeedsDstRead && (isSprite || (!isLine && !isPoint)))
        {
            lastFast.valid = true;
            lastFast.isSprite = isSprite;
            lastFast.writesFb = writesFb;
            lastFast.twoPass = (emittedCount == 2u);
            lastFast.twoPassFbOnly = (emittedCount == 2u && afail == 1u &&
                                      emittedItems[0].pipe.depthWriteEnable &&
                                      !emittedItems[1].pipe.depthWriteEnable);
            lastFast.ctAlphaWritable = ctAlphaWritable;
            lastFast.fbaOn = fbaOn;
            lastFast.hasTex = base.hasTex;
            lastFast.texPagesValid = base.hasTex && (base.texFromTarget ? texSrcPagesValid : texSpValid);
            lastFast.texStartPage = base.texFromTarget ? texSrcStartPage : texSpStartPage;
            lastFast.texEndPage = base.texFromTarget ? texSrcEndPage : texSpEndPage;
            lastFast.tcc = ctx.tex0.tcc;
            lastFast.tfx = ctx.tex0.tfx;
            lastFast.fixedTexMaxA = maxTexAlpha;
            lastFast.checkUvBounds = (base.hasTex && !base.texFromTarget &&
                                      (sampX > 0u || sampY > 0u ||
                                       sampW < static_cast<uint32_t>(std::max<int>(1, st.textureWidth)) ||
                                       sampH < static_cast<uint32_t>(std::max<int>(1, st.textureHeight))));
            lastFast.sampX = sampX;
            lastFast.sampY = sampY;
            lastFast.sampW = sampW;
            lastFast.sampH = sampH;

            lastFast.minAllowedVertA = 0u;
            lastFast.maxAllowedVertA = 255u;
            lastFast.checkVertAlphaRange = false;

            const uint8_t asel = std::min<uint8_t>(static_cast<uint8_t>(ctx.alpha & 3u), 2u);
            const uint8_t bsel = std::min<uint8_t>(static_cast<uint8_t>((ctx.alpha >> 2u) & 3u), 2u);
            const uint8_t csel = std::min<uint8_t>(static_cast<uint8_t>((ctx.alpha >> 4u) & 3u), 2u);
            const uint8_t dsel = std::min<uint8_t>(static_cast<uint8_t>((ctx.alpha >> 6u) & 3u), 2u);
            if (st.prim.abe && csel == 0u && blendUsesClampedC(asel, bsel, dsel) &&
                (!base.hasTex || !ctx.tex0.tcc || ctx.tex0.tfx == 0u || ctx.tex0.tfx == 2u))
            {
                lastFast.checkAlphaOver80 = true;
                if (!base.hasTex || !ctx.tex0.tcc)
                    lastFast.maxAllowedVertA = 0x80u;
                else if (ctx.tex0.tfx == 0u)
                    lastFast.maxAllowedVertA = (maxTexAlpha == 0u) ? 255u : static_cast<uint8_t>(std::min<uint32_t>(((0x81u << 7u) - 1u) / static_cast<uint32_t>(maxTexAlpha), 255u));
                else
                    lastFast.maxAllowedVertA = (maxTexAlpha >= 0x80u) ? 0u : static_cast<uint8_t>(0x80u - maxTexAlpha);
            }
            else
            {
                lastFast.checkAlphaOver80 = false;
            }

            if (usedRangeProofForAte && (!base.hasTex || !ctx.tex0.tcc || ctx.tex0.tfx == 0u || ctx.tex0.tfx == 2u))
            {
                uint8_t reqMin = minVertA;
                uint8_t reqMax = maxVertA;
                if (ateProvablyAlwaysPass && effAtst == 5u) // GEQUAL
                {
                    if (!base.hasTex || !ctx.tex0.tcc)
                    {
                        reqMin = static_cast<uint8_t>(std::min<uint32_t>(aref, 255u));
                        reqMax = 255u;
                    }
                    else if (ctx.tex0.tfx == 0u && minTexAlpha > 0u)
                    {
                        const uint32_t target = (minTexAlpha == maxTexAlpha) ? aref : (aref + 1u);
                        const uint32_t needVA = ((target << 7u) + static_cast<uint32_t>(minTexAlpha) - 1u) / static_cast<uint32_t>(minTexAlpha);
                        reqMin = static_cast<uint8_t>(std::min<uint32_t>(needVA, 255u));
                        reqMax = 255u;
                    }
                }
                else if (ateProvablyAlwaysFail && effAtst == 5u) // GEQUAL always fails -> srcMaxA < aref
                {
                    if (!base.hasTex || !ctx.tex0.tcc)
                    {
                        reqMin = 0u;
                        reqMax = (aref > 0u) ? static_cast<uint8_t>(std::min<uint32_t>(aref - 1u, 255u)) : 0u;
                    }
                    else if (ctx.tex0.tfx == 0u && maxTexAlpha > 0u)
                    {
                        const uint32_t lim = (aref > 1u) ? (aref - 1u) : 0u;
                        const uint32_t maxVA = (lim == 0u) ? 0u : ((((lim << 7u) - 1u)) / static_cast<uint32_t>(maxTexAlpha));
                        reqMin = 0u;
                        reqMax = static_cast<uint8_t>(std::min<uint32_t>(maxVA, 255u));
                    }
                }
                lastFast.checkVertAlphaRange = true;
                lastFast.minAllowedVertA = std::max(lastFast.minAllowedVertA, reqMin);
                lastFast.maxAllowedVertA = std::min(lastFast.maxAllowedVertA, reqMax);
            }

            lastFast.batchGen = pendingBatchGen;
            lastFast.mutationSeq = vramMutationSeq;
            lastFast.ct = ct;
            lastFast.rtW = rtW;
            lastFast.rtH = rtH;
            lastFast.ofx = ofx;
            lastFast.ofy = ofy;
            lastFast.zMask = zMask;
            lastFast.invZMax = invZMax;
            lastFast.state = st;
            if (lastFast.twoPass)
            {
                lastFast.pass0 = emittedItems[0];
                lastFast.pass1 = emittedItems[1];
            }
        }
        else
        {
            lastFast.valid = false;
        }

        if (pendingVerts.size() >= 262144u || pendingDraws.size() >= 8192u ||
            pendingTexSpans.size() >= 512u ||
            (pendingTexSpans.size() + static_cast<size_t>(pendingCachedTexTouches)) >= (kTexCacheCapacity - 64u))
        {
            recordPendingDrawsUnlocked();
            lastFast.valid = false;
        }
    }

    static void copyRgbaBytes(uint8_t *dst, const uint8_t *src, VkDeviceSize bytes, bool forceOpaqueAlpha) noexcept
    {
        if (!forceOpaqueAlpha)
        {
            std::memcpy(dst, src, static_cast<size_t>(bytes));
            return;
        }
        const size_t pxCount = static_cast<size_t>(bytes >> 2u);
        size_t i = 0u;
#if defined(__AVX2__)
        const __m256i alphaMask256 = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        for (; i + 8u <= pxCount; i += 8u)
        {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i * 4u));
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i * 4u), _mm256_or_si256(v, alphaMask256));
        }
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
        const __m128i alphaMask128 = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        for (; i + 4u <= pxCount; i += 4u)
        {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i * 4u));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i * 4u), _mm_or_si128(v, alphaMask128));
        }
#else
        if ((reinterpret_cast<uintptr_t>(dst) & 7u) == 0u && (reinterpret_cast<uintptr_t>(src) & 7u) == 0u)
        {
            const uint64_t *s64 = reinterpret_cast<const uint64_t *>(src);
            uint64_t *d64 = reinterpret_cast<uint64_t *>(dst);
            const size_t qCount = pxCount >> 1u;
            for (size_t q = 0u; q < qCount; ++q)
                d64[q] = s64[q] | 0xFF000000FF000000ull;
            i = qCount << 1u;
        }
#endif
        for (; i < pxCount; ++i)
        {
            uint32_t px = 0u;
            std::memcpy(&px, src + i * 4u, 4u);
            px |= 0xFF000000u;
            std::memcpy(dst + i * 4u, &px, 4u);
        }
    }

    bool ensurePresentCompositeUnlocked(uint32_t minW, uint32_t minH)
    {
        if (presentCompositeImg.image != VK_NULL_HANDLE &&
            presentDepthImg.image != VK_NULL_HANDLE &&
            presentFb != VK_NULL_HANDLE &&
            presentCompositeImg.width >= minW &&
            presentCompositeImg.height >= minH)
        {
            return true;
        }
        if (presentFb != VK_NULL_HANDLE)
        {
            slots[curSlot].deferredDestroyFramebuffers.push_back(presentFb);
            presentFb = VK_NULL_HANDLE;
        }
        if (presentCompositeImg.image != VK_NULL_HANDLE)
        {
            slots[curSlot].deferredDestroyImages.push_back(presentCompositeImg);
            presentCompositeImg = {};
        }
        if (presentDepthImg.image != VK_NULL_HANDLE)
        {
            slots[curSlot].deferredDestroyImages.push_back(presentDepthImg);
            presentDepthImg = {};
        }
        const uint32_t w = std::max<uint32_t>(minW, 64u);
        const uint32_t h = std::max<uint32_t>(minH, 64u);
        if (!createImage(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         VK_IMAGE_ASPECT_COLOR_BIT, presentCompositeImg))
        {
            return false;
        }
        if (!createImage(w, h, VK_FORMAT_D32_SFLOAT,
                         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         VK_IMAGE_ASPECT_DEPTH_BIT, presentDepthImg))
        {
            destroyAllocatedImage(presentCompositeImg);
            return false;
        }
        VkImageView views[2] = {presentCompositeImg.view, presentDepthImg.view};
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = renderPasses[0];
        fci.attachmentCount = 2u;
        fci.pAttachments = views;
        fci.width = w;
        fci.height = h;
        fci.layers = 1u;
        if (vkCreateFramebuffer(device, &fci, nullptr, &presentFb) != VK_SUCCESS)
        {
            presentFb = VK_NULL_HANDLE;
            destroyAllocatedImage(presentCompositeImg);
            destroyAllocatedImage(presentDepthImg);
            return false;
        }
        return true;
    }

    bool readGpuTargetScaledRgbaUnlocked(ColorTarget &ct, uint32_t dispW, uint32_t dispH,
                                         uint32_t originX, uint32_t originY, bool forceOpaqueAlpha,
                                         std::vector<uint8_t> &outPixels, uint32_t &outW, uint32_t &outH)
    {
        if (!ct.initializedOnGpu || ct.gpuSeq == 0u || ct.gpuSeq < ct.cpuSeq)
            return false;

        if (!beginCommandBufferUnlocked())
            return false;

        resolveMsaaColorIfDirtyUnlocked(ct);
        const uint32_t physOffX = std::min<uint32_t>(originX * scaleX, ct.color.width > 1u ? ct.color.width - 1u : 0u);
        const uint32_t physOffY = std::min<uint32_t>(originY * scale, ct.color.height > 1u ? ct.color.height - 1u : 0u);
        const uint32_t availW = ct.color.width - physOffX;
        const uint32_t availH = ct.color.height - physOffY;
        outW = std::min<uint32_t>(dispW * scaleX, availW);
        outH = std::min<uint32_t>(dispH * scale, availH);
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(outW) * static_cast<VkDeviceSize>(outH) * 4u;
        if (bytes == 0u || bytes > kSafeReadbackBytes)
            return false;

        transitionImageUnlocked(ct.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        VkBufferImageCopy bic{};
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        bic.imageOffset = {static_cast<int32_t>(physOffX), static_cast<int32_t>(physOffY), 0};
        bic.imageExtent = {outW, outH, 1u};
        vkCmdCopyImageToBuffer(slots[curSlot].cmd, ct.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer, 1u, &bic);

        const uint32_t submittedSlot = curSlot;
        submitCurrentSlotUnlocked(false);
        reclaimSlotResourcesUnlocked(submittedSlot, true);

        outPixels.resize(static_cast<size_t>(bytes));
        copyRgbaBytes(outPixels.data(), readbackPtr, bytes, forceOpaqueAlpha);
        return true;
    }

    bool renderPresentCompositeImageUnlocked(ColorTarget &ct1, ColorTarget *ct2,
                                             uint32_t w1, uint32_t h1, uint32_t o1x, uint32_t o1y,
                                             uint32_t w2, uint32_t h2, uint32_t o2x, uint32_t o2y,
                                             bool slbg, bool mmod, uint32_t alp, uint32_t bgcolor,
                                             uint32_t &outW, uint32_t &outH)
    {
        if (!ct1.initializedOnGpu || ct1.gpuSeq == 0u || ct1.gpuSeq < ct1.cpuSeq)
            return false;
        if (!slbg && (!ct2 || !ct2->initializedOnGpu || ct2->gpuSeq == 0u || ct2->gpuSeq < ct2->cpuSeq))
            return false;

        const uint32_t p1x = std::min<uint32_t>(o1x * scaleX, ct1.color.width > 1u ? ct1.color.width - 1u : 0u);
        const uint32_t p1y = std::min<uint32_t>(o1y * scale, ct1.color.height > 1u ? ct1.color.height - 1u : 0u);
        const uint32_t rw1 = std::min<uint32_t>(w1 * scaleX, ct1.color.width - p1x);
        const uint32_t rh1 = std::min<uint32_t>(h1 * scale, ct1.color.height - p1y);
        uint32_t p2x = 0u, p2y = 0u, rw2 = rw1, rh2 = rh1;
        if (!slbg)
        {
            p2x = std::min<uint32_t>(o2x * scaleX, ct2->color.width > 1u ? ct2->color.width - 1u : 0u);
            p2y = std::min<uint32_t>(o2y * scale, ct2->color.height > 1u ? ct2->color.height - 1u : 0u);
            rw2 = std::min<uint32_t>(w2 * scaleX, ct2->color.width - p2x);
            rh2 = std::min<uint32_t>(h2 * scale, ct2->color.height - p2y);
        }
        outW = std::max(rw1, rw2);
        outH = std::max(rh1, rh2);
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(outW) * static_cast<VkDeviceSize>(outH) * 4u;
        if (bytes == 0u || bytes > kSafeReadbackBytes)
            return false;

        if (!beginCommandBufferUnlocked())
            return false;
        if (!ensurePresentCompositeUnlocked(outW, outH))
            return false;

        resolveMsaaColorIfDirtyUnlocked(ct1);
        if (!slbg && ct2)
            resolveMsaaColorIfDirtyUnlocked(*ct2);

        if (slots[curSlot].vtxOffset + 256u > kVtxSlotBytes ||
            slots[curSlot].descAllocCount + 4u >= kMaxDescriptorsPerSlot)
        {
            submitCurrentSlotUnlocked(false);
            if (!beginCommandBufferUnlocked())
                return false;
        }

        transitionImageUnlocked(presentCompositeImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        const float bgR = static_cast<float>(bgcolor & 0xFFu) * (1.0f / 255.0f);
        const float bgG = static_cast<float>((bgcolor >> 8u) & 0xFFu) * (1.0f / 255.0f);
        const float bgB = static_cast<float>((bgcolor >> 16u) & 0xFFu) * (1.0f / 255.0f);
        VkClearColorValue bgClear{{bgR, bgG, bgB, 1.0f}};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vkCmdClearColorImage(slots[curSlot].cmd, presentCompositeImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bgClear, 1u, &rng);

        if (!slbg && rw2 > 0u && rh2 > 0u)
        {
            transitionImageUnlocked(ct2->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            VkImageCopy cp{};
            cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            cp.srcOffset = {static_cast<int32_t>(p2x), static_cast<int32_t>(p2y), 0};
            cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            cp.dstOffset = {0, 0, 0};
            cp.extent = {rw2, rh2, 1u};
            vkCmdCopyImage(slots[curSlot].cmd, ct2->color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           presentCompositeImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &cp);
        }

        if (rw1 > 0u && rh1 > 0u)
        {
            const float u0 = static_cast<float>(p1x) / static_cast<float>(ct1.color.width);
            const float v0 = static_cast<float>(p1y) / static_cast<float>(ct1.color.height);
            const float u1 = static_cast<float>(p1x + rw1) / static_cast<float>(ct1.color.width);
            const float v1 = static_cast<float>(p1y + rh1) / static_cast<float>(ct1.color.height);
            const float fx1 = static_cast<float>(rw1);
            const float fy1 = static_cast<float>(rh1);
            const VkGsVertex qv[6] = {
                {0.0f, 0.0f, 0.0f, 0x80808080u, u0, v0, 1.0f, 0.0f},
                {fx1, 0.0f, 0.0f, 0x80808080u, u1, v0, 1.0f, 0.0f},
                {fx1, fy1, 0.0f, 0x80808080u, u1, v1, 1.0f, 0.0f},
                {0.0f, 0.0f, 0.0f, 0x80808080u, u0, v0, 1.0f, 0.0f},
                {fx1, fy1, 0.0f, 0x80808080u, u1, v1, 1.0f, 0.0f},
                {0.0f, fy1, 0.0f, 0x80808080u, u0, v1, 1.0f, 0.0f},
            };
            const VkDeviceSize vOff = slots[curSlot].vtxBase + slots[curSlot].vtxOffset;
            std::memcpy(vtxPtr + vOff, qv, sizeof(qv));
            slots[curSlot].vtxOffset += (sizeof(qv) + 15ull) & ~15ull;

            transitionImageUnlocked(ct1.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            transitionImageUnlocked(presentCompositeImg, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            transitionImageUnlocked(presentDepthImg, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);

            PipelineKey pk{};
            pk.colorMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
            pk.blendEnable = true;
            pk.srcColorFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
            pk.dstColorFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
            pk.colorBlendOp = VK_BLEND_OP_ADD;
            pk.depthTestEnable = false;
            pk.depthWriteEnable = false;
            pk.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            VkPipeline pipe = getOrCreatePipelineUnlocked(pk);
            VkDescriptorSet set = getOrAllocDescSetUnlocked(ct1.color.view, 0u, dummyWhiteTex.view);
            if (pipe == VK_NULL_HANDLE || set == VK_NULL_HANDLE)
                return false;

            VkRenderPassBeginInfo rpbi{};
            rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rpbi.renderPass = renderPasses[0];
            rpbi.framebuffer = presentFb;
            rpbi.renderArea.extent = {outW, outH};
            vkCmdBeginRenderPass(slots[curSlot].cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindVertexBuffers(slots[curSlot].cmd, 0u, 1u, &vtxBuffer, &vOff);
            vkCmdBindPipeline(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            vkCmdBindDescriptorSets(slots[curSlot].cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout, 0u, 1u, &set, 0u, nullptr);
            VkViewport vp{0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
            VkRect2D sc{{0, 0}, {outW, outH}};
            vkCmdSetViewport(slots[curSlot].cmd, 0u, 1u, &vp);
            vkCmdSetScissor(slots[curSlot].cmd, 0u, 1u, &sc);

            VkGsPushConstants pc{};
            pc.invRtW = 1.0f / static_cast<float>(outW);
            pc.invRtH = 1.0f / static_cast<float>(outH);
            pc.uvScaleX = 1.0f;
            pc.uvScaleY = 1.0f;
            pc.fixAlphaNorm = static_cast<float>(alp) * (1.0f / 255.0f);
            pc.flags = (1u << 0u) | (1u << 2u) | (1u << 3u); // tme=1, tcc=1, tfx=1 (DECAL)
            pc.ateAndAlpha = 1u | ((mmod ? 2u : 0u) << 24u);
            vkCmdPushConstants(slots[curSlot].cmd, pipelineLayout,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0u, sizeof(VkGsPushConstants), &pc);
            vkCmdDraw(slots[curSlot].cmd, 6u, 1u, 0u, 0u);
            vkCmdEndRenderPass(slots[curSlot].cmd);
        }
        return true;
    }

    bool presentCompositeGpuUnlocked(ColorTarget &ct1, ColorTarget *ct2,
                                     uint32_t w1, uint32_t h1, uint32_t o1x, uint32_t o1y,
                                     uint32_t w2, uint32_t h2, uint32_t o2x, uint32_t o2y,
                                     bool slbg, bool mmod, uint32_t alp, uint32_t bgcolor,
                                     uint32_t dispFbp, PresentationFrame &outFrame)
    {
        uint32_t outW = 0u, outH = 0u;
        if (!renderPresentCompositeImageUnlocked(ct1, ct2, w1, h1, o1x, o1y, w2, h2, o2x, o2y,
                                                 slbg, mmod, alp, bgcolor, outW, outH))
            return false;
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(outW) * static_cast<VkDeviceSize>(outH) * 4u;

        transitionImageUnlocked(presentCompositeImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        VkBufferImageCopy bic{};
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        bic.imageExtent = {outW, outH, 1u};
        vkCmdCopyImageToBuffer(slots[curSlot].cmd, presentCompositeImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer, 1u, &bic);

        const uint32_t submittedSlot = curSlot;
        submitCurrentSlotUnlocked(false);
        reclaimSlotResourcesUnlocked(submittedSlot, true);

        outFrame.width = outW;
        outFrame.height = outH;
        outFrame.displayFbp = dispFbp;
        outFrame.sourceFbp = dispFbp;
        outFrame.usedPreferred = false;
        outFrame.pixels.resize(static_cast<size_t>(bytes));
        copyRgbaBytes(outFrame.pixels.data(), readbackPtr, bytes, true);
        return true;
    }

#if defined(_WIN32)
    static void computeSharedFlowGuideDims(uint32_t dispW, uint32_t dispH, uint32_t &outW, uint32_t &outH) noexcept
    {
        outW = std::max<uint32_t>(dispW, 1u);
        outH = std::max<uint32_t>(dispH, 1u);
        if (outW > 960u || outH > 540u)
        {
            const float sx = 960.0f / static_cast<float>(outW);
            const float sy = 540.0f / static_cast<float>(outH);
            const float s = std::min(sx, sy);
            outW = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(static_cast<float>(outW) * s)));
            outH = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(static_cast<float>(outH) * s)));
        }
    }

    bool hasAnySharedGlResourcesUnlocked() const noexcept
    {
        for (const SharedGlSlot &s : sharedGlSlots)
        {
            if (s.img.image != VK_NULL_HANDLE ||
                s.guideImg.image != VK_NULL_HANDLE ||
                s.readySem != VK_NULL_HANDLE ||
                s.doneSem != VK_NULL_HANDLE ||
                s.memHandle != nullptr ||
                s.guideMemHandle != nullptr ||
                s.readySemHandle != nullptr ||
                s.doneSemHandle != nullptr)
            {
                return true;
            }
        }
        return false;
    }

    bool hasValidSharedGlSlotsUnlocked(bool requireFlowGuide = false) const noexcept
    {
        for (const SharedGlSlot &s : sharedGlSlots)
        {
            if (s.img.image == VK_NULL_HANDLE ||
                s.memHandle == nullptr ||
                s.readySem == VK_NULL_HANDLE ||
                s.readySemHandle == nullptr ||
                s.doneSem == VK_NULL_HANDLE ||
                s.doneSemHandle == nullptr)
            {
                return false;
            }
            if (requireFlowGuide)
            {
                if (s.guideImg.image == VK_NULL_HANDLE || s.guideMemHandle == nullptr)
                    return false;
            }
            else
            {
                if (s.guideImg.image != VK_NULL_HANDLE || s.guideMemHandle != nullptr)
                    return false;
            }
        }
        return true;
    }

    bool ensureSharedGlTargetUnlocked(uint32_t w, uint32_t h, uint32_t wantGuideW, uint32_t wantGuideH, bool &outNeedsGlReset)
    {
        outNeedsGlReset = false;
        if (!supportsWin32ExternalInterop || w == 0u || h == 0u)
            return false;

        const bool wantGuide = (flowGuideEnabledFlag && wantGuideW > 0u && wantGuideH > 0u);
        if (hasValidSharedGlSlotsUnlocked(wantGuide) &&
            sharedGlSlots[0].img.width == w && sharedGlSlots[0].img.height == h &&
            sharedGlSlots[1].img.width == w && sharedGlSlots[1].img.height == h &&
            (!wantGuide ||
             (sharedGlSlots[0].guideImg.width == wantGuideW && sharedGlSlots[0].guideImg.height == wantGuideH &&
              sharedGlSlots[1].guideImg.width == wantGuideW && sharedGlSlots[1].guideImg.height == wantGuideH)))
        {
            return true;
        }

        // Cross-API resize safety: never destroy Vulkan shared images/semaphores while
        // host OpenGL still holds imported references to them.
        if (hasAnySharedGlResourcesUnlocked() && !sharedGlGlReleased)
        {
            outNeedsGlReset = true;
            return false;
        }

        destroySharedGlResourcesUnlocked();

        auto createExportRgba8Image = [&](uint32_t iw, uint32_t ih,
                                          AllocatedImage &outImg, VkDeviceSize &outMemSize, HANDLE &outHandle) -> bool
        {
            AllocatedImage img{};
            img.width = iw;
            img.height = ih;
            img.mipLevels = 1u;
            img.samples = VK_SAMPLE_COUNT_1_BIT;

            VkExternalMemoryImageCreateInfo extImgInfo{};
            extImgInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
            extImgInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

            VkImageCreateInfo ici{};
            ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ici.pNext = &extImgInfo;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {iw, ih, 1u};
            ici.mipLevels = 1u;
            ici.arrayLayers = 1u;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(device, &ici, nullptr, &img.image) != VK_SUCCESS)
                return false;

            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(device, img.image, &req);
            const uint32_t memType = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u);
            if (memType == UINT32_MAX)
            {
                destroyAllocatedImage(img);
                return false;
            }

            VkMemoryDedicatedAllocateInfo dedInfo{};
            dedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
            dedInfo.image = img.image;

            VkExportMemoryAllocateInfo expMemInfo{};
            expMemInfo.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
            expMemInfo.pNext = &dedInfo;
            expMemInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

            VkMemoryAllocateInfo mai{};
            mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            mai.pNext = &expMemInfo;
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = memType;
            if (vkAllocateMemory(device, &mai, nullptr, &img.memory) != VK_SUCCESS ||
                vkBindImageMemory(device, img.image, img.memory, 0u) != VK_SUCCESS)
            {
                destroyAllocatedImage(img);
                return false;
            }

            VkMemoryGetWin32HandleInfoKHR getMemInfo{};
            getMemInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR;
            getMemInfo.memory = img.memory;
            getMemInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            HANDLE memHandle = nullptr;
            if (pfnGetMemoryWin32HandleKHR(device, &getMemInfo, &memHandle) != VK_SUCCESS || memHandle == nullptr)
            {
                destroyAllocatedImage(img);
                return false;
            }
            outImg = img;
            outMemSize = req.size;
            outHandle = memHandle;
            return true;
        };

        auto createExportSem = [&](VkSemaphore &outSem, HANDLE &outHandle) -> bool
        {
            VkExportSemaphoreCreateInfo esci{};
            esci.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
            esci.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            VkSemaphoreCreateInfo sci{};
            sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            sci.pNext = &esci;
            if (vkCreateSemaphore(device, &sci, nullptr, &outSem) != VK_SUCCESS || outSem == VK_NULL_HANDLE)
                return false;
            VkSemaphoreGetWin32HandleInfoKHR gshi{};
            gshi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR;
            gshi.semaphore = outSem;
            gshi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            if (pfnGetSemaphoreWin32HandleKHR(device, &gshi, &outHandle) != VK_SUCCESS || outHandle == nullptr)
                return false;
            return true;
        };

        for (uint32_t i = 0u; i < kSharedGlRingSize; ++i)
        {
            SharedGlSlot &slot = sharedGlSlots[i];
            if (!createExportRgba8Image(w, h, slot.img, slot.memSize, slot.memHandle))
            {
                destroySharedGlResourcesUnlocked();
                supportsWin32ExternalInterop = false;
                return false;
            }
            if (wantGuide &&
                !createExportRgba8Image(wantGuideW, wantGuideH, slot.guideImg, slot.guideMemSize, slot.guideMemHandle))
            {
                destroySharedGlResourcesUnlocked();
                supportsWin32ExternalInterop = false;
                return false;
            }
            if (!createExportSem(slot.readySem, slot.readySemHandle) ||
                !createExportSem(slot.doneSem, slot.doneSemHandle))
            {
                destroySharedGlResourcesUnlocked();
                supportsWin32ExternalInterop = false;
                return false;
            }
            slot.waitForGlDone = false;
            slot.hasContent = false;
        }

        ++sharedGlGeneration;
        sharedGlLastWriteSlot = 1u;
        sharedGlPrevSlot = 0u;
        sharedGlHasPrev = false;
        return true;
    }

    void submitCurrentSlotWithSharedGlSemUnlocked(uint32_t writeSlot)
    {
        FrameSlot &fs = slots[curSlot];
        if (!fs.cmdRecording)
            return;
        const VkResult endRes = vkEndCommandBuffer(fs.cmd);
        fs.cmdRecording = false;
        if (endRes != VK_SUCCESS)
            std::cerr << "[vk-err] vkEndCommandBuffer failed: " << endRes << std::endl;

        SharedGlSlot &glSlot = sharedGlSlots[writeSlot];
        const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &fs.cmd;
        si.signalSemaphoreCount = 1u;
        si.pSignalSemaphores = &glSlot.readySem;
        if (glSlot.waitForGlDone && glSlot.doneSem != VK_NULL_HANDLE)
        {
            si.waitSemaphoreCount = 1u;
            si.pWaitSemaphores = &glSlot.doneSem;
            si.pWaitDstStageMask = &waitStage;
            glSlot.waitForGlDone = false;
        }
        const VkResult subRes = vkQueueSubmit(queue, 1u, &si, fs.fence);
        if (subRes != VK_SUCCESS)
            std::cerr << "[vk-err] vkQueueSubmit (shared GL) failed: " << subRes << std::endl;
        fs.fenceSubmitted = true;
        ++batchSeq;
        curSlot = (curSlot + 1u) % static_cast<uint32_t>(kInFlightSlots);
    }

    bool copyImageToSharedGlUnlocked(AllocatedImage &srcImg,
                                     uint32_t srcOffX, uint32_t srcOffY,
                                     uint32_t outW, uint32_t outH,
                                     uint32_t dispW, uint32_t dispH,
                                     uint32_t dispFbp, uint32_t srcFbp, bool usedPreferred,
                                     uint64_t presentedTick,
                                     GSVulkanBackend::SharedGlFrameExport &outExport,
                                     ColorTarget *guideCt = nullptr,
                                     uint32_t guideSrcOffX = 0u, uint32_t guideSrcOffY = 0u,
                                     uint32_t guideSrcW = 0u, uint32_t guideSrcH = 0u)
    {
        if (outW == 0u || outH == 0u)
            return false;
        uint32_t wantGuideW = 0u;
        uint32_t wantGuideH = 0u;
        if (flowGuideEnabledFlag && guideSrcW > 0u && guideSrcH > 0u)
            computeSharedFlowGuideDims(guideSrcW, guideSrcH, wantGuideW, wantGuideH);

        bool needsGlReset = false;
        if (!ensureSharedGlTargetUnlocked(outW, outH, wantGuideW, wantGuideH, needsGlReset))
        {
            if (needsGlReset)
            {
                outExport = {};
                outExport.needsGlReset = true;
            }
            return false;
        }
        if (!beginCommandBufferUnlocked())
            return false;

        // Flush guide depth pass before issuing final shared-slot transfer barriers so any
        // descriptor-pool rollover happens strictly before the shared semaphore submission.
        if (wantGuideW > 0u && wantGuideH > 0u && guideCt != nullptr)
        {
            flushFlowGuideDepthForTargetUnlocked(*guideCt);
            if (!beginCommandBufferUnlocked())
                return false;
        }

        const uint32_t writeSlot = (sharedGlLastWriteSlot + 1u) & 1u;
        SharedGlSlot &slot = sharedGlSlots[writeSlot];

        transitionImageUnlocked(srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

        // Explicit spec-compliant barrier chained after waiting on slot.doneSem at TRANSFER_BIT.
        VkImageMemoryBarrier toDst{};
        toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toDst.srcAccessMask = 0u;
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = slot.img.layout;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = slot.img.image;
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vkCmdPipelineBarrier(slots[curSlot].cmd,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toDst);
        slot.img.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

        VkImageCopy cp{};
        cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        cp.srcOffset = {static_cast<int32_t>(srcOffX), static_cast<int32_t>(srcOffY), 0};
        cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        cp.dstOffset = {0, 0, 0};
        cp.extent = {outW, outH, 1u};
        vkCmdCopyImage(slots[curSlot].cmd,
                       srcImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       slot.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1u, &cp);

        transitionImageUnlocked(slot.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

        const bool exportGuide = (wantGuideW > 0u && wantGuideH > 0u && slot.guideImg.image != VK_NULL_HANDLE);
        if (exportGuide)
        {
            VkImageMemoryBarrier gToDst{};
            gToDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            gToDst.srcAccessMask = 0u;
            gToDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            gToDst.oldLayout = slot.guideImg.layout;
            gToDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            gToDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            gToDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            gToDst.image = slot.guideImg.image;
            gToDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            vkCmdPipelineBarrier(slots[curSlot].cmd,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &gToDst);
            slot.guideImg.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

            if (guideCt != nullptr && guideCt->guideHasData && guideCt->guideImg.image != VK_NULL_HANDLE)
            {
                const uint32_t gOx = std::min<uint32_t>(guideSrcOffX, guideCt->guideImg.width > 1u ? guideCt->guideImg.width - 1u : 0u);
                const uint32_t gOy = std::min<uint32_t>(guideSrcOffY, guideCt->guideImg.height > 1u ? guideCt->guideImg.height - 1u : 0u);
                const uint32_t gCw = std::min<uint32_t>(guideSrcW, guideCt->guideImg.width - gOx);
                const uint32_t gCh = std::min<uint32_t>(guideSrcH, guideCt->guideImg.height - gOy);
                if (gCw > 0u && gCh > 0u)
                {
                    transitionImageUnlocked(guideCt->guideImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                    if (gCw == wantGuideW && gCh == wantGuideH)
                    {
                        VkImageCopy gcp{};
                        gcp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                        gcp.srcOffset = {static_cast<int32_t>(gOx), static_cast<int32_t>(gOy), 0};
                        gcp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                        gcp.dstOffset = {0, 0, 0};
                        gcp.extent = {wantGuideW, wantGuideH, 1u};
                        vkCmdCopyImage(slots[curSlot].cmd,
                                       guideCt->guideImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       slot.guideImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       1u, &gcp);
                    }
                    else
                    {
                        VkImageBlit gblit{};
                        gblit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                        gblit.srcOffsets[0] = {static_cast<int32_t>(gOx), static_cast<int32_t>(gOy), 0};
                        gblit.srcOffsets[1] = {static_cast<int32_t>(gOx + gCw), static_cast<int32_t>(gOy + gCh), 1};
                        gblit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                        gblit.dstOffsets[0] = {0, 0, 0};
                        gblit.dstOffsets[1] = {static_cast<int32_t>(wantGuideW), static_cast<int32_t>(wantGuideH), 1};
                        vkCmdBlitImage(slots[curSlot].cmd,
                                       guideCt->guideImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       slot.guideImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       1u, &gblit, VK_FILTER_NEAREST);
                    }
                }
                else
                {
                    VkClearColorValue zero{{0.0f, 0.0f, 0.0f, 1.0f}};
                    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                    vkCmdClearColorImage(slots[curSlot].cmd, slot.guideImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &rng);
                }
            }
            else
            {
                VkClearColorValue zero{{0.0f, 0.0f, 0.0f, 1.0f}};
                VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                vkCmdClearColorImage(slots[curSlot].cmd, slot.guideImg.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &rng);
            }
            transitionImageUnlocked(slot.guideImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        }

        submitCurrentSlotWithSharedGlSemUnlocked(writeSlot);

        const uint32_t oldLastSlot = sharedGlLastWriteSlot;
        const bool oldHasContent = sharedGlSlots[oldLastSlot].hasContent;
        if (oldHasContent)
            sharedGlPrevSlot = oldLastSlot;
        sharedGlHasPrev = oldHasContent;
        sharedGlLastWriteSlot = writeSlot;
        slot.hasContent = true;

        outExport = {};
        for (uint32_t i = 0u; i < kSharedGlRingSize; ++i)
        {
            outExport.memHandles[i] = sharedGlSlots[i].memHandle;
            outExport.memSizes[i] = sharedGlSlots[i].memSize;
            outExport.vkReadySemHandles[i] = sharedGlSlots[i].readySemHandle;
            outExport.glDoneSemHandles[i] = sharedGlSlots[i].doneSemHandle;
            if (exportGuide)
            {
                outExport.flowGuideMemHandles[i] = sharedGlSlots[i].guideMemHandle;
                outExport.flowGuideMemSizes[i] = sharedGlSlots[i].guideMemSize;
            }
        }
        outExport.activeSlot = writeSlot;
        outExport.prevSlot = sharedGlPrevSlot;
        outExport.hasPrevSlot = sharedGlHasPrev;
        outExport.isNewFrame = true;
        outExport.signaledReady = true;
        outExport.needsGlReset = false;
        outExport.width = outW;
        outExport.height = outH;
        outExport.displayFbp = dispFbp;
        outExport.displayWidth = dispW;
        outExport.displayHeight = dispH;
        outExport.importGeneration = sharedGlGeneration;
        outExport.presentedTick = presentedTick;

        outExport.memHandle = outExport.memHandles[writeSlot];
        outExport.memSize = outExport.memSizes[writeSlot];
        outExport.vkReadySemHandle = outExport.vkReadySemHandles[writeSlot];
        outExport.glDoneSemHandle = outExport.glDoneSemHandles[writeSlot];
        outExport.generation = sharedGlGeneration;
        outExport.sourceFbp = srcFbp;
        outExport.usedPreferred = usedPreferred;
        outExport.dedicatedMemory = true;
        outExport.valid = true;
        if (exportGuide)
        {
            outExport.flowGuideWidth = wantGuideW;
            outExport.flowGuideHeight = wantGuideH;
            outExport.hasFlowGuide = true;
        }
        return true;
    }
#endif

    void invalidateAfterVramRestoreUnlocked()
    {
        clearPendingBatchesUnlocked();
        hasDeferredHalfQuad = false;
        deferredHalfQuad = {};
        deferredQuadCornerMask = 0u;

        if (ready)
        {
            for (size_t si = 0u; si < kInFlightSlots; ++si)
            {
                FrameSlot &fs = slots[si];
                if (fs.cmdRecording)
                {
                    if (fs.cmd != VK_NULL_HANDLE)
                    {
                        vkEndCommandBuffer(fs.cmd);
                        vkResetCommandBuffer(fs.cmd, 0u);
                    }
                    fs.cmdRecording = false;
                }
            }
            for (size_t si = 0u; si < kInFlightSlots; ++si)
            {
                FrameSlot &fs = slots[si];
                if (fs.fenceSubmitted)
                {
                    vkWaitForFences(device, 1u, &fs.fence, VK_TRUE, UINT64_MAX);
                    vkResetFences(device, 1u, &fs.fence);
                    fs.fenceSubmitted = false;
                }
            }
            if (queue && vkQueueWaitIdle)
                vkQueueWaitIdle(queue);
            else if (device && vkDeviceWaitIdle)
                vkDeviceWaitIdle(device);
            for (size_t si = 0u; si < kInFlightSlots; ++si)
                reclaimSlotResourcesUnlocked(static_cast<uint32_t>(si), true);

            destroyTargetsUnlocked();
            for (auto &kv : texImagePool)
            {
                for (auto &img : kv.second)
                    destroyAllocatedImage(img);
            }
            texImagePool.clear();
            texPoolCount = 0u;
            for (auto &slot : texCache)
            {
                destroyAllocatedImage(slot.img);
                slot = {};
            }
            texCacheMap.clear();
            texEvictCursor = 0u;
            resetPersistentTexDescsAfterWaitUnlocked();
            resetDecodeSeqCacheUnlocked();
        }

        colCpuSeq.fill(0u);
        colWriteSeq.fill(0u);
        gpuOwnedPageBits.fill(0ull);
        gpuOwnedColBits.fill(0ull);
        ctRangePages.fill(0ull);
        dirtyCtPages.fill(0ull);
        hasDirtyCt = false;
        lastMarkedCt = nullptr;
        globalCtWriteSeq = 0u;
        vramPopulatedPages.fill(true);
        ++vramMutationSeq;
        ++opSeq;
        vramDirtySinceTexFlush = false;
        resetLastTexCachesUnlocked();
        lastFast.valid = false;
        hasLastPresentCache = false;
        lastPresentFrame = {};
#if defined(_WIN32)
        hasLastSharedGlCache = false;
        lastSharedGlExport = {};
        sharedGlHasPrev = false;
        for (SharedGlSlot &slot : sharedGlSlots)
            slot.hasContent = false;
#endif
        vramHost.invalidateAfterVramRestore();
    }

    bool presentGpuTargetUnlocked(ColorTarget &ct, uint32_t dispW, uint32_t dispH,
                                uint32_t originX, uint32_t originY,
                                uint32_t dispFbp, uint32_t srcFbp, bool usedPreferred,
                                PresentationFrame &outFrame)
    {
        if (!readGpuTargetScaledRgbaUnlocked(ct, dispW, dispH, originX, originY, true,
                                             outFrame.pixels, outFrame.width, outFrame.height))
            return false;
        outFrame.displayFbp = dispFbp;
        outFrame.sourceFbp = srcFbp;
        outFrame.usedPreferred = usedPreferred;
        return true;
    }
};

GSVulkanBackend::GSVulkanBackend(uint32_t scaleFactor, uint32_t msaaSamples)
    : m_impl(std::make_unique<Impl>(scaleFactor, msaaSamples))
{
}

GSVulkanBackend::~GSVulkanBackend() = default;

bool GSVulkanBackend::isReady() const noexcept
{
    return m_impl && m_impl->ready;
}

const char *GSVulkanBackend::deviceName() const noexcept
{
    return (m_impl && !m_impl->deviceNameStr.empty()) ? m_impl->deviceNameStr.c_str() : "Unavailable";
}

uint32_t GSVulkanBackend::scaleFactor() const noexcept
{
    return m_impl ? m_impl->scale : 1u;
}

uint32_t GSVulkanBackend::horizontalScaleFactor() const noexcept
{
    return m_impl ? m_impl->scaleX : 1u;
}

void GSVulkanBackend::setScaleFactor(uint32_t scale)
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const uint32_t nextScale = clampScaleFactor(scale);
    const uint32_t maxDim = m_impl->ready ? m_impl->physProps.limits.maxImageDimension2D : 8192u;
    const uint32_t nextScaleX = computeScaleX(nextScale, m_impl->displayAspect, maxDim);
    if (nextScale == m_impl->scale && nextScaleX == m_impl->scaleX)
        return;
    if (m_impl->ready)
    {
        m_impl->syncAllDirtyTargetsToVramUnlocked();
        m_impl->destroyTargetsUnlocked();
    }
    m_impl->scale = nextScale;
    m_impl->scaleX = nextScaleX;
    m_impl->hasLastPresentCache = false;
}

uint32_t GSVulkanBackend::msaaSamples() const noexcept
{
    return m_impl ? m_impl->activeMsaaSamples : 1u;
}

uint32_t GSVulkanBackend::maxMsaaSamples() const noexcept
{
    return m_impl ? m_impl->maxSupportedMsaaSamples : 1u;
}

void GSVulkanBackend::setMsaaSamples(uint32_t samples)
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const uint32_t req = clampRequestedMsaa(samples);
    m_impl->requestedMsaaSamples = req;
    const uint32_t nextMsaa = resolveSupportedMsaa(req, m_impl->supportedMsaaMask);
    if (nextMsaa == m_impl->activeMsaaSamples)
        return;
    if (m_impl->ready)
    {
        m_impl->syncAllDirtyTargetsToVramUnlocked();
        m_impl->destroyTargetsUnlocked();
    }
    m_impl->activeMsaaSamples = nextMsaa;
    m_impl->hasLastPresentCache = false;
}

float GSVulkanBackend::displayAspectRatio() const noexcept
{
    return m_impl ? m_impl->displayAspect : kNativeDisplayAspect;
}

void GSVulkanBackend::setDisplayAspectRatio(float aspectRatio)
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const float clamped = (std::isfinite(aspectRatio) && aspectRatio >= 1.0f && aspectRatio <= 4.0f)
        ? aspectRatio
        : kNativeDisplayAspect;
    m_impl->displayAspect = clamped;
    const uint32_t maxDim = m_impl->ready ? m_impl->physProps.limits.maxImageDimension2D : 8192u;
    const uint32_t nextScaleX = computeScaleX(m_impl->scale, clamped, maxDim);
    if (nextScaleX == m_impl->scaleX)
        return;
    if (m_impl->ready)
    {
        m_impl->syncAllDirtyTargetsToVramUnlocked();
        m_impl->destroyTargetsUnlocked();
    }
    m_impl->scaleX = nextScaleX;
    m_impl->hasLastPresentCache = false;
}

bool GSVulkanBackend::mipmapsEnabled() const noexcept
{
    return m_impl ? m_impl->mipmapsEnabledFlag : false;
}

void GSVulkanBackend::setMipmapsEnabled(bool enabled)
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->mipmapsEnabledFlag == enabled)
        return;
    m_impl->mipmapsEnabledFlag = enabled;
    m_impl->lastFast.valid = false;
    m_impl->hasLastPresentCache = false;
#if defined(_WIN32)
    m_impl->hasLastSharedGlCache = false;
#endif
}

uint32_t GSVulkanBackend::anisotropyLevel() const noexcept
{
    return m_impl ? m_impl->activeAnisoLevel : 1u;
}

uint32_t GSVulkanBackend::maxAnisotropyLevel() const noexcept
{
    return m_impl ? m_impl->maxSupportedAniso : 1u;
}

void GSVulkanBackend::setAnisotropyLevel(uint32_t level)
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const uint32_t req = clampRequestedAniso(level);
    m_impl->requestedAnisoLevel = req;
    const uint32_t nextAniso = std::min(req, m_impl->maxSupportedAniso);
    if (nextAniso == m_impl->activeAnisoLevel)
        return;
    m_impl->activeAnisoLevel = nextAniso;
    m_impl->lastFast.valid = false;
    m_impl->hasLastPresentCache = false;
#if defined(_WIN32)
    m_impl->hasLastSharedGlCache = false;
#endif
}

void GSVulkanBackend::setTexturePackDirectory(const std::string &dir)
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->scanTexturePackDirUnlocked(dir);
}

void GSVulkanBackend::setTextureDumpDirectory(const std::string &dir)
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->configureTextureDumpDirUnlocked(dir);
}

std::string GSVulkanBackend::texturePackDirectory() const
{
    if (!m_impl)
        return {};
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->texPackDirStr;
}

std::string GSVulkanBackend::textureDumpDirectory() const
{
    if (!m_impl)
        return {};
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->texDumpDirStr;
}

size_t GSVulkanBackend::texturePackEntryCount() const noexcept
{
    if (!m_impl)
        return 0u;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->texPackFiles.size();
}

size_t GSVulkanBackend::texturePackLoadedCount() const noexcept
{
    if (!m_impl)
        return 0u;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->texPackLoadedCountVal;
}

size_t GSVulkanBackend::textureDumpedCount() const noexcept
{
    if (!m_impl)
        return 0u;
    m_impl->flushPngDumpQueue();
    return m_impl->texDumpedCountVal.load(std::memory_order_relaxed);
}

void GSVulkanBackend::flushPipelineCache()
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->ready)
        m_impl->savePipelineCacheUnlocked();
}

bool GSVulkanBackend::supportsSharedGlPresent() const noexcept
{
#if defined(_WIN32)
    return m_impl && m_impl->ready && m_impl->supportsWin32ExternalInterop;
#else
    return false;
#endif
}

void GSVulkanBackend::markSharedGlFrameConsumed(uint32_t slot) noexcept
{
#if defined(_WIN32)
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const uint32_t targetSlot = (slot < Impl::kSharedGlRingSize) ? slot : m_impl->sharedGlLastWriteSlot;
    if (targetSlot < Impl::kSharedGlRingSize &&
        m_impl->sharedGlSlots[targetSlot].doneSem != VK_NULL_HANDLE)
    {
        m_impl->sharedGlSlots[targetSlot].waitForGlDone = true;
        m_impl->sharedGlGlReleased = false;
    }
#else
    (void)slot;
#endif
}

void GSVulkanBackend::notifySharedGlObjectsReleased() noexcept
{
#if defined(_WIN32)
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->sharedGlGlReleased = true;
    for (auto &slot : m_impl->sharedGlSlots)
    {
        slot.waitForGlDone = false;
    }
#endif
}

void GSVulkanBackend::releaseSharedGlResources()
{
#if defined(_WIN32)
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->sharedGlGlReleased = true;
    m_impl->destroySharedGlResourcesUnlocked();
#endif
}

bool GSVulkanBackend::flowGuideEnabled() const noexcept
{
    return m_impl ? m_impl->flowGuideEnabledFlag : false;
}

bool GSVulkanBackend::hasFlowGuideResourcesAllocated() const noexcept
{
    if (!m_impl)
        return false;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->hasFlowGuideResourcesAllocatedUnlocked();
}

void GSVulkanBackend::setFlowGuideEnabled(bool enabled)
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->flowGuideEnabledFlag == enabled)
        return;
    m_impl->flowGuideEnabledFlag = enabled;
    m_impl->lastFast.valid = false;
    m_impl->hasLastPresentCache = false;
#if defined(_WIN32)
    m_impl->hasLastSharedGlCache = false;
#endif
    if (!m_impl->ready)
        return;

    m_impl->flushDeferredHalfQuadUnlocked();
    m_impl->recordPendingDrawsUnlocked();
    if (!enabled)
    {
        m_impl->submitAndWaitUnlocked();
        m_impl->destroyColorTargetFlowGuidesUnlocked();
        m_impl->destroyFlowGuidePipelinesUnlocked();
#if defined(_WIN32)
        bool anySharedGuide = false;
        for (const auto &s : m_impl->sharedGlSlots)
        {
            if (s.guideImg.image != VK_NULL_HANDLE || s.guideMemHandle != nullptr)
            {
                anySharedGuide = true;
                break;
            }
        }
        if (anySharedGuide && m_impl->sharedGlGlReleased)
            m_impl->destroySharedGlResourcesUnlocked();
#endif
    }
    else
    {
        bool anyUnsampledDt = false;
        for (const auto &kv : m_impl->depthTargets)
        {
            if (!kv.second.supportsSampling)
            {
                anyUnsampledDt = true;
                break;
            }
        }
        if (anyUnsampledDt && m_impl->supportsD32Sampled)
        {
            m_impl->submitAndWaitUnlocked();
            for (const auto &fb : m_impl->framebuffers)
            {
                if (fb.fb != VK_NULL_HANDLE && m_impl->device && vkDestroyFramebuffer)
                    vkDestroyFramebuffer(m_impl->device, fb.fb, nullptr);
            }
            m_impl->framebuffers.clear();
            for (auto &kv : m_impl->depthTargets)
            {
                if (kv.second.depthOnlyFb != VK_NULL_HANDLE && m_impl->device && vkDestroyFramebuffer)
                    vkDestroyFramebuffer(m_impl->device, kv.second.depthOnlyFb, nullptr);
                kv.second.depthOnlyFb = VK_NULL_HANDLE;
                m_impl->destroyAllocatedImage(kv.second.depth);
            }
            m_impl->depthTargets.clear();
            m_impl->dtLut.fill(nullptr);
        }
        for (auto &kv : m_impl->colorTargets)
        {
            kv.second.guideNeedsClear = true;
            kv.second.guideDepthDirty = false;
            kv.second.guideHasData = false;
            kv.second.has3dDrawThisFrame = false;
            kv.second.last3dZbpPages = UINT32_MAX;
        }
    }
}

bool GSVulkanBackend::readFlowGuideRgba(const GSPresentationRequest &request,
                                        std::vector<uint8_t> &outRgba,
                                        uint32_t &outW, uint32_t &outH)
{
    outRgba.clear();
    outW = 0u;
    outH = 0u;
    if (!m_impl)
        return false;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->ready || !m_impl->flowGuideEnabledFlag)
        return false;

    m_impl->flushDeferredHalfQuadUnlocked();
    m_impl->recordPendingDrawsUnlocked();

    auto resolveDisplayCt = [&](const GSFrameReg &disp) -> Impl::ColorTarget *
    {
        const uint32_t effFbw = std::max<uint32_t>(disp.fbw, 1u);
        if (Impl::ColorTarget *exact = m_impl->findColorTargetUnlocked(disp.fbp, effFbw, disp.psm))
            return exact;
        if (disp.psm == GS_PSM_CT32 || disp.psm == GS_PSM_CT24)
        {
            const uint8_t altPsm = (disp.psm == GS_PSM_CT32) ? GS_PSM_CT24 : GS_PSM_CT32;
            if (Impl::ColorTarget *alt = m_impl->findColorTargetUnlocked(disp.fbp, effFbw, altPsm))
                return alt;
        }
        Impl::ColorTarget *lutCt = m_impl->ctLut[disp.fbp & 0x1FFu];
        if (lutCt && (disp.fbw == 0u || lutCt->fbw == disp.fbw))
            return lutCt;
        return nullptr;
    };

    const bool en1 = (request.pmode & 0x1ull) != 0ull;
    const bool en2 = (request.pmode & 0x2ull) != 0ull;
    const GSFrameReg disp1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg disp2 = decodeDisplayFrame(request.dispfb2);
    uint32_t w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
    decodeDisplaySize(request.display1, w1, h1);
    decodeDisplaySize(request.display2, w2, h2);
    const bool valid1 = en1 && hasDisplaySetup(request.display1, disp1);
    const bool valid2 = en2 && hasDisplaySetup(request.display2, disp2);
    if (!valid1 && !valid2)
        return false;

    const bool mmod = ((request.pmode >> 5u) & 1ull) != 0ull;
    const bool slbg = ((request.pmode >> 7u) & 1ull) != 0ull;
    const uint32_t alp = static_cast<uint32_t>((request.pmode >> 8u) & 0xFFu);
    const bool use1 = valid1 && !(valid2 && mmod && alp == 0u && !slbg);
    const GSFrameReg disp = use1 ? disp1 : disp2;
    const uint64_t dispfbRaw = use1 ? request.dispfb1 : request.dispfb2;
    const uint32_t dispW = use1 ? w1 : w2;
    const uint32_t dispH = use1 ? h1 : h2;
    const uint32_t originX = static_cast<uint32_t>((dispfbRaw >> 32u) & 0x7FFu);
    const uint32_t originY = static_cast<uint32_t>((dispfbRaw >> 43u) & 0x7FFu);
    bool usedPref = false;
    GSFrameReg chosen = disp;
    if (request.hasPreferredSource && request.preferredDestFbp == disp.fbp)
    {
        chosen = request.preferredSource;
        usedPref = true;
    }
    Impl::ColorTarget *ct = resolveDisplayCt(chosen);
    if (!ct || !ct->initializedOnGpu || ct->gpuSeq == 0u)
        return false;

    if (!m_impl->beginCommandBufferUnlocked())
        return false;
    m_impl->flushFlowGuideDepthForTargetUnlocked(*ct);

    const uint32_t effOx = usedPref ? 0u : originX;
    const uint32_t effOy = usedPref ? 0u : originY;
    const uint32_t srcMaxW = (ct->guideImg.image != VK_NULL_HANDLE) ? ct->guideImg.width : ct->allocW;
    const uint32_t srcMaxH = (ct->guideImg.image != VK_NULL_HANDLE) ? ct->guideImg.height : ct->allocH;
    const uint32_t clOx = std::min<uint32_t>(effOx, srcMaxW > 1u ? srcMaxW - 1u : 0u);
    const uint32_t clOy = std::min<uint32_t>(effOy, srcMaxH > 1u ? srcMaxH - 1u : 0u);
    const uint32_t readW = std::min<uint32_t>(dispW, srcMaxW - clOx);
    const uint32_t readH = std::min<uint32_t>(dispH, srcMaxH - clOy);
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(readW) * static_cast<VkDeviceSize>(readH) * 4u;
    if (bytes == 0u || bytes > kSafeReadbackBytes)
        return false;

    outW = readW;
    outH = readH;
    outRgba.resize(static_cast<size_t>(bytes));
    if (!ct->guideHasData || ct->guideImg.image == VK_NULL_HANDLE)
    {
        const size_t pxCount = static_cast<size_t>(readW) * static_cast<size_t>(readH);
        for (size_t p = 0u; p < pxCount; ++p)
        {
            outRgba[p * 4u + 0u] = 0u;
            outRgba[p * 4u + 1u] = 0u;
            outRgba[p * 4u + 2u] = 0u;
            outRgba[p * 4u + 3u] = 255u;
        }
        return true;
    }

    m_impl->transitionImageUnlocked(ct->guideImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    VkBufferImageCopy bic{};
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    bic.imageOffset = {static_cast<int32_t>(clOx), static_cast<int32_t>(clOy), 0};
    bic.imageExtent = {readW, readH, 1u};
    vkCmdCopyImageToBuffer(m_impl->slots[m_impl->curSlot].cmd,
                           ct->guideImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           m_impl->readbackBuffer, 1u, &bic);

    const uint32_t submittedSlot = m_impl->curSlot;
    m_impl->submitCurrentSlotUnlocked(false);
    m_impl->reclaimSlotResourcesUnlocked(submittedSlot, true);
    std::memcpy(outRgba.data(), m_impl->readbackPtr, static_cast<size_t>(bytes));
    return true;
}

void GSVulkanBackend::invalidateAfterVramRestore()
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->invalidateAfterVramRestoreUnlocked();
}

void GSVulkanBackend::saveBackendState(std::vector<uint8_t> &out) const
{
    if (!m_impl)
        return;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->vramHost.saveBackendState(out);
}

bool GSVulkanBackend::loadBackendState(const uint8_t *data, size_t size, size_t &offset)
{
    if (!m_impl)
        return false;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->vramHost.loadBackendState(data, size, offset))
        return false;
    m_impl->invalidateAfterVramRestoreUnlocked();
    return true;
}

bool GSVulkanBackend::presentToSharedGlImage(const GSPresentationRequest &request, SharedGlFrameExport &outExport)
{
    outExport = {};
#if !defined(_WIN32)
    (void)request;
    return false;
#else
    if (!m_impl)
        return false;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->ready || !m_impl->supportsWin32ExternalInterop)
        return false;

    auto resolveDisplayCt = [&](const GSFrameReg &disp) -> Impl::ColorTarget *
    {
        const uint32_t effFbw = std::max<uint32_t>(disp.fbw, 1u);
        if (Impl::ColorTarget *exact = m_impl->findColorTargetUnlocked(disp.fbp, effFbw, disp.psm))
            return exact;
        if (disp.psm == GS_PSM_CT32 || disp.psm == GS_PSM_CT24)
        {
            const uint8_t altPsm = (disp.psm == GS_PSM_CT32) ? GS_PSM_CT24 : GS_PSM_CT32;
            if (Impl::ColorTarget *alt = m_impl->findColorTargetUnlocked(disp.fbp, effFbw, altPsm))
                return alt;
        }
        Impl::ColorTarget *lutCt = m_impl->ctLut[disp.fbp & 0x1FFu];
        if (lutCt && (disp.fbw == 0u || lutCt->fbw == disp.fbw))
            return lutCt;
        return nullptr;
    };

    const bool en1 = (request.pmode & 0x1ull) != 0ull;
    const bool en2 = (request.pmode & 0x2ull) != 0ull;
    const GSFrameReg disp1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg disp2 = decodeDisplayFrame(request.dispfb2);
    uint32_t w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
    decodeDisplaySize(request.display1, w1, h1);
    decodeDisplaySize(request.display2, w2, h2);
    const bool valid1 = en1 && hasDisplaySetup(request.display1, disp1);
    const bool valid2 = en2 && hasDisplaySetup(request.display2, disp2);

    auto computeDisplayKeyTargets = [&](Impl::ColorTarget *&outCt1, Impl::ColorTarget *&outCt2)
    {
        outCt1 = nullptr;
        outCt2 = nullptr;
        if (valid1 != valid2)
        {
            GSFrameReg chosen = valid1 ? disp1 : disp2;
            if (request.hasPreferredSource && request.preferredDestFbp == chosen.fbp)
                chosen = request.preferredSource;
            outCt1 = resolveDisplayCt(chosen);
        }
        else if (valid1 && valid2)
        {
            const bool mmod = ((request.pmode >> 5u) & 1ull) != 0ull;
            const bool slbg = ((request.pmode >> 7u) & 1ull) != 0ull;
            const uint32_t alp = static_cast<uint32_t>((request.pmode >> 8u) & 0xFFu);
            const uint32_t o1x = static_cast<uint32_t>((request.dispfb1 >> 32u) & 0x7FFu);
            const uint32_t o1y = static_cast<uint32_t>((request.dispfb1 >> 43u) & 0x7FFu);
            const uint32_t o2x = static_cast<uint32_t>((request.dispfb2 >> 32u) & 0x7FFu);
            const uint32_t o2y = static_cast<uint32_t>((request.dispfb2 >> 43u) & 0x7FFu);
            const bool sameSurfaceFieldAvg = !slbg && disp1.fbp == disp2.fbp && w1 == w2 && h1 == h2 &&
                                             o1x == o2x && std::abs(static_cast<int>(o1y) - static_cast<int>(o2y)) <= 1;
            if ((mmod && alp >= 255u) || sameSurfaceFieldAvg)
            {
                GSFrameReg chosen = disp1;
                if (request.hasPreferredSource && request.preferredDestFbp == chosen.fbp)
                    chosen = request.preferredSource;
                outCt1 = resolveDisplayCt(chosen);
            }
            else if (mmod && alp == 0u && !slbg)
            {
                outCt1 = resolveDisplayCt(disp2);
            }
            else
            {
                outCt1 = resolveDisplayCt(disp1);
                outCt2 = slbg ? nullptr : resolveDisplayCt(disp2);
            }
        }
    };

    auto populatePresentKey = [&](Impl::PresentCacheKey &key)
    {
        Impl::ColorTarget *kCt1 = nullptr;
        Impl::ColorTarget *kCt2 = nullptr;
        computeDisplayKeyTargets(kCt1, kCt2);
        const bool needSecond = (valid1 && valid2) && !(((request.pmode >> 7u) & 1ull) != 0ull) &&
                                !((((request.pmode >> 5u) & 1ull) != 0ull) &&
                                  (static_cast<uint32_t>((request.pmode >> 8u) & 0xFFu) >= 255u ||
                                   static_cast<uint32_t>((request.pmode >> 8u) & 0xFFu) == 0u));
        const bool trackedByTargets =
            !m_impl->hasDeferredHalfQuad &&
            (valid1 || valid2) &&
            (kCt1 != nullptr) &&
            (!needSecond || kCt2 != nullptr);
        if (trackedByTargets)
        {
            key.opSeq = 0u;
            key.vramMutationSeq = 0u;
            key.disp1GpuSeq = kCt1->gpuSeq;
            key.disp1CpuSeq = kCt1->cpuSeq ^ (kCt1->needsVramUpload ? (1ull << 63u) : 0ull);
            key.disp2GpuSeq = kCt2 ? kCt2->gpuSeq : 0u;
            key.disp2CpuSeq = kCt2 ? (kCt2->cpuSeq ^ (kCt2->needsVramUpload ? (1ull << 63u) : 0ull)) : 0u;
        }
        else
        {
            key.opSeq = m_impl->opSeq;
            key.vramMutationSeq = m_impl->vramMutationSeq;
            key.disp1GpuSeq = 0u;
            key.disp1CpuSeq = 0u;
            key.disp2GpuSeq = 0u;
            key.disp2CpuSeq = 0u;
        }
        key.scale = m_impl->scale;
        key.scaleX = m_impl->scaleX;
        key.msaaSamples = m_impl->activeMsaaSamples;
        key.mipmapsEnabled = m_impl->mipmapsEnabledFlag;
        key.anisotropyLevel = m_impl->activeAnisoLevel;
        key.texPackGen = m_impl->texPackGen;
        key.flowGuideEnabled = m_impl->flowGuideEnabledFlag;
        key.pmode = request.pmode;
        key.dispfb1 = request.dispfb1;
        key.dispfb2 = request.dispfb2;
        key.display1 = request.display1;
        key.display2 = request.display2;
        key.bgcolor = request.bgcolor;
        key.hasPreferredSource = request.hasPreferredSource;
        key.preferredDestFbp = request.preferredDestFbp;
        key.prefFbp = request.preferredSource.fbp;
        key.prefFbw = request.preferredSource.fbw;
        key.prefPsm = request.preferredSource.psm;
        key.ctx0Fbp = trackedByTargets ? 0u : request.contextFrames[0].fbp;
        key.ctx0Fbw = trackedByTargets ? 0u : request.contextFrames[0].fbw;
        key.ctx0Psm = trackedByTargets ? 0u : request.contextFrames[0].psm;
        key.ctx1Fbp = trackedByTargets ? 0u : request.contextFrames[1].fbp;
        key.ctx1Fbw = trackedByTargets ? 0u : request.contextFrames[1].fbw;
        key.ctx1Psm = trackedByTargets ? 0u : request.contextFrames[1].psm;
    };

    Impl::PresentCacheKey presentKey{};
    populatePresentKey(presentKey);

    // Fast path: if the displayed frontbuffer(s) have not changed since our last shared-GL
    // export (e.g. odd VSync of a 30 FPS double-buffered game while EE renders to the
    // backbuffer), return immediately WITHOUT splitting the backbuffer's render pass,
    // clobbering sharedGlPrevSlot with a duplicate frame, or submitting an extra VkQueueSubmit.
    if (m_impl->hasLastSharedGlCache &&
        m_impl->lastSharedGlKey == presentKey &&
        m_impl->hasValidSharedGlSlotsUnlocked(m_impl->flowGuideEnabledFlag) &&
        m_impl->lastSharedGlExport.valid)
    {
        outExport = m_impl->lastSharedGlExport;
        outExport.activeSlot = m_impl->sharedGlLastWriteSlot;
        outExport.prevSlot = m_impl->sharedGlPrevSlot;
        outExport.hasPrevSlot = m_impl->sharedGlHasPrev;
        outExport.isNewFrame = false;
        outExport.signaledReady = false;
        outExport.needsGlReset = false;
        outExport.presentedTick = request.vsyncTick;
        outExport.memHandle = outExport.memHandles[outExport.activeSlot];
        outExport.memSize = outExport.memSizes[outExport.activeSlot];
        outExport.vkReadySemHandle = outExport.vkReadySemHandles[outExport.activeSlot];
        outExport.glDoneSemHandle = outExport.glDoneSemHandles[outExport.activeSlot];
        outExport.generation = outExport.importGeneration;
        return true;
    }

    m_impl->recordPendingDrawsUnlocked();

    auto cacheAndReturn = [&]() -> bool
    {
        populatePresentKey(presentKey);
        m_impl->lastSharedGlKey = presentKey;
        m_impl->lastSharedGlExport = outExport;
        m_impl->hasLastSharedGlCache = true;
        return true;
    };

    auto trySingle = [&](const GSFrameReg &disp, uint64_t dispfbRaw, uint32_t w, uint32_t h, bool allowPreferred) -> bool
    {
        const uint32_t originX = static_cast<uint32_t>((dispfbRaw >> 32u) & 0x7FFu);
        const uint32_t originY = static_cast<uint32_t>((dispfbRaw >> 43u) & 0x7FFu);
        bool usedPref = false;
        GSFrameReg chosen = disp;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == disp.fbp)
        {
            chosen = request.preferredSource;
            usedPref = true;
        }
        Impl::ColorTarget *ct = resolveDisplayCt(chosen);
        const uint32_t effOx = usedPref ? 0u : originX;
        const uint32_t effOy = usedPref ? 0u : originY;
        const bool ctRowsValid = (ct && (!ct->needsVramUpload || ct->vramUploadMinY == 0u || (effOy + h) <= ct->vramUploadMinY));
        if (!ctRowsValid || !ct->initializedOnGpu || ct->gpuSeq == 0u || ct->gpuSeq < ct->cpuSeq)
            return false;
        const uint32_t physOffX = std::min<uint32_t>(effOx * m_impl->scaleX, ct->color.width > 1u ? ct->color.width - 1u : 0u);
        const uint32_t physOffY = std::min<uint32_t>(effOy * m_impl->scale, ct->color.height > 1u ? ct->color.height - 1u : 0u);
        const uint32_t outW = std::min<uint32_t>(w * m_impl->scaleX, ct->color.width - physOffX);
        const uint32_t outH = std::min<uint32_t>(h * m_impl->scale, ct->color.height - physOffY);
        uint32_t wantGuideW = 0u, wantGuideH = 0u;
        if (m_impl->flowGuideEnabledFlag && w > 0u && h > 0u)
            Impl::computeSharedFlowGuideDims(w, h, wantGuideW, wantGuideH);
        bool needsGlReset = false;
        if (!m_impl->ensureSharedGlTargetUnlocked(outW, outH, wantGuideW, wantGuideH, needsGlReset))
        {
            if (needsGlReset)
                outExport.needsGlReset = true;
            return false;
        }
        if (!m_impl->beginCommandBufferUnlocked())
            return false;
        m_impl->resolveMsaaColorIfDirtyUnlocked(*ct);
        if (!m_impl->copyImageToSharedGlUnlocked(ct->color, physOffX, physOffY, outW, outH,
                                                 w, h, disp.fbp, chosen.fbp, usedPref,
                                                 request.vsyncTick, outExport,
                                                 ct, effOx, effOy, w, h))
            return false;
        return cacheAndReturn();
    };

    if (valid1 != valid2)
    {
        return trySingle(valid1 ? disp1 : disp2, valid1 ? request.dispfb1 : request.dispfb2,
                         valid1 ? w1 : w2, valid1 ? h1 : h2, true);
    }
    if (valid1 && valid2)
    {
        const bool mmod = ((request.pmode >> 5u) & 1ull) != 0ull;
        const bool slbg = ((request.pmode >> 7u) & 1ull) != 0ull;
        const uint32_t alp = static_cast<uint32_t>((request.pmode >> 8u) & 0xFFu);
        const uint32_t o1x = static_cast<uint32_t>((request.dispfb1 >> 32u) & 0x7FFu);
        const uint32_t o1y = static_cast<uint32_t>((request.dispfb1 >> 43u) & 0x7FFu);
        const uint32_t o2x = static_cast<uint32_t>((request.dispfb2 >> 32u) & 0x7FFu);
        const uint32_t o2y = static_cast<uint32_t>((request.dispfb2 >> 43u) & 0x7FFu);
        const bool sameSurfaceFieldAvg = !slbg && disp1.fbp == disp2.fbp && w1 == w2 && h1 == h2 &&
                                         o1x == o2x && std::abs(static_cast<int>(o1y) - static_cast<int>(o2y)) <= 1;
        if ((mmod && alp >= 255u) || sameSurfaceFieldAvg)
            return trySingle(disp1, request.dispfb1, w1, h1, true);
        if (mmod && alp == 0u && !slbg)
            return trySingle(disp2, request.dispfb2, w2, h2, false);

        Impl::ColorTarget *ct1 = resolveDisplayCt(disp1);
        Impl::ColorTarget *ct2 = resolveDisplayCt(disp2);
        const bool ct1Ok = (ct1 && ct1->gpuSeq >= ct1->cpuSeq && ct1->gpuSeq > 0u &&
                            (!ct1->needsVramUpload || ct1->vramUploadMinY == 0u || (o1y + h1) <= ct1->vramUploadMinY));
        const bool ct2Ok = !slbg && (ct2 && ct2->gpuSeq >= ct2->cpuSeq && ct2->gpuSeq > 0u &&
                                     (!ct2->needsVramUpload || ct2->vramUploadMinY == 0u || (o2y + h2) <= ct2->vramUploadMinY));
        if (ct1Ok && ct1->initializedOnGpu && (slbg || (ct2Ok && ct2->initializedOnGpu)))
        {
            const uint32_t p1x = std::min<uint32_t>(o1x * m_impl->scaleX, ct1->color.width > 1u ? ct1->color.width - 1u : 0u);
            const uint32_t p1y = std::min<uint32_t>(o1y * m_impl->scale, ct1->color.height > 1u ? ct1->color.height - 1u : 0u);
            const uint32_t rw1 = std::min<uint32_t>(w1 * m_impl->scaleX, ct1->color.width - p1x);
            const uint32_t rh1 = std::min<uint32_t>(h1 * m_impl->scale, ct1->color.height - p1y);
            uint32_t rw2 = rw1;
            uint32_t rh2 = rh1;
            if (!slbg)
            {
                const uint32_t p2x = std::min<uint32_t>(o2x * m_impl->scaleX, ct2->color.width > 1u ? ct2->color.width - 1u : 0u);
                const uint32_t p2y = std::min<uint32_t>(o2y * m_impl->scale, ct2->color.height > 1u ? ct2->color.height - 1u : 0u);
                rw2 = std::min<uint32_t>(w2 * m_impl->scaleX, ct2->color.width - p2x);
                rh2 = std::min<uint32_t>(h2 * m_impl->scale, ct2->color.height - p2y);
            }
            const uint32_t preOutW = std::max(rw1, rw2);
            const uint32_t preOutH = std::max(rh1, rh2);
            const VkDeviceSize preBytes = static_cast<VkDeviceSize>(preOutW) * static_cast<VkDeviceSize>(preOutH) * 4u;
            if (preBytes == 0u || preBytes > kSafeReadbackBytes)
                return false;

            uint32_t wantGuideW = 0u, wantGuideH = 0u;
            if (m_impl->flowGuideEnabledFlag && w1 > 0u && h1 > 0u)
                Impl::computeSharedFlowGuideDims(w1, h1, wantGuideW, wantGuideH);
            bool needsGlReset = false;
            if (!m_impl->ensureSharedGlTargetUnlocked(preOutW, preOutH, wantGuideW, wantGuideH, needsGlReset))
            {
                if (needsGlReset)
                    outExport.needsGlReset = true;
                return false;
            }

            uint32_t outW = 0u, outH = 0u;
            if (m_impl->renderPresentCompositeImageUnlocked(*ct1, ct2,
                                                            w1, h1, o1x, o1y,
                                                            w2, h2, o2x, o2y,
                                                            slbg, mmod, alp, request.bgcolor,
                                                            outW, outH) &&
                m_impl->copyImageToSharedGlUnlocked(m_impl->presentCompositeImg, 0u, 0u, outW, outH,
                                                    slbg ? w1 : std::max(w1, w2),
                                                    slbg ? h1 : std::max(h1, h2),
                                                    disp1.fbp, disp1.fbp, false,
                                                    request.vsyncTick, outExport,
                                                    ct1, o1x, o1y, w1, h1))
            {
                return cacheAndReturn();
            }
        }
    }
    return false;
#endif
}

void GSVulkanBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->vram == vram && m_impl->vramSize == vramSize && vram != nullptr)
        return;
    m_impl->vram = vram;
    m_impl->vramSize = vramSize;
    m_impl->vramHost.Initialize(vram, vramSize);
    if (m_impl->ready)
    {
        m_impl->recordPendingDrawsUnlocked();
        m_impl->submitAndWaitUnlocked();
        m_impl->destroyTargetsUnlocked();
    }
    m_impl->clearPendingBatchesUnlocked();
    m_impl->vramPopulatedPages.fill(false);
    m_impl->colCpuSeq.fill(0u);
    m_impl->colWriteSeq.fill(0u);
    m_impl->lastMarkedCt = nullptr;
    m_impl->globalCtWriteSeq = 0u;
    m_impl->opSeq = 1u;
    ++m_impl->vramMutationSeq;
    m_impl->vramDirtySinceTexFlush = false;
    m_impl->resetDecodeSeqCacheUnlocked();
    m_impl->resetLastTexCachesUnlocked();
    m_impl->lastFast.valid = false;
    m_impl->hasLastPresentCache = false;
    m_impl->lastPresentFrame = {};
#if defined(_WIN32)
    m_impl->hasLastSharedGlCache = false;
    m_impl->lastSharedGlExport = {};
    m_impl->sharedGlHasPrev = false;
    for (auto &slot : m_impl->sharedGlSlots)
        slot.hasContent = false;
#endif
}

void GSVulkanBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->vramHost.Reset();
    m_impl->clearPendingBatchesUnlocked();
    m_impl->vramPopulatedPages.fill(false);
    m_impl->colCpuSeq.fill(0u);
    m_impl->colWriteSeq.fill(0u);
    m_impl->lastMarkedCt = nullptr;
    m_impl->globalCtWriteSeq = 0u;
    if (m_impl->ready)
    {
        m_impl->submitAndWaitUnlocked();
        m_impl->destroyTargetsUnlocked();
        for (auto &kv : m_impl->texImagePool)
        {
            for (auto &img : kv.second)
                m_impl->destroyAllocatedImage(img);
        }
        m_impl->texImagePool.clear();
        m_impl->texPoolCount = 0u;
        for (auto &slot : m_impl->texCache)
        {
            m_impl->destroyAllocatedImage(slot.img);
            slot = {};
        }
        m_impl->texCacheMap.clear();
        m_impl->texEvictCursor = 0u;
        m_impl->resetPersistentTexDescsAfterWaitUnlocked();
    }
    m_impl->opSeq = 1u;
    ++m_impl->vramMutationSeq;
    m_impl->vramDirtySinceTexFlush = false;
    m_impl->resetDecodeSeqCacheUnlocked();
    m_impl->resetLastTexCachesUnlocked();
    m_impl->lastFast.valid = false;
    m_impl->hasDeferredHalfQuad = false;
    m_impl->hasLastPresentCache = false;
    m_impl->lastPresentFrame = {};
#if defined(_WIN32)
    m_impl->hasLastSharedGlCache = false;
    m_impl->lastSharedGlExport = {};
    m_impl->sharedGlHasPrev = false;
    for (auto &slot : m_impl->sharedGlSlots)
        slot.hasContent = false;
#endif
}

void GSVulkanBackend::Submit(const GSPrimitiveBatch &batch)
{
    VkScopedProf pf(g_profVkSubmitUs, g_profVkSubmitCalls);
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->ready)
    {
        m_impl->vramHost.Submit(batch);
        return;
    }
    m_impl->submitOrPairHalfQuadUnlocked(batch);
}

void GSVulkanBackend::SubmitTriangles(const GSDrawState &state, const GSVertex *triVerts, uint32_t triCount)
{
    if (!triVerts || triCount == 0u)
        return;
    VkScopedProf pf(g_profVkSubmitUs, g_profVkSubmitCalls);
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->ready)
    {
        m_impl->vramHost.SubmitTriangles(state, triVerts, triCount);
        return;
    }

    auto &impl = *m_impl;
    uint32_t idx = 0u;
    bool seededTwoPassInThisStrip = false;
    GSPrimitiveBatch single{};
    single.vertexCount = 3u;
    single.state = state;

    while (idx < triCount)
    {
        // Fast batched triangle path: emit an entire same-state mesh strip under a single
        // mutex acquisition, single draw-state validation, and single GPU-owned rect update.
        // For single-pass meshes, coalesce directly into pendingDraws.back().
        // For two-pass AFAIL=FB_ONLY strips (opaque core pass0 + translucent fringe pass1),
        // emit one pass0 + one pass1 draw per strip (strictly preserving inter-strip order).
        const auto &lf = impl.lastFast;
        const bool twoPassBatchOk = (!lf.twoPass) || lf.twoPassFbOnly;
        bool canFastBulk =
            !impl.hasDeferredHalfQuad &&
            lf.valid &&
            lf.batchGen == impl.pendingBatchGen &&
            lf.mutationSeq == impl.vramMutationSeq &&
            !lf.isSprite &&
            twoPassBatchOk &&
            (!lf.checkUvBounds || !impl.hasDirtyCt) &&
            !impl.pendingDraws.empty() &&
            impl.sameDrawState(state, lf.state);

        int32_t scX0 = 0, scY0 = 0, scX1 = -1, scY1 = -1;
        if (canFastBulk && lf.writesFb && lf.ct)
        {
            scX0 = std::max<int32_t>(0, lf.state.context.scissor.x0);
            scY0 = std::max<int32_t>(0, lf.state.context.scissor.y0);
            scX1 = std::min<int32_t>(static_cast<int32_t>(lf.rtW) - 1, lf.state.context.scissor.x1);
            scY1 = std::min<int32_t>(static_cast<int32_t>(lf.rtH) - 1, lf.state.context.scissor.y1);
            if (lf.hasTex && lf.texPagesValid &&
                static_cast<int32_t>(lf.ct->drawnMaxY) <= scY1 && scX1 >= scX0 && scY1 >= scY0)
            {
                const uint32_t maxCandY = std::clamp<uint32_t>(static_cast<uint32_t>(scY1 + 1), 32u, lf.ct->logicalH);
                const uint32_t maxPages = impl.computeTargetPageCount(lf.ct->fbw, maxCandY, lf.ct->psm);
                if (maxPages > lf.ct->pageCount &&
                    impl.pageSpansOverlap(lf.ct->fbpPages, lf.ct->fbpPages + maxPages,
                                          lf.texStartPage, lf.texEndPage))
                {
                    canFastBulk = false;
                }
            }
        }

        uint32_t chunk = 0u;
        if (canFastBulk)
        {
            const size_t curVerts = impl.pendingVerts.size();
            const uint32_t maxRoomTris = (curVerts < 262144u)
                                             ? static_cast<uint32_t>((262144u - curVerts + 2u) / 3u)
                                             : 1u;
            chunk = std::min<uint32_t>(triCount - idx, std::max<uint32_t>(1u, maxRoomTris));
            if (lf.checkAlphaOver80 || lf.checkVertAlphaRange)
            {
                const bool iipCheck = state.prim.iip;
                const uint8_t loA = lf.minAllowedVertA;
                const uint8_t hiA = lf.maxAllowedVertA;
                const GSVertex *p = triVerts + static_cast<size_t>(idx) * 3u;
                uint32_t okTris = 0u;
                if (iipCheck)
                {
                    for (; okTris < chunk; ++okTris, p += 3u)
                    {
                        const uint8_t a0 = p[0].a, a1 = p[1].a, a2 = p[2].a;
                        if (a0 < loA || a0 > hiA || a1 < loA || a1 > hiA || a2 < loA || a2 > hiA)
                            break;
                    }
                }
                else
                {
                    for (; okTris < chunk; ++okTris, p += 3u)
                    {
                        const uint8_t a2 = p[2].a;
                        if (a2 < loA || a2 > hiA)
                            break;
                    }
                }
                chunk = okTris;
                if (chunk == 0u)
                    canFastBulk = false;
            }
        }

        if (!canFastBulk)
        {
            single.vertices[0] = triVerts[idx * 3u + 0u];
            single.vertices[1] = triVerts[idx * 3u + 1u];
            single.vertices[2] = triVerts[idx * 3u + 2u];
            impl.submitOrPairHalfQuadUnlocked(single);
            seededTwoPassInThisStrip = (impl.lastFast.valid && impl.lastFast.twoPass && impl.lastFast.twoPassFbOnly);
            ++idx;
            continue;
        }

        const size_t curVerts = impl.pendingVerts.size();
        const uint32_t addVerts = chunk * 3u;
        impl.pendingVerts.resize(curVerts + addVerts);
        VkGsVertex *dst = impl.pendingVerts.data() + curVerts;

        const float ofx = lf.ofx;
        const float ofy = lf.ofy;
        const uint32_t zMask = lf.zMask;
        const double invZMax = lf.invZMax;
        const bool iip = state.prim.iip;
        const bool tme = state.prim.tme;
        const bool fst = state.prim.fst;

        float stripMinX = 1.0e30f;
        float stripMaxX = -1.0e30f;
        float stripMinY = 1.0e30f;
        float stripMaxY = -1.0e30f;
        uint8_t stripMaxVertA = 0u;

        auto fillVert = [&](VkGsVertex &out, const GSVertex &src, const GSVertex &colorSrc) noexcept
        {
            const float x = src.x - ofx;
            const float y = src.y - ofy;
            out.x = x;
            out.y = y;
            if (x < stripMinX) stripMinX = x;
            if (x > stripMaxX) stripMaxX = x;
            if (y < stripMinY) stripMinY = y;
            if (y > stripMaxY) stripMaxY = y;
            const double zVal = static_cast<double>(static_cast<uint32_t>(std::max(0.0, src.z)) & zMask);
            out.z = static_cast<float>(std::clamp(zVal * invZMax, 0.0, 1.0));
            out.rgba = packVertexRgba(colorSrc.r, colorSrc.g, colorSrc.b, colorSrc.a);
            if (tme)
            {
                if (fst)
                {
                    out.s = static_cast<float>(src.u) * (1.0f / 16.0f);
                    out.t = static_cast<float>(src.v) * (1.0f / 16.0f);
                    out.q = 1.0f;
                }
                else
                {
                    out.s = src.s;
                    out.t = src.t;
                    out.q = src.q;
                }
            }
            else
            {
                out.s = 0.0f;
                out.t = 0.0f;
                out.q = 1.0f;
            }
            out.fog = static_cast<float>(src.fog) * (1.0f / 255.0f);
        };

        const GSVertex *srcPtr = triVerts + static_cast<size_t>(idx) * 3u;
        for (uint32_t t = 0u; t < chunk; ++t, srcPtr += 3u, dst += 3u)
        {
            const GSVertex &v0 = srcPtr[0];
            const GSVertex &v1 = srcPtr[1];
            const GSVertex &v2 = srcPtr[2];
            if (iip)
            {
                fillVert(dst[0], v0, v0);
                fillVert(dst[1], v1, v1);
                fillVert(dst[2], v2, v2);
                const uint8_t ta = std::max({v0.a, v1.a, v2.a});
                if (ta > stripMaxVertA) stripMaxVertA = ta;
            }
            else
            {
                fillVert(dst[0], v0, v2);
                fillVert(dst[1], v1, v2);
                fillVert(dst[2], v2, v2);
                if (v2.a > stripMaxVertA) stripMaxVertA = v2.a;
            }
        }

        const bool isTwoPassEmit = lf.twoPass;
        if (!isTwoPassEmit)
        {
            impl.pendingDraws.back().vertexCount += addVerts;
        }
        else
        {
            const size_t nDraws = impl.pendingDraws.size();
            const bool canExtendThisStrip =
                seededTwoPassInThisStrip && nDraws >= 2u &&
                impl.pendingDraws[nDraws - 2u].firstVertex == impl.pendingDraws[nDraws - 1u].firstVertex &&
                (impl.pendingDraws[nDraws - 2u].firstVertex + impl.pendingDraws[nDraws - 2u].vertexCount) == curVerts;
            if (canExtendThisStrip)
            {
                impl.pendingDraws[nDraws - 2u].vertexCount += addVerts;
                impl.pendingDraws[nDraws - 1u].vertexCount += addVerts;
            }
            else
            {
                Impl::DrawCmdItem d0 = lf.pass0;
                d0.firstVertex = static_cast<uint32_t>(curVerts);
                d0.vertexCount = addVerts;
                Impl::DrawCmdItem d1 = lf.pass1;
                d1.firstVertex = static_cast<uint32_t>(curVerts);
                d1.vertexCount = addVerts;
                impl.pendingDraws.push_back(std::move(d0));
                impl.pendingDraws.push_back(std::move(d1));
                seededTwoPassInThisStrip = true;
            }
        }

        if (lf.writesFb && lf.ct && scX1 >= scX0 && scY1 >= scY0 &&
            stripMaxX > static_cast<float>(scX0) && stripMinX < static_cast<float>(scX1 + 1) &&
            stripMaxY > static_cast<float>(scY0) && stripMinY < static_cast<float>(scY1 + 1))
        {
            const int32_t px0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(stripMinX)), scX0, scX1);
            const int32_t py0 = std::clamp<int32_t>(static_cast<int32_t>(std::floor(stripMinY)), scY0, scY1);
            const int32_t px1 = std::clamp<int32_t>(std::max<int32_t>(px0, static_cast<int32_t>(std::ceil(stripMaxX)) - 1), scX0, scX1);
            const int32_t py1 = std::clamp<int32_t>(std::max<int32_t>(py0, static_cast<int32_t>(std::ceil(stripMaxY)) - 1), scY0, scY1);
            lf.ct->gpuSeq = ++impl.opSeq;
            if (isTwoPassEmit && impl.pendingDraws.size() >= 2u)
            {
                auto &d0 = impl.pendingDraws[impl.pendingDraws.size() - 2u];
                auto &d1 = impl.pendingDraws.back();
                d0.drawOpSeq = std::max(d0.drawOpSeq, lf.ct->gpuSeq);
                d1.drawOpSeq = std::max(d1.drawOpSeq, lf.ct->gpuSeq);
            }
            else
            {
                impl.pendingDraws.back().drawOpSeq = std::max(impl.pendingDraws.back().drawOpSeq, lf.ct->gpuSeq);
            }
            if (lf.ctAlphaWritable)
            {
                uint8_t fastSrcMaxA = stripMaxVertA;
                if (lf.hasTex && lf.tcc != 0u)
                {
                    switch (lf.tfx & 3u)
                    {
                    case 0u:
                        fastSrcMaxA = static_cast<uint8_t>(std::min<uint32_t>(
                            (static_cast<uint32_t>(lf.fixedTexMaxA) * static_cast<uint32_t>(stripMaxVertA)) >> 7u, 255u));
                        break;
                    case 1u:
                    case 3u:
                        fastSrcMaxA = lf.fixedTexMaxA;
                        break;
                    case 2u:
                        fastSrcMaxA = static_cast<uint8_t>(std::min<uint32_t>(
                            static_cast<uint32_t>(lf.fixedTexMaxA) + static_cast<uint32_t>(stripMaxVertA), 255u));
                        break;
                    }
                }
                const uint8_t effOutA = lf.fbaOn ? static_cast<uint8_t>(fastSrcMaxA > 0u ? 0xFFu : 0x80u) : fastSrcMaxA;
                lf.ct->maxAlpha = std::max(lf.ct->maxAlpha, effOutA);
            }
            impl.markCtGpuOwnedRectUnlocked(*lf.ct, static_cast<uint32_t>(px0), static_cast<uint32_t>(py0),
                                            static_cast<uint32_t>(px1 - px0 + 1), static_cast<uint32_t>(py1 - py0 + 1));
            const uint32_t newDrawMaxY = static_cast<uint32_t>(py1 + 1);
            if (isTwoPassEmit && impl.pendingDraws.size() >= 2u)
            {
                auto &d0 = impl.pendingDraws[impl.pendingDraws.size() - 2u];
                auto &d1 = impl.pendingDraws.back();
                d0.drawMaxY = std::max(d0.drawMaxY, newDrawMaxY);
                d1.drawMaxY = std::max(d1.drawMaxY, newDrawMaxY);
                impl.orPageRange(impl.pendingWritePages, d1.fbpPages,
                                 impl.computeTargetPageCount(d1.fbw, d1.drawMaxY, d1.fpsm));
            }
            else
            {
                impl.pendingDraws.back().drawMaxY = std::max(impl.pendingDraws.back().drawMaxY, newDrawMaxY);
                impl.orPageRange(impl.pendingWritePages, impl.pendingDraws.back().fbpPages,
                                 impl.computeTargetPageCount(impl.pendingDraws.back().fbw, impl.pendingDraws.back().drawMaxY, impl.pendingDraws.back().fpsm));
            }
        }

        idx += chunk;
        if (impl.pendingVerts.size() >= 262144u || impl.pendingDraws.size() >= 8192u)
        {
            impl.recordPendingDrawsUnlocked();
            impl.lastFast.valid = false;
            seededTwoPassInThisStrip = false;
        }
    }
}

void GSVulkanBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const bool isIndexed = (tex0.psm == GS_PSM_T8 || tex0.psm == GS_PSM_T4 ||
                            tex0.psm == GS_PSM_T8H || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH);
    if (!isIndexed || tex0.cld == 0u || tex0.cld >= 6u)
        return;

    // If CLUT source overlaps GPU-owned blocks of a dirty color target, read it back first
    if (m_impl->ready)
    {
        m_impl->flushDeferredHalfQuadUnlocked();
        const bool fourBit = (tex0.psm == GS_PSM_T4 || tex0.psm == GS_PSM_T4HL || tex0.psm == GS_PSM_T4HH);
        const uint32_t cbw = (tex0.csm == 0u) ? 1u : (texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u);
        const uint32_t cx0 = (tex0.csm == 0u) ? 0u : (static_cast<uint32_t>(texclut.cou) << 4u);
        const uint32_t cy0 = (tex0.csm == 0u) ? 0u : static_cast<uint32_t>(texclut.cov);
        const uint32_t cw = (tex0.csm == 0u) ? (fourBit ? 8u : 16u) : (fourBit ? 16u : 256u);
        const uint32_t ch = (tex0.csm == 0u) ? (fourBit ? 2u : 16u) : 1u;
        const Impl::CpuWriteSpan clutSp = Impl::computeCpuWriteSpan(tex0.cbp, cbw, cw, ch, tex0.cpsm, cx0, cy0);
        if (m_impl->hasDirtyCt && Impl::pageSpanHitsBits(m_impl->gpuOwnedPageBits, clutSp.startPage, clutSp.endPage))
        {
            std::vector<Impl::ColorTarget *> syncTargets;
            for (auto &kv : m_impl->colorTargets)
            {
                auto &ct = kv.second;
                if (ct.gpuSeq > ct.syncedGpuSeq &&
                    Impl::pageSpansOverlap(clutSp.startPage, clutSp.endPage, ct.fbpPages, ct.fbpPages + ct.pageCount) &&
                    m_impl->rectHasGpuOwnedColumnUnlocked(ct, tex0.cbp, cbw, tex0.cpsm, cx0, cy0, cw, ch))
                {
                    syncTargets.push_back(&ct);
                }
            }
            if (!syncTargets.empty())
            {
                std::sort(syncTargets.begin(), syncTargets.end(), [](const Impl::ColorTarget *a, const Impl::ColorTarget *b) noexcept {
                    return a->gpuSeq < b->gpuSeq;
                });
                if (!m_impl->pendingDraws.empty())
                    m_impl->recordPendingDrawsUnlocked();
                for (Impl::ColorTarget *ct : syncTargets)
                    m_impl->readTargetRegionToVramUnlocked(*ct, true);
            }
        }
    }
    m_impl->vramHost.LoadClut(tex0, texclut);
    if (m_impl->ready)
        ++m_impl->vramMutationSeq;
}

void GSVulkanBackend::BeginTransfer(const GSTransferCommand &command)
{
    VkScopedProf pf(g_profVkBeginTxUs, g_profVkBeginTxCalls);
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->ready)
        m_impl->flushDeferredHalfQuadUnlocked();
    if (m_impl->ready && (command.direction == 1u || command.direction == 2u) && m_impl->hasDirtyCt)
    {
        const Impl::CpuWriteSpan srcSp = Impl::computeCpuWriteSpan(command.bitbltbuf.sbp,
                                                                     std::max<uint32_t>(command.bitbltbuf.sbw, 1u),
                                                                     command.trxreg.rrw,
                                                                     command.trxreg.rrh,
                                                                     command.bitbltbuf.spsm,
                                                                     command.trxpos.ssax,
                                                                     command.trxpos.ssay);
        if (srcSp.valid && Impl::pageSpanHitsBits(m_impl->gpuOwnedPageBits, srcSp.startPage, srcSp.endPage))
        {
            std::vector<Impl::ColorTarget *> syncTargets;
            for (auto &kv : m_impl->colorTargets)
            {
                auto &ct = kv.second;
                if (ct.gpuSeq > ct.syncedGpuSeq &&
                    Impl::pageSpansOverlap(srcSp.startPage, srcSp.endPage, ct.fbpPages, ct.fbpPages + ct.pageCount) &&
                    m_impl->rectHasGpuOwnedColumnUnlocked(ct, srcSp.startBlock, srcSp.bw, srcSp.psm,
                                                          srcSp.dsax, srcSp.dsay, srcSp.width, srcSp.height))
                {
                    syncTargets.push_back(&ct);
                }
            }
            if (!syncTargets.empty())
            {
                std::sort(syncTargets.begin(), syncTargets.end(), [](const Impl::ColorTarget *a, const Impl::ColorTarget *b) noexcept {
                    return a->gpuSeq < b->gpuSeq;
                });
                m_impl->recordPendingDrawsUnlocked();
                for (Impl::ColorTarget *ct : syncTargets)
                    m_impl->readTargetRegionToVramUnlocked(*ct);
            }
        }
    }
    Impl::CpuWriteSpan dstSp{};
    if (m_impl->ready && command.direction == 2u)
    {
        dstSp = Impl::computeCpuWriteSpan(command.bitbltbuf.dbp,
                                          std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                                          command.trxreg.rrw,
                                          command.trxreg.rrh,
                                          command.bitbltbuf.dpsm,
                                          command.trxpos.dsax,
                                          command.trxpos.dsay);
        m_impl->prepareCpuVramWriteUnlocked(dstSp, true, true);
    }
    m_impl->vramHost.BeginTransfer(command);
    if (m_impl->ready && command.direction == 2u)
    {
        ++m_impl->vramMutationSeq;
        m_impl->vramDirtySinceTexFlush = true;
        m_impl->finishCpuVramWriteUnlocked(dstSp, true, true);
    }
}

void GSVulkanBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    VkScopedProf pf(g_profVkUploadImgUs, g_profVkUploadImgCalls);
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->ready)
    {
        const GSTransferCommand &cmd = m_impl->vramHost.currentTransferCommand();
        Impl::CpuWriteSpan sp{};
        bool wholeTransferRect = false;
        bool singleShotComplete = false;
        if (cmd.direction == 0u)
        {
            sp = Impl::computeCpuWriteSpan(cmd.bitbltbuf.dbp,
                                           std::max<uint32_t>(cmd.bitbltbuf.dbw, 1u),
                                           cmd.trxreg.rrw,
                                           cmd.trxreg.rrh,
                                           cmd.bitbltbuf.dpsm,
                                           cmd.trxpos.dsax,
                                           cmd.trxpos.dsay);
            const uint32_t bpp = static_cast<uint32_t>(
                GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(cmd.bitbltbuf.dpsm)));
            const uint64_t expectedBytes =
                (static_cast<uint64_t>(cmd.trxreg.rrw) * static_cast<uint64_t>(cmd.trxreg.rrh) * static_cast<uint64_t>(bpp) + 7ull) / 8ull;
            const uint32_t copiedBefore = m_impl->vramHost.GetTransferSnapshot().copiedPixels;
            singleShotComplete = (copiedBefore == 0u && bpp > 0u && expectedBytes > 0ull &&
                                  static_cast<uint64_t>(sizeBytes) >= expectedBytes);
            wholeTransferRect = (bpp > 0u && expectedBytes > 0ull &&
                (static_cast<uint64_t>(sizeBytes) >= expectedBytes ||
                 Impl::isWholeColumnWriteRect(sp.psm, sp.dsax, sp.dsay, sp.width, sp.height) ||
                 (sp.psm == GS_PSM_CT24 && (sp.dsax & 7u) == 0u && (sp.dsay & 1u) == 0u &&
                  (sp.width & 7u) == 0u && (sp.height & 1u) == 0u)));
            if (copiedBefore == 0u)
                m_impl->prepareCpuVramWriteUnlocked(sp, wholeTransferRect, singleShotComplete);
        }
        m_impl->vramHost.UploadImage(data, sizeBytes);
        if (cmd.direction == 0u)
        {
            ++m_impl->vramMutationSeq;
            m_impl->vramDirtySinceTexFlush = true;
            m_impl->finishCpuVramWriteUnlocked(sp, wholeTransferRect, singleShotComplete);
        }
        return;
    }
    m_impl->vramHost.UploadImage(data, sizeBytes);
}

void GSVulkanBackend::Flush()
{
    VkScopedProf pf(g_profVkFlushSyncUs, g_profVkFlushSyncCalls);
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->ready)
        m_impl->recordPendingDrawsUnlocked();
    else
        m_impl->vramHost.Flush();
}

void GSVulkanBackend::TextureFlush()
{
    VkScopedProf pf(g_profVkFlushSyncUs, g_profVkFlushSyncCalls);
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->ready)
        m_impl->flushDeferredHalfQuadUnlocked();
    if (m_impl->ready && m_impl->vramDirtySinceTexFlush)
    {
        ++m_impl->vramMutationSeq;
        m_impl->vramDirtySinceTexFlush = false;
    }
    m_impl->vramHost.TextureFlush();
}

void GSVulkanBackend::Sync(GSSyncReason reason)
{
    VkScopedProf pf(g_profVkFlushSyncUs, g_profVkFlushSyncCalls);
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->ready)
    {
        m_impl->vramHost.Sync(reason);
        return;
    }
    if (reason == GSSyncReason::Reset ||
        reason == GSSyncReason::LocalToHost ||
        reason == GSSyncReason::DebugReadback)
    {
        m_impl->syncAllDirtyTargetsToVramUnlocked();
        return;
    }
    m_impl->recordPendingDrawsUnlocked();
}

PresentationFrame GSVulkanBackend::Present(const GSPresentationRequest &request)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->ready)
        return m_impl->vramHost.presentFromLocalMemory(request);

    m_impl->recordPendingDrawsUnlocked();

    Impl::PresentCacheKey presentKey{};
    presentKey.opSeq = m_impl->opSeq;
    presentKey.vramMutationSeq = m_impl->vramMutationSeq;
    presentKey.scale = m_impl->scale;
    presentKey.scaleX = m_impl->scaleX;
    presentKey.msaaSamples = m_impl->activeMsaaSamples;
    presentKey.mipmapsEnabled = m_impl->mipmapsEnabledFlag;
    presentKey.anisotropyLevel = m_impl->activeAnisoLevel;
    presentKey.texPackGen = m_impl->texPackGen;
    presentKey.flowGuideEnabled = m_impl->flowGuideEnabledFlag;
    presentKey.pmode = request.pmode;
    presentKey.dispfb1 = request.dispfb1;
    presentKey.dispfb2 = request.dispfb2;
    presentKey.display1 = request.display1;
    presentKey.display2 = request.display2;
    presentKey.bgcolor = request.bgcolor;
    presentKey.hasPreferredSource = request.hasPreferredSource;
    presentKey.preferredDestFbp = request.preferredDestFbp;
    presentKey.prefFbp = request.preferredSource.fbp;
    presentKey.prefFbw = request.preferredSource.fbw;
    presentKey.prefPsm = request.preferredSource.psm;
    presentKey.ctx0Fbp = request.contextFrames[0].fbp;
    presentKey.ctx0Fbw = request.contextFrames[0].fbw;
    presentKey.ctx0Psm = request.contextFrames[0].psm;
    presentKey.ctx1Fbp = request.contextFrames[1].fbp;
    presentKey.ctx1Fbw = request.contextFrames[1].fbw;
    presentKey.ctx1Psm = request.contextFrames[1].psm;

    if (m_impl->hasLastPresentCache && m_impl->lastPresentKey == presentKey)
        return m_impl->lastPresentFrame;

    auto cacheAndReturn = [&](PresentationFrame &&frame) -> PresentationFrame
    {
        presentKey.opSeq = m_impl->opSeq;
        presentKey.vramMutationSeq = m_impl->vramMutationSeq;
        m_impl->lastPresentKey = presentKey;
        m_impl->lastPresentFrame = frame;
        m_impl->hasLastPresentCache = true;
        return frame;
    };

    auto resolveDisplayCt = [&](const GSFrameReg &disp) -> Impl::ColorTarget *
    {
        const uint32_t effFbw = std::max<uint32_t>(disp.fbw, 1u);
        if (Impl::ColorTarget *exact = m_impl->findColorTargetUnlocked(disp.fbp, effFbw, disp.psm))
            return exact;
        if (disp.psm == GS_PSM_CT32 || disp.psm == GS_PSM_CT24)
        {
            const uint8_t altPsm = (disp.psm == GS_PSM_CT32) ? GS_PSM_CT24 : GS_PSM_CT32;
            if (Impl::ColorTarget *alt = m_impl->findColorTargetUnlocked(disp.fbp, effFbw, altPsm))
                return alt;
        }
        Impl::ColorTarget *lutCt = m_impl->ctLut[disp.fbp & 0x1FFu];
        if (lutCt && (disp.fbw == 0u || lutCt->fbw == disp.fbw))
            return lutCt;
        return nullptr;
    };

    const bool en1 = (request.pmode & 0x1ull) != 0ull;
    const bool en2 = (request.pmode & 0x2ull) != 0ull;
    const GSFrameReg disp1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg disp2 = decodeDisplayFrame(request.dispfb2);
    uint32_t w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
    decodeDisplaySize(request.display1, w1, h1);
    decodeDisplaySize(request.display2, w2, h2);
    const bool valid1 = en1 && hasDisplaySetup(request.display1, disp1);
    const bool valid2 = en2 && hasDisplaySetup(request.display2, disp2);

    auto tryPresentSingleGpu = [&](const GSFrameReg &disp, uint64_t dispfbRaw, uint32_t w, uint32_t h,
                                   bool allowPreferred, PresentationFrame &outFrame) -> bool
    {
        const uint32_t originX = static_cast<uint32_t>((dispfbRaw >> 32u) & 0x7FFu);
        const uint32_t originY = static_cast<uint32_t>((dispfbRaw >> 43u) & 0x7FFu);
        bool usedPref = false;
        GSFrameReg chosen = disp;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == disp.fbp)
        {
            chosen = request.preferredSource;
            usedPref = true;
        }
        Impl::ColorTarget *ct = resolveDisplayCt(chosen);
        const uint32_t effOy = usedPref ? 0u : originY;
        const bool ctRowsValid = (ct && (!ct->needsVramUpload || ct->vramUploadMinY == 0u || (effOy + h) <= ct->vramUploadMinY));
        if (ctRowsValid && ct->gpuSeq >= ct->cpuSeq && ct->gpuSeq > 0u)
        {
            if (m_impl->presentGpuTargetUnlocked(*ct, w, h,
                                                 usedPref ? 0u : originX, usedPref ? 0u : originY,
                                                 disp.fbp, chosen.fbp, usedPref, outFrame))
            {
                return true;
            }
        }
        return false;
    };

    if (valid1 != valid2)
    {
        PresentationFrame frame{};
        if (tryPresentSingleGpu(valid1 ? disp1 : disp2, valid1 ? request.dispfb1 : request.dispfb2,
                                valid1 ? w1 : w2, valid1 ? h1 : h2, true, frame))
            return cacheAndReturn(std::move(frame));
    }
    else if (valid1 && valid2)
    {
        const bool mmod = ((request.pmode >> 5u) & 1ull) != 0ull;
        const bool slbg = ((request.pmode >> 7u) & 1ull) != 0ull;
        const uint32_t alp = static_cast<uint32_t>((request.pmode >> 8u) & 0xFFu);
        const uint32_t o1x = static_cast<uint32_t>((request.dispfb1 >> 32u) & 0x7FFu);
        const uint32_t o1y = static_cast<uint32_t>((request.dispfb1 >> 43u) & 0x7FFu);
        const uint32_t o2x = static_cast<uint32_t>((request.dispfb2 >> 32u) & 0x7FFu);
        const uint32_t o2y = static_cast<uint32_t>((request.dispfb2 >> 43u) & 0x7FFu);

        const bool sameSurfaceFieldAvg = !slbg && disp1.fbp == disp2.fbp && w1 == w2 && h1 == h2 &&
                                         o1x == o2x && std::abs(static_cast<int>(o1y) - static_cast<int>(o2y)) <= 1;
        if ((mmod && alp >= 255u) || sameSurfaceFieldAvg)
        {
            PresentationFrame frame{};
            if (tryPresentSingleGpu(disp1, request.dispfb1, w1, h1, true, frame))
                return cacheAndReturn(std::move(frame));
        }
        else if (mmod && alp == 0u && !slbg)
        {
            PresentationFrame frame{};
            if (tryPresentSingleGpu(disp2, request.dispfb2, w2, h2, false, frame))
                return cacheAndReturn(std::move(frame));
        }
        else
        {
            // Single-pass GPU composite for dual-CRT or SLBG when primary source is valid on GPU
            Impl::ColorTarget *ct1 = resolveDisplayCt(disp1);
            Impl::ColorTarget *ct2 = resolveDisplayCt(disp2);
            const bool ct1Ok = (ct1 && ct1->gpuSeq >= ct1->cpuSeq && ct1->gpuSeq > 0u &&
                                (!ct1->needsVramUpload || ct1->vramUploadMinY == 0u || (o1y + h1) <= ct1->vramUploadMinY));
            const bool ct2Ok = !slbg && (ct2 && ct2->gpuSeq >= ct2->cpuSeq && ct2->gpuSeq > 0u &&
                                         (!ct2->needsVramUpload || ct2->vramUploadMinY == 0u || (o2y + h2) <= ct2->vramUploadMinY));
            if (ct1Ok && (slbg || ct2Ok))
            {
                PresentationFrame frame{};
                if (m_impl->presentCompositeGpuUnlocked(*ct1, ct2,
                                                        w1, h1, o1x, o1y,
                                                        w2, h2, o2x, o2y,
                                                        slbg, mmod, alp, request.bgcolor,
                                                        disp1.fbp, frame))
                {
                    return cacheAndReturn(std::move(frame));
                }
            }
        }
    }

    // Fallback to CPU VRAM presentation (e.g., FMVs / pure UploadImage frames): selectively sync display-overlapping RTs only
    if (m_impl->hasDirtyCt)
    {
        std::array<Impl::CpuWriteSpan, 3> dispSpans{};
        size_t dispSpanCount = 0u;
        if (valid1)
            dispSpans[dispSpanCount++] = Impl::computeCpuWriteSpan(disp1.fbp << 5u, std::max<uint32_t>(disp1.fbw, 1u), w1, h1, disp1.psm,
                                                                   static_cast<uint32_t>((request.dispfb1 >> 32u) & 0x7FFu),
                                                                   static_cast<uint32_t>((request.dispfb1 >> 43u) & 0x7FFu));
        if (valid2)
            dispSpans[dispSpanCount++] = Impl::computeCpuWriteSpan(disp2.fbp << 5u, std::max<uint32_t>(disp2.fbw, 1u), w2, h2, disp2.psm,
                                                                   static_cast<uint32_t>((request.dispfb2 >> 32u) & 0x7FFu),
                                                                   static_cast<uint32_t>((request.dispfb2 >> 43u) & 0x7FFu));
        if (request.hasPreferredSource)
            dispSpans[dispSpanCount++] = Impl::computeCpuWriteSpan(request.preferredSource.fbp << 5u,
                                                                   std::max<uint32_t>(request.preferredSource.fbw, 1u),
                                                                   valid1 ? w1 : w2, valid1 ? h1 : h2,
                                                                   request.preferredSource.psm, 0u, 0u);
        std::vector<Impl::ColorTarget *> dispSyncTargets;
        for (auto &kv : m_impl->colorTargets)
        {
            Impl::ColorTarget &ct = kv.second;
            if (ct.gpuSeq <= ct.syncedGpuSeq)
                continue;
            bool overlapsDisp = false;
            for (size_t si = 0u; si < dispSpanCount; ++si)
            {
                const Impl::CpuWriteSpan &sp = dispSpans[si];
                if (sp.valid &&
                    Impl::pageSpansOverlap(sp.startPage, sp.endPage, ct.fbpPages, ct.fbpPages + ct.pageCount) &&
                    m_impl->rectHasGpuOwnedColumnUnlocked(ct, sp.startBlock, sp.bw, sp.psm, sp.dsax, sp.dsay, sp.width, sp.height))
                {
                    overlapsDisp = true;
                    break;
                }
            }
            if (overlapsDisp)
                dispSyncTargets.push_back(&ct);
        }
        std::sort(dispSyncTargets.begin(), dispSyncTargets.end(), [](const Impl::ColorTarget *a, const Impl::ColorTarget *b) noexcept {
            return a->gpuSeq < b->gpuSeq;
        });
        for (Impl::ColorTarget *ct : dispSyncTargets)
            m_impl->readTargetRegionToVramUnlocked(*ct);
    }
    return cacheAndReturn(m_impl->vramHost.presentFromLocalMemory(request));
}

bool GSVulkanBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->ready)
        return m_impl->vramHost.ClearFramebuffer(context, rgba);

    if (context.frame.fbw == 0u)
        return false;
    const bool is16 = (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S);
    if (is16)
    {
        if ((context.frame.fbmsk & 0xFFFFu) == 0xFFFFu)
            return true;
    }
    else if (context.frame.psm == GS_PSM_CT24)
    {
        if ((context.frame.fbmsk & 0x00FFFFFFu) == 0x00FFFFFFu)
            return true;
    }
    else if (context.frame.fbmsk == 0xFFFFFFFFu)
    {
        return true;
    }

    GSPrimitiveBatch batch{};
    batch.vertexCount = 2u;
    batch.state.context = context;
    batch.state.prim.type = GS_PRIM_SPRITE;
    batch.state.prim.iip = false;
    batch.state.prim.tme = false;
    batch.state.prim.fge = false;
    batch.state.prim.abe = false;
    batch.state.prim.fst = true;
    batch.state.context.zbuf.zmask = true;
    batch.state.context.test = (1ull << 16u) | (1ull << 17u); // ATE off, ZTE on + ALWAYS

    const float ofx = static_cast<float>(context.xyoffset.ofx) * (1.0f / 16.0f);
    const float ofy = static_cast<float>(context.xyoffset.ofy) * (1.0f / 16.0f);
    const uint32_t x0 = context.scissor.x0;
    const uint32_t y0 = context.scissor.y0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1) + 1u;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1) + 1u;

    batch.vertices[0].x = static_cast<float>(x0) + ofx;
    batch.vertices[0].y = static_cast<float>(y0) + ofy;
    batch.vertices[1].x = static_cast<float>(x1) + ofx;
    batch.vertices[1].y = static_cast<float>(y1) + ofy;
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if (is16)
    {
        r &= 0xF8u;
        g &= 0xF8u;
        b &= 0xF8u;
        a = (a >= 0x40u) ? 0x80u : 0x00u;
        const uint32_t m16 = context.frame.fbmsk & 0xFFFFu;
        auto expand5ToByte = [](uint32_t m5) -> uint32_t {
            return (m5 == 0x1Fu) ? 0xFFu : (m5 << 3u);
        };
        batch.state.context.frame.fbmsk =
            expand5ToByte(m16 & 0x1Fu) |
            (expand5ToByte((m16 >> 5u) & 0x1Fu) << 8u) |
            (expand5ToByte((m16 >> 10u) & 0x1Fu) << 16u) |
            (((m16 & 0x8000u) != 0u) ? 0xFF000000u : 0u);
    }
    batch.vertices[1].r = r;
    batch.vertices[1].g = g;
    batch.vertices[1].b = b;
    batch.vertices[1].a = a;

    const uint32_t clearFbpPage = context.frame.fbp & 0x1FFu;
    const uint32_t clearFbw = std::max<uint32_t>(context.frame.fbw, 1u);
    const uint8_t clearPsm = context.frame.psm;
    m_impl->flushDeferredHalfQuadUnlocked();
    Impl::ColorTarget *priorClearCt = m_impl->findColorTargetUnlocked(clearFbpPage, clearFbw, clearPsm);
    const bool hadPriorForTarget = (priorClearCt != nullptr && priorClearCt->pendingBatchGen == m_impl->pendingBatchGen);
    m_impl->enqueueBatchUnlocked(batch);
    m_impl->lastFast.valid = false;
    if (!hadPriorForTarget && context.frame.fbmsk == 0u && context.frame.psm != GS_PSM_CT24 &&
        x0 == 0u && y0 == 0u && x1 >= clearFbw * 64u)
    {
        if (Impl::ColorTarget *ct = m_impl->findColorTargetUnlocked(clearFbpPage, clearFbw, clearPsm))
        {
            if (y1 >= ct->logicalH)
            {
                ct->needsVramUpload = false;
                ct->vramUploadMinY = 0u;
                ct->maxAlpha = ((context.fba & 1ull) != 0ull) ? static_cast<uint8_t>(a | 0x80u) : a;
            }
            else if (y1 >= ct->drawnMaxY)
            {
                ct->maxAlpha = ((context.fba & 1ull) != 0ull) ? static_cast<uint8_t>(a | 0x80u) : a;
            }
        }
    }
    return true;
}

uint32_t GSVulkanBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->ready)
        m_impl->syncAllDirtyTargetsToVramUnlocked();
    return m_impl->vramHost.ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t GSVulkanBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->ready)
        m_impl->syncAllDirtyTargetsToVramUnlocked();
    return m_impl->vramHost.ReadVram(psm, base, bw, x, y);
}

void GSVulkanBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    Impl::CpuWriteSpan sp{};
    if (m_impl->ready)
    {
        sp = Impl::computeCpuWriteSpan(base, std::max<uint32_t>(bw, 1u), 1u, 1u, static_cast<uint8_t>(psm), x, y);
        m_impl->prepareCpuVramWriteUnlocked(sp, false, true);
    }
    m_impl->vramHost.WriteVram(psm, base, bw, x, y, value);
    if (m_impl->ready)
    {
        ++m_impl->vramMutationSeq;
        m_impl->finishCpuVramWriteUnlocked(sp, false, true);
    }
}

void GSVulkanBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->ready)
        m_impl->syncAllDirtyTargetsToVramUnlocked();
    m_impl->vramHost.SnapshotVram(out);
}

GSTransferSnapshot GSVulkanBackend::GetTransferSnapshot() const
{
    VkScopedProf pf(g_profVkSnapUs, g_profVkSnapCalls);
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->vramHost.GetTransferSnapshot();
}

#else

struct GSVulkanBackend::Impl
{
    GSCpuBackend fallback;
    uint32_t scale = 1u;
};

GSVulkanBackend::GSVulkanBackend(uint32_t, uint32_t)
    : m_impl(std::make_unique<Impl>())
{
}

GSVulkanBackend::~GSVulkanBackend() = default;
bool GSVulkanBackend::isReady() const noexcept { return false; }
const char *GSVulkanBackend::deviceName() const noexcept { return "Disabled"; }
uint32_t GSVulkanBackend::scaleFactor() const noexcept { return 1u; }
uint32_t GSVulkanBackend::horizontalScaleFactor() const noexcept { return 1u; }
void GSVulkanBackend::setScaleFactor(uint32_t) {}
uint32_t GSVulkanBackend::msaaSamples() const noexcept { return 1u; }
uint32_t GSVulkanBackend::maxMsaaSamples() const noexcept { return 1u; }
void GSVulkanBackend::setMsaaSamples(uint32_t) {}
float GSVulkanBackend::displayAspectRatio() const noexcept { return 4.0f / 3.0f; }
void GSVulkanBackend::setDisplayAspectRatio(float) {}
bool GSVulkanBackend::mipmapsEnabled() const noexcept { return false; }
void GSVulkanBackend::setMipmapsEnabled(bool) {}
uint32_t GSVulkanBackend::anisotropyLevel() const noexcept { return 1u; }
uint32_t GSVulkanBackend::maxAnisotropyLevel() const noexcept { return 1u; }
void GSVulkanBackend::setAnisotropyLevel(uint32_t) {}
void GSVulkanBackend::setTexturePackDirectory(const std::string &) {}
void GSVulkanBackend::setTextureDumpDirectory(const std::string &) {}
std::string GSVulkanBackend::texturePackDirectory() const { return {}; }
std::string GSVulkanBackend::textureDumpDirectory() const { return {}; }
size_t GSVulkanBackend::texturePackEntryCount() const noexcept { return 0u; }
size_t GSVulkanBackend::texturePackLoadedCount() const noexcept { return 0u; }
size_t GSVulkanBackend::textureDumpedCount() const noexcept { return 0u; }
void GSVulkanBackend::flushPipelineCache() {}
bool GSVulkanBackend::supportsSharedGlPresent() const noexcept { return false; }
bool GSVulkanBackend::presentToSharedGlImage(const GSPresentationRequest &, SharedGlFrameExport &outExport) { outExport = {}; return false; }
void GSVulkanBackend::markSharedGlFrameConsumed(uint32_t) noexcept {}
void GSVulkanBackend::notifySharedGlObjectsReleased() noexcept {}
void GSVulkanBackend::releaseSharedGlResources() {}
bool GSVulkanBackend::flowGuideEnabled() const noexcept { return false; }
void GSVulkanBackend::setFlowGuideEnabled(bool) {}
bool GSVulkanBackend::hasFlowGuideResourcesAllocated() const noexcept { return false; }
bool GSVulkanBackend::readFlowGuideRgba(const GSPresentationRequest &, std::vector<uint8_t> &outRgba, uint32_t &outW, uint32_t &outH) { outRgba.clear(); outW = 0u; outH = 0u; return false; }
void GSVulkanBackend::invalidateAfterVramRestore() { m_impl->fallback.invalidateAfterVramRestore(); }
void GSVulkanBackend::saveBackendState(std::vector<uint8_t> &out) const { m_impl->fallback.saveBackendState(out); }
bool GSVulkanBackend::loadBackendState(const uint8_t *data, size_t size, size_t &offset) { return m_impl->fallback.loadBackendState(data, size, offset); }
void GSVulkanBackend::Initialize(uint8_t *vram, uint32_t vramSize) { m_impl->fallback.Initialize(vram, vramSize); }
void GSVulkanBackend::Reset() { m_impl->fallback.Reset(); }
void GSVulkanBackend::Submit(const GSPrimitiveBatch &batch) { m_impl->fallback.Submit(batch); }
void GSVulkanBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) { m_impl->fallback.LoadClut(tex0, texclut); }
void GSVulkanBackend::BeginTransfer(const GSTransferCommand &command) { m_impl->fallback.BeginTransfer(command); }
void GSVulkanBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes) { m_impl->fallback.UploadImage(data, sizeBytes); }
void GSVulkanBackend::Flush() { m_impl->fallback.Flush(); }
void GSVulkanBackend::TextureFlush() { m_impl->fallback.TextureFlush(); }
void GSVulkanBackend::Sync(GSSyncReason reason) { m_impl->fallback.Sync(reason); }
PresentationFrame GSVulkanBackend::Present(const GSPresentationRequest &request) { return m_impl->fallback.Present(request); }
bool GSVulkanBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba) { return m_impl->fallback.ClearFramebuffer(context, rgba); }
uint32_t GSVulkanBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) { return m_impl->fallback.ConsumeLocalToHostBytes(dst, maxBytes); }
uint32_t GSVulkanBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const { return m_impl->fallback.ReadVram(psm, base, bw, x, y); }
void GSVulkanBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) { m_impl->fallback.WriteVram(psm, base, bw, x, y, value); }
void GSVulkanBackend::SnapshotVram(std::vector<uint8_t> &out) const { m_impl->fallback.SnapshotVram(out); }
GSTransferSnapshot GSVulkanBackend::GetTransferSnapshot() const { return m_impl->fallback.GetTransferSnapshot(); }

#endif
