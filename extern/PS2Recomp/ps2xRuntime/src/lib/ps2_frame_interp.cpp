#include "runtime/ps2_frame_interp.h"

#include "ps2_host_backend.h"

#include <array>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>

#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
#include "rlgl.h"
#if defined(_WIN32)
extern "C" __declspec(dllimport) void *__stdcall GetModuleHandleW(const wchar_t *lpModuleName);
extern "C" __declspec(dllimport) void *__stdcall GetProcAddress(void *hModule, const char *lpProcName);
#define PS2_GL_API __stdcall
#else
#include <dlfcn.h>
#define PS2_GL_API
#endif
#endif

namespace ps2_present
{
#if defined(PLATFORM_VITA) || defined(__ANDROID__)

    struct FrameInterpPresenter::Impl
    {
        bool initialized = false;
    };

    FrameInterpPresenter::FrameInterpPresenter() : m_impl(std::make_unique<Impl>()) {}
    FrameInterpPresenter::~FrameInterpPresenter() = default;
    FrameInterpPresenter::FrameInterpPresenter(FrameInterpPresenter &&) noexcept = default;
    FrameInterpPresenter &FrameInterpPresenter::operator=(FrameInterpPresenter &&) noexcept = default;

    bool FrameInterpPresenter::init()
    {
        return false;
    }

    void FrameInterpPresenter::shutdown()
    {
        if (m_impl)
            m_impl->initialized = false;
    }

    bool FrameInterpPresenter::isReady() const noexcept { return false; }
    bool FrameInterpPresenter::isFlowSupported() const noexcept { return false; }
    bool FrameInterpPresenter::isFlowAllocated() const noexcept { return false; }
    bool FrameInterpPresenter::hasValidFlow() const noexcept { return false; }
    bool FrameInterpPresenter::hasGuideFlow() const noexcept { return false; }
    int FrameInterpPresenter::flowWidth() const noexcept { return 0; }
    int FrameInterpPresenter::flowHeight() const noexcept { return 0; }
    void FrameInterpPresenter::releaseFlowResources() {}
    void FrameInterpPresenter::invalidateFlow() noexcept {}
    void FrameInterpPresenter::invalidateHistory() noexcept {}

    bool FrameInterpPresenter::captureHistoryFrame(uint32_t srcTexId, int srcW, int srcH)
    {
        (void)srcTexId;
        (void)srcW;
        (void)srcH;
        return false;
    }

    uint32_t FrameInterpPresenter::historyTextureId() const noexcept { return 0u; }

    bool FrameInterpPresenter::hasValidHistory(int srcW, int srcH) const noexcept
    {
        (void)srcW;
        (void)srcH;
        return false;
    }

    bool FrameInterpPresenter::updateFlow(uint32_t prevTexId,
                                          uint32_t currTexId,
                                          int srcW,
                                          int srcH,
                                          uint32_t prevGuideTexId,
                                          uint32_t currGuideTexId)
    {
        (void)prevTexId;
        (void)currTexId;
        (void)srcW;
        (void)srcH;
        (void)prevGuideTexId;
        (void)currGuideTexId;
        return false;
    }

    bool FrameInterpPresenter::presentFrame(uint32_t currTexId,
                                            int currW,
                                            int currH,
                                            uint32_t prevTexId,
                                            const PresentRect &srcRect,
                                            const PresentRect &dstRect,
                                            const PresentOptions &options)
    {
        (void)prevTexId;
        (void)options;
        if (currTexId == 0u || currW <= 0 || currH <= 0)
            return false;
        Texture2D tex{};
        tex.id = currTexId;
        tex.width = currW;
        tex.height = currH;
        tex.mipmaps = 1;
        tex.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        const Rectangle rlSrc{srcRect.x, srcRect.y, srcRect.width, srcRect.height};
        const Rectangle rlDst{dstRect.x, dstRect.y, dstRect.width, dstRect.height};
        DrawTexturePro(tex, rlSrc, rlDst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        return false;
    }

#else // Desktop OpenGL 3.3 Core

    namespace
    {
        // Self-contained OpenGL 3.3 Core constants (zero GLEW/GLAD/GL header dependency)
        constexpr unsigned int kGlNoError = 0x0000u;
        constexpr unsigned int kGlTriangles = 0x0004u;
        constexpr unsigned int kGlCullFace = 0x0B44u;
        constexpr unsigned int kGlDepthTest = 0x0B71u;
        constexpr unsigned int kGlViewport = 0x0BA2u;
        constexpr unsigned int kGlBlend = 0x0BE2u;
        constexpr unsigned int kGlScissorTest = 0x0C11u;
        constexpr unsigned int kGlColorWritemask = 0x0C23u;
        constexpr unsigned int kGlTexture2D = 0x0DE1u;
        constexpr unsigned int kGlUnsignedByte = 0x1401u;
        constexpr unsigned int kGlHalfFloat = 0x140Bu;
        constexpr unsigned int kGlRed = 0x1903u;
        constexpr unsigned int kGlRgba = 0x1908u;
        constexpr int kGlNearest = 0x2600;
        constexpr int kGlLinear = 0x2601;
        constexpr int kGlLinearMipmapLinear = 0x2703;
        constexpr unsigned int kGlTextureMagFilter = 0x2800u;
        constexpr unsigned int kGlTextureMinFilter = 0x2801u;
        constexpr unsigned int kGlTextureWrapS = 0x2802u;
        constexpr unsigned int kGlTextureWrapT = 0x2803u;
        constexpr unsigned int kGlRgba8 = 0x8058u;
        constexpr unsigned int kGlTextureBinding2D = 0x8069u;
        constexpr int kGlClampToEdge = 0x812F;
        constexpr unsigned int kGlTextureBaseLevel = 0x813Cu;
        constexpr unsigned int kGlTextureMaxLevel = 0x813Du;
        constexpr unsigned int kGlRg = 0x8227u;
        constexpr unsigned int kGlR16f = 0x822Du;
        constexpr unsigned int kGlRg16f = 0x822Fu;
        constexpr unsigned int kGlTexture0 = 0x84C0u;
        constexpr unsigned int kGlActiveTexture = 0x84E0u;
        constexpr unsigned int kGlVertexArrayBinding = 0x85B5u;
        constexpr unsigned int kGlRgba16f = 0x881Au;
        constexpr unsigned int kGlFragmentShader = 0x8B30u;
        constexpr unsigned int kGlVertexShader = 0x8B31u;
        constexpr unsigned int kGlDeleteStatus = 0x8B80u;
        constexpr unsigned int kGlCompileStatus = 0x8B81u;
        constexpr unsigned int kGlLinkStatus = 0x8B82u;
        constexpr unsigned int kGlInfoLogLength = 0x8B84u;
        constexpr unsigned int kGlCurrentProgram = 0x8B8Du;
        constexpr unsigned int kGlDrawFramebufferBinding = 0x8CA6u;
        constexpr unsigned int kGlReadFramebuffer = 0x8CA8u;
        constexpr unsigned int kGlDrawFramebuffer = 0x8CA9u;
        constexpr unsigned int kGlReadFramebufferBinding = 0x8CAAu;
        constexpr unsigned int kGlFramebufferComplete = 0x8CD5u;
        constexpr unsigned int kGlColorAttachment0 = 0x8CE0u;
        constexpr unsigned int kGlFramebuffer = 0x8D40u;

        // -----------------------------------------------------------------------------------------
        // GLSL 3.30 Core Shaders
        // -----------------------------------------------------------------------------------------

        // Attributeless fullscreen triangle vertex shader for internal offscreen FBO passes
        constexpr const char *kFlowVertShader = R"GLSL(#version 330 core
out vec2 vUv;
void main()
{
    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0,
                    (gl_VertexID == 2) ? 3.0 : -1.0);
    vUv = pos * 0.5 + 0.5;
    gl_Position = vec4(pos, 0.0, 1.0);
}
)GLSL";

        // Simple GPU texture copy (samples source via SHADER_READ_ONLY layout)
        constexpr const char *kCopyFragShader = R"GLSL(#version 330 core
in vec2 vUv;
out vec4 fragColor;
uniform sampler2D u_tex;
void main()
{
    fragColor = vec4(texture(u_tex, vUv).rgb, 1.0);
}
)GLSL";

        // Pass 1: 4-level luma + spatial gradient pyramid downsample (RGBA16F: R=luma, G=dL/dx, B=dL/dy, A=1)
        constexpr const char *kPyrDownFrag = R"GLSL(#version 330 core
in vec2 vUv;
out vec4 fragColor;
uniform sampler2D u_tex;
uniform vec2 u_invDstSize;
uniform int u_isColorInput;

float fetchLuma(vec2 uv)
{
    vec4 s = texture(u_tex, clamp(uv, vec2(0.0), vec2(1.0)));
    if (u_isColorInput != 0)
        return dot(s.rgb, vec3(0.299, 0.587, 0.114));
    return s.r;
}

void main()
{
    vec2 h = 0.25 * u_invDstSize;
    float l00 = fetchLuma(vUv + vec2(-h.x, -h.y));
    float l10 = fetchLuma(vUv + vec2( h.x, -h.y));
    float l01 = fetchLuma(vUv + vec2(-h.x,  h.y));
    float l11 = fetchLuma(vUv + vec2( h.x,  h.y));
    float luma = 0.25 * (l00 + l10 + l01 + l11);

    float lL = fetchLuma(vUv - vec2(u_invDstSize.x, 0.0));
    float lR = fetchLuma(vUv + vec2(u_invDstSize.x, 0.0));
    float lU = fetchLuma(vUv - vec2(0.0, u_invDstSize.y));
    float lD = fetchLuma(vUv + vec2(0.0, u_invDstSize.y));
    float dLdx = 0.5 * (lR - lL);
    float dLdy = 0.5 * (lD - lU);

    fragColor = vec4(luma, dLdx, dLdy, 1.0);
}
)GLSL";

        // Pass 2: Coarse-to-fine 9-point diamond search + spatial coarse candidate propagation +
        // sub-pixel parabolic refinement on 3x3 (luma, dL/dx, dL/dy) patch SAD
        constexpr const char *kFlowCoarseToFineFrag = R"GLSL(#version 330 core
in vec2 vUv;
out vec4 fragColor;
uniform sampler2D u_srcPyr;
uniform sampler2D u_dstPyr;
uniform sampler2D u_coarseMv;
uniform vec2 u_invLevelSize;
uniform vec2 u_maxMvUv;
uniform int u_hasCoarse;
uniform int u_searchPasses;
uniform int u_doSubpixel;

float evalPatchSad(vec3 srcPatch[9], vec2 candMv)
{
    float sad = 0.0;
    int idx = 0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            vec2 uv = clamp(vUv + candMv + vec2(float(dx), float(dy)) * u_invLevelSize,
                            vec2(0.0), vec2(1.0));
            vec3 d = texture(u_dstPyr, uv).rgb;
            vec3 diff = abs(srcPatch[idx] - d);
            sad += diff.r + 0.5 * (diff.g + diff.b);
            ++idx;
        }
    }
    return sad * (1.0 / 9.0);
}

void main()
{
    vec3 srcPatch[9];
    int idx = 0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            vec2 uv = clamp(vUv + vec2(float(dx), float(dy)) * u_invLevelSize,
                            vec2(0.0), vec2(1.0));
            srcPatch[idx] = texture(u_srcPyr, uv).rgb;
            ++idx;
        }
    }

    // Apply only a tiny zero-motion tie-breaker at coarse levels so thin moving limbs
    // (e.g. ankles/weapons) are not pulled to (0,0); apply stronger static-UI preference at L0.
    float zeroBias = (u_doSubpixel != 0) ? 0.90 : 0.98;
    float rawZeroSad = evalPatchSad(srcPatch, vec2(0.0));
    vec2 bestMv = vec2(0.0);
    float bestCost = rawZeroSad * zeroBias;
    bool lockedZero = true;

    if (u_hasCoarse != 0)
    {
        // Test center + 4 adjacent coarse texels so thin silhouettes inherit pure
        // foreground/background motion instead of bilinear-averaged boundary vectors.
        vec2 coarseStep = 2.0 * u_invLevelSize;
        vec2 coarseUvs[5];
        coarseUvs[0] = vUv;
        coarseUvs[1] = clamp(vUv + vec2(-coarseStep.x, 0.0), vec2(0.0), vec2(1.0));
        coarseUvs[2] = clamp(vUv + vec2( coarseStep.x, 0.0), vec2(0.0), vec2(1.0));
        coarseUvs[3] = clamp(vUv + vec2(0.0, -coarseStep.y), vec2(0.0), vec2(1.0));
        coarseUvs[4] = clamp(vUv + vec2(0.0,  coarseStep.y), vec2(0.0), vec2(1.0));

        for (int c = 0; c < 5; ++c)
        {
            vec2 coarse = clamp(texture(u_coarseMv, coarseUvs[c]).rg, -u_maxMvUv, u_maxMvUv);
            float coarseCost = evalPatchSad(srcPatch, coarse);
            if (coarseCost < bestCost)
            {
                bestCost = coarseCost;
                bestMv = coarse;
                lockedZero = false;
            }
        }
    }

    int radius = (u_searchPasses >= 4) ? 8 : ((u_searchPasses == 3) ? 4 : ((u_searchPasses == 2) ? 2 : 1));
    for (int p = 0; p < 4; ++p)
    {
        if (p >= u_searchPasses)
            break;
        float r = float(radius);
        float hr = max(1.0, floor(r * 0.5 + 0.5));
        vec2 offsets[8];
        offsets[0] = vec2(-r,  0.0);
        offsets[1] = vec2( r,  0.0);
        offsets[2] = vec2( 0.0, -r);
        offsets[3] = vec2( 0.0,  r);
        offsets[4] = vec2(-hr, -hr);
        offsets[5] = vec2( hr, -hr);
        offsets[6] = vec2(-hr,  hr);
        offsets[7] = vec2( hr,  hr);

        vec2 base = bestMv;
        for (int k = 0; k < 8; ++k)
        {
            vec2 cand = clamp(base + offsets[k] * u_invLevelSize, -u_maxMvUv, u_maxMvUv);
            float cost = evalPatchSad(srcPatch, cand);
            if (cost < bestCost)
            {
                bestCost = cost;
                bestMv = cand;
                lockedZero = false;
            }
        }
        radius = max(1, radius / 2);
    }

    if (u_doSubpixel != 0 && (!lockedZero || rawZeroSad > 0.015))
    {
        float c0 = lockedZero ? rawZeroSad : bestCost;
        float cL = evalPatchSad(srcPatch, clamp(bestMv - vec2(u_invLevelSize.x, 0.0), -u_maxMvUv, u_maxMvUv));
        float cR = evalPatchSad(srcPatch, clamp(bestMv + vec2(u_invLevelSize.x, 0.0), -u_maxMvUv, u_maxMvUv));
        float cU = evalPatchSad(srcPatch, clamp(bestMv - vec2(0.0, u_invLevelSize.y), -u_maxMvUv, u_maxMvUv));
        float cD = evalPatchSad(srcPatch, clamp(bestMv + vec2(0.0, u_invLevelSize.y), -u_maxMvUv, u_maxMvUv));

        float subX = 0.0;
        float denomX = cL - 2.0 * c0 + cR;
        if (cL >= c0 && cR >= c0 && denomX > 1e-5)
            subX = clamp(0.5 * (cL - cR) / denomX, -0.5, 0.5);

        float subY = 0.0;
        float denomY = cU - 2.0 * c0 + cD;
        if (cU >= c0 && cD >= c0 && denomY > 1e-5)
            subY = clamp(0.5 * (cU - cD) / denomY, -0.5, 0.5);

        bestMv = clamp(bestMv + vec2(subX, subY) * u_invLevelSize, -u_maxMvUv, u_maxMvUv);
    }

    fragColor = vec4(bestMv, 0.0, 1.0);
}
)GLSL";

        // Pass 3A: 3x3 edge-aware (luma + optional depth/HUD) bilateral + median outlier filter,
        // FB + depth-occlusion consistency confidence, and hardware/heuristic static HUD lock
        constexpr const char *kFlowFilterFrag = R"GLSL(#version 330 core
in vec2 vUv;
out vec4 fragColor;
uniform sampler2D u_mvFwd;
uniform sampler2D u_mvBwd;
uniform sampler2D u_pyrPrev;
uniform sampler2D u_pyrCurr;
uniform sampler2D u_guidePrev;
uniform sampler2D u_guideCurr;
uniform vec2 u_flowSize;
uniform int u_hasGuide;

#define SWAP2(a, b) { float t = min(a, b); b = max(a, b); a = t; }

float median9(float v0, float v1, float v2, float v3, float v4, float v5, float v6, float v7, float v8)
{
    SWAP2(v1, v2); SWAP2(v4, v5); SWAP2(v7, v8);
    SWAP2(v0, v1); SWAP2(v3, v4); SWAP2(v6, v7);
    SWAP2(v1, v2); SWAP2(v4, v5); SWAP2(v7, v8);
    SWAP2(v0, v3); SWAP2(v5, v8); SWAP2(v4, v7);
    SWAP2(v3, v6); SWAP2(v1, v4); SWAP2(v2, v5);
    SWAP2(v4, v7); SWAP2(v4, v2); SWAP2(v6, v4);
    SWAP2(v4, v2);
    return v4;
}

vec2 filterFlow3x3(sampler2D mvTex, sampler2D guidePyr, sampler2D guideMask, vec2 invSize)
{
    float centerLuma = texture(guidePyr, vUv).r;
    vec3 centerG = (u_hasGuide != 0) ? texture(guideMask, vUv).rgb : vec3(0.0);
    vec2 samples[9];
    vec2 sumMv = vec2(0.0);
    float sumW = 0.0;
    float compatCount = 0.0;

    int idx = 0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            vec2 uv = clamp(vUv + vec2(float(dx), float(dy)) * invSize, vec2(0.0), vec2(1.0));
            vec2 m = texture(mvTex, uv).rg;
            samples[idx] = m;
            ++idx;

            float dL = texture(guidePyr, uv).r - centerLuma;
            float spatialW = (dx == 0 && dy == 0) ? 2.0 : ((dx == 0 || dy == 0) ? 1.0 : 0.7);
            float w = spatialW * exp(-(dL * dL) / 0.008);
            if (u_hasGuide != 0)
            {
                vec3 nG = texture(guideMask, uv).rgb;
                float dZ = nG.r - centerG.r;
                float dHud = nG.g - centerG.g;
                float dHasZ = nG.b - centerG.b;
                float depthW = exp(-(dZ * dZ) / 0.0018) * exp(-(dHasZ * dHasZ + dHud * dHud) / 0.05);
                w *= depthW;
                compatCount += step(0.35, depthW);
            }
            sumMv += m * w;
            sumW += w;
        }
    }

    vec2 bilat = (sumW > 1e-5) ? (sumMv / sumW) : samples[4];
    vec2 med = vec2(
        median9(samples[0].x, samples[1].x, samples[2].x,
                samples[3].x, samples[4].x, samples[5].x,
                samples[6].x, samples[7].x, samples[8].x),
        median9(samples[0].y, samples[1].y, samples[2].y,
                samples[3].y, samples[4].y, samples[5].y,
                samples[6].y, samples[7].y, samples[8].y)
    );

    float devPx = length((bilat - med) * u_flowSize);
    float medBlend = smoothstep(1.0, 2.5, devPx);
    if (u_hasGuide != 0)
    {
        // Preserve sharp depth/HUD silhouette edges where unweighted 3x3 median would bleed
        // background vectors onto thin foreground parallax geometry or vice versa.
        medBlend *= smoothstep(5.5, 8.0, compatCount);
    }
    return mix(bilat, med, medBlend);
}

void main()
{
    vec2 invSize = 1.0 / max(u_flowSize, vec2(1.0));
    vec2 mvF = filterFlow3x3(u_mvFwd, u_pyrPrev, u_guidePrev, invSize);
    vec2 mvB = filterFlow3x3(u_mvBwd, u_pyrCurr, u_guideCurr, invSize);

    // Forward-backward consistency in flow-grid pixel space
    vec2 fwdUv = clamp(vUv + mvF, vec2(0.0), vec2(1.0));
    vec2 bwdUv = clamp(vUv + mvB, vec2(0.0), vec2(1.0));
    vec2 bAtFwd = texture(u_mvBwd, fwdUv).rg;
    vec2 fAtBwd = texture(u_mvFwd, bwdUv).rg;

    vec2 dFwdPx = (mvF + bAtFwd) * u_flowSize;
    vec2 dBwdPx = (mvB + fAtBwd) * u_flowSize;
    float sigma2F = 4.0 + 0.015 * dot(mvF * u_flowSize, mvF * u_flowSize);
    float sigma2B = 4.0 + 0.015 * dot(mvB * u_flowSize, mvB * u_flowSize);

    float confF = exp(-dot(dFwdPx, dFwdPx) / sigma2F);
    float confB = exp(-dot(dBwdPx, dBwdPx) / sigma2B);

    vec3 gPrevHere = vec3(0.0);
    vec3 gCurrHere = vec3(0.0);
    if (u_hasGuide != 0)
    {
        gPrevHere = texture(u_guidePrev, vUv).rgb;
        gCurrHere = texture(u_guideCurr, vUv).rgb;
        vec3 gCurrAtFwd = texture(u_guideCurr, fwdUv).rgb;
        vec3 gPrevAtBwd = texture(u_guidePrev, bwdUv).rgb;

        float dZF = gPrevHere.r - gCurrAtFwd.r;
        float dHudF = gPrevHere.g - gCurrAtFwd.g;
        float dHasZF = gPrevHere.b - gCurrAtFwd.b;
        float depthConfF = exp(-(dZF * dZF) / 0.008) * exp(-(dHasZF * dHasZF + dHudF * dHudF) / 0.12);

        float dZB = gCurrHere.r - gPrevAtBwd.r;
        float dHudB = gCurrHere.g - gPrevAtBwd.g;
        float dHasZB = gCurrHere.b - gPrevAtBwd.b;
        float depthConfB = exp(-(dZB * dZB) / 0.008) * exp(-(dHasZB * dHasZB + dHudB * dHudB) / 0.12);

        confF *= depthConfF;
        confB *= depthConfB;
    }

    float conf = 0.5 * (confF + confB);

    float wF = confF + 1e-4;
    float wB = confB + 1e-4;
    vec2 mvOut = (mvF * wF - mvB * wB) / (wF + wB);

    vec3 pPrev = texture(u_pyrPrev, vUv).rgb;
    vec3 pCurr = texture(u_pyrCurr, vUv).rgb;
    float temporalStatic = step(abs(pPrev.r - pCurr.r), 0.012) *
                           step(length(pPrev.gb - pCurr.gb), 0.025);
    // Require either crisp local static edge structure (2D HUD/text/icons/borders)
    // or already near-zero filtered neighborhood motion so flat/smooth moving 3D surfaces
    // keep their coherent optical flow instead of freezing and tearing.
    float hasStaticStructure = step(0.018, max(length(pPrev.gb), length(pCurr.gb)));
    float nearZeroMotion = step(length(mvOut * u_flowSize), 1.5);
    float staticHudLock = temporalStatic * max(hasStaticStructure, nearZeroMotion);
    if (u_hasGuide != 0)
    {
        // Hardware GS 2D-HUD lock combined with temporal luma stability: locks static/translucent
        // 2D HUD overlays even when 3D world moves behind them, without freezing bright 2D flashes.
        // When hardware 3D depth is present (B > 0.5), rely exclusively on the Vulkan 2D-HUD mask
        // (G > 0.5) so flat/matching 3D geometry is never misclassified as HUD in u_mvTex.a
        // (which kPresentFragShader uses to prevent 3D warps from sampling out of 2D HUD).
        float hwHud = step(0.5, gCurrHere.g) * step(0.5, gPrevHere.g) *
                      step(abs(pPrev.r - pCurr.r), 0.04);
        float has3dDepth = step(0.5, max(gPrevHere.b, gCurrHere.b));
        float non3dFallback = staticHudLock * 0.5;
        staticHudLock = max(hwHud, (1.0 - has3dDepth) * non3dFallback);
    }
    if (staticHudLock > 0.75 || (u_hasGuide == 0 && staticHudLock > 0.5))
    {
        mvOut = vec2(0.0);
        conf = 1.0;
    }

    fragColor = vec4(mvOut, conf, staticHudLock);
}
)GLSL";

        // Pass 3B: 16x16 scene-cut MAD grid (glGenerateMipmap reduces to 1x1 at mip level 4)
        constexpr const char *kSceneCutFrag = R"GLSL(#version 330 core
in vec2 vUv;
out vec4 fragColor;
uniform sampler2D u_pyrPrev;
uniform sampler2D u_pyrCurr;

void main()
{
    const vec2 o = vec2(1.0 / 64.0, 1.0 / 64.0);
    vec2 uv0 = clamp(vUv + vec2(-o.x, -o.y), vec2(0.0), vec2(1.0));
    vec2 uv1 = clamp(vUv + vec2( o.x, -o.y), vec2(0.0), vec2(1.0));
    vec2 uv2 = clamp(vUv + vec2(-o.x,  o.y), vec2(0.0), vec2(1.0));
    vec2 uv3 = clamp(vUv + vec2( o.x,  o.y), vec2(0.0), vec2(1.0));

    float d0 = abs(texture(u_pyrPrev, uv0).r - texture(u_pyrCurr, uv0).r);
    float d1 = abs(texture(u_pyrPrev, uv1).r - texture(u_pyrCurr, uv1).r);
    float d2 = abs(texture(u_pyrPrev, uv2).r - texture(u_pyrCurr, uv2).r);
    float d3 = abs(texture(u_pyrPrev, uv3).r - texture(u_pyrCurr, uv3).r);

    float mad = 0.25 * (d0 + d1 + d2 + d3);
    fragColor = vec4(mad, 0.0, 0.0, 1.0);
}
)GLSL";

        // Unified Final Presentation Fragment Shader (Raylib default vertex shader compatible)
        constexpr const char *kPresentFragShader = R"GLSL(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
out vec4 finalColor;

uniform sampler2D texture0;
uniform sampler2D u_texPrev;
uniform sampler2D u_mvTex;
uniform sampler2D u_sceneCutTex;
uniform vec4 colDiffuse;

uniform vec2 u_texSize;
uniform vec2 u_dstSize;
uniform float u_interpAlpha;
uniform int u_flowValid;
uniform int u_hasGuide;
uniform int u_filterMode;    // 0 = Sharp, 1 = Bilinear, 2 = Nearest
uniform float u_casStrength; // 0.0..0.50 (sharpness / 200.0)
uniform int u_postFx;        // 0 = Off, 1 = Subtle CRT, 2 = Vibrant
uniform float u_gamma;       // 0.80..1.30
uniform int u_dither;        // 0 = Off, 1 = IGN Dither

vec2 computeSharpUv(vec2 uv, vec2 safeTex, vec2 scale)
{
    vec2 texel = uv * safeTex;
    vec2 texelFloor = floor(texel - 0.5);
    vec2 f = fract(texel - 0.5);
    vec2 fw = clamp(1.0 / max(scale, vec2(1.0)), vec2(0.001), vec2(1.0));
    vec2 sharpF = clamp((f - 0.5) / fw + 0.5, 0.0, 1.0);
    vec2 sharpUv = (texelFloor + sharpF + 0.5) / safeTex;
    return vec2(scale.x > 1.001 ? sharpUv.x : uv.x,
                scale.y > 1.001 ? sharpUv.y : uv.y);
}

vec3 sampleDownscaleRgss(sampler2D tex, vec2 uv, vec2 safeDst, vec2 scale)
{
    vec2 mask = vec2(scale.x < 0.99 ? 1.0 : 0.0, scale.y < 0.99 ? 1.0 : 0.0);
    vec2 o1 = (vec2(0.125,  0.375) / safeDst) * mask;
    vec2 o2 = (vec2(0.375, -0.125) / safeDst) * mask;
    vec3 s0 = texture(tex, clamp(uv + o1, vec2(0.0), vec2(1.0))).rgb;
    vec3 s1 = texture(tex, clamp(uv - o1, vec2(0.0), vec2(1.0))).rgb;
    vec3 s2 = texture(tex, clamp(uv + o2, vec2(0.0), vec2(1.0))).rgb;
    vec3 s3 = texture(tex, clamp(uv - o2, vec2(0.0), vec2(1.0))).rgb;
    return 0.25 * (s0 + s1 + s2 + s3);
}

vec3 sampleSource(sampler2D tex, vec2 uv, vec2 safeTex, vec2 safeDst, vec2 scale, int filterMode, out vec2 resolvedUv)
{
    vec2 clampedUv = clamp(uv, vec2(0.0), vec2(1.0));
    resolvedUv = clampedUv;
    if (filterMode == 2)
    {
        vec2 nearestUv = clamp((floor(clampedUv * safeTex) + 0.5) / safeTex, vec2(0.0), vec2(1.0));
        resolvedUv = nearestUv;
        return texture(tex, nearestUv).rgb;
    }
    if (scale.x < 0.99 || scale.y < 0.99)
    {
        return sampleDownscaleRgss(tex, clampedUv, safeDst, scale);
    }
    if (filterMode == 0 && (scale.x > 1.001 || scale.y > 1.001))
    {
        vec2 sharpUv = clamp(computeSharpUv(clampedUv, safeTex, scale), vec2(0.0), vec2(1.0));
        resolvedUv = sharpUv;
        return texture(tex, sharpUv).rgb;
    }
    return texture(tex, clampedUv).rgb;
}

vec3 sampleMotionTap(sampler2D tex, vec2 uv, vec2 safeDst, vec2 scale)
{
    vec2 clampedUv = clamp(uv, vec2(0.0), vec2(1.0));
    if (scale.x < 0.99 || scale.y < 0.99)
        return sampleDownscaleRgss(tex, clampedUv, safeDst, scale);
    return texture(tex, clampedUv).rgb;
}

void main()
{
    vec2 safeTex = max(u_texSize, vec2(1.0));
    vec2 safeDst = max(u_dstSize, vec2(1.0));
    vec2 scale = safeDst / safeTex;

    vec2 baseSampleUv = fragTexCoord;
    vec3 baseCol = sampleSource(texture0, fragTexCoord, safeTex, safeDst, scale, u_filterMode, baseSampleUv);

    bool interpApplied = false;
    float interpWeight = 0.0;
    vec2 warpPrevUv = fragTexCoord;
    vec2 warpCurrUv = fragTexCoord;

    // Motion-compensated interpolation (skipped uniformly with zero flow cost when normal rendering)
    if (u_flowValid != 0 && u_interpAlpha > 0.001 && u_interpAlpha < 0.999)
    {
        float sceneMad = textureLod(u_sceneCutTex, vec2(0.5, 0.5), 4.0).r;
        if (sceneMad <= 0.18)
        {
            vec4 flow = texture(u_mvTex, fragTexCoord);
            vec2 mv = flow.rg;
            float conf = flow.b;
            float staticHudLock = flow.a;
            float hudWeight = 1.0 - smoothstep(0.25, 0.75, staticHudLock);
            if (hudWeight > 0.001)
            {
                float t = u_interpAlpha;
                vec2 rawPrev = fragTexCoord - t * mv;
                vec2 rawCurr = fragTexCoord + (1.0 - t) * mv;
                warpPrevUv = clamp(rawPrev, vec2(0.0), vec2(1.0));
                warpCurrUv = clamp(rawCurr, vec2(0.0), vec2(1.0));

                vec3 cPrev = sampleMotionTap(u_texPrev, warpPrevUv, safeDst, scale);
                vec3 cCurr = sampleMotionTap(texture0, warpCurrUv, safeDst, scale);
                vec3 cBlend = mix(cPrev, cCurr, t);

                float diff = length(cPrev - cCurr);
                float confWeight = smoothstep(0.10, 0.30, conf);
                // Relax mismatch rejection on high-confidence FB-consistent silhouettes so
                // high-contrast character outlines move in unison with smooth interiors.
                float diffLo = mix(0.24, 0.42, conf);
                float diffHi = mix(0.42, 0.72, conf);
                float diffWeight = 1.0 - smoothstep(diffLo, diffHi, diff);
                float inBounds =
                    smoothstep(-0.005, 0.002, rawPrev.x) * smoothstep(-0.005, 0.002, 1.0 - rawPrev.x) *
                    smoothstep(-0.005, 0.002, rawPrev.y) * smoothstep(-0.005, 0.002, 1.0 - rawPrev.y) *
                    smoothstep(-0.005, 0.002, rawCurr.x) * smoothstep(-0.005, 0.002, 1.0 - rawCurr.x) *
                    smoothstep(-0.005, 0.002, rawCurr.y) * smoothstep(-0.005, 0.002, 1.0 - rawCurr.y);

                interpWeight = confWeight * diffWeight * inBounds * hudWeight;
                if (u_hasGuide != 0)
                {
                    // Prevent adjacent 3D scene pixels from warping out of true hardware 2D HUD (> 0.75)
                    float warpHud = max(texture(u_mvTex, warpPrevUv).a, texture(u_mvTex, warpCurrUv).a);
                    interpWeight *= (1.0 - smoothstep(0.65, 0.90, warpHud));
                }
                baseCol = mix(baseCol, cBlend, interpWeight);
                interpApplied = (interpWeight > 0.01);
            }
        }
    }

    // Configurable destination-pitch CAS (samples at max(1/srcSize, 1/dstSize))
    vec3 col = baseCol;
    if (u_casStrength > 0.001 && u_filterMode != 2)
    {
        vec2 casStep = max(1.0 / safeTex, 1.0 / safeDst);
        vec3 n, s, e, w;
        if (interpApplied)
        {
            float t = u_interpAlpha;
            vec3 nCurr = texture(texture0, clamp(baseSampleUv + vec2(0.0, -casStep.y), vec2(0.0), vec2(1.0))).rgb;
            vec3 sCurr = texture(texture0, clamp(baseSampleUv + vec2(0.0,  casStep.y), vec2(0.0), vec2(1.0))).rgb;
            vec3 eCurr = texture(texture0, clamp(baseSampleUv + vec2( casStep.x, 0.0), vec2(0.0), vec2(1.0))).rgb;
            vec3 wCurr = texture(texture0, clamp(baseSampleUv + vec2(-casStep.x, 0.0), vec2(0.0), vec2(1.0))).rgb;

            vec3 nWarp = mix(texture(u_texPrev, clamp(warpPrevUv + vec2(0.0, -casStep.y), vec2(0.0), vec2(1.0))).rgb,
                             texture(texture0,  clamp(warpCurrUv + vec2(0.0, -casStep.y), vec2(0.0), vec2(1.0))).rgb, t);
            vec3 sWarp = mix(texture(u_texPrev, clamp(warpPrevUv + vec2(0.0,  casStep.y), vec2(0.0), vec2(1.0))).rgb,
                             texture(texture0,  clamp(warpCurrUv + vec2(0.0,  casStep.y), vec2(0.0), vec2(1.0))).rgb, t);
            vec3 eWarp = mix(texture(u_texPrev, clamp(warpPrevUv + vec2( casStep.x, 0.0), vec2(0.0), vec2(1.0))).rgb,
                             texture(texture0,  clamp(warpCurrUv + vec2( casStep.x, 0.0), vec2(0.0), vec2(1.0))).rgb, t);
            vec3 wWarp = mix(texture(u_texPrev, clamp(warpPrevUv + vec2(-casStep.x, 0.0), vec2(0.0), vec2(1.0))).rgb,
                             texture(texture0,  clamp(warpCurrUv + vec2(-casStep.x, 0.0), vec2(0.0), vec2(1.0))).rgb, t);

            n = mix(nCurr, nWarp, interpWeight);
            s = mix(sCurr, sWarp, interpWeight);
            e = mix(eCurr, eWarp, interpWeight);
            w = mix(wCurr, wWarp, interpWeight);
        }
        else
        {
            n = texture(texture0, clamp(baseSampleUv + vec2(0.0, -casStep.y), vec2(0.0), vec2(1.0))).rgb;
            s = texture(texture0, clamp(baseSampleUv + vec2(0.0,  casStep.y), vec2(0.0), vec2(1.0))).rgb;
            e = texture(texture0, clamp(baseSampleUv + vec2( casStep.x, 0.0), vec2(0.0), vec2(1.0))).rgb;
            w = texture(texture0, clamp(baseSampleUv + vec2(-casStep.x, 0.0), vec2(0.0), vec2(1.0))).rgb;
        }
        vec3 mn = min(baseCol, min(min(n, s), min(e, w)));
        vec3 mx = max(baseCol, max(max(n, s), max(e, w)));
        vec3 avg = 0.25 * (n + s + e + w);
        float contrast = max(max(mx.r - mn.r, mx.g - mn.g), mx.b - mn.b);
        float casWeight = u_casStrength * (1.0 - smoothstep(0.35, 0.85, contrast));
        col = clamp(baseCol + (baseCol - avg) * casWeight, mn, mx);
    }

    // Optional Post-FX: Vibrant (clean sRGB/saturation lift compensating PS2 TV gamma)
    if (u_postFx == 2)
    {
        vec3 tvCol = mix(col, pow(max(col, vec3(0.0)), vec3(1.08)), 0.65);
        float lum = dot(tvCol, vec3(0.2126, 0.7152, 0.0722));
        float satBoost = mix(1.18, 1.05, smoothstep(0.65, 1.0, lum));
        col = clamp(mix(vec3(lum), tvCol, satBoost), vec3(0.0), vec3(1.0));
    }

    // Gamma adjustment
    if (abs(u_gamma - 1.0) > 0.001)
    {
        col = pow(max(col, vec3(0.0)), vec3(1.0 / max(u_gamma, 0.1)));
    }

    // Optional Post-FX: Subtle CRT scanlines + aperture mask scaled cleanly to dst Y
    if (u_postFx == 1)
    {
        float linePitch = max(2.0, floor(safeDst.y / 360.0));
        float scanPhase = fract(floor(gl_FragCoord.y) / linePitch);
        float luma = dot(col, vec3(0.299, 0.587, 0.114));
        float scanDepth = mix(0.16, 0.06, clamp(luma, 0.0, 1.0));
        float scanMask = 1.0 - scanDepth * (0.5 - 0.5 * cos(scanPhase * 6.2831853));
        float triad = mod(floor(gl_FragCoord.x), 3.0);
        vec3 grille = (triad < 0.5)
                          ? vec3(1.03, 0.985, 0.985)
                          : ((triad < 1.5) ? vec3(0.985, 1.03, 0.985) : vec3(0.985, 0.985, 1.03));
        col = clamp(col * (scanMask * 1.05) * grille, vec3(0.0), vec3(1.0));
    }

    // Interleaved Gradient Noise dithering (zero precision artifacts at 3440x1440 / 4K)
    if (u_dither != 0)
    {
        float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;
        col = clamp(col + vec3(ign * (1.0 / 255.0)), vec3(0.0), vec3(1.0));
    }

    finalColor = vec4(clamp(col, vec3(0.0), vec3(1.0)), 1.0) * colDiffuse * fragColor;
    finalColor.a = 1.0;
}
)GLSL";

        // -----------------------------------------------------------------------------------------
        // Dynamically Resolved OpenGL 3.3 Core Function Table
        // -----------------------------------------------------------------------------------------
        struct Gl33Funcs
        {
            using PfnGlGetError = unsigned int(PS2_GL_API *)();
            using PfnGlGetIntegerv = void(PS2_GL_API *)(unsigned int, int *);
            using PfnGlIsEnabled = unsigned char(PS2_GL_API *)(unsigned int);
            using PfnGlEnable = void(PS2_GL_API *)(unsigned int);
            using PfnGlDisable = void(PS2_GL_API *)(unsigned int);
            using PfnGlViewport = void(PS2_GL_API *)(int, int, int, int);
            using PfnGlColorMask = void(PS2_GL_API *)(unsigned char, unsigned char, unsigned char, unsigned char);
            using PfnGlDrawArrays = void(PS2_GL_API *)(unsigned int, int, int);
            using PfnGlGenTextures = void(PS2_GL_API *)(int, unsigned int *);
            using PfnGlDeleteTextures = void(PS2_GL_API *)(int, const unsigned int *);
            using PfnGlIsTexture = unsigned char(PS2_GL_API *)(unsigned int);
            using PfnGlBindTexture = void(PS2_GL_API *)(unsigned int, unsigned int);
            using PfnGlTexImage2D = void(PS2_GL_API *)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void *);
            using PfnGlTexParameteri = void(PS2_GL_API *)(unsigned int, unsigned int, int);
            using PfnGlGetTexParameteriv = void(PS2_GL_API *)(unsigned int, unsigned int, int *);
            using PfnGlActiveTexture = void(PS2_GL_API *)(unsigned int);
            using PfnGlGenerateMipmap = void(PS2_GL_API *)(unsigned int);
            using PfnGlGenFramebuffers = void(PS2_GL_API *)(int, unsigned int *);
            using PfnGlDeleteFramebuffers = void(PS2_GL_API *)(int, const unsigned int *);
            using PfnGlIsFramebuffer = unsigned char(PS2_GL_API *)(unsigned int);
            using PfnGlBindFramebuffer = void(PS2_GL_API *)(unsigned int, unsigned int);
            using PfnGlFramebufferTexture2D = void(PS2_GL_API *)(unsigned int, unsigned int, unsigned int, unsigned int, int);
            using PfnGlCheckFramebufferStatus = unsigned int(PS2_GL_API *)(unsigned int);
            using PfnGlGenVertexArrays = void(PS2_GL_API *)(int, unsigned int *);
            using PfnGlDeleteVertexArrays = void(PS2_GL_API *)(int, const unsigned int *);
            using PfnGlIsVertexArray = unsigned char(PS2_GL_API *)(unsigned int);
            using PfnGlBindVertexArray = void(PS2_GL_API *)(unsigned int);
            using PfnGlCreateShader = unsigned int(PS2_GL_API *)(unsigned int);
            using PfnGlDeleteShader = void(PS2_GL_API *)(unsigned int);
            using PfnGlShaderSource = void(PS2_GL_API *)(unsigned int, int, const char *const *, const int *);
            using PfnGlCompileShader = void(PS2_GL_API *)(unsigned int);
            using PfnGlGetShaderiv = void(PS2_GL_API *)(unsigned int, unsigned int, int *);
            using PfnGlGetShaderInfoLog = void(PS2_GL_API *)(unsigned int, int, int *, char *);
            using PfnGlCreateProgram = unsigned int(PS2_GL_API *)();
            using PfnGlDeleteProgram = void(PS2_GL_API *)(unsigned int);
            using PfnGlIsProgram = unsigned char(PS2_GL_API *)(unsigned int);
            using PfnGlAttachShader = void(PS2_GL_API *)(unsigned int, unsigned int);
            using PfnGlDetachShader = void(PS2_GL_API *)(unsigned int, unsigned int);
            using PfnGlLinkProgram = void(PS2_GL_API *)(unsigned int);
            using PfnGlGetProgramiv = void(PS2_GL_API *)(unsigned int, unsigned int, int *);
            using PfnGlGetProgramInfoLog = void(PS2_GL_API *)(unsigned int, int, int *, char *);
            using PfnGlUseProgram = void(PS2_GL_API *)(unsigned int);
            using PfnGlGetUniformLocation = int(PS2_GL_API *)(unsigned int, const char *);
            using PfnGlUniform1i = void(PS2_GL_API *)(int, int);
            using PfnGlUniform1f = void(PS2_GL_API *)(int, float);
            using PfnGlUniform2f = void(PS2_GL_API *)(int, float, float);

            PfnGlGetError getError = nullptr;
            PfnGlGetIntegerv getIntegerv = nullptr;
            PfnGlIsEnabled isEnabled = nullptr;
            PfnGlEnable enable = nullptr;
            PfnGlDisable disable = nullptr;
            PfnGlViewport viewport = nullptr;
            PfnGlColorMask colorMask = nullptr;
            PfnGlDrawArrays drawArrays = nullptr;
            PfnGlGenTextures genTextures = nullptr;
            PfnGlDeleteTextures deleteTextures = nullptr;
            PfnGlIsTexture isTexture = nullptr;
            PfnGlBindTexture bindTexture = nullptr;
            PfnGlTexImage2D texImage2D = nullptr;
            PfnGlTexParameteri texParameteri = nullptr;
            PfnGlGetTexParameteriv getTexParameteriv = nullptr;
            PfnGlActiveTexture activeTexture = nullptr;
            PfnGlGenerateMipmap generateMipmap = nullptr;
            PfnGlGenFramebuffers genFramebuffers = nullptr;
            PfnGlDeleteFramebuffers deleteFramebuffers = nullptr;
            PfnGlIsFramebuffer isFramebuffer = nullptr;
            PfnGlBindFramebuffer bindFramebuffer = nullptr;
            PfnGlFramebufferTexture2D framebufferTexture2D = nullptr;
            PfnGlCheckFramebufferStatus checkFramebufferStatus = nullptr;
            PfnGlGenVertexArrays genVertexArrays = nullptr;
            PfnGlDeleteVertexArrays deleteVertexArrays = nullptr;
            PfnGlIsVertexArray isVertexArray = nullptr;
            PfnGlBindVertexArray bindVertexArray = nullptr;
            PfnGlCreateShader createShader = nullptr;
            PfnGlDeleteShader deleteShader = nullptr;
            PfnGlShaderSource shaderSource = nullptr;
            PfnGlCompileShader compileShader = nullptr;
            PfnGlGetShaderiv getShaderiv = nullptr;
            PfnGlGetShaderInfoLog getShaderInfoLog = nullptr;
            PfnGlCreateProgram createProgram = nullptr;
            PfnGlDeleteProgram deleteProgram = nullptr;
            PfnGlIsProgram isProgram = nullptr;
            PfnGlAttachShader attachShader = nullptr;
            PfnGlDetachShader detachShader = nullptr;
            PfnGlLinkProgram linkProgram = nullptr;
            PfnGlGetProgramiv getProgramiv = nullptr;
            PfnGlGetProgramInfoLog getProgramInfoLog = nullptr;
            PfnGlUseProgram useProgram = nullptr;
            PfnGlGetUniformLocation getUniformLocation = nullptr;
            PfnGlUniform1i uniform1i = nullptr;
            PfnGlUniform1f uniform1f = nullptr;
            PfnGlUniform2f uniform2f = nullptr;

            bool attempted = false;
            bool loaded = false;

            bool resolve()
            {
                if (attempted)
                    return loaded;
                attempted = true;

#if defined(_WIN32)
                void *glMod = GetModuleHandleW(L"opengl32.dll");
                if (!glMod)
                    return false;
                using PfnWglGetProcAddress = void *(PS2_GL_API *)(const char *);
                auto wglGetProc = reinterpret_cast<PfnWglGetProcAddress>(GetProcAddress(glMod, "wglGetProcAddress"));
                if (!wglGetProc)
                    return false;

                auto loadProc = [&](const char *name) -> void *
                {
                    void *p = wglGetProc(name);
                    if (p == nullptr ||
                        p == reinterpret_cast<void *>(static_cast<intptr_t>(1)) ||
                        p == reinterpret_cast<void *>(static_cast<intptr_t>(2)) ||
                        p == reinterpret_cast<void *>(static_cast<intptr_t>(3)) ||
                        p == reinterpret_cast<void *>(static_cast<intptr_t>(-1)))
                    {
                        p = GetProcAddress(glMod, name);
                    }
                    return p;
                };
#elif defined(__APPLE__)
                auto loadProc = [&](const char *name) -> void *
                {
                    return dlsym(RTLD_DEFAULT, name);
                };
#else
                using PfnGlXGetProcAddress = void *(*)(const unsigned char *);
                using PfnEglGetProcAddress = void *(*)(const char *);
                void *glLib = dlopen("libGL.so.1", RTLD_LAZY | RTLD_LOCAL);
                void *searchLib = glLib ? glLib : RTLD_DEFAULT;
                auto glxGetProc = reinterpret_cast<PfnGlXGetProcAddress>(dlsym(searchLib, "glXGetProcAddressARB"));
                if (!glxGetProc)
                    glxGetProc = reinterpret_cast<PfnGlXGetProcAddress>(dlsym(searchLib, "glXGetProcAddress"));
                auto eglGetProc = reinterpret_cast<PfnEglGetProcAddress>(dlsym(RTLD_DEFAULT, "eglGetProcAddress"));

                auto loadProc = [&](const char *name) -> void *
                {
                    void *p = nullptr;
                    if (glxGetProc)
                        p = glxGetProc(reinterpret_cast<const unsigned char *>(name));
                    if (!p && eglGetProc)
                        p = eglGetProc(name);
                    if (!p)
                        p = dlsym(searchLib, name);
                    if (!p && searchLib != RTLD_DEFAULT)
                        p = dlsym(RTLD_DEFAULT, name);
                    return p;
                };
#endif

                getError = reinterpret_cast<PfnGlGetError>(loadProc("glGetError"));
                getIntegerv = reinterpret_cast<PfnGlGetIntegerv>(loadProc("glGetIntegerv"));
                isEnabled = reinterpret_cast<PfnGlIsEnabled>(loadProc("glIsEnabled"));
                enable = reinterpret_cast<PfnGlEnable>(loadProc("glEnable"));
                disable = reinterpret_cast<PfnGlDisable>(loadProc("glDisable"));
                viewport = reinterpret_cast<PfnGlViewport>(loadProc("glViewport"));
                colorMask = reinterpret_cast<PfnGlColorMask>(loadProc("glColorMask"));
                drawArrays = reinterpret_cast<PfnGlDrawArrays>(loadProc("glDrawArrays"));
                genTextures = reinterpret_cast<PfnGlGenTextures>(loadProc("glGenTextures"));
                deleteTextures = reinterpret_cast<PfnGlDeleteTextures>(loadProc("glDeleteTextures"));
                isTexture = reinterpret_cast<PfnGlIsTexture>(loadProc("glIsTexture"));
                bindTexture = reinterpret_cast<PfnGlBindTexture>(loadProc("glBindTexture"));
                texImage2D = reinterpret_cast<PfnGlTexImage2D>(loadProc("glTexImage2D"));
                texParameteri = reinterpret_cast<PfnGlTexParameteri>(loadProc("glTexParameteri"));
                getTexParameteriv = reinterpret_cast<PfnGlGetTexParameteriv>(loadProc("glGetTexParameteriv"));
                activeTexture = reinterpret_cast<PfnGlActiveTexture>(loadProc("glActiveTexture"));
                generateMipmap = reinterpret_cast<PfnGlGenerateMipmap>(loadProc("glGenerateMipmap"));
                genFramebuffers = reinterpret_cast<PfnGlGenFramebuffers>(loadProc("glGenFramebuffers"));
                deleteFramebuffers = reinterpret_cast<PfnGlDeleteFramebuffers>(loadProc("glDeleteFramebuffers"));
                isFramebuffer = reinterpret_cast<PfnGlIsFramebuffer>(loadProc("glIsFramebuffer"));
                bindFramebuffer = reinterpret_cast<PfnGlBindFramebuffer>(loadProc("glBindFramebuffer"));
                framebufferTexture2D = reinterpret_cast<PfnGlFramebufferTexture2D>(loadProc("glFramebufferTexture2D"));
                checkFramebufferStatus = reinterpret_cast<PfnGlCheckFramebufferStatus>(loadProc("glCheckFramebufferStatus"));
                genVertexArrays = reinterpret_cast<PfnGlGenVertexArrays>(loadProc("glGenVertexArrays"));
                deleteVertexArrays = reinterpret_cast<PfnGlDeleteVertexArrays>(loadProc("glDeleteVertexArrays"));
                isVertexArray = reinterpret_cast<PfnGlIsVertexArray>(loadProc("glIsVertexArray"));
                bindVertexArray = reinterpret_cast<PfnGlBindVertexArray>(loadProc("glBindVertexArray"));
                createShader = reinterpret_cast<PfnGlCreateShader>(loadProc("glCreateShader"));
                deleteShader = reinterpret_cast<PfnGlDeleteShader>(loadProc("glDeleteShader"));
                shaderSource = reinterpret_cast<PfnGlShaderSource>(loadProc("glShaderSource"));
                compileShader = reinterpret_cast<PfnGlCompileShader>(loadProc("glCompileShader"));
                getShaderiv = reinterpret_cast<PfnGlGetShaderiv>(loadProc("glGetShaderiv"));
                getShaderInfoLog = reinterpret_cast<PfnGlGetShaderInfoLog>(loadProc("glGetShaderInfoLog"));
                createProgram = reinterpret_cast<PfnGlCreateProgram>(loadProc("glCreateProgram"));
                deleteProgram = reinterpret_cast<PfnGlDeleteProgram>(loadProc("glDeleteProgram"));
                isProgram = reinterpret_cast<PfnGlIsProgram>(loadProc("glIsProgram"));
                attachShader = reinterpret_cast<PfnGlAttachShader>(loadProc("glAttachShader"));
                detachShader = reinterpret_cast<PfnGlDetachShader>(loadProc("glDetachShader"));
                linkProgram = reinterpret_cast<PfnGlLinkProgram>(loadProc("glLinkProgram"));
                getProgramiv = reinterpret_cast<PfnGlGetProgramiv>(loadProc("glGetProgramiv"));
                getProgramInfoLog = reinterpret_cast<PfnGlGetProgramInfoLog>(loadProc("glGetProgramInfoLog"));
                useProgram = reinterpret_cast<PfnGlUseProgram>(loadProc("glUseProgram"));
                getUniformLocation = reinterpret_cast<PfnGlGetUniformLocation>(loadProc("glGetUniformLocation"));
                uniform1i = reinterpret_cast<PfnGlUniform1i>(loadProc("glUniform1i"));
                uniform1f = reinterpret_cast<PfnGlUniform1f>(loadProc("glUniform1f"));
                uniform2f = reinterpret_cast<PfnGlUniform2f>(loadProc("glUniform2f"));

                loaded = (getError && getIntegerv && isEnabled && enable && disable &&
                          viewport && colorMask && drawArrays &&
                          genTextures && deleteTextures && bindTexture && texImage2D &&
                          texParameteri && getTexParameteriv && activeTexture && generateMipmap &&
                          genFramebuffers && deleteFramebuffers && bindFramebuffer &&
                          framebufferTexture2D && checkFramebufferStatus &&
                          genVertexArrays && deleteVertexArrays && bindVertexArray &&
                          createShader && deleteShader && shaderSource && compileShader &&
                          getShaderiv && getShaderInfoLog && createProgram && deleteProgram &&
                          attachShader && detachShader && linkProgram && getProgramiv &&
                          getProgramInfoLog && useProgram && getUniformLocation &&
                          uniform1i && uniform1f && uniform2f);
                return loaded;
            }
        };

        // RAII guard saving & restoring all GL state mutated by offscreen optical-flow passes
        struct GlStateGuard
        {
            const Gl33Funcs &gl;
            int drawFbo = 0;
            int readFbo = 0;
            int viewport[4] = {0, 0, 0, 0};
            int program = 0;
            int vao = 0;
            int activeTex = static_cast<int>(kGlTexture0);
            int colorMask[4] = {1, 1, 1, 1};
            int texBindings[6] = {0, 0, 0, 0, 0, 0};
            bool blendEnabled = false;
            bool depthEnabled = false;
            bool scissorEnabled = false;
            bool cullEnabled = false;

            explicit GlStateGuard(const Gl33Funcs &funcs) : gl(funcs)
            {
                rlDrawRenderBatchActive();

                gl.getIntegerv(kGlDrawFramebufferBinding, &drawFbo);
                gl.getIntegerv(kGlReadFramebufferBinding, &readFbo);
                gl.getIntegerv(kGlViewport, viewport);
                gl.getIntegerv(kGlCurrentProgram, &program);
                gl.getIntegerv(kGlVertexArrayBinding, &vao);
                gl.getIntegerv(kGlActiveTexture, &activeTex);
                gl.getIntegerv(kGlColorWritemask, colorMask);
                blendEnabled = (gl.isEnabled(kGlBlend) != 0u);
                depthEnabled = (gl.isEnabled(kGlDepthTest) != 0u);
                scissorEnabled = (gl.isEnabled(kGlScissorTest) != 0u);
                cullEnabled = (gl.isEnabled(kGlCullFace) != 0u);

                for (int i = 0; i < 6; ++i)
                {
                    gl.activeTexture(kGlTexture0 + static_cast<unsigned int>(i));
                    gl.getIntegerv(kGlTextureBinding2D, &texBindings[i]);
                }

                gl.disable(kGlBlend);
                gl.disable(kGlDepthTest);
                gl.disable(kGlScissorTest);
                gl.disable(kGlCullFace);
                gl.colorMask(1u, 1u, 1u, 1u);
            }

            ~GlStateGuard()
            {
                for (int i = 0; i < 6; ++i)
                {
                    gl.activeTexture(kGlTexture0 + static_cast<unsigned int>(i));
                    unsigned int texId = (texBindings[i] > 0) ? static_cast<unsigned int>(texBindings[i]) : 0u;
                    if (texId != 0u && gl.isTexture && gl.isTexture(texId) == 0u)
                        texId = 0u;
                    gl.bindTexture(kGlTexture2D, texId);
                }
                gl.activeTexture(static_cast<unsigned int>(activeTex));

                unsigned int vaoId = (vao > 0) ? static_cast<unsigned int>(vao) : 0u;
                if (vaoId != 0u && gl.isVertexArray && gl.isVertexArray(vaoId) == 0u)
                    vaoId = 0u;
                gl.bindVertexArray(vaoId);

                unsigned int progId = (program > 0) ? static_cast<unsigned int>(program) : 0u;
                if (progId != 0u)
                {
                    if (gl.isProgram && gl.isProgram(progId) == 0u)
                    {
                        progId = 0u;
                    }
                    else if (gl.getProgramiv)
                    {
                        int deleteStatus = 0;
                        gl.getProgramiv(progId, kGlDeleteStatus, &deleteStatus);
                        if (deleteStatus != 0)
                            progId = 0u;
                    }
                }
                gl.useProgram(progId);

                unsigned int drawFboId = (drawFbo > 0) ? static_cast<unsigned int>(drawFbo) : 0u;
                if (drawFboId != 0u && gl.isFramebuffer && gl.isFramebuffer(drawFboId) == 0u)
                    drawFboId = 0u;
                gl.bindFramebuffer(kGlDrawFramebuffer, drawFboId);

                unsigned int readFboId = (readFbo > 0) ? static_cast<unsigned int>(readFbo) : 0u;
                if (readFboId != 0u && gl.isFramebuffer && gl.isFramebuffer(readFboId) == 0u)
                    readFboId = 0u;
                gl.bindFramebuffer(kGlReadFramebuffer, readFboId);
                gl.viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
                gl.colorMask(colorMask[0] != 0 ? 1u : 0u,
                             colorMask[1] != 0 ? 1u : 0u,
                             colorMask[2] != 0 ? 1u : 0u,
                             colorMask[3] != 0 ? 1u : 0u);
                if (blendEnabled)
                    gl.enable(kGlBlend);
                else
                    gl.disable(kGlBlend);
                if (depthEnabled)
                    gl.enable(kGlDepthTest);
                else
                    gl.disable(kGlDepthTest);
                if (scissorEnabled)
                    gl.enable(kGlScissorTest);
                else
                    gl.disable(kGlScissorTest);
                if (cullEnabled)
                    gl.enable(kGlCullFace);
                else
                    gl.disable(kGlCullFace);
            }

            GlStateGuard(const GlStateGuard &) = delete;
            GlStateGuard &operator=(const GlStateGuard &) = delete;
        };

        // Temporarily enforces GL_LINEAR + GL_CLAMP_TO_EDGE on an input texture and restores original params
        struct ScopedLinearClamp
        {
            const Gl33Funcs &gl;
            unsigned int texId = 0u;
            int minFilter = kGlLinear;
            int magFilter = kGlLinear;
            int wrapS = kGlClampToEdge;
            int wrapT = kGlClampToEdge;
            bool active = false;

            ScopedLinearClamp(const Gl33Funcs &funcs, unsigned int id, int targetFilter = kGlLinear) : gl(funcs), texId(id)
            {
                if (texId == 0u)
                    return;
                gl.activeTexture(kGlTexture0);
                gl.bindTexture(kGlTexture2D, texId);
                gl.getTexParameteriv(kGlTexture2D, kGlTextureMinFilter, &minFilter);
                gl.getTexParameteriv(kGlTexture2D, kGlTextureMagFilter, &magFilter);
                gl.getTexParameteriv(kGlTexture2D, kGlTextureWrapS, &wrapS);
                gl.getTexParameteriv(kGlTexture2D, kGlTextureWrapT, &wrapT);
                gl.texParameteri(kGlTexture2D, kGlTextureMinFilter, targetFilter);
                gl.texParameteri(kGlTexture2D, kGlTextureMagFilter, targetFilter);
                gl.texParameteri(kGlTexture2D, kGlTextureWrapS, kGlClampToEdge);
                gl.texParameteri(kGlTexture2D, kGlTextureWrapT, kGlClampToEdge);
                active = true;
            }

            ~ScopedLinearClamp()
            {
                if (!active)
                    return;
                gl.activeTexture(kGlTexture0);
                gl.bindTexture(kGlTexture2D, texId);
                gl.texParameteri(kGlTexture2D, kGlTextureMinFilter, minFilter);
                gl.texParameteri(kGlTexture2D, kGlTextureMagFilter, magFilter);
                gl.texParameteri(kGlTexture2D, kGlTextureWrapS, wrapS);
                gl.texParameteri(kGlTexture2D, kGlTextureWrapT, wrapT);
            }

            ScopedLinearClamp(const ScopedLinearClamp &) = delete;
            ScopedLinearClamp &operator=(const ScopedLinearClamp &) = delete;
        };

        struct RenderTarget
        {
            unsigned int fbo = 0u;
            unsigned int tex = 0u;
            int width = 0;
            int height = 0;
        };

        unsigned int compileGlShader(const Gl33Funcs &gl, unsigned int stage, const char *src, const char *label)
        {
            unsigned int shader = gl.createShader(stage);
            if (shader == 0u)
                return 0u;
            gl.shaderSource(shader, 1, &src, nullptr);
            gl.compileShader(shader);
            int ok = 0;
            gl.getShaderiv(shader, kGlCompileStatus, &ok);
            if (ok == 0)
            {
                int logLen = 0;
                gl.getShaderiv(shader, kGlInfoLogLength, &logLen);
                std::string log(static_cast<size_t>(std::max(1, logLen)), '\0');
                if (logLen > 1)
                    gl.getShaderInfoLog(shader, logLen, nullptr, log.data());
                std::cerr << "[frame-interp] GLSL compile error (" << label << "): " << log << std::endl;
                gl.deleteShader(shader);
                return 0u;
            }
            return shader;
        }

        unsigned int linkGlProgram(const Gl33Funcs &gl, const char *vsSrc, const char *fsSrc, const char *label)
        {
            unsigned int vs = compileGlShader(gl, kGlVertexShader, vsSrc, label);
            if (vs == 0u)
                return 0u;
            unsigned int fs = compileGlShader(gl, kGlFragmentShader, fsSrc, label);
            if (fs == 0u)
            {
                gl.deleteShader(vs);
                return 0u;
            }
            unsigned int prog = gl.createProgram();
            if (prog == 0u)
            {
                gl.deleteShader(vs);
                gl.deleteShader(fs);
                return 0u;
            }
            gl.attachShader(prog, vs);
            gl.attachShader(prog, fs);
            gl.linkProgram(prog);
            int ok = 0;
            gl.getProgramiv(prog, kGlLinkStatus, &ok);
            gl.detachShader(prog, vs);
            gl.detachShader(prog, fs);
            gl.deleteShader(vs);
            gl.deleteShader(fs);
            if (ok == 0)
            {
                int logLen = 0;
                gl.getProgramiv(prog, kGlInfoLogLength, &logLen);
                std::string log(static_cast<size_t>(std::max(1, logLen)), '\0');
                if (logLen > 1)
                    gl.getProgramInfoLog(prog, logLen, nullptr, log.data());
                std::cerr << "[frame-interp] GLSL link error (" << label << "): " << log << std::endl;
                gl.deleteProgram(prog);
                return 0u;
            }
            return prog;
        }

        void destroyRenderTarget(const Gl33Funcs &gl, RenderTarget &rt)
        {
            if (rt.fbo != 0u && gl.deleteFramebuffers)
            {
                gl.deleteFramebuffers(1, &rt.fbo);
                rt.fbo = 0u;
            }
            if (rt.tex != 0u && gl.deleteTextures)
            {
                gl.deleteTextures(1, &rt.tex);
                rt.tex = 0u;
            }
            rt.width = 0;
            rt.height = 0;
        }

        bool createRenderTarget(const Gl33Funcs &gl,
                                RenderTarget &rt,
                                int width,
                                int height,
                                unsigned int internalFormat,
                                unsigned int format,
                                unsigned int type,
                                bool mipmapped = false,
                                int maxMipLevel = 0)
        {
            destroyRenderTarget(gl, rt);
            if (width <= 0 || height <= 0)
                return false;

            gl.genTextures(1, &rt.tex);
            if (rt.tex == 0u)
                return false;

            gl.activeTexture(kGlTexture0);
            gl.bindTexture(kGlTexture2D, rt.tex);
            gl.texImage2D(kGlTexture2D, 0, static_cast<int>(internalFormat), width, height, 0, format, type, nullptr);
            gl.texParameteri(kGlTexture2D, kGlTextureMinFilter, mipmapped ? kGlLinearMipmapLinear : kGlLinear);
            gl.texParameteri(kGlTexture2D, kGlTextureMagFilter, kGlLinear);
            gl.texParameteri(kGlTexture2D, kGlTextureWrapS, kGlClampToEdge);
            gl.texParameteri(kGlTexture2D, kGlTextureWrapT, kGlClampToEdge);
            if (mipmapped)
            {
                gl.texParameteri(kGlTexture2D, kGlTextureBaseLevel, 0);
                gl.texParameteri(kGlTexture2D, kGlTextureMaxLevel, maxMipLevel);
                gl.generateMipmap(kGlTexture2D);
            }

            gl.genFramebuffers(1, &rt.fbo);
            if (rt.fbo == 0u)
            {
                destroyRenderTarget(gl, rt);
                return false;
            }
            gl.bindFramebuffer(kGlFramebuffer, rt.fbo);
            gl.framebufferTexture2D(kGlFramebuffer, kGlColorAttachment0, kGlTexture2D, rt.tex, 0);

            const unsigned int status = gl.checkFramebufferStatus(kGlFramebuffer);
            if (status != kGlFramebufferComplete)
            {
                destroyRenderTarget(gl, rt);
                return false;
            }

            rt.width = width;
            rt.height = height;
            return true;
        }
    } // namespace

    struct FrameInterpPresenter::Impl
    {
        Gl33Funcs gl{};

        // Final presentation Raylib shader (always lightweight; zero flow FBOs required)
        Shader presentShader{};
        int locTexPrev = -1;
        int locMvTex = -1;
        int locSceneCutTex = -1;
        int locTexSize = -1;
        int locDstSize = -1;
        int locInterpAlpha = -1;
        int locFlowValid = -1;
        int locHasGuide = -1;
        int locFilterMode = -1;
        int locCasStrength = -1;
        int locPostFx = -1;
        int locGamma = -1;
        int locDither = -1;
        bool presentReady = false;

        // Lazily allocated internal GL 3.3 programs & VAO (allocated ONLY when flow/history is used)
        unsigned int emptyVao = 0u;
        unsigned int copyProg = 0u;
        int locCopyTex = -1;

        unsigned int pyrProg = 0u;
        int locPyrTex = -1;
        int locPyrInvDstSize = -1;
        int locPyrIsColorInput = -1;

        unsigned int flowProg = 0u;
        int locFlowSrcPyr = -1;
        int locFlowDstPyr = -1;
        int locFlowCoarseMv = -1;
        int locFlowInvLevelSize = -1;
        int locFlowMaxMvUv = -1;
        int locFlowHasCoarse = -1;
        int locFlowSearchPasses = -1;
        int locFlowDoSubpixel = -1;

        unsigned int filterProg = 0u;
        int locFilterMvFwd = -1;
        int locFilterMvBwd = -1;
        int locFilterPyrPrev = -1;
        int locFilterPyrCurr = -1;
        int locFilterGuidePrev = -1;
        int locFilterGuideCurr = -1;
        int locFilterFlowSize = -1;
        int locFilterHasGuide = -1;

        unsigned int sceneCutProg = 0u;
        int locSceneCutPrev = -1;
        int locSceneCutCurr = -1;

        // Lazily allocated GPU history snapshot (zero allocation while Frame Interp == Off)
        RenderTarget historyRt{};
        bool historyValid = false;

        // Lazily allocated 4-level pyramids & flow buffers (capped <= 960x540; zero allocation while Off)
        std::array<RenderTarget, 4> pyrPrev{};
        std::array<RenderTarget, 4> pyrCurr{};
        RenderTarget mvVeryCoarse{}; // L3 RG16F
        RenderTarget mvCoarse{};     // L2 RG16F
        RenderTarget mvMid{};        // L1 RG16F
        RenderTarget mvFwdFine{};    // L0 RG16F
        RenderTarget mvBwdFine{};    // L0 RG16F
        RenderTarget mvFiltered{};   // L0 RGBA16F (RG=mv, B=conf, A=staticHudLock)
        RenderTarget sceneCutRt{};   // 16x16 R16F mipmapped down to 1x1 (mip 4)

        bool flowProgramsFailed = false;
        bool flowTargetsAllocated = false;
        bool flowValid = false;
        bool flowUsedGuide = false;
        int flowSrcW = 0;
        int flowSrcH = 0;
        int flowBaseW = 0;
        int flowBaseH = 0;

        bool ensureSharedVaoAndCopyProg()
        {
            if (!gl.resolve())
                return false;
            if (emptyVao == 0u)
            {
                gl.genVertexArrays(1, &emptyVao);
                if (emptyVao == 0u)
                    return false;
            }
            if (copyProg == 0u)
            {
                copyProg = linkGlProgram(gl, kFlowVertShader, kCopyFragShader, "copy");
                if (copyProg == 0u)
                    return false;
                locCopyTex = gl.getUniformLocation(copyProg, "u_tex");
            }
            return true;
        }

        bool ensureFlowPrograms()
        {
            if (flowProgramsFailed)
                return false;
            if (!gl.resolve())
            {
                flowProgramsFailed = true;
                return false;
            }
            if (emptyVao == 0u)
            {
                gl.genVertexArrays(1, &emptyVao);
                if (emptyVao == 0u)
                {
                    flowProgramsFailed = true;
                    return false;
                }
            }
            if (pyrProg != 0u && flowProg != 0u && filterProg != 0u && sceneCutProg != 0u)
                return true;

            pyrProg = linkGlProgram(gl, kFlowVertShader, kPyrDownFrag, "pyrDown");
            flowProg = linkGlProgram(gl, kFlowVertShader, kFlowCoarseToFineFrag, "flowCoarseToFine");
            filterProg = linkGlProgram(gl, kFlowVertShader, kFlowFilterFrag, "flowFilter");
            sceneCutProg = linkGlProgram(gl, kFlowVertShader, kSceneCutFrag, "sceneCut");

            if (pyrProg == 0u || flowProg == 0u || filterProg == 0u || sceneCutProg == 0u)
            {
                destroyFlowPrograms();
                flowProgramsFailed = true;
                return false;
            }

            locPyrTex = gl.getUniformLocation(pyrProg, "u_tex");
            locPyrInvDstSize = gl.getUniformLocation(pyrProg, "u_invDstSize");
            locPyrIsColorInput = gl.getUniformLocation(pyrProg, "u_isColorInput");

            locFlowSrcPyr = gl.getUniformLocation(flowProg, "u_srcPyr");
            locFlowDstPyr = gl.getUniformLocation(flowProg, "u_dstPyr");
            locFlowCoarseMv = gl.getUniformLocation(flowProg, "u_coarseMv");
            locFlowInvLevelSize = gl.getUniformLocation(flowProg, "u_invLevelSize");
            locFlowMaxMvUv = gl.getUniformLocation(flowProg, "u_maxMvUv");
            locFlowHasCoarse = gl.getUniformLocation(flowProg, "u_hasCoarse");
            locFlowSearchPasses = gl.getUniformLocation(flowProg, "u_searchPasses");
            locFlowDoSubpixel = gl.getUniformLocation(flowProg, "u_doSubpixel");

            locFilterMvFwd = gl.getUniformLocation(filterProg, "u_mvFwd");
            locFilterMvBwd = gl.getUniformLocation(filterProg, "u_mvBwd");
            locFilterPyrPrev = gl.getUniformLocation(filterProg, "u_pyrPrev");
            locFilterPyrCurr = gl.getUniformLocation(filterProg, "u_pyrCurr");
            locFilterGuidePrev = gl.getUniformLocation(filterProg, "u_guidePrev");
            locFilterGuideCurr = gl.getUniformLocation(filterProg, "u_guideCurr");
            locFilterFlowSize = gl.getUniformLocation(filterProg, "u_flowSize");
            locFilterHasGuide = gl.getUniformLocation(filterProg, "u_hasGuide");

            locSceneCutPrev = gl.getUniformLocation(sceneCutProg, "u_pyrPrev");
            locSceneCutCurr = gl.getUniformLocation(sceneCutProg, "u_pyrCurr");
            return true;
        }

        void destroyFlowPrograms()
        {
            if (gl.deleteProgram)
            {
                if (pyrProg != 0u)
                    gl.deleteProgram(pyrProg);
                if (flowProg != 0u)
                    gl.deleteProgram(flowProg);
                if (filterProg != 0u)
                    gl.deleteProgram(filterProg);
                if (sceneCutProg != 0u)
                    gl.deleteProgram(sceneCutProg);
                if (copyProg != 0u)
                    gl.deleteProgram(copyProg);
            }
            pyrProg = 0u;
            flowProg = 0u;
            filterProg = 0u;
            sceneCutProg = 0u;
            copyProg = 0u;

            if (emptyVao != 0u && gl.deleteVertexArrays)
            {
                gl.deleteVertexArrays(1, &emptyVao);
                emptyVao = 0u;
            }
        }

        void destroyFlowTargets()
        {
            for (auto &rt : pyrPrev)
                destroyRenderTarget(gl, rt);
            for (auto &rt : pyrCurr)
                destroyRenderTarget(gl, rt);
            destroyRenderTarget(gl, mvVeryCoarse);
            destroyRenderTarget(gl, mvCoarse);
            destroyRenderTarget(gl, mvMid);
            destroyRenderTarget(gl, mvFwdFine);
            destroyRenderTarget(gl, mvBwdFine);
            destroyRenderTarget(gl, mvFiltered);
            destroyRenderTarget(gl, sceneCutRt);

            flowTargetsAllocated = false;
            flowValid = false;
            flowUsedGuide = false;
            flowSrcW = 0;
            flowSrcH = 0;
            flowBaseW = 0;
            flowBaseH = 0;
        }

        void destroyHistoryTarget()
        {
            destroyRenderTarget(gl, historyRt);
            historyValid = false;
        }

        bool ensureFlowTargets(int srcW, int srcH)
        {
            int w0 = 0;
            int h0 = 0;
            computeFlowGridSize(srcW, srcH, w0, h0);
            if (flowTargetsAllocated && flowBaseW == w0 && flowBaseH == h0)
            {
                flowSrcW = srcW;
                flowSrcH = srcH;
                return true;
            }

            destroyFlowTargets();

            const int w1 = std::max(8, (w0 + 1) / 2);
            const int h1 = std::max(8, (h0 + 1) / 2);
            const int w2 = std::max(4, (w1 + 1) / 2);
            const int h2 = std::max(4, (h1 + 1) / 2);
            const int w3 = std::max(4, (w2 + 1) / 2);
            const int h3 = std::max(4, (h2 + 1) / 2);
            const int widths[4] = {w0, w1, w2, w3};
            const int heights[4] = {h0, h1, h2, h3};

            bool ok = true;
            for (int lvl = 0; lvl < 4 && ok; ++lvl)
            {
                ok = createRenderTarget(gl, pyrPrev[static_cast<size_t>(lvl)],
                                        widths[lvl], heights[lvl], kGlRgba16f, kGlRgba, kGlHalfFloat) &&
                     createRenderTarget(gl, pyrCurr[static_cast<size_t>(lvl)],
                                        widths[lvl], heights[lvl], kGlRgba16f, kGlRgba, kGlHalfFloat);
            }
            ok = ok &&
                 createRenderTarget(gl, mvVeryCoarse, w3, h3, kGlRg16f, kGlRg, kGlHalfFloat) &&
                 createRenderTarget(gl, mvCoarse, w2, h2, kGlRg16f, kGlRg, kGlHalfFloat) &&
                 createRenderTarget(gl, mvMid, w1, h1, kGlRg16f, kGlRg, kGlHalfFloat) &&
                 createRenderTarget(gl, mvFwdFine, w0, h0, kGlRg16f, kGlRg, kGlHalfFloat) &&
                 createRenderTarget(gl, mvBwdFine, w0, h0, kGlRg16f, kGlRg, kGlHalfFloat) &&
                 createRenderTarget(gl, mvFiltered, w0, h0, kGlRgba16f, kGlRgba, kGlHalfFloat) &&
                 createRenderTarget(gl, sceneCutRt, 16, 16, kGlR16f, kGlRed, kGlHalfFloat, true, 4);

            if (!ok)
            {
                destroyFlowTargets();
                return false;
            }

            flowTargetsAllocated = true;
            flowSrcW = srcW;
            flowSrcH = srcH;
            flowBaseW = w0;
            flowBaseH = h0;
            return true;
        }

        void drawFullscreenTriangle() const
        {
            gl.bindVertexArray(emptyVao);
            gl.drawArrays(kGlTriangles, 0, 3);
        }

        void runPyramidPass(unsigned int inputColorTex, std::array<RenderTarget, 4> &pyr) const
        {
            gl.useProgram(pyrProg);
            gl.uniform1i(locPyrTex, 0);

            for (int lvl = 0; lvl < 4; ++lvl)
            {
                const RenderTarget &dst = pyr[static_cast<size_t>(lvl)];
                const unsigned int srcTex = (lvl == 0) ? inputColorTex : pyr[static_cast<size_t>(lvl - 1)].tex;

                gl.bindFramebuffer(kGlFramebuffer, dst.fbo);
                gl.viewport(0, 0, dst.width, dst.height);
                gl.activeTexture(kGlTexture0);
                gl.bindTexture(kGlTexture2D, srcTex);
                gl.uniform2f(locPyrInvDstSize,
                             1.0f / static_cast<float>(std::max(1, dst.width)),
                             1.0f / static_cast<float>(std::max(1, dst.height)));
                gl.uniform1i(locPyrIsColorInput, (lvl == 0) ? 1 : 0);
                drawFullscreenTriangle();
            }
        }

        void runDirectionalFlowPasses(const std::array<RenderTarget, 4> &srcPyr,
                                      const std::array<RenderTarget, 4> &dstPyr,
                                      const RenderTarget &fineOut,
                                      float maxMvUvX,
                                      float maxMvUvY) const
        {
            gl.useProgram(flowProg);
            gl.uniform1i(locFlowSrcPyr, 0);
            gl.uniform1i(locFlowDstPyr, 1);
            gl.uniform1i(locFlowCoarseMv, 2);
            gl.uniform2f(locFlowMaxMvUv, maxMvUvX, maxMvUvY);

            const RenderTarget *targets[4] = {&mvVeryCoarse, &mvCoarse, &mvMid, &fineOut};
            const int pyrIdx[4] = {3, 2, 1, 0};
            const int searchPasses[4] = {4, 2, 2, 1};
            const int doSubpixel[4] = {0, 0, 0, 1};

            for (int step = 0; step < 4; ++step)
            {
                const int lvl = pyrIdx[step];
                const RenderTarget &outRt = *targets[step];
                const unsigned int coarseTex = (step == 0) ? srcPyr[static_cast<size_t>(lvl)].tex : targets[step - 1]->tex;

                gl.bindFramebuffer(kGlFramebuffer, outRt.fbo);
                gl.viewport(0, 0, outRt.width, outRt.height);

                gl.activeTexture(kGlTexture0);
                gl.bindTexture(kGlTexture2D, srcPyr[static_cast<size_t>(lvl)].tex);
                gl.activeTexture(kGlTexture0 + 1u);
                gl.bindTexture(kGlTexture2D, dstPyr[static_cast<size_t>(lvl)].tex);
                gl.activeTexture(kGlTexture0 + 2u);
                gl.bindTexture(kGlTexture2D, coarseTex);

                gl.uniform2f(locFlowInvLevelSize,
                             1.0f / static_cast<float>(std::max(1, outRt.width)),
                             1.0f / static_cast<float>(std::max(1, outRt.height)));
                gl.uniform1i(locFlowHasCoarse, (step == 0) ? 0 : 1);
                gl.uniform1i(locFlowSearchPasses, searchPasses[step]);
                gl.uniform1i(locFlowDoSubpixel, doSubpixel[step]);
                drawFullscreenTriangle();
            }
        }
    };

    FrameInterpPresenter::FrameInterpPresenter() : m_impl(std::make_unique<Impl>()) {}

    FrameInterpPresenter::~FrameInterpPresenter()
    {
        shutdown();
    }

    FrameInterpPresenter::FrameInterpPresenter(FrameInterpPresenter &&) noexcept = default;
    FrameInterpPresenter &FrameInterpPresenter::operator=(FrameInterpPresenter &&) noexcept = default;

    bool FrameInterpPresenter::init()
    {
        if (!m_impl)
            m_impl = std::make_unique<Impl>();
        if (m_impl->presentReady)
            return true;
        if (!IsWindowReady())
            return false;

        m_impl->gl.resolve();

        Shader sh = LoadShaderFromMemory(nullptr, kPresentFragShader);
        if (sh.id == 0u || sh.id == rlGetShaderIdDefault())
        {
            if (sh.locs != nullptr)
                MemFree(sh.locs);
            return false;
        }

        const int locTexSize = GetShaderLocation(sh, "u_texSize");
        const int locDstSize = GetShaderLocation(sh, "u_dstSize");
        if (locTexSize < 0 || locDstSize < 0)
        {
            UnloadShader(sh);
            return false;
        }

        m_impl->presentShader = sh;
        m_impl->locTexPrev = GetShaderLocation(sh, "u_texPrev");
        m_impl->locMvTex = GetShaderLocation(sh, "u_mvTex");
        m_impl->locSceneCutTex = GetShaderLocation(sh, "u_sceneCutTex");
        m_impl->locTexSize = locTexSize;
        m_impl->locDstSize = locDstSize;
        m_impl->locInterpAlpha = GetShaderLocation(sh, "u_interpAlpha");
        m_impl->locFlowValid = GetShaderLocation(sh, "u_flowValid");
        m_impl->locHasGuide = GetShaderLocation(sh, "u_hasGuide");
        m_impl->locFilterMode = GetShaderLocation(sh, "u_filterMode");
        m_impl->locCasStrength = GetShaderLocation(sh, "u_casStrength");
        m_impl->locPostFx = GetShaderLocation(sh, "u_postFx");
        m_impl->locGamma = GetShaderLocation(sh, "u_gamma");
        m_impl->locDither = GetShaderLocation(sh, "u_dither");
        m_impl->presentReady = true;
        return true;
    }

    void FrameInterpPresenter::shutdown()
    {
        if (!m_impl)
            return;

        if (IsWindowReady())
        {
            releaseFlowResources();
            if (m_impl->presentShader.id != 0u)
            {
                UnloadShader(m_impl->presentShader);
            }
        }
        else
        {
            // GL context already torn down; zero handles without issuing GL delete calls
            m_impl->flowTargetsAllocated = false;
            m_impl->flowValid = false;
            m_impl->flowUsedGuide = false;
            m_impl->historyValid = false;
            m_impl->historyRt = {};
            m_impl->pyrPrev = {};
            m_impl->pyrCurr = {};
            m_impl->mvVeryCoarse = {};
            m_impl->mvCoarse = {};
            m_impl->mvMid = {};
            m_impl->mvFwdFine = {};
            m_impl->mvBwdFine = {};
            m_impl->mvFiltered = {};
            m_impl->sceneCutRt = {};
            m_impl->pyrProg = 0u;
            m_impl->flowProg = 0u;
            m_impl->filterProg = 0u;
            m_impl->sceneCutProg = 0u;
            m_impl->copyProg = 0u;
            m_impl->emptyVao = 0u;
        }

        m_impl->presentShader = {};
        m_impl->presentReady = false;
    }

    bool FrameInterpPresenter::isReady() const noexcept
    {
        return m_impl && m_impl->presentReady;
    }

    bool FrameInterpPresenter::isFlowSupported() const noexcept
    {
        return m_impl && m_impl->gl.loaded && !m_impl->flowProgramsFailed;
    }

    bool FrameInterpPresenter::isFlowAllocated() const noexcept
    {
        return m_impl && (m_impl->flowTargetsAllocated || m_impl->historyRt.tex != 0u);
    }

    bool FrameInterpPresenter::hasValidFlow() const noexcept
    {
        return m_impl && m_impl->flowValid && m_impl->mvFiltered.tex != 0u && m_impl->sceneCutRt.tex != 0u;
    }

    bool FrameInterpPresenter::hasGuideFlow() const noexcept
    {
        return hasValidFlow() && m_impl->flowUsedGuide;
    }

    int FrameInterpPresenter::flowWidth() const noexcept
    {
        return m_impl ? m_impl->flowBaseW : 0;
    }

    int FrameInterpPresenter::flowHeight() const noexcept
    {
        return m_impl ? m_impl->flowBaseH : 0;
    }

    void FrameInterpPresenter::releaseFlowResources()
    {
        if (!m_impl)
            return;
        if (!IsWindowReady() || !m_impl->gl.loaded)
        {
            m_impl->flowTargetsAllocated = false;
            m_impl->flowValid = false;
            m_impl->flowUsedGuide = false;
            m_impl->historyValid = false;
            return;
        }
        GlStateGuard guard(m_impl->gl);
        m_impl->destroyFlowTargets();
        m_impl->destroyHistoryTarget();
        m_impl->destroyFlowPrograms();
    }

    void FrameInterpPresenter::invalidateFlow() noexcept
    {
        if (m_impl)
        {
            m_impl->flowValid = false;
            m_impl->flowUsedGuide = false;
        }
    }

    void FrameInterpPresenter::invalidateHistory() noexcept
    {
        if (m_impl)
        {
            m_impl->historyValid = false;
            m_impl->flowValid = false;
            m_impl->flowUsedGuide = false;
        }
    }

    bool FrameInterpPresenter::captureHistoryFrame(uint32_t srcTexId, int srcW, int srcH)
    {
        if (!m_impl || srcTexId == 0u || srcW <= 0 || srcH <= 0 || !IsWindowReady())
            return false;
        if (!m_impl->gl.resolve())
            return false;

        GlStateGuard guard(m_impl->gl);
        if (!m_impl->ensureSharedVaoAndCopyProg())
            return false;

        if (m_impl->historyRt.tex == 0u || m_impl->historyRt.width != srcW || m_impl->historyRt.height != srcH)
        {
            m_impl->historyValid = false;
            if (!createRenderTarget(m_impl->gl, m_impl->historyRt, srcW, srcH, kGlRgba8, kGlRgba, kGlUnsignedByte))
                return false;
        }

        ScopedLinearClamp srcGuard(m_impl->gl, srcTexId);

        m_impl->gl.bindFramebuffer(kGlFramebuffer, m_impl->historyRt.fbo);
        m_impl->gl.viewport(0, 0, srcW, srcH);
        m_impl->gl.useProgram(m_impl->copyProg);
        m_impl->gl.activeTexture(kGlTexture0);
        m_impl->gl.bindTexture(kGlTexture2D, srcTexId);
        m_impl->gl.uniform1i(m_impl->locCopyTex, 0);
        m_impl->drawFullscreenTriangle();

        m_impl->historyValid = true;
        return true;
    }

    uint32_t FrameInterpPresenter::historyTextureId() const noexcept
    {
        return (m_impl && m_impl->historyValid) ? m_impl->historyRt.tex : 0u;
    }

    bool FrameInterpPresenter::hasValidHistory(int srcW, int srcH) const noexcept
    {
        return m_impl &&
               m_impl->historyValid &&
               m_impl->historyRt.tex != 0u &&
               m_impl->historyRt.width == srcW &&
               m_impl->historyRt.height == srcH;
    }

    bool FrameInterpPresenter::updateFlow(uint32_t prevTexId,
                                          uint32_t currTexId,
                                          int srcW,
                                          int srcH,
                                          uint32_t prevGuideTexId,
                                          uint32_t currGuideTexId)
    {
        if (!m_impl || prevTexId == 0u || currTexId == 0u || srcW <= 0 || srcH <= 0 || !IsWindowReady())
            return false;
        if (!m_impl->gl.resolve())
            return false;

        GlStateGuard guard(m_impl->gl);

        while (m_impl->gl.getError() != kGlNoError)
        {
        }

        if (!m_impl->ensureFlowPrograms() || !m_impl->ensureFlowTargets(srcW, srcH))
        {
            m_impl->flowValid = false;
            m_impl->flowUsedGuide = false;
            return false;
        }

        const bool useGuide = (prevGuideTexId != 0u && currGuideTexId != 0u);

        // Ensure linear clamped sampling on color inputs and nearest clamped sampling on depth/HUD guides
        // without disturbing caller texture parameter state.
        ScopedLinearClamp prevFilterGuard(m_impl->gl, prevTexId, kGlLinear);
        ScopedLinearClamp currFilterGuard(m_impl->gl, (currTexId != prevTexId) ? currTexId : 0u, kGlLinear);
        const uint32_t guardPrevGuide =
            (useGuide && prevGuideTexId != prevTexId && prevGuideTexId != currTexId) ? prevGuideTexId : 0u;
        const uint32_t guardCurrGuide =
            (useGuide && currGuideTexId != prevTexId && currGuideTexId != currTexId && currGuideTexId != prevGuideTexId)
                ? currGuideTexId
                : 0u;
        ScopedLinearClamp prevGuideFilterGuard(m_impl->gl, guardPrevGuide, kGlNearest);
        ScopedLinearClamp currGuideFilterGuard(m_impl->gl, guardCurrGuide, kGlNearest);

        // Pass 1: Build 4-level luma+gradient pyramids (1/2, 1/4, 1/8, 1/16) for prev and curr
        m_impl->runPyramidPass(prevTexId, m_impl->pyrPrev);
        m_impl->runPyramidPass(currTexId, m_impl->pyrCurr);

        // Pass 2: Coarse-to-fine optical flow (L3 -> L2 -> L1 -> L0, +-8%..10% frame span)
        // Covers fast 30 FPS camera yaw pans (e.g. +-80..160 px at 2048w) without clamping.
        const float maxMvUvX = std::min(0.10f, std::max(0.08f, 64.0f / static_cast<float>(std::max(1, m_impl->flowBaseW))));
        const float maxMvUvY = std::min(0.10f, std::max(0.08f, 64.0f / static_cast<float>(std::max(1, m_impl->flowBaseH))));
        // Forward flow (prev -> curr)
        m_impl->runDirectionalFlowPasses(m_impl->pyrPrev, m_impl->pyrCurr, m_impl->mvFwdFine, maxMvUvX, maxMvUvY);
        // Backward flow (curr -> prev)
        m_impl->runDirectionalFlowPasses(m_impl->pyrCurr, m_impl->pyrPrev, m_impl->mvBwdFine, maxMvUvX, maxMvUvY);

        // Pass 3A: 3x3 edge-aware (luma + optional depth/HUD) bilateral/median filter,
        // FB + depth-occlusion confidence, and static HUD lock
        m_impl->gl.bindFramebuffer(kGlFramebuffer, m_impl->mvFiltered.fbo);
        m_impl->gl.viewport(0, 0, m_impl->mvFiltered.width, m_impl->mvFiltered.height);
        m_impl->gl.useProgram(m_impl->filterProg);
        m_impl->gl.activeTexture(kGlTexture0);
        m_impl->gl.bindTexture(kGlTexture2D, m_impl->mvFwdFine.tex);
        m_impl->gl.activeTexture(kGlTexture0 + 1u);
        m_impl->gl.bindTexture(kGlTexture2D, m_impl->mvBwdFine.tex);
        m_impl->gl.activeTexture(kGlTexture0 + 2u);
        m_impl->gl.bindTexture(kGlTexture2D, m_impl->pyrPrev[0].tex);
        m_impl->gl.activeTexture(kGlTexture0 + 3u);
        m_impl->gl.bindTexture(kGlTexture2D, m_impl->pyrCurr[0].tex);
        m_impl->gl.activeTexture(kGlTexture0 + 4u);
        m_impl->gl.bindTexture(kGlTexture2D, useGuide ? prevGuideTexId : m_impl->pyrPrev[0].tex);
        m_impl->gl.activeTexture(kGlTexture0 + 5u);
        m_impl->gl.bindTexture(kGlTexture2D, useGuide ? currGuideTexId : m_impl->pyrCurr[0].tex);
        m_impl->gl.uniform1i(m_impl->locFilterMvFwd, 0);
        m_impl->gl.uniform1i(m_impl->locFilterMvBwd, 1);
        m_impl->gl.uniform1i(m_impl->locFilterPyrPrev, 2);
        m_impl->gl.uniform1i(m_impl->locFilterPyrCurr, 3);
        if (m_impl->locFilterGuidePrev >= 0)
            m_impl->gl.uniform1i(m_impl->locFilterGuidePrev, 4);
        if (m_impl->locFilterGuideCurr >= 0)
            m_impl->gl.uniform1i(m_impl->locFilterGuideCurr, 5);
        m_impl->gl.uniform2f(m_impl->locFilterFlowSize,
                             static_cast<float>(m_impl->mvFiltered.width),
                             static_cast<float>(m_impl->mvFiltered.height));
        if (m_impl->locFilterHasGuide >= 0)
            m_impl->gl.uniform1i(m_impl->locFilterHasGuide, useGuide ? 1 : 0);
        m_impl->drawFullscreenTriangle();

        // Pass 3B: 16x16 scene-cut MAD reduction + mipmap generation down to 1x1 (zero CPU readback!)
        m_impl->gl.bindFramebuffer(kGlFramebuffer, m_impl->sceneCutRt.fbo);
        m_impl->gl.viewport(0, 0, m_impl->sceneCutRt.width, m_impl->sceneCutRt.height);
        m_impl->gl.useProgram(m_impl->sceneCutProg);
        m_impl->gl.activeTexture(kGlTexture0);
        m_impl->gl.bindTexture(kGlTexture2D, m_impl->pyrPrev[2].tex);
        m_impl->gl.activeTexture(kGlTexture0 + 1u);
        m_impl->gl.bindTexture(kGlTexture2D, m_impl->pyrCurr[2].tex);
        m_impl->gl.uniform1i(m_impl->locSceneCutPrev, 0);
        m_impl->gl.uniform1i(m_impl->locSceneCutCurr, 1);
        m_impl->drawFullscreenTriangle();

        // Detach FBO before generating mipmaps for strict OpenGL 3.3 Core driver compliance
        m_impl->gl.bindFramebuffer(kGlFramebuffer, 0u);
        m_impl->gl.activeTexture(kGlTexture0);
        m_impl->gl.bindTexture(kGlTexture2D, m_impl->sceneCutRt.tex);
        m_impl->gl.generateMipmap(kGlTexture2D);

        unsigned int glErr = kGlNoError;
        while (true)
        {
            const unsigned int err = m_impl->gl.getError();
            if (err == kGlNoError)
                break;
            if (glErr == kGlNoError)
                glErr = err;
        }
        if (glErr != kGlNoError)
        {
            m_impl->flowValid = false;
            m_impl->flowUsedGuide = false;
            return false;
        }

        m_impl->flowValid = true;
        m_impl->flowUsedGuide = useGuide;
        return true;
    }

    bool FrameInterpPresenter::presentFrame(uint32_t currTexId,
                                            int currW,
                                            int currH,
                                            uint32_t prevTexId,
                                            const PresentRect &srcRect,
                                            const PresentRect &dstRect,
                                            const PresentOptions &options)
    {
        if (currTexId == 0u || currW <= 0 || currH <= 0)
            return false;

        Texture2D currTex{};
        currTex.id = currTexId;
        currTex.width = currW;
        currTex.height = currH;
        currTex.mipmaps = 1;
        currTex.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;

        const Rectangle rlSrc{srcRect.x, srcRect.y, srcRect.width, srcRect.height};
        const Rectangle rlDst{dstRect.x, dstRect.y, dstRect.width, dstRect.height};

        if (!m_impl || !m_impl->presentReady)
        {
            DrawTexturePro(currTex, rlSrc, rlDst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            return false;
        }

        const uint32_t effectivePrevId =
            (prevTexId != 0u) ? prevTexId : ((m_impl->historyValid && m_impl->historyRt.width == currW && m_impl->historyRt.height == currH) ? m_impl->historyRt.tex : 0u);

        const float clampedAlpha = std::isfinite(options.interpAlpha) ? std::clamp(options.interpAlpha, 0.0f, 1.0f) : 1.0f;
        const bool interpActive =
            options.allowInterp &&
            clampedAlpha > 0.001f &&
            clampedAlpha < 0.999f &&
            effectivePrevId != 0u &&
            m_impl->flowValid &&
            m_impl->mvFiltered.tex != 0u &&
            m_impl->sceneCutRt.tex != 0u &&
            m_impl->flowSrcW == currW &&
            m_impl->flowSrcH == currH;

        const float texSz[2] = {
            std::max(1.0f, std::fabs(srcRect.width)),
            std::max(1.0f, std::fabs(srcRect.height)),
        };
        const float dstSz[2] = {
            std::max(1.0f, std::fabs(dstRect.width)),
            std::max(1.0f, std::fabs(dstRect.height)),
        };
        const float interpAlphaVal = interpActive ? clampedAlpha : 1.0f;
        const int flowValidVal = interpActive ? 1 : 0;
        const int hasGuideVal = (interpActive && m_impl->flowUsedGuide) ? 1 : 0;
        const int filterModeVal = static_cast<int>(options.filterMode);
        const float casStrengthVal = (options.filterMode == DisplayFilterMode::Nearest)
                                         ? 0.0f
                                         : sharpnessToCasWeight(options.sharpness);
        const int postFxVal = static_cast<int>(options.postFx);
        const float gammaVal = std::isfinite(options.gamma) ? std::clamp(options.gamma, 0.80f, 1.30f) : 1.00f;
        const int ditherVal = options.dither ? 1 : 0;

        // When Nearest filtering is paired with active motion-compensated interpolation,
        // temporarily sample curr/prev with GL_LINEAR so fractional warped UVs do not shimmer
        // (sampleSource still snaps static/non-warped pixels to exact texel centers).
        const bool tempLinearForNearest =
            interpActive &&
            options.filterMode == DisplayFilterMode::Nearest &&
            m_impl->gl.loaded;
        int savedTex0Binding = 0;
        if (tempLinearForNearest)
        {
            rlDrawRenderBatchActive();
            m_impl->gl.activeTexture(kGlTexture0);
            m_impl->gl.getIntegerv(kGlTextureBinding2D, &savedTex0Binding);
        }

        {
            ScopedLinearClamp currLinearGuard(m_impl->gl, tempLinearForNearest ? currTexId : 0u);
            ScopedLinearClamp prevLinearGuard(
                m_impl->gl,
                (tempLinearForNearest && effectivePrevId != currTexId) ? effectivePrevId : 0u);
            if (tempLinearForNearest)
            {
                m_impl->gl.activeTexture(kGlTexture0);
                unsigned int restoreTex0 = (savedTex0Binding > 0) ? static_cast<unsigned int>(savedTex0Binding) : 0u;
                if (restoreTex0 != 0u && m_impl->gl.isTexture && m_impl->gl.isTexture(restoreTex0) == 0u)
                    restoreTex0 = 0u;
                m_impl->gl.bindTexture(kGlTexture2D, restoreTex0);
            }

            // Bind shader BEFORE SetShaderValueTexture so BeginShaderMode's batch flush does not clear activeTextureId[]
            BeginShaderMode(m_impl->presentShader);
            SetShaderValue(m_impl->presentShader, m_impl->locTexSize, texSz, SHADER_UNIFORM_VEC2);
            SetShaderValue(m_impl->presentShader, m_impl->locDstSize, dstSz, SHADER_UNIFORM_VEC2);
            SetShaderValue(m_impl->presentShader, m_impl->locInterpAlpha, &interpAlphaVal, SHADER_UNIFORM_FLOAT);
            SetShaderValue(m_impl->presentShader, m_impl->locFlowValid, &flowValidVal, SHADER_UNIFORM_INT);
            if (m_impl->locHasGuide >= 0)
                SetShaderValue(m_impl->presentShader, m_impl->locHasGuide, &hasGuideVal, SHADER_UNIFORM_INT);
            SetShaderValue(m_impl->presentShader, m_impl->locFilterMode, &filterModeVal, SHADER_UNIFORM_INT);
            SetShaderValue(m_impl->presentShader, m_impl->locCasStrength, &casStrengthVal, SHADER_UNIFORM_FLOAT);
            SetShaderValue(m_impl->presentShader, m_impl->locPostFx, &postFxVal, SHADER_UNIFORM_INT);
            SetShaderValue(m_impl->presentShader, m_impl->locGamma, &gammaVal, SHADER_UNIFORM_FLOAT);
            SetShaderValue(m_impl->presentShader, m_impl->locDither, &ditherVal, SHADER_UNIFORM_INT);

            if (interpActive)
            {
                Texture2D prevTex{};
                prevTex.id = effectivePrevId;
                prevTex.width = currW;
                prevTex.height = currH;
                prevTex.mipmaps = 1;
                prevTex.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;

                Texture2D mvTex{};
                mvTex.id = m_impl->mvFiltered.tex;
                mvTex.width = m_impl->mvFiltered.width;
                mvTex.height = m_impl->mvFiltered.height;
                mvTex.mipmaps = 1;

                Texture2D cutTex{};
                cutTex.id = m_impl->sceneCutRt.tex;
                cutTex.width = m_impl->sceneCutRt.width;
                cutTex.height = m_impl->sceneCutRt.height;
                cutTex.mipmaps = 5;

                SetShaderValueTexture(m_impl->presentShader, m_impl->locTexPrev, prevTex);
                SetShaderValueTexture(m_impl->presentShader, m_impl->locMvTex, mvTex);
                SetShaderValueTexture(m_impl->presentShader, m_impl->locSceneCutTex, cutTex);
            }
            else
            {
                // Point unused sampler uniforms safely to unit 0 (currTex) so every sampler stays valid
                const int unit0 = 0;
                SetShaderValue(m_impl->presentShader, m_impl->locTexPrev, &unit0, SHADER_UNIFORM_INT);
                SetShaderValue(m_impl->presentShader, m_impl->locMvTex, &unit0, SHADER_UNIFORM_INT);
                SetShaderValue(m_impl->presentShader, m_impl->locSceneCutTex, &unit0, SHADER_UNIFORM_INT);
            }

            DrawTexturePro(currTex, rlSrc, rlDst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            EndShaderMode();
        }

        if (tempLinearForNearest)
        {
            m_impl->gl.activeTexture(kGlTexture0);
            unsigned int restoreTex0 = (savedTex0Binding > 0) ? static_cast<unsigned int>(savedTex0Binding) : 0u;
            if (restoreTex0 != 0u && m_impl->gl.isTexture && m_impl->gl.isTexture(restoreTex0) == 0u)
                restoreTex0 = 0u;
            m_impl->gl.bindTexture(kGlTexture2D, restoreTex0);
        }

        // Explicitly unbind auxiliary flow/history texture units 1..3 so subsequent
        // releaseFlowResources() / shutdown() / flow resize never leaves deleted texture
        // handles bound in strict OpenGL 3.3 Core contexts (AMD GL_INVALID_OPERATION 0x0502).
        if (interpActive && m_impl->gl.activeTexture && m_impl->gl.bindTexture)
        {
            for (unsigned int unit = 1u; unit <= 3u; ++unit)
            {
                m_impl->gl.activeTexture(kGlTexture0 + unit);
                m_impl->gl.bindTexture(kGlTexture2D, 0u);
            }
            m_impl->gl.activeTexture(kGlTexture0);
        }

        return true;
    }

#endif // !PLATFORM_VITA && !__ANDROID__
} // namespace ps2_present
