#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "dothack/imoq_hooks.h"
#include "ps2_stubs.h"
#include "runtime/ps2_save_state.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#endif

namespace
{
    constinit DothackHookConfig g_cfg{};
    thread_local int g_worldSpritePosPivotDepth = 0;
    thread_local float g_lastHpBarWorldX = 256.0f;
    thread_local bool g_hasHpBarWorldX = false;
    thread_local float g_lastTargetReticleWorldX = 256.0f;
    thread_local bool g_hasTargetReticleWorldX = false;

#if defined(_WIN32)
    LONG WINAPI dothackCrashHandler(EXCEPTION_POINTERS *info)
    {
        if (!info || !info->ExceptionRecord)
            return EXCEPTION_CONTINUE_SEARCH;

        const DWORD code = info->ExceptionRecord->ExceptionCode;
        // Ignore C++ exceptions (0xE06D7363) and thread-naming exceptions (0x406D1388)
        if (code == 0xE06D7363u || code == 0x406D1388u || code == DBG_PRINTEXCEPTION_C)
            return EXCEPTION_CONTINUE_SEARCH;

        void *addr = info->ExceptionRecord->ExceptionAddress;
        HMODULE mod = nullptr;
        char modName[MAX_PATH] = "<unknown>";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(addr), &mod) && mod)
        {
            GetModuleFileNameA(mod, modName, sizeof(modName));
        }
        const uintptr_t rel = mod ? (reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod)) : 0;

        std::fprintf(stderr,
                     "\n[CRASH][%s] Exception 0x%08lX at %p (%s + 0x%llX)\n",
                     g_cfg.gameName ? g_cfg.gameName : "IMOQ",
                     static_cast<unsigned long>(code),
                     addr,
                     modName,
                     static_cast<unsigned long long>(rel));
        if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2)
        {
            std::fprintf(stderr,
                         "[CRASH] Access violation %s address 0x%llX\n",
                         info->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                         static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]));
        }

        HANDLE proc = GetCurrentProcess();
        SymInitialize(proc, nullptr, TRUE);
        void *frames[24] = {};
        const USHORT captured = CaptureStackBackTrace(0, 24, frames, nullptr);
        alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 256];
        auto *sym = reinterpret_cast<SYMBOL_INFO *>(symBuf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        for (USHORT i = 0; i < captured; ++i)
        {
            DWORD64 disp = 0;
            if (SymFromAddr(proc, reinterpret_cast<DWORD64>(frames[i]), &disp, sym))
            {
                std::fprintf(stderr, "  #%02u %p %s + 0x%llX\n", i, frames[i], sym->Name, static_cast<unsigned long long>(disp));
            }
            else
            {
                HMODULE fmod = nullptr;
                char fmodName[MAX_PATH] = "?";
                if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       static_cast<LPCSTR>(frames[i]), &fmod) && fmod)
                {
                    GetModuleFileNameA(fmod, fmodName, sizeof(fmodName));
                }
                const uintptr_t frel = fmod ? (reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(fmod)) : 0;
                std::fprintf(stderr, "  #%02u %p %s + 0x%llX\n", i, frames[i], fmodName, static_cast<unsigned long long>(frel));
            }
        }
        std::fflush(stderr);
        std::fflush(stdout);
        return EXCEPTION_EXECUTE_HANDLER;
    }
#endif

    bool readGuestU32Safe(const uint8_t *rdram, uint32_t addr, uint32_t &out)
    {
        if (!rdram || addr == 0u)
            return false;
        const uint32_t phys = addr & PS2_RAM_MASK;
        if (phys + 4u > PS2_RAM_SIZE)
            return false;
        std::memcpy(&out, rdram + phys, 4u);
        return true;
    }

    bool readGuestF32Safe(const uint8_t *rdram, uint32_t addr, float &out)
    {
        if (!rdram || addr == 0u)
            return false;
        const uint32_t phys = addr & PS2_RAM_MASK;
        if (phys + 4u > PS2_RAM_SIZE)
            return false;
        std::memcpy(&out, rdram + phys, 4u);
        return true;
    }

    bool writeGuestF32Safe(uint8_t *rdram, uint32_t addr, float val)
    {
        if (!rdram || addr == 0u)
            return false;
        const uint32_t phys = addr & PS2_RAM_MASK;
        if (phys + 4u > PS2_RAM_SIZE)
            return false;
        std::memcpy(rdram + phys, &val, 4u);
        return true;
    }

    bool readGuestF32RuntimeSafe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, float &out)
    {
        if (!rdram || addr == 0u)
            return false;
        if (PS2Runtime::isSpecialAddress(addr))
        {
            if (!runtime || !ctx)
                return false;
            const uint32_t bits = runtime->Load32(rdram, ctx, addr);
            std::memcpy(&out, &bits, sizeof(out));
            return true;
        }
        return readGuestF32Safe(rdram, addr, out);
    }

    bool writeGuestF32RuntimeSafe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, float val)
    {
        if (!rdram || addr == 0u)
            return false;
        if (PS2Runtime::isSpecialAddress(addr))
        {
            if (!runtime || !ctx)
                return false;
            uint32_t bits = 0u;
            std::memcpy(&bits, &val, sizeof(bits));
            runtime->Store32(rdram, ctx, addr, bits);
            return true;
        }
        return writeGuestF32Safe(rdram, addr, val);
    }

    uint64_t getRegU64Safe(const R5900Context *ctx, int reg)
    {
        if (!ctx || reg <= 0 || reg > 31)
            return 0ull;
        uint64_t val = 0ull;
        std::memcpy(&val, &ctx->r[reg], sizeof(val));
        return val;
    }

    void setReturnRawU64(R5900Context *ctx, uint64_t val)
    {
        if (!ctx)
            return;
        ctx->r[2] = _mm_set_epi64x(0, static_cast<int64_t>(val));
    }

    // Native IEEE-754 overrides for libgcc 64-bit soft-float helpers whose recompiled MIPS code
    // uses 64-bit sign branches (BLEZ/BGTZ/BLTZ/BGEZ) on 64-bit GPRs (e.g. _fpadd_parts's
    // `dsubu $v1; bltzl $v1` corrupting __floatdisf(-1LL) on Status/Equipment screens, and
    // __fixunsdfdi/__fixunssfdi's `dsll32 $s0; bltz $s0`).
    void hookDothackAddDf3(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        if (!ctx)
            return;
        const uint64_t aBits = getRegU64Safe(ctx, 4);
        const uint64_t bBits = getRegU64Safe(ctx, 5);
        double a = 0.0;
        double b = 0.0;
        std::memcpy(&a, &aBits, sizeof(a));
        std::memcpy(&b, &bBits, sizeof(b));
        const double r = a + b;
        uint64_t rBits = 0ull;
        std::memcpy(&rBits, &r, sizeof(rBits));
        setReturnRawU64(ctx, rBits);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hookDothackSubDf3(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        if (!ctx)
            return;
        const uint64_t aBits = getRegU64Safe(ctx, 4);
        const uint64_t bBits = getRegU64Safe(ctx, 5);
        double a = 0.0;
        double b = 0.0;
        std::memcpy(&a, &aBits, sizeof(a));
        std::memcpy(&b, &bBits, sizeof(b));
        const double r = a - b;
        uint64_t rBits = 0ull;
        std::memcpy(&rBits, &r, sizeof(rBits));
        setReturnRawU64(ctx, rBits);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hookDothackFixUnsDfDi(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        if (!ctx)
            return;
        const uint64_t aBits = getRegU64Safe(ctx, 4);
        double a = 0.0;
        std::memcpy(&a, &aBits, sizeof(a));
        uint64_t r = 0ull;
        if (!std::isnan(a) && a >= 0.0)
        {
            if (a >= 18446744073709551616.0)
                r = 0xFFFFFFFFFFFFFFFFull;
            else
                r = static_cast<uint64_t>(a);
        }
        setReturnRawU64(ctx, r);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hookDothackFixUnsSfDi(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        if (!ctx)
            return;
        const float a = ctx->f[12];
        uint64_t r = 0ull;
        if (!std::isnan(a) && a >= 0.0f)
        {
            if (a >= 18446744073709551616.0f)
                r = 0xFFFFFFFFFFFFFFFFull;
            else
                r = static_cast<uint64_t>(a);
        }
        setReturnRawU64(ctx, r);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hookDothackPerspectiveProjection(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_cfg.origPerspProj)
            return;

        const float wScale = runtime ? runtime->widescreenHorizontalScale() : 1.0f;
        if (wScale >= 0.999f || wScale <= 0.1f)
        {
            g_cfg.origPerspProj(rdram, ctx, runtime);
            return;
        }

        // Perspective projection builder($a0=M_proj, $a1=M_clip, $a2=M_screen2, $f12=zProj, $f13=aspectX, $f14=aspectY*pixelAspect, ...)
        // Hor+ widescreen: scale aspectX ($f13) by (4/3)/targetAspect for wider horizontal FOV,
        // then widen M_clip[0][0] by the same factor (preventing VU0/VU1 frustum culling and
        // Sutherland-Hodgman polygon clipping at the 4:3 edges on ultrawide spell beams/VFX)
        // and divide M_screen2[0][0] by wScale so (M_screen2 * M_clip)[0][0] == M_proj[0][0] identically.
        // Note: ccView::SetCamera passes M_clip in PS2 scratchpad (0x70000080), so we MUST access
        // clipAddr via the runtime's special-address-aware Load32/Store32 helpers instead of masking
        // into low RDRAM.
        const uint32_t clipAddr = getRegU32(ctx, 5);
        const uint32_t screen2Addr = getRegU32(ctx, 6);
        ctx->f[13] *= wScale;
        g_cfg.origPerspProj(rdram, ctx, runtime);

        if (rdram)
        {
            float clipX = 0.0f;
            if (clipAddr != 0u && readGuestF32RuntimeSafe(rdram, ctx, runtime, clipAddr, clipX))
            {
                clipX *= wScale;
                writeGuestF32RuntimeSafe(rdram, ctx, runtime, clipAddr, clipX);
            }
            float scr2X = 0.0f;
            if (screen2Addr != 0u && readGuestF32RuntimeSafe(rdram, ctx, runtime, screen2Addr, scr2X))
            {
                scr2X /= wScale;
                writeGuestF32RuntimeSafe(rdram, ctx, runtime, screen2Addr, scr2X);
            }
        }
    }

    struct PendingSubViewViewport
    {
        bool active = false;
        uint32_t viewAddr = 0u;
        uint32_t expectedRa = 0u;
        uint32_t entrySp = 0u;
        float origX = 0.0f;
        float origW = 0.0f;
        float origCenterX = 0.0f;
        float origScaleX = 1.0f;
        float origOffsetX = 0.0f;
        bool restoreOffsetX = false;
    };

    thread_local PendingSubViewViewport g_pendingSubViewViewports[8] = {};

    struct PendingSubViewOffset
    {
        bool active = false;
        uint32_t viewAddr = 0u;
        uint32_t expectedRa = 0u;
        uint32_t entrySp = 0u;
        float origScaleX = 1.0f;
        float origOffsetX = 0.0f;
    };

    thread_local PendingSubViewOffset g_pendingSubViewOffsets[8] = {};

    constexpr uint32_t kViewOffsetRotAngle = 0x26Cu;
    constexpr uint32_t kViewOffsetOffsetX = 0x270u;

    float readDothackVirtualWidth(const uint8_t *rdram)
    {
        float virtualW = 512.0f;
        if (g_cfg.virtualWidthAddr != 0u && readGuestF32Safe(rdram, g_cfg.virtualWidthAddr, virtualW))
        {
            if (!std::isfinite(virtualW) || virtualW < 64.0f || virtualW > 4096.0f)
                virtualW = 512.0f;
        }
        return virtualW;
    }

    // Aspect-correct sub-viewport ccViews (e.g. Field/Dungeon minimap, Desktop scrolled windows,
    // picture-in-picture views) so their GS SCISSOR, 3D viewport center, and 2D layerScreenMatrix
    // all stay aligned inside the 4:3 HUD safe zone with zero clipping or double-scaling.
    // Restores the original unscaled x/w/centerX/scaleX metadata fields on return so callers that
    // re-invoke ccView::SetViewport from stored ccView fields remain 100% idempotent.
    void hookDothackViewSetViewport(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_cfg.origViewSetViewport)
            return;

        if (rdram && ctx && runtime && ctx->pc == g_cfg.viewSetViewportAddr && runtime->hudAspectCorrection())
        {
            const float wScale = runtime->widescreenHorizontalScale();
            if (wScale < 0.999f && wScale > 0.1f)
            {
                const float virtualW = readDothackVirtualWidth(rdram);
                const float origX = ctx->f[12];
                const float origW = ctx->f[14];
                const float origCenterX = ctx->f[16];
                const float origScaleX = ctx->f[18];
                const uint32_t viewAddr = getRegU32(ctx, 4);
                if (viewAddr != 0u &&
                    std::isfinite(origX) && std::isfinite(origW) &&
                    std::isfinite(origCenterX) && std::isfinite(origScaleX) &&
                    origW > 4.0f && origW < (virtualW - 4.0f))
                {
                    int slotIdx = -1;
                    for (int i = 0; i < 8; ++i)
                    {
                        if (g_pendingSubViewViewports[i].active && g_pendingSubViewViewports[i].viewAddr == viewAddr)
                        {
                            slotIdx = i;
                            break;
                        }
                        if (!g_pendingSubViewViewports[i].active && slotIdx < 0)
                            slotIdx = i;
                    }
                    if (slotIdx >= 0)
                    {
                        float origOffsetX = 0.0f;
                        const bool hasOffsetX =
                            readGuestF32Safe(rdram, viewAddr + kViewOffsetOffsetX, origOffsetX) &&
                            std::isfinite(origOffsetX) && origOffsetX != 0.0f;
                        g_pendingSubViewViewports[slotIdx] = PendingSubViewViewport{
                            true,
                            viewAddr,
                            getRegU32(ctx, 31),
                            getRegU32(ctx, 29),
                            origX,
                            origW,
                            origCenterX,
                            origScaleX,
                            origOffsetX,
                            hasOffsetX};
                        if (hasOffsetX)
                            writeGuestF32Safe(rdram, viewAddr + kViewOffsetOffsetX, origOffsetX * wScale);
                        const float halfW = 0.5f * virtualW;
                        ctx->f[12] = halfW + (origX - halfW) * wScale;
                        ctx->f[14] = origW * wScale;
                        ctx->f[16] = origCenterX * wScale;
                        ctx->f[18] = origScaleX * wScale;
                    }
                }
            }
        }

        g_cfg.origViewSetViewport(rdram, ctx, runtime);

        if (rdram && ctx)
        {
            const uint32_t curPc = ctx->pc;
            const uint32_t curSp = getRegU32(ctx, 29);
            for (int i = 0; i < 8; ++i)
            {
                PendingSubViewViewport &slot = g_pendingSubViewViewports[i];
                if (slot.active && curPc == slot.expectedRa && curSp == slot.entrySp)
                {
                    writeGuestF32Safe(rdram, slot.viewAddr + g_cfg.viewOffsetX, slot.origX);
                    writeGuestF32Safe(rdram, slot.viewAddr + g_cfg.viewOffsetW, slot.origW);
                    writeGuestF32Safe(rdram, slot.viewAddr + g_cfg.viewOffsetCenterX, slot.origCenterX);
                    writeGuestF32Safe(rdram, slot.viewAddr + g_cfg.viewOffsetScaleX, slot.origScaleX);
                    if (slot.restoreOffsetX)
                        writeGuestF32Safe(rdram, slot.viewAddr + kViewOffsetOffsetX, slot.origOffsetX);
                    slot.active = false;
                    break;
                }
            }
        }
    }

    // Companion hook for ccView::SetOffset on aspect-corrected sub-views:
    // ensures any direct scroll/offset update preserves wScale on both M[0][0] and offsetX,
    // while restoring unscaled scaleX/offsetX metadata so later live aspect switches re-bake cleanly.
    void hookDothackViewSetOffset(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_cfg.origViewSetOffset)
            return;

        if (rdram && ctx && runtime && ctx->pc == g_cfg.viewSetOffsetAddr && runtime->hudAspectCorrection())
        {
            const float wScale = runtime->widescreenHorizontalScale();
            if (wScale < 0.999f && wScale > 0.1f)
            {
                const uint32_t viewAddr = getRegU32(ctx, 4);
                const float virtualW = readDothackVirtualWidth(rdram);
                float viewW = virtualW;
                float origScaleX = 1.0f;
                const float origOffsetX = ctx->f[12];
                if (viewAddr != 0u &&
                    readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetW, viewW) &&
                    readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetScaleX, origScaleX) &&
                    std::isfinite(viewW) && std::isfinite(origScaleX) && std::isfinite(origOffsetX) &&
                    viewW > 4.0f && viewW < (virtualW - 4.0f))
                {
                    int slotIdx = -1;
                    for (int i = 0; i < 8; ++i)
                    {
                        if (g_pendingSubViewOffsets[i].active && g_pendingSubViewOffsets[i].viewAddr == viewAddr)
                        {
                            slotIdx = i;
                            break;
                        }
                        if (!g_pendingSubViewOffsets[i].active && slotIdx < 0)
                            slotIdx = i;
                    }
                    if (slotIdx >= 0)
                    {
                        g_pendingSubViewOffsets[slotIdx] = PendingSubViewOffset{
                            true, viewAddr, getRegU32(ctx, 31), getRegU32(ctx, 29), origScaleX, origOffsetX};
                        writeGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetScaleX, origScaleX * wScale);
                        ctx->f[12] = origOffsetX * wScale;
                    }
                }
            }
        }

        g_cfg.origViewSetOffset(rdram, ctx, runtime);

        if (rdram && ctx)
        {
            const uint32_t curPc = ctx->pc;
            const uint32_t curSp = getRegU32(ctx, 29);
            for (int i = 0; i < 8; ++i)
            {
                PendingSubViewOffset &slot = g_pendingSubViewOffsets[i];
                if (slot.active && curPc == slot.expectedRa && curSp == slot.entrySp)
                {
                    writeGuestF32Safe(rdram, slot.viewAddr + g_cfg.viewOffsetScaleX, slot.origScaleX);
                    writeGuestF32Safe(rdram, slot.viewAddr + kViewOffsetOffsetX, slot.origOffsetX);
                    slot.active = false;
                    break;
                }
            }
        }
    }

    // Dynamically re-bake sub-viewport ccViews (minimap, Field Overall Map, Desktop sub-windows)
    // whenever the active display aspect ratio or HUD aspect mode differs from the scale baked into
    // layerScreenMatrix M[0][0] (e.g. after live F2/F7 aspect switches or loading a savestate
    // recorded at a different aspect ratio).
    void resyncSubViewViewportIfStale(uint8_t *rdram,
                                      R5900Context *ctx,
                                      PS2Runtime *runtime,
                                      uint32_t viewAddr,
                                      float virtualW,
                                      bool hudCorrect,
                                      float wScale)
    {
        static thread_local bool s_inResync = false;
        if (s_inResync || !rdram || !ctx || !runtime || viewAddr == 0u ||
            !g_cfg.origViewSetViewport || g_cfg.viewSetViewportAddr == 0u)
            return;

        float origScaleX = 0.0f, origScaleY = 0.0f;
        float origCenterX = 0.0f, origCenterY = 0.0f;
        float origX = 0.0f, origY = 0.0f, origW = 0.0f, origH = 0.0f;
        float bakedM00 = 0.0f;
        float rotAngle = 0.0f;
        if (!readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetScaleX, origScaleX) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetScaleX + 4u, origScaleY) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetCenterX, origCenterX) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetCenterX + 4u, origCenterY) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetX, origX) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetX + 4u, origY) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetW, origW) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetW + 4u, origH) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetLayerM00, bakedM00) ||
            !readGuestF32Safe(rdram, viewAddr + kViewOffsetRotAngle, rotAngle))
            return;

        if (!std::isfinite(origScaleX) || !std::isfinite(origScaleY) ||
            !std::isfinite(origCenterX) || !std::isfinite(origCenterY) ||
            !std::isfinite(origX) || !std::isfinite(origY) ||
            !std::isfinite(origW) || !std::isfinite(origH) ||
            !std::isfinite(bakedM00) || !std::isfinite(rotAngle) ||
            std::fabs(origScaleX) < 1e-4f || origW <= 4.0f || std::fabs(rotAngle) > 1e-4f)
            return;

        float fbW = virtualW;
        const uint32_t gp = getRegU32(ctx, 28);
        uint32_t sysPtr = 0u;
        if (readGuestU32Safe(rdram, gp + static_cast<uint32_t>(g_cfg.spriteLayerGpOffset + 8), sysPtr) &&
            sysPtr != 0u)
        {
            const uint32_t phys = (sysPtr + 0xCu) & PS2_RAM_MASK;
            if (phys + 2u <= PS2_RAM_SIZE)
            {
                uint16_t rawFbW = 0u;
                std::memcpy(&rawFbW, rdram + phys, 2u);
                if (rawFbW >= 64u && rawFbW <= 4096u)
                    fbW = static_cast<float>(rawFbW);
            }
        }

        const float desiredScale = (hudCorrect && wScale > 0.1f && wScale < 0.999f) ? wScale : 1.0f;
        const float expectedM00 = (fbW * 16.0f / virtualW) * origScaleX * desiredScale;
        if (std::fabs(bakedM00 - expectedM00) <= 0.05f)
            return;

        const uint32_t curSp = getRegU32(ctx, 29);
        if (curSp < 0x1000u)
            return;
        const uint32_t callSp = (curSp - 0x100u) & ~0xFu;

        s_inResync = true;
        R5900Context callCtx = *ctx;
        callCtx.pc = g_cfg.viewSetViewportAddr;
        callCtx.in_delay_slot = false;
        callCtx.branch_pc = 0u;
        callCtx.r[4] = _mm_set_epi32(0, 0, 0, static_cast<int32_t>(viewAddr));
        callCtx.r[29] = _mm_set_epi32(0, 0, 0, static_cast<int32_t>(callSp));
        callCtx.r[31] = _mm_set_epi32(0, 0, 0, static_cast<int32_t>(0xFFFFFFFCu));
        callCtx.f[12] = origX;
        callCtx.f[13] = origY;
        callCtx.f[14] = origW;
        callCtx.f[15] = origH;
        callCtx.f[16] = origCenterX;
        callCtx.f[17] = origCenterY;
        callCtx.f[18] = origScaleX;
        callCtx.f[19] = origScaleY;
        hookDothackViewSetViewport(rdram, &callCtx, runtime);
        s_inResync = false;
    }

    // Aspect-correct 2D HUD / portraits / fonts / menus in 16:9 & 21:9:
    // Temporarily scales layerScreenMatrix M[0][0] (view+viewOffsetLayerM00) by wScale around pivotX
    // (centered virtualW/2 for normal HUD, or sprite->posX for floating battle damage numbers)
    // while leaving ccScFade, bloom, shadows, and full-width solid bars/dimmers edge-to-edge.
    void hookDothackSpriteHud(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_cfg.origSpriteMakePacket)
            return;

        if (!rdram || !ctx)
        {
            g_cfg.origSpriteMakePacket(rdram, ctx, runtime);
            return;
        }

        const float wScale = runtime ? runtime->widescreenHorizontalScale() : 1.0f;
        const bool hudCorrect = runtime ? runtime->hudAspectCorrection() : true;
        const bool freshEntry = (ctx->pc == g_cfg.spriteMakePacketAddr);
        const uint32_t spriteAddr = freshEntry ? getRegU32(ctx, 4)
                                               : getRegU32(ctx, static_cast<int>(g_cfg.spriteRegResumed));
        uint32_t layerAddr = 0u;
        if (freshEntry)
        {
            readGuestU32Safe(rdram, spriteAddr + g_cfg.spriteOffsetLayer, layerAddr);
            if (layerAddr == 0u)
            {
                const uint32_t gp = getRegU32(ctx, 28);
                const uint32_t defaultLayerPtrAddr = gp + static_cast<uint32_t>(g_cfg.spriteLayerGpOffset);
                readGuestU32Safe(rdram, defaultLayerPtrAddr, layerAddr);
            }
        }
        else
        {
            layerAddr = getRegU32(ctx, static_cast<int>(g_cfg.layerRegResumed));
        }

        uint32_t viewAddr = 0u;
        if (spriteAddr == 0u || layerAddr == 0u ||
            !readGuestU32Safe(rdram, layerAddr + g_cfg.layerOffsetView, viewAddr) || viewAddr == 0u)
        {
            g_cfg.origSpriteMakePacket(rdram, ctx, runtime);
            return;
        }

        const float virtualW = readDothackVirtualWidth(rdram);

        // Sub-viewport ccViews (minimap, Field Overall Map, Desktop scrolled sub-windows, etc.)
        // have their GS SCISSOR and layerScreenMatrix baked by hookDothackViewSetViewport.
        // Re-sync them dynamically whenever aspect or HUD aspect changed since they were created.
        float viewW = virtualW;
        if (readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetW, viewW) &&
            std::isfinite(viewW) && viewW > 4.0f && viewW < (virtualW - 4.0f))
        {
            if (freshEntry)
            {
                resyncSubViewViewportIfStale(rdram, ctx, runtime, viewAddr, virtualW, hudCorrect, wScale);
            }
            g_cfg.origSpriteMakePacket(rdram, ctx, runtime);
            return;
        }

        if (!hudCorrect || wScale >= 0.999f || wScale <= 0.1f)
        {
            g_cfg.origSpriteMakePacket(rdram, ctx, runtime);
            return;
        }

        uint32_t flags = 0u;
        float offsetX = 0.0f;
        float posX = 0.0f;
        float sizeX = 0.0f;
        readGuestU32Safe(rdram, spriteAddr + g_cfg.spriteOffsetFlags, flags);
        readGuestF32Safe(rdram, spriteAddr + g_cfg.spriteOffsetOffX, offsetX);
        readGuestF32Safe(rdram, spriteAddr + g_cfg.spriteOffsetPosX, posX);
        readGuestF32Safe(rdram, spriteAddr + g_cfg.spriteOffsetSizeX, sizeX);

        // Keep full-width solid bars/dimmers (e.g. menu screen dimmers, cutscene letterbox bands)
        // and fullscreen field/dungeon atmosphere VFX overlays (TEX_sfsmo1) edge-to-edge.
        // 1) gcmn.prg's tiled translucent menu screen-dimmer draws a 4x2 grid of 128x224 tiles covering
        //    0..512 x 0..448 behind PERSONAL, PARTY, Items, Equipment, Status, and Chaos Gate menus.
        //    Keep all 8 tiles full-width edge-to-edge so ultrawide menus never show 4:3 dimmer seams.
        const uint32_t sp = getRegU32(ctx, 29);
        uint32_t callerRa = freshEntry ? getRegU32(ctx, 31) : 0u;
        if (!freshEntry)
            readGuestU32Safe(rdram, sp + g_cfg.spriteFrameRaOffset, callerRa);

        uint32_t grandParentRa = 0u;
        if (g_cfg.spriteDrawWrapperRa != 0u && callerRa == g_cfg.spriteDrawWrapperRa)
        {
            const uint32_t gpRaOff = freshEntry ? g_cfg.spriteDrawWrapperGpRaOffFresh
                                                : g_cfg.spriteDrawWrapperGpRaOffResumed;
            readGuestU32Safe(rdram, sp + gpRaOff, grandParentRa);
        }
        if ((g_cfg.menuDimmerGrandParentRa != 0u && grandParentRa == g_cfg.menuDimmerGrandParentRa) ||
            (g_cfg.fieldSmokeOverlayGrandParentRa != 0u && grandParentRa == g_cfg.fieldSmokeOverlayGrandParentRa))
        {
            g_cfg.origSpriteMakePacket(rdram, ctx, runtime);
            return;
        }
        // 2) Full-width untextured or <=32x32 swatch quads (leftX <= 4, rightX >= virtualW - 4).
        //    Full-screen artwork/wallpapers (Desktop, Title) use large textures/cells and stay 4:3 aspect-correct.
        const float leftX = posX + offsetX;
        if (std::isfinite(leftX) && std::isfinite(sizeX) &&
            sizeX >= (virtualW - 4.0f) &&
            leftX <= 4.0f && (leftX + sizeX) >= (virtualW - 4.0f))
        {
            bool isSolidFullscreenOverlay = ((flags & 0x1u) == 0u);
            if (!isSolidFullscreenOverlay)
            {
                uint32_t tex0Lo = 0u;
                uint32_t tex0Hi = 0u;
                if (readGuestU32Safe(rdram, spriteAddr + g_cfg.spriteOffsetTex0, tex0Lo) &&
                    readGuestU32Safe(rdram, spriteAddr + g_cfg.spriteOffsetTex0 + 4u, tex0Hi))
                {
                    const uint64_t tex0 = static_cast<uint64_t>(tex0Lo) | (static_cast<uint64_t>(tex0Hi) << 32);
                    const uint32_t tw = static_cast<uint32_t>((tex0 >> 26) & 0xFu);
                    const uint32_t th = static_cast<uint32_t>((tex0 >> 30) & 0xFu);
                    if (tw <= 4u && th <= 4u)
                        isSolidFullscreenOverlay = true;
                }
            }
            if (!isSolidFullscreenOverlay)
            {
                uint32_t cellW = 0u;
                uint32_t cellH = 0u;
                if (readGuestU32Safe(rdram, spriteAddr + g_cfg.spriteOffsetCellW, cellW) &&
                    readGuestU32Safe(rdram, spriteAddr + g_cfg.spriteOffsetCellH, cellH) &&
                    cellW <= 32u && cellH <= 32u)
                {
                    isSolidFullscreenOverlay = true;
                }
            }
            if (isSolidFullscreenOverlay)
            {
                g_cfg.origSpriteMakePacket(rdram, ctx, runtime);
                return;
            }
        }

        float origM00 = 0.0f;
        float origM30 = 0.0f;
        if (!readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetLayerM00, origM00) ||
            !readGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetLayerM30, origM30) ||
            !std::isfinite(origM00) || !std::isfinite(origM30))
        {
            g_cfg.origSpriteMakePacket(rdram, ctx, runtime);
            return;
        }

        float pivotX = 0.5f * virtualW;

        const bool isHpBarSprite =
            g_hasHpBarWorldX && grandParentRa != 0u &&
            ((g_cfg.hpBarFillDrawRa != 0u && grandParentRa == g_cfg.hpBarFillDrawRa) ||
             (g_cfg.hpBarBgDrawRa != 0u && grandParentRa == g_cfg.hpBarBgDrawRa));
        const bool isTargetReticleCorner =
            g_hasTargetReticleWorldX && grandParentRa != 0u &&
            ((g_cfg.targetReticleCornerRas[0] != 0u && grandParentRa == g_cfg.targetReticleCornerRas[0]) ||
             (g_cfg.targetReticleCornerRas[1] != 0u && grandParentRa == g_cfg.targetReticleCornerRas[1]) ||
             (g_cfg.targetReticleCornerRas[2] != 0u && grandParentRa == g_cfg.targetReticleCornerRas[2]) ||
             (g_cfg.targetReticleCornerRas[3] != 0u && grandParentRa == g_cfg.targetReticleCornerRas[3]));
        const bool isEnemyTagText =
            g_cfg.enemyTagTextDirectRa != 0u && callerRa == g_cfg.enemyTagTextDirectRa;
        const bool isEnemyTagBox =
            g_cfg.enemyTagBoxDrawRa != 0u && grandParentRa != 0u && grandParentRa == g_cfg.enemyTagBoxDrawRa;
        const bool isTargetCenteredMarker =
            grandParentRa != 0u &&
            ((g_cfg.targetTagDrawRa != 0u && grandParentRa == g_cfg.targetTagDrawRa) ||
             (g_cfg.targetBigDiamondDrawRa != 0u && grandParentRa == g_cfg.targetBigDiamondDrawRa) ||
             (g_cfg.targetSmallDiamondDrawRa != 0u && grandParentRa == g_cfg.targetSmallDiamondDrawRa));

        if (isHpBarSprite)
        {
            pivotX = g_lastHpBarWorldX;
        }
        else if (isTargetReticleCorner)
        {
            pivotX = g_lastTargetReticleWorldX;
        }
        else if (isEnemyTagText)
        {
            if (std::isfinite(posX))
                pivotX = posX + 25.0f;
        }
        else if (isEnemyTagBox)
        {
            if (std::isfinite(posX))
                pivotX = posX + 33.0f;
        }
        else if (isTargetCenteredMarker)
        {
            if (std::isfinite(posX))
                pivotX = posX;
        }
        else
        {
            bool useSpritePosPivot = (g_worldSpritePosPivotDepth > 0);
            if (!useSpritePosPivot &&
                (g_cfg.damageSpriteDirectRa != 0u ||
                 (g_cfg.damageSpriteWrapperRa != 0u && g_cfg.damageSpriteWrapperParentRa != 0u)))
            {
                if (g_cfg.damageSpriteDirectRa != 0u && callerRa == g_cfg.damageSpriteDirectRa)
                {
                    useSpritePosPivot = true;
                }
                else if (g_cfg.damageSpriteWrapperRa != 0u &&
                         g_cfg.damageSpriteWrapperParentRa != 0u &&
                         callerRa == g_cfg.damageSpriteWrapperRa)
                {
                    const uint32_t parentRaOff = freshEntry ? g_cfg.damageSpriteWrapperRaOffFresh
                                                            : g_cfg.damageSpriteWrapperRaOffResumed;
                    uint32_t parentRa = 0u;
                    if (readGuestU32Safe(rdram, sp + parentRaOff, parentRa) &&
                        parentRa == g_cfg.damageSpriteWrapperParentRa)
                        useSpritePosPivot = true;
                }
            }
            if (useSpritePosPivot && std::isfinite(posX))
            {
                pivotX = posX;
            }
        }

        struct ScopedViewMatrixRestore
        {
            uint8_t *mem;
            uint32_t addr;
            uint32_t m00Off;
            uint32_t m30Off;
            float m00;
            float m30;
            ~ScopedViewMatrixRestore()
            {
                writeGuestF32Safe(mem, addr + m00Off, m00);
                writeGuestF32Safe(mem, addr + m30Off, m30);
            }
        } restoreGuard{rdram, viewAddr, g_cfg.viewOffsetLayerM00, g_cfg.viewOffsetLayerM30, origM00, origM30};

        const float newM00 = origM00 * wScale;
        const float newM30 = origM30 + origM00 * pivotX * (1.0f - wScale);
        writeGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetLayerM00, newM00);
        writeGuestF32Safe(rdram, viewAddr + g_cfg.viewOffsetLayerM30, newM30);

        g_cfg.origSpriteMakePacket(rdram, ctx, runtime);
    }

    // World-to-screen projection for overhead enemy HP bars, lock-on target reticle, and world markers:
    // Inverse-expand outXY[0] around virtualW/2 so ccSprite's HUD compression pins the unstretched element
    // directly on top of the 3D widescreen target.
    void hookDothackWorldToScreen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_cfg.origWorldToScreen)
            return;

        const uint32_t outPtr = (ctx && ctx->pc == g_cfg.worldToScreenAddr)
                                    ? getRegU32(ctx, static_cast<int>(g_cfg.worldToScreenOutPtrRegFresh))
                                    : getRegU32(ctx, static_cast<int>(g_cfg.worldToScreenOutPtrRegResumed));
        g_cfg.origWorldToScreen(rdram, ctx, runtime);

        if (!rdram || !ctx || !runtime || outPtr == 0u)
            return;
        const uint32_t ra = getRegU32(ctx, 31);
        const bool yieldedInside = (ra >= g_cfg.worldToScreenAddr && ra < g_cfg.worldToScreenEnd) ||
                                   (ctx->pc >= g_cfg.worldToScreenAddr && ctx->pc < g_cfg.worldToScreenEnd);
        if (yieldedInside || getRegU32(ctx, 2) != 1u)
            return;

        const float wScale = runtime->widescreenHorizontalScale();
        if (!runtime->hudAspectCorrection() || wScale >= 0.999f || wScale <= 0.1f)
            return;

        // Scratchpad outputs (e.g. on-screen visibility tests) stay in true screen space
        // and must never alias low RDRAM via PS2_RAM_MASK.
        if ((outPtr & 0xFFFFC000u) == 0x70000000u)
            return;

        const uint32_t outPhys = outPtr & PS2_RAM_MASK;
        if (outPhys + 4u <= PS2_RAM_SIZE)
        {
            int32_t sx = 0;
            std::memcpy(&sx, rdram + outPhys, sizeof(sx));

            // Enemy overhead HP bars clamp sx to [26, 486] right after worldToScreen.
            // Keep sx in true [0..512] screen space so clamping happens at the real ultrawide
            // edges (5%..95%) instead of 75.7%, and pivot both HP bar segments around the clamped X.
            if (g_cfg.hpBarWorldToScreenRa != 0u && ra == g_cfg.hpBarWorldToScreenRa)
            {
                g_lastHpBarWorldX = static_cast<float>(std::clamp(sx, 26, 486));
                g_hasHpBarWorldX = true;
                return;
            }

            const float halfW = 0.5f * readDothackVirtualWidth(rdram);
            sx = static_cast<int32_t>(std::lround(halfW + (static_cast<float>(sx) - halfW) / wScale));
            std::memcpy(rdram + outPhys, &sx, sizeof(sx));
        }
    }

    // World-to-screen visibility wrapper (calls WorldToScreen with a scratchpad output buffer,
    // so hookDothackWorldToScreen intentionally leaves outXY in true [0..512] ultrawide screen space).
    // Capture the clamped lock-on target reticle X so all 4 reticle corner sprites pivot together
    // around the target's true 3D screen position with aspect-correct 4:3 proportions.
    void hookDothackWorldToScreenVis(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_cfg.origWorldToScreenVis)
            return;

        const uint32_t outPtr = (ctx && ctx->pc == g_cfg.worldToScreenVisAddr)
                                    ? getRegU32(ctx, static_cast<int>(g_cfg.worldToScreenVisOutPtrRegFresh))
                                    : getRegU32(ctx, static_cast<int>(g_cfg.worldToScreenVisOutPtrRegResumed));
        g_cfg.origWorldToScreenVis(rdram, ctx, runtime);

        if (!rdram || !ctx || !runtime || outPtr == 0u)
            return;
        const uint32_t ra = getRegU32(ctx, 31);
        const bool yieldedInside = (ra >= g_cfg.worldToScreenVisAddr && ra < g_cfg.worldToScreenVisEnd) ||
                                   (ctx->pc >= g_cfg.worldToScreenVisAddr && ctx->pc < g_cfg.worldToScreenVisEnd);
        if (yieldedInside || getRegU32(ctx, 2) == 0u)
            return;

        const float wScale = runtime->widescreenHorizontalScale();
        if (!runtime->hudAspectCorrection() || wScale >= 0.999f || wScale <= 0.1f)
            return;

        if (g_cfg.targetReticleVisRa != 0u && ra == g_cfg.targetReticleVisRa)
        {
            if ((outPtr & 0xFFFFC000u) == 0x70000000u)
                return;
            const uint32_t outPhys = outPtr & PS2_RAM_MASK;
            if (outPhys + 4u <= PS2_RAM_SIZE)
            {
                int32_t sx = 0;
                std::memcpy(&sx, rdram + outPhys, sizeof(sx));
                g_lastTargetReticleWorldX = static_cast<float>(std::clamp(sx, 16, 496));
                g_hasTargetReticleWorldX = true;
            }
        }
    }

    // Floating battle damage numbers / battle popups: pivot each sprite at its own world-projected posX.
    void hookDothackDamageNumbers(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_cfg.origDamageNumbers)
            return;

        struct ScopedDepth
        {
            int &depth;
            explicit ScopedDepth(int &d) : depth(d) { ++depth; }
            ~ScopedDepth() { --depth; }
        } guard(g_worldSpritePosPivotDepth);
        g_cfg.origDamageNumbers(rdram, ctx, runtime);
    }

    // Overhead character speech bubbles ("First Aid!"):
    // On fresh entry, temporarily inverse-expand bubble->x (+speechBubbleXOffset) before it is latched,
    // so both the bubble frame and its text stay centered over the 3D speaker and completely unstretched.
    void hookDothackSpeechBubbleDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_cfg.origSpeechBubbleDraw)
            return;

        bool patched = false;
        uint32_t xPhys = 0u;
        int16_t origX = 0;
        if (rdram && ctx && runtime && ctx->pc == g_cfg.speechBubbleDrawAddr && runtime->hudAspectCorrection())
        {
            const float wScale = runtime->widescreenHorizontalScale();
            if (wScale < 0.999f && wScale > 0.1f)
            {
                const uint32_t bubbleAddr = getRegU32(ctx, 4);
                if (bubbleAddr != 0u)
                {
                    xPhys = (bubbleAddr + g_cfg.speechBubbleXOffset) & PS2_RAM_MASK;
                    if (xPhys + 2u <= PS2_RAM_SIZE)
                    {
                        const float halfW = 0.5f * readDothackVirtualWidth(rdram);
                        std::memcpy(&origX, rdram + xPhys, sizeof(origX));
                        const long expanded = std::lround(halfW + (static_cast<float>(origX) - halfW) / wScale);
                        const int16_t clamped = static_cast<int16_t>(std::clamp(expanded, -32000L, 32000L));
                        std::memcpy(rdram + xPhys, &clamped, sizeof(clamped));
                        patched = true;
                    }
                }
            }
        }

        struct ScopedRestoreI16
        {
            uint8_t *mem;
            uint32_t phys;
            int16_t orig;
            bool active;
            ~ScopedRestoreI16()
            {
                if (active)
                    std::memcpy(mem + phys, &orig, sizeof(orig));
            }
        } restoreGuard{rdram, xPhys, origX, patched};

        g_cfg.origSpeechBubbleDraw(rdram, ctx, runtime);
    }

    // Replace SetAnalogStick's +/-37.5% square deadzone and dy==0 snap bug
    // with a smooth configurable circular deadzone and true atan2(-dx, dy) angle.
    void hookDothackAnalogStick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!ctx)
            return;

        const uint32_t outAngleAddr = getRegU32(ctx, 4);
        const uint32_t outStrengthAddr = getRegU32(ctx, 5);
        const int32_t rawX = static_cast<int32_t>(getRegU32(ctx, 6) & 0xFFu);
        const int32_t rawY = static_cast<int32_t>(getRegU32(ctx, 7) & 0xFFu);

        const float dx = static_cast<float>(rawX - 128);
        const float dy = static_cast<float>(rawY - 128);
        const float nx = dx / 127.0f;
        const float ny = dy / 127.0f;
        const float mag = std::hypot(nx, ny);
        // Physical gamepad radial deadzone is applied in Pad.cpp so mouse-camera and
        // rescaled gamepad sticks only need a small 1.5% center noise floor here.
        constexpr float kStickNoiseFloor = 0.015f;
        (void)runtime;

        float angle = 0.0f;
        uint8_t strength = 0u;
        uint32_t retVal = 1u;

        if (mag > kStickNoiseFloor && (rawX != 128 || rawY != 128))
        {
            const float normMag = std::clamp((mag - kStickNoiseFloor) / (1.0f - kStickNoiseFloor), 0.0f, 1.0f);
            const int scaled = static_cast<int>(std::lround(normMag * 255.0f));
            if (scaled > 0)
            {
                strength = static_cast<uint8_t>(std::clamp(scaled, 1, 255));
                angle = std::atan2(-dx, dy);
                retVal = 0u;
            }
        }

        if (rdram)
        {
            writeGuestF32Safe(rdram, outAngleAddr, angle);
            if (outStrengthAddr != 0u)
            {
                const uint32_t sPhys = outStrengthAddr & PS2_RAM_MASK;
                if (sPhys < PS2_RAM_SIZE)
                    rdram[sPhys] = strength;
            }
        }

        setReturnU32(ctx, retVal);
        ctx->pc = getRegU32(ctx, 31);
    }

    void hookDothackSifFreeSysMemory(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_stubs::sceSifFreeSysMemory(rdram, ctx, runtime);
        if (ctx)
            ctx->pc = getRegU32(ctx, 31);
    }

    void hookDothackSifFreeIopHeap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_stubs::sceSifFreeIopHeap(rdram, ctx, runtime);
        if (ctx)
            ctx->pc = getRegU32(ctx, 31);
    }
}

void dothackInstallHooks(const DothackHookConfig &cfg)
{
    g_cfg = cfg;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
#if defined(_WIN32)
    SetUnhandledExceptionFilter(dothackCrashHandler);
#endif
    if (g_cfg.forceLinkDemo)
        g_cfg.forceLinkDemo();
    if (g_cfg.forceLinkToppage)
        g_cfg.forceLinkToppage();
    if (g_cfg.forceLinkDesktop)
        g_cfg.forceLinkDesktop();
    if (g_cfg.forceLinkGcmn)
        g_cfg.forceLinkGcmn();

    if (g_cfg.perspProjAddr != 0u && g_cfg.origPerspProj != nullptr)
    {
        PS2Runtime::registerGlobalFunctionOverride(g_cfg.perspProjAddr, &hookDothackPerspectiveProjection);
    }
    if (g_cfg.analogStickAddr != 0u)
    {
        PS2Runtime::registerGlobalFunctionOverride(g_cfg.analogStickAddr, &hookDothackAnalogStick);
    }
    if (g_cfg.sifFreeSysMemoryAddr != 0u)
    {
        PS2Runtime::registerGlobalFunctionOverride(g_cfg.sifFreeSysMemoryAddr, &hookDothackSifFreeSysMemory);
    }
    if (g_cfg.sifFreeIopHeapAddr != 0u)
    {
        PS2Runtime::registerGlobalFunctionOverride(g_cfg.sifFreeIopHeapAddr, &hookDothackSifFreeIopHeap);
    }
    if (g_cfg.adddf3Addr != 0u)
    {
        PS2Runtime::registerGlobalFunctionOverride(g_cfg.adddf3Addr, &hookDothackAddDf3);
    }
    if (g_cfg.subdf3Addr != 0u)
    {
        PS2Runtime::registerGlobalFunctionOverride(g_cfg.subdf3Addr, &hookDothackSubDf3);
    }
    if (g_cfg.fixunsdfdiAddr != 0u)
    {
        PS2Runtime::registerGlobalFunctionOverride(g_cfg.fixunsdfdiAddr, &hookDothackFixUnsDfDi);
    }
    if (g_cfg.fixunssfdiAddr != 0u)
    {
        PS2Runtime::registerGlobalFunctionOverride(g_cfg.fixunssfdiAddr, &hookDothackFixUnsSfDi);
    }
    if (g_cfg.viewSetViewportAddr != 0u &&
        g_cfg.viewSetViewportEnd > g_cfg.viewSetViewportAddr &&
        g_cfg.origViewSetViewport != nullptr)
    {
        PS2Runtime::registerGlobalFunctionOverrideRange(g_cfg.viewSetViewportAddr,
                                                        g_cfg.viewSetViewportEnd,
                                                        g_cfg.origViewSetViewport,
                                                        &hookDothackViewSetViewport);
    }
    if (g_cfg.viewSetOffsetAddr != 0u &&
        g_cfg.viewSetOffsetEnd > g_cfg.viewSetOffsetAddr &&
        g_cfg.origViewSetOffset != nullptr)
    {
        PS2Runtime::registerGlobalFunctionOverrideRange(g_cfg.viewSetOffsetAddr,
                                                        g_cfg.viewSetOffsetEnd,
                                                        g_cfg.origViewSetOffset,
                                                        &hookDothackViewSetOffset);
    }
    if (g_cfg.spriteMakePacketAddr != 0u &&
        g_cfg.spriteMakePacketEnd > g_cfg.spriteMakePacketAddr &&
        g_cfg.origSpriteMakePacket != nullptr)
    {
        PS2Runtime::registerGlobalFunctionOverrideRange(g_cfg.spriteMakePacketAddr,
                                                        g_cfg.spriteMakePacketEnd,
                                                        g_cfg.origSpriteMakePacket,
                                                        &hookDothackSpriteHud);
    }
    if (g_cfg.worldToScreenAddr != 0u &&
        g_cfg.worldToScreenEnd > g_cfg.worldToScreenAddr &&
        g_cfg.origWorldToScreen != nullptr)
    {
        PS2Runtime::registerGlobalOverlayFunctionOverride("gcmn.prg",
                                                          g_cfg.origWorldToScreen,
                                                          &hookDothackWorldToScreen);
    }
    if (g_cfg.worldToScreenVisAddr != 0u &&
        g_cfg.worldToScreenVisEnd > g_cfg.worldToScreenVisAddr &&
        g_cfg.origWorldToScreenVis != nullptr)
    {
        PS2Runtime::registerGlobalOverlayFunctionOverride("gcmn.prg",
                                                          g_cfg.origWorldToScreenVis,
                                                          &hookDothackWorldToScreenVis);
    }
    if (g_cfg.origDamageNumbers != nullptr)
    {
        PS2Runtime::registerGlobalOverlayFunctionOverride("gcmn.prg",
                                                          g_cfg.origDamageNumbers,
                                                          &hookDothackDamageNumbers);
    }
    if (g_cfg.speechBubbleDrawAddr != 0u && g_cfg.origSpeechBubbleDraw != nullptr)
    {
        PS2Runtime::registerGlobalOverlayFunctionOverride("gcmn.prg",
                                                          g_cfg.origSpeechBubbleDraw,
                                                          &hookDothackSpeechBubbleDraw);
    }

    PS2Runtime::SaveStateExtension overlayLinkerExt{};
    overlayLinkerExt.id = "dothack.overlay_linker";
    overlayLinkerExt.canSave = []() -> bool
    {
        for (const auto &slot : g_pendingSubViewViewports)
        {
            if (slot.active)
                return false;
        }
        for (const auto &slot : g_pendingSubViewOffsets)
        {
            if (slot.active)
                return false;
        }
        return true;
    };
    overlayLinkerExt.save = [](std::vector<uint8_t> &out)
    {
        ps2_savestate::BinaryWriter w(out);
        w.writeU32(2u);
        w.writeI32(static_cast<int32_t>(g_worldSpritePosPivotDepth));
        w.writeF32(g_lastHpBarWorldX);
        w.writeBool(g_hasHpBarWorldX);
        w.writeF32(g_lastTargetReticleWorldX);
        w.writeBool(g_hasTargetReticleWorldX);
    };
    overlayLinkerExt.load = [](const uint8_t *data, size_t size, size_t &offset) -> bool
    {
        ps2_savestate::BinaryReader r(data, size, offset);
        uint32_t version = 0u;
        int32_t pivotDepth = 0;
        float lastHpBarX = 256.0f;
        bool hasHpBarX = false;
        float lastTargetReticleX = 256.0f;
        bool hasTargetReticleX = false;
        if (!r.readU32(version) || (version != 1u && version != 2u) ||
            !r.readI32(pivotDepth) ||
            !r.readF32(lastHpBarX) ||
            !r.readBool(hasHpBarX))
        {
            return false;
        }
        if (version >= 2u)
        {
            if (!r.readF32(lastTargetReticleX) ||
                !r.readBool(hasTargetReticleX))
            {
                return false;
            }
        }
        g_worldSpritePosPivotDepth = static_cast<int>(pivotDepth);
        g_lastHpBarWorldX = lastHpBarX;
        g_hasHpBarWorldX = hasHpBarX;
        g_lastTargetReticleWorldX = lastTargetReticleX;
        g_hasTargetReticleWorldX = hasTargetReticleX;
        for (auto &slot : g_pendingSubViewViewports)
            slot = {};
        for (auto &slot : g_pendingSubViewOffsets)
            slot = {};
        offset = r.offset();
        return true;
    };
    PS2Runtime::registerSaveStateExtension(overlayLinkerExt);
}
