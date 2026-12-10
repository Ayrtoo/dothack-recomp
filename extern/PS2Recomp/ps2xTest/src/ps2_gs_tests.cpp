#include "MiniTest.h"
#include "runtime/ps2_memory.h"
#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_vulkan_backend.h"
#include "gs/gs_vulkan_shaders.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "Stubs/Helpers/Support.h"
#include "Stubs/GS.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

using namespace ps2_syscalls;

namespace ps2x_png
{
    bool savePngRgba8(const char *path, uint32_t w, uint32_t h, const uint8_t *rgba);
}

namespace
{
    std::atomic<uint32_t> g_gsSyncCallbackHits{0u};
    std::atomic<uint32_t> g_gsSyncCallbackLastTick{0u};
    std::atomic<int32_t> g_gsSyncFirstField{-1};
    std::atomic<int32_t> g_gsSyncSecondField{-1};
    std::atomic<uint32_t> g_gsSyncCallbackSp{0u};
    std::atomic<uint32_t> g_gsSyncCallbackGp{0u};
    std::atomic<uint32_t> g_gsSyncCallbackPrevious{0u};

    constexpr uint32_t kGsSyncWait0Pc = 0x0011F000u;
    constexpr uint32_t kGsSyncResume0Pc = 0x0011F010u;
    constexpr uint32_t kGsSyncWait1Pc = 0x0011F020u;
    constexpr uint32_t kGsSyncResume1Pc = 0x0011F030u;
    constexpr uint32_t kGsCallbackMainPc = 0x0011F040u;
    constexpr uint32_t kGsCallbackResumePc = 0x0011F050u;
    constexpr uint32_t kGsCallbackPc = 0x00120000u;
    constexpr uint32_t kGsCallbackGp = 0x0036A7F0u;
    constexpr uint32_t kGsCallbackCallerSp = 0x00123450u;

    static_assert(sizeof(GsImageMem) == 12, "GsImageMem size mismatch");

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    void setRegU64(R5900Context &ctx, int reg, uint64_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    uint32_t getRegU32Test(const R5900Context &ctx, int reg)
    {
        return ::getRegU32(&ctx, reg);
    }

    uint64_t getReturnU64(const R5900Context &ctx)
    {
        const uint64_t lo = static_cast<uint64_t>(getRegU32Test(ctx, 2));
        const uint64_t hi = static_cast<uint64_t>(getRegU32Test(ctx, 3));
        return lo | (hi << 32);
    }

    uint64_t makeGifTag(uint16_t nloop, uint8_t flg, uint8_t nreg, bool eop = true)
    {
        uint64_t tag = static_cast<uint64_t>(nloop & 0x7FFFu);
        if (eop)
            tag |= (1ull << 15);
        tag |= (static_cast<uint64_t>(flg & 0x3u) << 58);
        tag |= (static_cast<uint64_t>(nreg & 0xFu) << 60);
        return tag;
    }

    void appendU64(std::vector<uint8_t> &dst, uint64_t value)
    {
        const size_t pos = dst.size();
        dst.resize(pos + sizeof(uint64_t));
        std::memcpy(dst.data() + pos, &value, sizeof(uint64_t));
    }

    void appendGifAd(std::vector<uint8_t> &dst, uint64_t value, uint64_t reg)
    {
        appendU64(dst, value);
        appendU64(dst, reg);
    }

    template <typename Predicate>
    bool waitUntil(Predicate pred, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        return pred();
    }

    void testGsSyncVCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;

        g_gsSyncCallbackLastTick.store(getRegU32(ctx, 4), std::memory_order_relaxed);
        g_gsSyncCallbackSp.store(getRegU32(ctx, 29), std::memory_order_relaxed);
        g_gsSyncCallbackGp.store(getRegU32(ctx, 28), std::memory_order_relaxed);
        g_gsSyncCallbackHits.fetch_add(1u, std::memory_order_relaxed);
        ctx->pc = 0u;
    }

    void testGsSyncWait0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = kGsSyncResume0Pc;
        ps2_stubs::sceGsSyncV(rdram, ctx, runtime);
    }

    void testGsSyncResume0(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_gsSyncFirstField.store(static_cast<int32_t>(getRegU32(ctx, 2)), std::memory_order_release);
        ctx->pc = kGsSyncWait1Pc;
    }

    void testGsSyncWait1(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = kGsSyncResume1Pc;
        ps2_stubs::sceGsSyncV(rdram, ctx, runtime);
    }

    void testGsSyncResume1(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_gsSyncSecondField.store(static_cast<int32_t>(getRegU32(ctx, 2)), std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void testGsCallbackMain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setRegU32(*ctx, 4, kGsCallbackPc);
        setRegU32(*ctx, 28, kGsCallbackGp);
        setRegU32(*ctx, 29, kGsCallbackCallerSp);
        ctx->pc = kGsCallbackResumePc;
        ps2_stubs::sceGsSyncVCallback(rdram, ctx, runtime);
        g_gsSyncCallbackPrevious.store(getRegU32(ctx, 2), std::memory_order_release);
        ps2_syscalls::WaitVSyncTick(rdram, ctx, runtime, -1);
    }

    void testGsCallbackResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void writeGsImageTest(uint8_t *rdram, uint32_t addr, const GsImageMem &image)
    {
        std::memcpy(rdram + addr, &image, sizeof(image));
    }

    void writeGsImageTest(std::vector<uint8_t> &rdram, uint32_t addr, const GsImageMem &image)
    {
        writeGsImageTest(rdram.data(), addr, image);
    }

    void writePSMT4Texel(std::vector<uint8_t> &vram, uint32_t tbp, uint32_t tbw, uint32_t x, uint32_t y, uint8_t index)
    {
        const uint32_t nibbleAddr = GSPSMT4::addrPSMT4(tbp, tbw, x, y);
        const uint32_t byteOff = nibbleAddr >> 1;
        uint8_t &packed = vram[byteOff];
        if ((nibbleAddr & 1u) != 0u)
        {
            packed = static_cast<uint8_t>((packed & 0x0Fu) | ((index & 0x0Fu) << 4));
        }
        else
        {
            packed = static_cast<uint8_t>((packed & 0xF0u) | (index & 0x0Fu));
        }
    }

    uint32_t referenceAddrPSMT4(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable4[8][4] = {
            {0, 2, 8, 10},
            {1, 3, 9, 11},
            {4, 6, 12, 14},
            {5, 7, 13, 15},
            {16, 18, 24, 26},
            {17, 19, 25, 27},
            {20, 22, 28, 30},
            {21, 23, 29, 31},
        };

        static constexpr uint16_t kColumnTable4[16][32] = {
            {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
            {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
            {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
            {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63},
            {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
            {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
            {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
            {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255},
            {256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366},
            {272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382},
            {321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303},
            {337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319},
            {448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430},
            {464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446},
            {385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495},
            {401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511},
        };

        const uint32_t pagesPerRow = ((width >> 1u) != 0u) ? (width >> 1u) : 1u;
        const uint32_t page = (block >> 5u) + (y >> 7u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable4[(y >> 4u) & 7u][(x >> 5u) & 3u];
        const uint32_t pageOffset = (blockId >> 5u) << 14u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 14u) + pageOffset + localBlock * 512u + kColumnTable4[y & 0x0Fu][x & 0x1Fu];
    }

    void writeReferencePSMT4Texel(std::vector<uint8_t> &vram, uint32_t tbp, uint32_t tbw, uint32_t x, uint32_t y, uint8_t index)
    {
        const uint32_t nibbleAddr = referenceAddrPSMT4(tbp, tbw, x, y);
        const uint32_t byteOff = nibbleAddr >> 1;
        uint8_t &packed = vram[byteOff];
        if ((nibbleAddr & 1u) != 0u)
        {
            packed = static_cast<uint8_t>((packed & 0x0Fu) | ((index & 0x0Fu) << 4));
        }
        else
        {
            packed = static_cast<uint8_t>((packed & 0xF0u) | (index & 0x0Fu));
        }
    }

    uint32_t referenceAddrPSMT8(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable8[4][8] = {
            {0, 1, 4, 5, 16, 17, 20, 21},
            {2, 3, 6, 7, 18, 19, 22, 23},
            {8, 9, 12, 13, 24, 25, 28, 29},
            {10, 11, 14, 15, 26, 27, 30, 31},
        };

        static constexpr uint8_t kColumnTable8[16][16] = {
            {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54},
            {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
            {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23},
            {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
            {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86},
            {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
            {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119},
            {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
            {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
            {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
            {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151},
            {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
            {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
            {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
            {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
            {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255},
        };

        const uint32_t pagesPerRow = ((width >> 1u) != 0u) ? (width >> 1u) : 1u;
        const uint32_t page = (block >> 5u) + (y >> 6u) * pagesPerRow + (x >> 7u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable8[(y >> 4u) & 3u][(x >> 4u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 13u) + pageOffset + localBlock * 256u + kColumnTable8[y & 0x0Fu][x & 0x0Fu];
    }

    uint32_t referenceAddrPSMCT32(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
    {
        static constexpr uint8_t kBlockTable32[4][8] = {
            {0, 1, 4, 5, 16, 17, 20, 21},
            {2, 3, 6, 7, 18, 19, 22, 23},
            {8, 9, 12, 13, 24, 25, 28, 29},
            {10, 11, 14, 15, 26, 27, 30, 31},
        };

        static constexpr uint8_t kColumnTable32[8][8] = {
            {0, 1, 4, 5, 8, 9, 12, 13},
            {2, 3, 6, 7, 10, 11, 14, 15},
            {16, 17, 20, 21, 24, 25, 28, 29},
            {18, 19, 22, 23, 26, 27, 30, 31},
            {32, 33, 36, 37, 40, 41, 44, 45},
            {34, 35, 38, 39, 42, 43, 46, 47},
            {48, 49, 52, 53, 56, 57, 60, 61},
            {50, 51, 54, 55, 58, 59, 62, 63},
        };

        const uint32_t pagesPerRow = (width != 0u) ? width : 1u;
        const uint32_t page = (block >> 5u) + (y >> 5u) * pagesPerRow + (x >> 6u);
        const uint32_t blockId = (block & 0x1Fu) + kBlockTable32[(y >> 3u) & 3u][(x >> 3u) & 7u];
        const uint32_t pageOffset = (blockId >> 5u) << 13u;
        const uint32_t localBlock = blockId & 0x1Fu;
        return (page << 13u) + pageOffset + localBlock * 256u +
               static_cast<uint32_t>(kColumnTable32[y & 0x7u][x & 0x7u]) * 4u;
    }

    void writeReferencePSMCT32Pixel(std::vector<uint8_t> &vram,
                                    uint32_t fbp,
                                    uint32_t fbw,
                                    uint32_t x,
                                    uint32_t y,
                                    uint32_t pixel)
    {
        const uint32_t off = referenceAddrPSMCT32(fbp, (fbw != 0u) ? fbw : 1u, x, y);
        std::memcpy(vram.data() + off, &pixel, sizeof(pixel));
    }

    uint32_t readReferencePSMCT32Pixel(const std::vector<uint8_t> &vram,
                                       uint32_t fbp,
                                       uint32_t fbw,
                                       uint32_t x,
                                       uint32_t y)
    {
        const uint32_t off = referenceAddrPSMCT32(fbp, (fbw != 0u) ? fbw : 1u, x, y);
        uint32_t pixel = 0u;
        std::memcpy(&pixel, vram.data() + off, sizeof(pixel));
        return pixel;
    }

    uint32_t frameBaseToBlock(uint32_t fbp)
    {
        return fbp << 5u;
    }

    void writeReferenceFramePSMCT32Pixel(std::vector<uint8_t> &vram,
                                         uint32_t fbp,
                                         uint32_t fbw,
                                         uint32_t x,
                                         uint32_t y,
                                         uint32_t pixel)
    {
        writeReferencePSMCT32Pixel(vram, frameBaseToBlock(fbp), fbw, x, y, pixel);
    }

    uint32_t readReferenceFramePSMCT32Pixel(const std::vector<uint8_t> &vram,
                                            uint32_t fbp,
                                            uint32_t fbw,
                                            uint32_t x,
                                            uint32_t y)
    {
        return readReferencePSMCT32Pixel(vram, frameBaseToBlock(fbp), fbw, x, y);
    }

    void expectGuestHeapReusable(TestCase &t, PS2Runtime &runtime, const char *message)
    {
        const uint32_t expectedBase = runtime.guestHeapBase();
        const uint32_t probe = runtime.guestMalloc(16u, 16u);
        t.Equals(probe, expectedBase, message);
        runtime.guestFree(probe);
    }

    struct GsPixelTestResult
    {
        uint32_t framebuffer = 0u;
        uint32_t depth = 0u;
    };

    GsPixelTestResult drawGsPixelForTests(uint8_t framePsm,
                                          uint64_t testReg,
                                          bool zmask,
                                          uint32_t initialFramebuffer,
                                          uint32_t initialDepth,
                                          uint8_t sourceAlpha)
    {
        constexpr uint32_t kFrameBlock = 0u;
        constexpr uint32_t kDepthBlock = 32u;
        constexpr uint32_t kSourceDepth = 0x22222222u;

        std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
        GS gs;
        gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

        gs.WriteVram(framePsm, kFrameBlock, 1u, 0u, 0u, initialFramebuffer);
        gs.WriteVram(GS_PSM_Z32, kDepthBlock, 1u, 0u, 0u, initialDepth);

        const uint64_t frame =
            (1ull << 16) |
            (static_cast<uint64_t>(framePsm) << 24);
        const uint64_t zbuf =
            1ull |
            (static_cast<uint64_t>(zmask ? 1u : 0u) << 32);
        const uint64_t rgbaq =
            (0x12ull << 0) |
            (0x34ull << 8) |
            (0x56ull << 16) |
            (static_cast<uint64_t>(sourceAlpha) << 24) |
            (0x3F800000ull << 32);

        gs.writeRegister(GS_REG_FRAME_1, frame);
        gs.writeRegister(GS_REG_ZBUF_1, zbuf);
        gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
        gs.writeRegister(GS_REG_TEST_1, testReg);
        gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
        gs.writeRegister(GS_REG_RGBAQ, rgbaq);
        gs.writeRegister(GS_REG_XYZ2, static_cast<uint64_t>(kSourceDepth) << 32);

        return {
            gs.ReadVram(framePsm, kFrameBlock, 1u, 0u, 0u),
            gs.ReadVram(GS_PSM_Z32, kDepthBlock, 1u, 0u, 0u),
        };
    }
}

void register_ps2_gs_tests()
{
    MiniTest::Case("PS2GS", [](TestCase &tc)
    {
        tc.Run("GS CSR/IMR support coherent 64-bit and 32-bit access", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGsCsr = 0x12001000u;
            constexpr uint32_t kGsImr = 0x12001010u;

            const uint64_t csrPattern = 0xA1B2C3D4E5F60718ull;
            mem.write64(kGsCsr, csrPattern);
            t.Equals(mem.read64(kGsCsr), csrPattern, "64-bit CSR read should match prior 64-bit write");
            t.Equals(mem.read32(kGsCsr), static_cast<uint32_t>(csrPattern & 0xFFFFFFFFull), "CSR low dword read should match");
            t.Equals(mem.read32(kGsCsr + 4u), static_cast<uint32_t>(csrPattern >> 32), "CSR high dword read should match");

            mem.write32(kGsCsr, 0x11223344u);
            t.Equals(mem.read64(kGsCsr), 0xA1B2C3D411223344ull, "32-bit low write should preserve CSR high dword");

            mem.write32(kGsCsr + 4u, 0x55667788u);
            t.Equals(mem.read64(kGsCsr), 0x5566778811223344ull, "32-bit high write should preserve CSR low dword");

            const uint64_t imrPattern = 0x0123456789ABCDEFull;
            mem.write64(kGsImr, imrPattern);
            t.Equals(mem.read64(kGsImr), imrPattern, "IMR 64-bit read should match prior write");
            t.Equals(mem.read32(kGsImr), 0x89ABCDEFu, "IMR low dword should match");
            t.Equals(mem.read32(kGsImr + 4u), 0x01234567u, "IMR high dword should match");
        });

        tc.Run("unknown GS privileged offsets are no-op and read as zero", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kKnownBusdir = 0x12001040u;
            constexpr uint32_t kUnknown = 0x12001008u; // inside GS priv range, but not mapped by gsRegPtr.

            mem.write64(kKnownBusdir, 0xCAFEBABE12345678ull);
            const uint64_t before = mem.read64(kKnownBusdir);
            mem.write32(kUnknown, 0xDEADBEEFu);
            t.Equals(mem.read32(kUnknown), 0u, "unknown GS offset should read as zero");
            t.Equals(mem.read64(kKnownBusdir), before, "unknown GS writes should not corrupt mapped GS registers");
        });

        tc.Run("GS writeIORegister increments GS write counter", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            constexpr uint32_t kGsPmode = 0x12000000u;
            constexpr uint32_t kGsImr = 0x12001010u;

            const uint64_t countBefore = mem.gsWriteCount();
            t.IsTrue(mem.writeIORegister(kGsPmode, 0x11u), "writeIORegister PMODE should succeed");
            t.IsTrue(mem.writeIORegister(kGsImr, 0x22u), "writeIORegister IMR should succeed");
            t.Equals(mem.gsWriteCount(), countBefore + 2ull, "GS IO writes should increment GS write counter");

            t.Equals(mem.readIORegister(kGsPmode), 0x11u, "writeIORegister PMODE value should be readable");
            t.Equals(mem.readIORegister(kGsImr), 0x22u, "writeIORegister IMR value should be readable");
        });

        tc.Run("GsPutIMR and GsGetIMR roundtrip old and new values", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            runtime.memory().gs().imr = 0xAAAABBBBCCCCDDDDull;

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};

            setRegU64(ctx, 4, 0x3333444411112222ull);
            GsPutIMR(rdram.data(), &ctx, &runtime);

            const uint64_t oldImr = getReturnU64(ctx);
            t.Equals(oldImr, 0xAAAABBBBCCCCDDDDull, "GsPutIMR should return previous IMR");
            t.Equals(runtime.memory().gs().imr, 0x3333444411112222ull, "GsPutIMR should update GS IMR");

            std::memset(&ctx, 0, sizeof(ctx));
            GsGetIMR(rdram.data(), &ctx, &runtime);
            const uint64_t currentImr = getReturnU64(ctx);
            t.Equals(currentImr, 0x3333444411112222ull, "GsGetIMR should return current GS IMR");
        });

        tc.Run("GsSetCrt updates SMODE2 for host presentation mode", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};
            setRegU32(ctx, 4, 1u); // interlaced
            setRegU32(ctx, 5, 0u); // NTSC
            setRegU32(ctx, 6, 0u); // field mode

            runtime.memory().gs().pmode = 0u;
            runtime.memory().gs().smode2 = 0u;
            GsSetCrt(rdram.data(), &ctx, &runtime);

            t.Equals(runtime.memory().gs().smode2, 0x1ull,
                     "GsSetCrt should publish interlaced field mode through SMODE2");
            t.Equals(runtime.memory().gs().pmode & 0x3ull, 0x1ull,
                     "GsSetCrt should leave CRT1 enabled for presentation");
            t.Equals(getRegU32Test(ctx, 2), 0u,
                     "GsSetCrt should return success");
        });

        tc.Run("sceGsSetDefDBuffDc seeds display envs and swap applies the selected page", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x4000u;
            constexpr uint32_t kDispEnvSize = 40u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kDispFbOffset = 16u;
            constexpr uint32_t kDisplayOffset = 24u;
            constexpr uint32_t kDraw01Offset = 0x60u;
            constexpr uint32_t kFrame1Offset = kDraw01Offset + 0x00u;
            constexpr uint32_t kFrame1AddrOffset = kDraw01Offset + 0x08u;
            constexpr uint32_t kXYOffset1Offset = kDraw01Offset + 0x20u;
            constexpr uint32_t kXYOffset1AddrOffset = kDraw01Offset + 0x28u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t dispfb0 = 0u;
            uint64_t display0 = 0u;
            uint64_t frame10 = 0u;
            uint64_t frame10Addr = 0u;
            uint64_t xyoffset10 = 0u;
            uint64_t xyoffset10Addr = 0u;
            std::memcpy(&dispfb0, rdram.data() + kEnvAddr + kDispFbOffset, sizeof(dispfb0));
            std::memcpy(&display0, rdram.data() + kEnvAddr + kDisplayOffset, sizeof(display0));
            std::memcpy(&frame10, rdram.data() + kEnvAddr + kFrame1Offset, sizeof(frame10));
            std::memcpy(&frame10Addr, rdram.data() + kEnvAddr + kFrame1AddrOffset, sizeof(frame10Addr));
            std::memcpy(&xyoffset10, rdram.data() + kEnvAddr + kXYOffset1Offset, sizeof(xyoffset10));
            std::memcpy(&xyoffset10Addr, rdram.data() + kEnvAddr + kXYOffset1AddrOffset, sizeof(xyoffset10Addr));

            t.Equals((dispfb0 >> 9) & 0x3Fu, 10ull, "dbuff display env should seed FBW from width");
            t.Equals((display0 >> 32) & 0x0FFFull, 639ull, "dbuff display env should seed DW from width");
            t.Equals((display0 >> 44) & 0x07FFull, 447ull, "dbuff display env should seed DH from height");
            t.Equals((frame10 >> 16) & 0x3Full, 10ull, "dbuff draw env should seed FRAME FBW from width");
            t.Equals(frame10Addr, 0x4Cull, "dbuff draw env should seed FRAME_1 register id");
            t.Equals(xyoffset10 & 0xFFFFull, 0x6C00ull, "dbuff draw env should seed OFX in 12.4 fixed point");
            t.Equals((xyoffset10 >> 32) & 0xFFFFull, 0x7200ull, "dbuff draw env should seed OFY in 12.4 fixed point");
            t.Equals(xyoffset10Addr, 0x18ull, "dbuff draw env should seed XYOFFSET_1 register id");

            dispfb0 = (dispfb0 & ~0x1FFull) | 150ull;
            std::memcpy(rdram.data() + kEnvAddr + kDispFbOffset, &dispfb0, sizeof(dispfb0));

            uint64_t dispfb1 = dispfb0;
            dispfb1 = (dispfb1 & ~0x1FFull) | 151ull;
            std::memcpy(rdram.data() + kEnvAddr + kDispEnvSize + kDispFbOffset, &dispfb1, sizeof(dispfb1));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 1u);
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            t.Equals(runtime.memory().gs().dispfb1 & 0x1FFull, 151ull,
                     "sceGsSwapDBuffDc should program GS to the selected display page");
            t.Equals((runtime.memory().gs().display1 >> 32) & 0x0FFFull, 639ull,
                     "sceGsSwapDBuffDc should preserve the display width from the seeded env");
        });

        tc.Run("sceGsSetDefDBuffDc seeds a clear packet and swap clears the draw buffer", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x5000u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kClear0Offset = 0x160u;
            constexpr uint32_t kTestAAddrOffset = kClear0Offset + 0x08u;
            constexpr uint32_t kPrimAddrOffset = kClear0Offset + 0x18u;
            constexpr uint32_t kRgbaqOffset = kClear0Offset + 0x20u;
            constexpr uint32_t kRgbaqAddrOffset = kClear0Offset + 0x28u;
            constexpr uint32_t kXyz2AAddrOffset = kClear0Offset + 0x38u;
            constexpr uint32_t kXyz2BAddrOffset = kClear0Offset + 0x48u;
            constexpr uint32_t kTestBAddrOffset = kClear0Offset + 0x58u;
            constexpr uint32_t kClearColor = 0x80402010u;
            constexpr uint32_t kStackAddr = 0x900u;
            const uint32_t kZTest = 2u;
            const uint32_t kEnableClear = 1u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 29, kStackAddr);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            std::memcpy(rdram.data() + kStackAddr + 16u, &kZTest, sizeof(kZTest));
            std::memcpy(rdram.data() + kStackAddr + 24u, &kEnableClear, sizeof(kEnableClear));
            std::memset(runtime.memory().getGSVRAM(), 0xAB, 16u);
            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t testAAddr = 0u;
            uint64_t primAddr = 0u;
            uint64_t rgbaqAddr = 0u;
            uint64_t xyz2AAddr = 0u;
            uint64_t xyz2BAddr = 0u;
            uint64_t testBAddr = 0u;
            std::memcpy(&testAAddr, rdram.data() + kEnvAddr + kTestAAddrOffset, sizeof(testAAddr));
            std::memcpy(&primAddr, rdram.data() + kEnvAddr + kPrimAddrOffset, sizeof(primAddr));
            std::memcpy(&rgbaqAddr, rdram.data() + kEnvAddr + kRgbaqAddrOffset, sizeof(rgbaqAddr));
            std::memcpy(&xyz2AAddr, rdram.data() + kEnvAddr + kXyz2AAddrOffset, sizeof(xyz2AAddr));
            std::memcpy(&xyz2BAddr, rdram.data() + kEnvAddr + kXyz2BAddrOffset, sizeof(xyz2BAddr));
            std::memcpy(&testBAddr, rdram.data() + kEnvAddr + kTestBAddrOffset, sizeof(testBAddr));

            t.Equals(testAAddr, 0x47ull, "dbuff clear packet should program TEST_1 before clearing");
            t.Equals(primAddr, 0x00ull, "dbuff clear packet should program PRIM before clearing");
            t.Equals(rgbaqAddr, 0x01ull, "dbuff clear packet should expose RGBAQ for runtime color updates");
            t.Equals(xyz2AAddr, 0x05ull, "dbuff clear packet should seed the first clear vertex as XYZ2");
            t.Equals(xyz2BAddr, 0x05ull, "dbuff clear packet should seed the second clear vertex as XYZ2");
            t.Equals(testBAddr, 0x47ull, "dbuff clear packet should restore TEST_1 after clearing");

            uint64_t rgbaq = static_cast<uint64_t>(kClearColor);
            std::memcpy(rdram.data() + kEnvAddr + kRgbaqOffset, &rgbaq, sizeof(rgbaq));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            // Read via GS::ReadVram so both GPU-backed (Vulkan) and CPU backends
            // synchronize dirty render targets and decode PSMCT32 swizzling.
            const uint32_t clearedPixel = runtime.gs().ReadVram(GS_PSM_CT32, 0u, 10u, 0u, 0u);
            t.Equals(clearedPixel, kClearColor,
                     "sceGsSwapDBuffDc should execute the seeded clear packet against the active draw buffer");

            constexpr uint32_t kMidX = 320u;
            constexpr uint32_t kMidY = 200u;
            const uint32_t clearedMidPixel = runtime.gs().ReadVram(GS_PSM_CT32, 0u, 10u, kMidX, kMidY);
            t.Equals(clearedMidPixel, kClearColor,
                     "sceGsSwapDBuffDc should clear the interior of the active draw buffer, not just the first pixel");
        });

        tc.Run("sceGsSetDefDBuffDc accepts trailing args from the recompiler register ABI", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            constexpr uint32_t kEnvAddr = 0x5400u;
            constexpr uint32_t kDBuffSize = 0x330u;
            constexpr uint32_t kClear0Offset = 0x160u;
            constexpr uint32_t kRgbaqOffset = kClear0Offset + 0x20u;
            constexpr uint32_t kRgbaqAddrOffset = kClear0Offset + 0x28u;
            constexpr uint32_t kStackAddr = 0xA00u;
            constexpr uint32_t kClearColor = 0x40201008u;

            R5900Context ctx{};
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 640u);
            setRegU32(ctx, 7, 448u);
            setRegU32(ctx, 8, 2u);
            setRegU32(ctx, 9, 58u);
            setRegU32(ctx, 10, 1u);
            setRegU32(ctx, 29, kStackAddr);
            std::memset(rdram.data() + kEnvAddr, 0xCD, kDBuffSize);
            std::memset(runtime.memory().getGSVRAM(), 0xAB, 16u);

            ps2_stubs::sceGsSetDefDBuffDc(rdram.data(), &ctx, &runtime);

            uint64_t rgbaqAddr = 0u;
            std::memcpy(&rgbaqAddr, rdram.data() + kEnvAddr + kRgbaqAddrOffset, sizeof(rgbaqAddr));
            t.Equals(rgbaqAddr, 0x01ull,
                     "sceGsSetDefDBuffDc should seed the clear packet when trailing args arrive in t0-t2");

            const uint64_t rgbaq = static_cast<uint64_t>(kClearColor);
            std::memcpy(rdram.data() + kEnvAddr + kRgbaqOffset, &rgbaq, sizeof(rgbaq));

            std::memset(&ctx, 0, sizeof(ctx));
            setRegU32(ctx, 4, kEnvAddr);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::sceGsSwapDBuffDc(rdram.data(), &ctx, &runtime);

            // Read via GS::ReadVram so both GPU-backed (Vulkan) and CPU backends
            // synchronize dirty render targets and decode PSMCT32 swizzling.
            const uint32_t clearedPixel = runtime.gs().ReadVram(GS_PSM_CT32, 0u, 10u, 0u, 0u);
            t.Equals(clearedPixel, kClearColor,
                     "sceGsSwapDBuffDc should honor a clear packet seeded from register-based trailing args");
        });

        tc.Run("clearFramebufferContext clears the requested context even if another context is active", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kCtx0Color = 0x11223344u;
            constexpr uint32_t kCtx1Sentinel = 0xAABBCCDDu;

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16)); // FBP=0, FBW=1, PSMCT32
            gs.writeRegister(GS_REG_SCISSOR_1, (0ull << 0) | (0ull << 16) | (1ull << 32) | (1ull << 48));
            gs.writeRegister(GS_REG_FRAME_2, 150ull | (1ull << 16));
            gs.writeRegister(GS_REG_SCISSOR_2, (0ull << 0) | (0ull << 16) | (1ull << 32) | (1ull << 48));
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 9));

            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u, kCtx1Sentinel);

            t.IsTrue(gs.clearFramebufferContext(0u, kCtx0Color),
                     "context-targeted clear should succeed for a configured CT32 framebuffer");

            const uint32_t ctx0Pixel = readReferenceFramePSMCT32Pixel(vram, 0u, 1u, 0u, 1u);
            t.Equals(ctx0Pixel, kCtx0Color,
                     "context-targeted clear should write the requested context even when PRIM.ctxt points elsewhere");

            const uint32_t ctx1Pixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u);
            t.Equals(ctx1Pixel, kCtx1Sentinel,
                     "context-targeted clear should leave the other context framebuffer untouched");
        });

        tc.Run("XYZ3 culls a triangle strip primitive without desynchronizing the vertex queue", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kColor = 0xFF0000FFu;
            constexpr uint64_t kFrame =
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (6ull << 16) |
                (6ull << 48);

            auto xyz = [](uint32_t x, uint32_t y) -> uint64_t
            {
                return static_cast<uint64_t>(x * 16u) |
                       (static_cast<uint64_t>(y * 16u) << 16);
            };

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_TRISTRIP));
            gs.writeRegister(GS_REG_RGBAQ, kColor);

            // ABC is rejected by XYZ3. D must then draw BCD, not stale ABC.
            gs.writeRegister(GS_REG_XYZ2, xyz(0u, 0u));
            gs.writeRegister(GS_REG_XYZ2, xyz(6u, 0u));
            gs.writeRegister(GS_REG_XYZ3, xyz(0u, 6u));
            gs.writeRegister(GS_REG_XYZ2, xyz(6u, 6u));

            t.Equals(readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u), 0u,
                     "XYZ3 should suppress the completed ABC triangle");
            t.Equals(readReferencePSMCT32Pixel(vram, 0u, 1u, 4u, 4u), kColor,
                     "the next XYZ2 should draw BCD from the advanced strip queue");
        });

        tc.Run("GS fog blends the shaded color toward FOGCOL before framebuffer blending", [](TestCase &t)
        {
            auto renderFoggedPoint = [](bool fogEnabled, uint8_t fog, uint32_t fogColor = 0u) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kWhite = 0x80FFFFFFull;

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_FOGCOL, fogColor);
                gs.writeRegister(
                    GS_REG_PRIM,
                    static_cast<uint64_t>(GS_PRIM_POINT) |
                        (static_cast<uint64_t>(fogEnabled ? 1u : 0u) << 5));
                gs.writeRegister(GS_REG_RGBAQ, kWhite);
                gs.writeRegister(GS_REG_FOG, static_cast<uint64_t>(fog) << 56);
                gs.writeRegister(GS_REG_XYZ2, 0ull);

                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            t.Equals(renderFoggedPoint(false, 0x80u), 0x80FFFFFFu,
                     "FOG and FOGCOL must not affect primitives with FGE disabled");
            t.Equals(renderFoggedPoint(true, 0x80u), 0x807F7F7Fu,
                     "F=0x80 over black FOGCOL should halve the point RGB and preserve alpha");
            t.Equals(renderFoggedPoint(true, 0x00u), 0x80000000u,
                     "F=0 should replace the point RGB with black FOGCOL");
            t.Equals(renderFoggedPoint(true, 0x00u, 0x00302010u), 0x802F1F0Fu,
                     "F=0 should replace point RGB with the programmed FOGCOL");
        });

        tc.Run("PRMODE supplies primitive attributes while PRMODECONT AC is clear", [](TestCase &t)
        {
            auto renderPoint = [](bool usePrmodeAttributes) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_FOGCOL, 0ull);
                gs.writeRegister(GS_REG_RGBAQ, 0x80FFFFFFull);
                gs.writeRegister(GS_REG_FOG, 0ull);
                gs.writeRegister(GS_REG_PRMODE, 1ull << 5);
                gs.writeRegister(GS_REG_PRMODECONT, usePrmodeAttributes ? 0ull : 1ull);

                // FGE is clear in PRIM. AC decides whether that clear bit or
                // PRMODE's set bit supplies the effective fog enable.
                gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
                gs.writeRegister(GS_REG_XYZ2, 0ull);

                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            t.Equals(renderPoint(true), 0x80000000u,
                     "AC=0 should retain FGE from PRMODE across a PRIM write");
            t.Equals(renderPoint(false), 0x80FFFFFFu,
                     "AC=1 should source FGE from PRIM instead of PRMODE");
        });

        tc.Run("PABE bypasses alpha blend for low-alpha source pixels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16)); // FBW=1, PSMCT32, FBP=0
            gs.writeRegister(GS_REG_ZBUF_1, (1ull << 32));
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0x6000000064ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));

            const uint32_t dstWhite = 0xFFFFFFFFu;
            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PABE, 0ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t blendedPixel = 0u;
            std::memcpy(&blendedPixel, vram.data(), sizeof(blendedPixel));
            t.Equals(blendedPixel, 0x013F3F3Fu,
                     "without PABE, low-alpha fullscreen copies should still apply ALPHA blending");

            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));
            gs.writeRegister(GS_REG_PABE, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pabeBypassedPixel = 0u;
            std::memcpy(&pabeBypassedPixel, vram.data(), sizeof(pabeBypassedPixel));
            t.Equals(pabeBypassedPixel, 0x01000000u,
                     "with PABE enabled, low-alpha source pixels should bypass ALPHA blending and overwrite the destination");

            std::memcpy(vram.data(), &dstWhite, sizeof(dstWhite));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 6));
            gs.writeRegister(GS_REG_PABE, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x80000000ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t highAlphaPixel = 0u;
            std::memcpy(&highAlphaPixel, vram.data(), sizeof(highAlphaPixel));
            t.Equals(highAlphaPixel, 0x803F3F3Fu,
                     "with PABE enabled, high-alpha source pixels should still use the configured ALPHA blend");
        });

        tc.Run("FBA forces the framebuffer alpha high bit on CT32 writes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            gs.writeRegister(GS_REG_FRAME_1, (1ull << 16));
            gs.writeRegister(GS_REG_ZBUF_1, (1ull) << 32);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
            gs.writeRegister(GS_REG_FBA_1, 0ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01112233ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelWithoutFba = 0u;
            std::memcpy(&pixelWithoutFba, vram.data(), sizeof(pixelWithoutFba));
            t.Equals(pixelWithoutFba, 0x01112233u,
                     "without FBA, CT32 writes should preserve the source alpha byte");

            std::memset(vram.data(), 0, sizeof(uint32_t));

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT));
            gs.writeRegister(GS_REG_FBA_1, 1ull);
            gs.writeRegister(GS_REG_RGBAQ, 0x01112233ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelWithFba = 0u;
            std::memcpy(&pixelWithFba, vram.data(), sizeof(pixelWithFba));
            t.Equals(pixelWithFba, 0x81112233u,
                     "with FBA enabled, CT32 writes should force the framebuffer alpha high bit");
        });

        tc.Run("CT32 raster writes alias cleanly into later CT32 texture sampling", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame1 =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf1 = (1ull << 32);
            constexpr uint64_t kScissor1 =
                (0ull << 0) |
                (1ull << 16) |
                (0ull << 32) |
                (1ull << 48);
            constexpr uint64_t kFrame2 =
                (150ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (1ull << 32);
            constexpr uint64_t kScissor2 = 0ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (1ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPointPrim = static_cast<uint64_t>(GS_PRIM_POINT);
            constexpr uint64_t kCopyPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kSourceColor = 0x80665544ull;
            constexpr uint64_t kPointXyz =
                (0ull << 0) |
                (16ull << 16);
            constexpr uint64_t kUvRow1 =
                (0ull << 0) |
                (16ull << 16);

            gs.writeRegister(GS_REG_FRAME_1, kFrame1);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf1);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor1);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, kPointPrim);
            gs.writeRegister(GS_REG_RGBAQ, kSourceColor);
            gs.writeRegister(GS_REG_XYZ2, kPointXyz);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, 0ull);
            gs.writeRegister(GS_REG_TEST_2, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kCopyPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUvRow1);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, kUvRow1);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            const uint32_t dstPixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 0u);
            t.Equals(dstPixel, static_cast<uint32_t>(kSourceColor),
                     "CT32 primitives should land in the same local-memory layout that later CT32 texture sampling expects");
        });

        tc.Run("FST sprite 1:1 CT32 copies preserve source texels at the right and bottom edges", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrame =
                (150ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (3ull << 16) |
                (0ull << 32) |
                (3ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (2ull << 26) |
                (2ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint64_t kXyz0 = 0ull;
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(4u << 4) << 0) |
                (static_cast<uint64_t>(4u << 4) << 16);
            constexpr uint64_t kUv0 = 0ull;
            constexpr uint64_t kUv1 =
                ((4ull * 16ull) << 0) |
                ((4ull * 16ull) << 16);
            constexpr uint32_t kSourcePixels[4] = {
                0x800000FFu,
                0x8000FF00u,
                0x80FF0000u,
                0x80FFFFFFu,
            };

            for (uint32_t y = 0u; y < 4u; ++y)
            {
                for (uint32_t x = 0u; x < 4u; ++x)
                {
                    writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, x, y, kSourcePixels[x]);
                }
            }

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEX1_1, 0ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            for (uint32_t y = 0u; y < 4u; ++y)
            {
                for (uint32_t x = 0u; x < 4u; ++x)
                {
                    const uint32_t pixel = readReferenceFramePSMCT32Pixel(vram, 150u, 1u, x, y);
                    t.Equals(pixel, kSourcePixels[x],
                             "1:1 FST sprite copies should preserve each source texel without off-by-one edge skew");
                }
            }
        });

        tc.Run("fullscreen display copy tracks the preferred presentation source frame", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            GSFrameReg preferredSource{};
            uint32_t preferredDestFbp = 0u;
            t.IsTrue(gs.getPreferredDisplaySource(preferredSource, preferredDestFbp),
                     "fullscreen display-copy sprites should record their source frame for host presentation");
            t.Equals(preferredDestFbp, 150u,
                     "preferred presentation tracking should target the copied display page");
            t.Equals(preferredSource.fbp, 0u,
                     "preferred presentation tracking should expose the copy source frame base");
            t.Equals(preferredSource.fbw, 10u,
                     "preferred presentation tracking should expose the copy source width");
            t.Equals(static_cast<uint32_t>(preferredSource.psm), static_cast<uint32_t>(GS_PSM_CT32),
                     "preferred presentation tracking should expose the copy source format");

            gs.writeRegister(GS_REG_PRIM, static_cast<uint64_t>(GS_PRIM_POINT) | (1ull << 9));
            gs.writeRegister(GS_REG_RGBAQ, 0xFFFFFFFFull);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);

            t.IsFalse(gs.getPreferredDisplaySource(preferredSource, preferredDestFbp),
                      "non-copy primitives that touch the display target should invalidate the preferred presentation source");
        });

        tc.Run("latched host presentation frame stays stable until the next latch", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kDisplayPixel = 0x00332211u;
            constexpr uint32_t kSourcePixel = 0x00665544u;
            constexpr uint32_t kUpdatedSourcePixel = 0x00998877u;
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kDisplayPixel);
            std::memcpy(vram.data() + 0u, &kSourcePixel, sizeof(kSourcePixel));

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (1ull << 32);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (0ull << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         &sourceFbp,
                                                         &usedPreferred),
                     "host presentation latch should produce a readable frame");
            t.Equals(displayFbp, 150u,
                     "latched host presentation should remember the selected display page");
            t.Equals(sourceFbp, 0u,
                     "latched host presentation should switch to the fullscreen copy source");
            t.IsTrue(usedPreferred,
                     "latched host presentation should record when it used the preferred copy source");
            t.Equals(latchedWidth, 640u,
                     "latched host presentation should preserve display width");
            t.Equals(latchedHeight, 448u,
                     "latched host presentation should preserve display height");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 0x44u,
                     "latched host presentation should expose the source frame RGB data");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0x55u,
                     "latched host presentation should preserve the source frame green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 0x66u,
                     "latched host presentation should preserve the source frame blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "latched host presentation should normalize framebuffer alpha for host upload");

            std::memcpy(vram.data() + 0u, &kUpdatedSourcePixel, sizeof(kUpdatedSourcePixel));

            std::vector<uint8_t> staleFrame;
            uint32_t staleWidth = 0u;
            uint32_t staleHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(staleFrame, staleWidth, staleHeight),
                     "latched host presentation should remain readable without relatching");
            t.Equals(static_cast<uint32_t>(staleFrame[0]), 0x44u,
                     "latched host presentation should stay stable until the next latch");

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> refreshedFrame;
            uint32_t refreshedWidth = 0u;
            uint32_t refreshedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(refreshedFrame, refreshedWidth, refreshedHeight),
                     "latched host presentation should refresh after a new latch");
            t.Equals(static_cast<uint32_t>(refreshedFrame[0]), 0x77u,
                     "relatching should pick up the updated source frame contents");
        });

        tc.Run("latched host presentation frame is returned tightly packed for narrower display widths", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (1ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (63ull << 32) |
                (63ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kTopLeft = 0xFF332211u;
            constexpr uint32_t kTopRight = 0xFF665544u;
            constexpr uint32_t kBottomLeft = 0xFF998877u;
            constexpr uint32_t kBottomRight = 0xFFCCBBAAu;
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 0u, kTopLeft);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 1u, 0u, kTopRight);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 0u, 1u, kBottomLeft);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 1u, 1u, 1u, kBottomRight);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "latched host presentation should be readable for narrow display widths");
            t.Equals(latchedWidth, 64u,
                     "latched host presentation should preserve the decoded display width");
            t.Equals(latchedHeight, 64u,
                     "latched host presentation should preserve the decoded display height");
            t.Equals(static_cast<uint32_t>(latchedFrame.size()), 64u * 64u * 4u,
                     "latched host presentation should return a tightly packed RGBA buffer");

            uint32_t pixel = 0u;
            std::memcpy(&pixel, latchedFrame.data() + 0u, sizeof(pixel));
            t.Equals(pixel, kTopLeft,
                     "latched host presentation should keep the first row intact");
            std::memcpy(&pixel, latchedFrame.data() + 4u, sizeof(pixel));
            t.Equals(pixel, kTopRight,
                     "latched host presentation should pack the first row contiguously");
            std::memcpy(&pixel, latchedFrame.data() + (64u * 4u), sizeof(pixel));
            t.Equals(pixel, kBottomLeft,
                     "latched host presentation should start the second row immediately after the first");
            std::memcpy(&pixel, latchedFrame.data() + (64u * 4u) + 4u, sizeof(pixel));
            t.Equals(pixel, kBottomRight,
                     "latched host presentation should preserve subsequent rows without the internal 640-pixel stride");
        });

        tc.Run("latched host presentation reads preferred CT32 source with GS swizzle", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 1ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kSourceTbp0 = 64u;
            constexpr uint32_t kSourcePixelRow1 = 0x00665544u;
            constexpr uint32_t kDisplayPixelRow1 = 0x00CCBBAAu;
            const uint32_t swizzledSourceOff = GSPSMCT32::addrPSMCT32(kSourceTbp0, 10u, 0u, 1u);
            std::memcpy(vram.data() + swizzledSourceOff, &kSourcePixelRow1, sizeof(kSourcePixelRow1));
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 1u, kDisplayPixelRow1);

            constexpr uint64_t kFrame2 =
                150ull |
                (10ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf2 = (static_cast<uint64_t>(1) << 32);
            constexpr uint64_t kScissor2 =
                (0ull << 0) |
                (639ull << 16) |
                (0ull << 32) |
                (479ull << 48);
            constexpr uint64_t kXYOffset2 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 32);
            constexpr uint64_t kAlpha2 = 0x6000000064ull;
            constexpr uint64_t kTest2 = 0x30000ull;
            constexpr uint64_t kTex0_2 =
                (static_cast<uint64_t>(kSourceTbp0) << 0) |
                (10ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (10ull << 26) |
                (9ull << 30) |
                (1ull << 34);
            constexpr uint64_t kPrimCopy =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 6) |
                (1ull << 8) |
                (1ull << 9);
            constexpr uint64_t kXyz0 =
                (static_cast<uint64_t>(1728u << 4) << 0) |
                (static_cast<uint64_t>(1808u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kXyz1 =
                (static_cast<uint64_t>(2368u << 4) << 0) |
                (static_cast<uint64_t>(2288u << 4) << 16) |
                (256ull << 32);
            constexpr uint64_t kUv0 =
                (8ull << 0) |
                (8ull << 16);
            constexpr uint64_t kUv1 =
                ((8ull + (640ull * 16ull)) << 0) |
                ((8ull + (480ull * 16ull)) << 16);

            gs.writeRegister(GS_REG_FRAME_2, kFrame2);
            gs.writeRegister(GS_REG_ZBUF_2, kZbuf2);
            gs.writeRegister(GS_REG_SCISSOR_2, kScissor2);
            gs.writeRegister(GS_REG_XYOFFSET_2, kXYOffset2);
            gs.writeRegister(GS_REG_ALPHA_2, kAlpha2);
            gs.writeRegister(GS_REG_TEST_2, kTest2);
            gs.writeRegister(GS_REG_TEX0_2, kTex0_2);
            gs.writeRegister(GS_REG_PRIM, kPrimCopy);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, kUv0);
            gs.writeRegister(GS_REG_XYZ2, kXyz0);
            gs.writeRegister(GS_REG_UV, kUv1);
            gs.writeRegister(GS_REG_XYZ2, kXyz1);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         &sourceFbp,
                                                         &usedPreferred),
                     "preferred-source presentation should produce a host frame");
            t.IsTrue(usedPreferred,
                     "preferred-source presentation should use the fullscreen copy source");
            t.Equals(displayFbp, 150u,
                     "preferred-source presentation should still target the display page");
            t.Equals(sourceFbp, kSourceTbp0,
                     "preferred-source presentation should report the CT32 source frame");

            const size_t row1Off = 640u * 4u;
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 0u]), 0x44u,
                     "preferred-source presentation should read row 1 red from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 1u]), 0x55u,
                     "preferred-source presentation should read row 1 green from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 2u]), 0x66u,
                     "preferred-source presentation should read row 1 blue from the swizzled CT32 source");
            t.Equals(static_cast<uint32_t>(latchedFrame[row1Off + 3u]), 0xFFu,
                     "preferred-source presentation should normalize row 1 alpha for the host frame");
        });

        tc.Run("latched host presentation reads direct CT32 display frames with GS swizzle", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kRow1Pixel =
                0x44u |
                (0x55u << 8) |
                (0x66u << 16) |
                (0x77u << 24);
            constexpr uint32_t kLinearGarbageRow1 =
                0xAAu |
                (0xBBu << 8) |
                (0xCCu << 16) |
                (0xDDu << 24);
            constexpr size_t kHostRow1Off = 640u * 4u;

            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 1u, kRow1Pixel);
            std::memcpy(vram.data() + (150u * 8192u) + kHostRow1Off, &kLinearGarbageRow1, sizeof(kLinearGarbageRow1));

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         nullptr,
                                                         &usedPreferred),
                     "direct CT32 display presentation should produce a host frame");
            t.Equals(displayFbp, 150u,
                     "direct CT32 presentation should report the active display page");
            t.IsFalse(usedPreferred,
                      "direct CT32 presentation should not claim it used a preferred copy source");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 0u]), 0x44u,
                     "direct CT32 presentation should read row 1 red from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 1u]), 0x55u,
                     "direct CT32 presentation should read row 1 green from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 2u]), 0x66u,
                     "direct CT32 presentation should read row 1 blue from the GS-swizzled display page");
            t.Equals(static_cast<uint32_t>(latchedFrame[kHostRow1Off + 3u]), 0xFFu,
                     "direct CT32 presentation should normalize row 1 alpha for the host frame");
        });

        tc.Run("latched host presentation merges both enabled PMODE circuits", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x8007ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);
            regs.dispfb2 =
                0ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display2 = regs.display1;

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kCircuit1Pixel =
                200u |
                (0u << 8) |
                (0u << 16) |
                (64u << 24);
            constexpr uint32_t kCircuit2Pixel =
                0u |
                (0u << 8) |
                (200u << 16) |
                (255u << 24);

            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kCircuit1Pixel);
            std::memcpy(vram.data(), &kCircuit2Pixel, sizeof(kCircuit2Pixel));

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            uint32_t displayFbp = 0u;
            bool usedPreferred = false;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame,
                                                         latchedWidth,
                                                         latchedHeight,
                                                         &displayFbp,
                                                         nullptr,
                                                         &usedPreferred),
                     "dual-circuit PMODE presentation should produce a host frame");
            t.Equals(displayFbp, 150u,
                     "dual-circuit presentation should still report the primary display page");
            t.IsFalse(usedPreferred,
                      "dual-circuit PMODE presentation should not bypass the first circuit with the preferred-copy shortcut");
            t.Equals(latchedWidth, 640u,
                     "dual-circuit presentation should preserve the display width");
            t.Equals(latchedHeight, 448u,
                     "dual-circuit presentation should preserve the display height");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 100u,
                     "dual-circuit presentation should blend the first circuit red channel over the second circuit");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0u,
                     "dual-circuit presentation should preserve a zero green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 100u,
                     "dual-circuit presentation should blend the second circuit blue channel under the first circuit");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "dual-circuit presentation should normalize the final host alpha");
        });

        tc.Run("latched host presentation normalizes alpha for single-circuit display", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kPixel =
                0x22u |
                (0x44u << 8) |
                (0x66u << 16) |
                (0x01u << 24);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 0u, kPixel);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "single-circuit presentation should produce a host frame");
            t.Equals(static_cast<uint32_t>(latchedFrame[0]), 0x22u,
                     "single-circuit presentation should preserve the red channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[1]), 0x44u,
                     "single-circuit presentation should preserve the green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[2]), 0x66u,
                     "single-circuit presentation should preserve the blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[3]), 0xFFu,
                     "single-circuit presentation should upload an opaque host alpha");
        });

        tc.Run("latched host presentation preserves 480-line display height", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            regs.dispfb1 =
                150ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (479ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kLastRowPixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x78u << 24);
            writeReferenceFramePSMCT32Pixel(vram, 150u, 10u, 0u, 479u, kLastRowPixel);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "480-line single-circuit presentation should produce a host frame");
            t.Equals(latchedWidth, 640u,
                     "480-line presentation should preserve the display width");
            t.Equals(latchedHeight, 480u,
                     "480-line presentation should preserve the full display height");

            const size_t lastRowOffset = static_cast<size_t>(479u) * 640u * 4u;
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 0u]), 0x12u,
                     "480-line presentation should keep the last row red channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 1u]), 0x34u,
                     "480-line presentation should keep the last row green channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 2u]), 0x56u,
                     "480-line presentation should keep the last row blue channel");
            t.Equals(static_cast<uint32_t>(latchedFrame[lastRowOffset + 3u]), 0xFFu,
                     "single-circuit presentation should normalize the last row alpha");
        });

        tc.Run("latched host presentation preserves progressive scanlines for interlaced field SMODE2", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            regs.pmode = 0x0001ull;
            // .hack//INFECTION calls sceGsResetGraph(0, 1, 3, 0) -> SMODE2=0x0001
            // while rendering full progressive framebuffers; host presentation must
            // preserve every scanline rather than line-doubling alternating fields.
            regs.smode2 = 0x0001ull; // interlaced, field mode
            regs.dispfb1 =
                0ull |
                (10ull << 9) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 15);
            regs.display1 =
                (639ull << 32) |
                (447ull << 44);

            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            constexpr uint32_t kLine0 = 0x000000FFu;
            constexpr uint32_t kLine1 = 0x0000FF00u;
            constexpr uint32_t kLine2 = 0x00FF0000u;
            constexpr uint32_t kLine3 = 0x00FFFF00u;
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 0u, kLine0);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 1u, kLine1);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 2u, kLine2);
            writeReferencePSMCT32Pixel(vram, 0u, 10u, 0u, 3u, kLine3);

            gs.latchHostPresentationFrame();

            std::vector<uint8_t> latchedFrame;
            uint32_t latchedWidth = 0u;
            uint32_t latchedHeight = 0u;
            t.IsTrue(gs.copyLatchedHostPresentationFrame(latchedFrame, latchedWidth, latchedHeight),
                     "interlaced field SMODE2 presentation should produce a host frame");
            t.Equals(latchedWidth, 640u,
                     "progressive presentation should preserve display width");
            t.Equals(latchedHeight, 448u,
                     "progressive presentation should preserve display height");

            auto pixelAtRow = [&](uint32_t row) -> uint32_t
            {
                const size_t off = static_cast<size_t>(row) * 640u * 4u;
                return static_cast<uint32_t>(latchedFrame[off + 0u]) |
                       (static_cast<uint32_t>(latchedFrame[off + 1u]) << 8) |
                       (static_cast<uint32_t>(latchedFrame[off + 2u]) << 16);
            };

            const uint32_t row0 = pixelAtRow(0u);
            const uint32_t row1 = pixelAtRow(1u);
            const uint32_t row2 = pixelAtRow(2u);
            const uint32_t row3 = pixelAtRow(3u);

            t.Equals(row0, kLine0,
                     "progressive presentation should preserve scanline 0 in interlaced field SMODE2");
            t.Equals(row1, kLine1,
                     "progressive presentation should preserve scanline 1 in interlaced field SMODE2");
            t.Equals(row2, kLine2,
                     "progressive presentation should preserve scanline 2 in interlaced field SMODE2");
            t.Equals(row3, kLine3,
                     "progressive presentation should preserve scanline 3 in interlaced field SMODE2");
        });

        tc.Run("GIF PACKED A+D writes DISPFB1 and DISPLAY1 privileged registers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(2u, GIF_FMT_PACKED, 1u, true));
            appendU64(packet, 0x0Eull); // REGS[0] = A+D

            const uint64_t dispfb1 = 0x0123456789ABCDEFull;
            const uint64_t display1 = 0x1111222233334444ull;
            appendU64(packet, dispfb1);
            appendU64(packet, 0x59ull); // DISPFB1
            appendU64(packet, display1);
            appendU64(packet, 0x5Aull); // DISPLAY1

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(regs.dispfb1, dispfb1, "A+D should write GS DISPFB1");
            t.Equals(regs.display1, display1, "A+D should write GS DISPLAY1");
        });

        tc.Run("GIF PACKED A+D writes DISPFB2 and DISPLAY2 privileged registers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GSRegisters regs{};
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), &regs);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(2u, GIF_FMT_PACKED, 1u, true));
            appendU64(packet, 0x0Eull); // REGS[0] = A+D

            const uint64_t dispfb2 = 0x2222333344445555ull;
            const uint64_t display2 = 0x6666777788889999ull;
            appendU64(packet, dispfb2);
            appendU64(packet, 0x5Bull); // DISPFB2
            appendU64(packet, display2);
            appendU64(packet, 0x5Cull); // DISPLAY2

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(regs.dispfb2, dispfb2, "A+D should write GS DISPFB2");
            t.Equals(regs.display2, display2, "A+D should write GS DISPLAY2");
        });

        tc.Run("reserved PSM 0x3F uses null VRAM handlers", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0xA5u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            t.Equals(gs.ReadVram(0x3Fu, 0u, 1u, 0u, 0u), 0u,
                     "reserved PSM reads should use the null handler");

            gs.WriteVram(0x3Fu, 0u, 1u, 0u, 0u, 0x0005180Bu);
            t.Equals(static_cast<uint32_t>(vram[0]), 0xA5u,
                     "reserved PSM writes should leave VRAM unchanged");
        });

        tc.Run("PSMT4 address mapping matches GS manual layout", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 0u;
            constexpr uint32_t kWidth = 2u; // One 128x128 PSMT4 page.

            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 0u), 0u,
                     "PSMT4 origin should map to nibble offset 0");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 1u, 0u), 8u,
                     "PSMT4 x=1 should advance to the next packed nibble group");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 1u), 16u,
                     "PSMT4 second source row should follow the manual's row packing");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 2u), 65u,
                     "PSMT4 third source row should include the manual's odd-row permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 0u, 3u), 81u,
                     "PSMT4 fourth source row should stay in the first block's manual column layout");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 31u, 15u), 511u,
                     "PSMT4 final texel in the first 32x16 block should land at the end of the block");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 32u, 0u), 1024u,
                     "PSMT4 x=32 should advance to the next swizzled block in the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 32u, 16u), 1536u,
                     "PSMT4 x=32,y=16 should follow the manual's second block-row permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 64u, 0u), 4096u,
                     "PSMT4 x=64 should advance to the third swizzled block column in the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 96u, 112u), 15872u,
                     "PSMT4 bottom-right block origin should match the manual's page permutation");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 127u, 127u), 16383u,
                     "PSMT4 final texel in a 128x128 page should land at the end of the page");
            t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, 128u, 0u), 16384u,
                     "PSMT4 x=128 should advance to the next page of nibble addresses");
        });

        tc.Run("PSMT4 large atlases keep manual page layout across 512x512 textures", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 64u;
            constexpr uint32_t kWidth = 8u; // 512 pixel-wide T4 atlas, like Veronica font pages.
            constexpr uint32_t kCoords[][2] = {
                {0u, 0u},
                {31u, 15u},
                {32u, 0u},
                {95u, 31u},
                {127u, 127u},
                {128u, 0u},
                {255u, 127u},
                {256u, 0u},
                {383u, 127u},
                {384u, 128u},
                {511u, 511u},
            };

            for (const auto &coord : kCoords)
            {
                const uint32_t x = coord[0];
                const uint32_t y = coord[1];
                t.Equals(GSPSMT4::addrPSMT4(kBaseBlock, kWidth, x, y),
                         referenceAddrPSMT4(kBaseBlock, kWidth, x, y),
                         "PSMT4 512x512 atlas mapping should match the GS manual for every sampled page boundary");
            }
        });

        tc.Run("GS T4 triangle sampling reads manual-layout texels from a 512x512 atlas", [](TestCase &t)
        {
            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (4ull << 16) |
                (0ull << 32) |
                (4ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (8ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (9ull << 26) |
                (9ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                (1ull << 4);
            constexpr uint64_t kRgbaq = 0x3F80000080808080ull;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };

            auto packSt = [&](float s, float tVal) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tVal)) << 32);
            };

            const struct SampleCase
            {
                uint32_t x;
                uint32_t y;
                uint8_t index;
                uint32_t color;
            } cases[] = {
                {5u, 5u, 1u, 0xFF0000FFu},
                {129u, 5u, 2u, 0xFF00FF00u},
                {257u, 5u, 3u, 0xFFFF0000u},
                {385u, 129u, 4u, 0xFFFFFFFFu},
            };

            for (const auto &sample : cases)
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                writeReferencePSMT4Texel(vram, kTexTbp, 8u, sample.x, sample.y, sample.index);
                const uint32_t clutOff = referenceAddrPSMCT32(kClutCbp, 1u, sample.index, 0u);
                std::memcpy(vram.data() + clutOff, &sample.color, sizeof(sample.color));

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_ALPHA_1, 0ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_TEX1_1, 0ull);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);

                const float s = (static_cast<float>(sample.x) + 0.25f) / 512.0f;
                const float tVal = (static_cast<float>(sample.y) + 0.25f) / 512.0f;
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, (64ull << 0) | (0ull << 16));
                gs.writeRegister(GS_REG_ST, packSt(s, tVal));
                gs.writeRegister(GS_REG_XYZ2, (0ull << 0) | (64ull << 16));

                const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
                t.Equals(pixel, sample.color,
                         "T4 triangle sampling should fetch the manual-layout atlas texel from the correct 128x128 page");
            }
        });

        tc.Run("PSMT8 address mapping matches Veronica Conv8to32 layout", [](TestCase &t)
        {
            constexpr uint32_t kBaseBlock = 0u;
            constexpr uint32_t kWidth = 2u; // One 128x64 PSMT8 page.

            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 0u), 0u,
                     "PSMT8 origin should map to byte offset 0");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 1u, 0u), 4u,
                     "PSMT8 x=1 should follow Veronica's Conv8to32 byte interleave");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 1u), 8u,
                     "PSMT8 second source row should land on the next Conv8to32 row stride");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 2u), 33u,
                     "PSMT8 third source row should preserve Veronica's odd-row shuffle");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 0u, 3u), 41u,
                     "PSMT8 fourth source row should preserve Veronica's alternating block rows");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 15u, 15u), 255u,
                     "PSMT8 final texel in the first 16x16 block should end at byte 255");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 16u, 0u), 256u,
                     "PSMT8 x=16 should advance to the next 16x16 block");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 16u, 16u), 768u,
                     "PSMT8 x=16,y=16 should include both block-column and block-row offsets");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 32u, 0u), 1024u,
                     "PSMT8 x=32 should advance to the third block column in the page");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 64u, 0u), 4096u,
                     "PSMT8 x=64 should advance to the second page half");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 96u, 48u), 7680u,
                     "PSMT8 lower-right interior block should follow Veronica's page permutation");
            t.Equals(GSPSMT8::addrPSMT8(kBaseBlock, kWidth, 127u, 63u), 8191u,
                     "PSMT8 final texel in a 128x64 page should land at the final byte");
        });

        tc.Run("GIF REGLIST with odd register count consumes 128-bit padding before next tag", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_REGLIST, 1u, false));
            appendU64(packet, 0x0ull); // REGS[0] = PRIM
            appendU64(packet, 0x0000000000000006ull); // PRIM write
            appendU64(packet, 0xDEADBEEFCAFEBABEull); // required REGLIST pad qword

            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t payload[16] = {
                0x31u, 0x32u, 0x33u, 0x34u,
                0x35u, 0x36u, 0x37u, 0x38u,
                0x39u, 0x3Au, 0x3Bu, 0x3Cu,
                0x3Du, 0x3Eu, 0x3Fu, 0x40u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vram[off + c] != payload[x * 4u + c])
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "odd REGLIST payload should not corrupt alignment of the following IMAGE tag");
        });

        tc.Run("GIF REGLIST NREG=0 is treated as sixteen descriptors", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_REGLIST, 0u, false)); // NREG=0 -> 16 regs
            appendU64(packet, 0ull); // 16x PRIM descriptors
            for (uint32_t i = 0; i < 16u; ++i)
            {
                appendU64(packet, static_cast<uint64_t>(i));
            }

            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t payload[16] = {
                0x51u, 0x52u, 0x53u, 0x54u,
                0x55u, 0x56u, 0x57u, 0x58u,
                0x59u, 0x5Au, 0x5Bu, 0x5Cu,
                0x5Du, 0x5Eu, 0x5Fu, 0x60u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool imageOk = true;
            for (uint32_t x = 0; x < 4u && imageOk; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (vram[off + c] != payload[x * 4u + c])
                    {
                        imageOk = false;
                        break;
                    }
                }
            }
            t.IsTrue(imageOk, "NREG=0 REGLIST should consume 16 data words and keep following tag aligned");
        });

        tc.Run("GS SIGNAL and FINISH set CSR bits that clear by CSR write-one acknowledge", [](TestCase &t)
        {
            PS2Memory mem;
            t.IsTrue(mem.initialize(), "PS2Memory initialize should succeed");

            GS gs;
            gs.init(mem.getGSVRAM(), static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &mem.gs());

            const uint64_t signalValue = (0xFFFFFFFFull << 32) | 0x11223344ull;
            gs.writeRegister(GS_REG_SIGNAL, signalValue);
            gs.writeRegister(GS_REG_FINISH, 0u);

            t.IsTrue((mem.gs().csr & 0x1ull) != 0ull, "SIGNAL should raise CSR.SIGNAL");
            t.IsTrue((mem.gs().csr & 0x2ull) != 0ull, "FINISH should raise CSR.FINISH");
            t.Equals(static_cast<uint32_t>(mem.gs().siglblid & 0xFFFFFFFFull), 0x11223344u, "SIGNAL should update SIGLBLID low dword");

            mem.write64(0x12001000u, 0x1ull);
            t.IsTrue((mem.gs().csr & 0x1ull) == 0ull, "writing CSR bit0 should acknowledge SIGNAL");
            t.IsTrue((mem.gs().csr & 0x2ull) != 0ull, "acknowledging SIGNAL should not clear FINISH");

            mem.write32(0x12001000u, 0x2u);
            t.IsTrue((mem.gs().csr & 0x2ull) == 0ull, "writing CSR bit1 should acknowledge FINISH");
        });

        tc.Run("GIF IMAGE packet writes host-to-local data into GS VRAM", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            // Setup for host->local transfer to DBP=0, DBW=1, PSMCT32, rect 2x2.
            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(0u) << 56);      // DPSM (CT32)
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (2ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "GIF IMAGE transfer should write payload bytes into GS VRAM");
        });

        tc.Run("GIF FLG=3 (IMAGE2) packet writes host-to-local data like IMAGE", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            // Setup for host->local transfer to DBP=0, DBW=1, PSMCT32, rect 2x2.
            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(0u) << 56);      // DPSM (CT32)
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (2ull << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_DISABLED, 0u, true));
            appendU64(packet, 0ull);

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "GIF FLG=3 transfer should write payload bytes into GS VRAM like IMAGE");
        });

        tc.Run("GIF load-image packet uses native upload fast path", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(0u) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            const uint64_t trxpos = 0ull;
            const uint64_t trxreg = (2ull << 0) | (2ull << 32);
            const uint64_t trxdir = 0ull;

            const uint8_t payload[16] = {
                0x10u, 0x11u, 0x12u, 0x13u,
                0x20u, 0x21u, 0x22u, 0x23u,
                0x30u, 0x31u, 0x32u, 0x33u,
                0x40u, 0x41u, 0x42u, 0x43u,
            };

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(4u, GIF_FMT_PACKED, 1u, false));
            appendU64(packet, 0x0Eull);
            appendGifAd(packet, bitblt, GS_REG_BITBLTBUF);
            appendGifAd(packet, trxpos, GS_REG_TRXPOS);
            appendGifAd(packet, trxreg, GS_REG_TRXREG);
            appendGifAd(packet, trxdir, GS_REG_TRXDIR);
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), payload, payload + sizeof(payload));

            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            t.Equals(gs.nativeImageUploadCount(), 1ull, "load-image packet should use the native image upload fast path");

            bool same = true;
            for (uint32_t y = 0; y < 2u && same; ++y)
            {
                for (uint32_t x = 0; x < 2u; ++x)
                {
                    const uint32_t pixelIndex = y * 2u + x;
                    const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, y);
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        if (vram[off + c] != payload[pixelIndex * 4u + c])
                        {
                            same = false;
                            break;
                        }
                    }
                    if (!same)
                        break;
                }
            }
            t.IsTrue(same, "native load-image upload should preserve pixel payload");
        });

        tc.Run("GS local-to-host transfer supports partial incremental reads", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            for (uint32_t x = 0; x < 4u; ++x)
            {
                const uint32_t off = referenceAddrPSMCT32(0u, 1u, x, 0u);
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    vram[off + c] = static_cast<uint8_t>(0xA0u + x * 4u + c);
                }
            }

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(0u) << 24) |     // SPSM (CT32)
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(0u) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32)); // 4 pixels, 1 row -> 16 bytes
            gs.writeRegister(GS_REG_TRXDIR, 1ull);

            uint8_t bufA[8] = {};
            uint8_t bufB[16] = {};

            const uint32_t nA = gs.consumeLocalToHostBytes(bufA, 6u);
            const uint32_t nB = gs.consumeLocalToHostBytes(bufB, 16u);
            const uint32_t nC = gs.consumeLocalToHostBytes(bufB, 4u);

            t.Equals(nA, 6u, "first partial read should consume requested bytes");
            t.Equals(nB, 10u, "second read should consume the remaining bytes");
            t.Equals(nC, 0u, "buffer should be empty after all bytes are consumed");

            bool bytesOk = true;
            for (uint32_t i = 0; i < 6u; ++i)
            {
                if (bufA[i] != static_cast<uint8_t>(0xA0u + i))
                    bytesOk = false;
            }
            for (uint32_t i = 0; i < 10u; ++i)
            {
                if (bufB[i] != static_cast<uint8_t>(0xA6u + i))
                    bytesOk = false;
            }
            t.IsTrue(bytesOk, "partial reads should return local->host data in-order");
        });

        tc.Run("GS CT24 host-local-host transfer preserves 24-bit RGB payload", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(1u) << 24) |     // SPSM CT24
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(1u) << 56);      // DPSM CT24
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (2ull << 0) | (1ull << 32)); // 2 pixels
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t rgbData[16] = {
                0x11u, 0x22u, 0x33u,
                0x44u, 0x55u, 0x66u,
                0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
            };
            packet.insert(packet.end(), rgbData, rgbData + sizeof(rgbData));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            // Read back from local to host in CT24.
            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[16] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 6u, "CT24 local->host read should output 3 bytes per pixel");
            t.Equals(out[0], static_cast<uint8_t>(0x11u), "pixel0 R should roundtrip");
            t.Equals(out[1], static_cast<uint8_t>(0x22u), "pixel0 G should roundtrip");
            t.Equals(out[2], static_cast<uint8_t>(0x33u), "pixel0 B should roundtrip");
            t.Equals(out[3], static_cast<uint8_t>(0x44u), "pixel1 R should roundtrip");
            t.Equals(out[4], static_cast<uint8_t>(0x55u), "pixel1 G should roundtrip");
            t.Equals(out[5], static_cast<uint8_t>(0x66u), "pixel1 B should roundtrip");
        });

        tc.Run("GS PSMT4 host-local-host keeps nibble packing stable", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |      // SBP
                (static_cast<uint64_t>(1u) << 16) |     // SBW
                (static_cast<uint64_t>(20u) << 24) |    // SPSM PSMT4
                (static_cast<uint64_t>(0u) << 32) |     // DBP
                (static_cast<uint64_t>(1u) << 48) |     // DBW
                (static_cast<uint64_t>(20u) << 56);     // DPSM PSMT4
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (4ull << 0) | (1ull << 32)); // 4 texels => 2 bytes
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const uint8_t nibbleData[16] = {0x21u, 0x43u};
            packet.insert(packet.end(), nibbleData, nibbleData + sizeof(nibbleData));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[8] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 2u, "PSMT4 local->host should return packed nibble bytes");
            t.Equals(out[0], static_cast<uint8_t>(0x21u), "packed nibble byte 0 should roundtrip");
            t.Equals(out[1], static_cast<uint8_t>(0x43u), "packed nibble byte 1 should roundtrip");
        });

        tc.Run("GS PSMT4 host-local upload keeps position across split IMAGE packets", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (8ull << 0) | (8ull << 32)); // 64 texels => 32 bytes
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            uint8_t packedSource[32] = {};
            for (uint32_t i = 0; i < 32u; ++i)
            {
                packedSource[i] = static_cast<uint8_t>(0x10u + i);
            }

            std::vector<uint8_t> packetA;
            appendU64(packetA, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packetA, 0ull);
            packetA.insert(packetA.end(), packedSource, packedSource + 16u);

            std::vector<uint8_t> packetB;
            appendU64(packetB, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packetB, 0ull);
            packetB.insert(packetB.end(), packedSource + 16u, packedSource + 32u);

            gs.processGIFPacket(packetA.data(), static_cast<uint32_t>(packetA.size()));
            gs.processGIFPacket(packetB.data(), static_cast<uint32_t>(packetB.size()));

            gs.writeRegister(GS_REG_TRXDIR, 1ull);
            uint8_t out[32] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));

            t.Equals(outBytes, 32u, "split T4 IMAGE upload should fill the full packed byte range");
            for (uint32_t i = 0; i < 32u; ++i)
            {
                t.Equals(out[i], packedSource[i], "split T4 IMAGE upload should preserve packed nibble order");
            }
        });

        tc.Run("GS CT32 upload aliases cleanly into later PSMT8 sampling", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexWidth = 128u;
            constexpr uint32_t kTexHeight = 64u;
            constexpr uint32_t kUploadWidth = 64u;
            constexpr uint32_t kUploadHeight = 32u;
            constexpr uint32_t kTexTbp = 0u;
            constexpr uint32_t kTexTbw = 2u;

            std::vector<uint8_t> source(kTexWidth * kTexHeight, 0u);
            for (uint32_t i = 0; i < source.size(); ++i)
            {
                source[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
            }

            std::vector<uint16_t> rawToUpload(8192u, 0xFFFFu);
            for (uint32_t y = 0; y < kUploadHeight; ++y)
            {
                for (uint32_t x = 0; x < kUploadWidth; ++x)
                {
                    const uint32_t rawBase = referenceAddrPSMCT32(kTexTbp, 1u, x, y);
                    const uint32_t uploadBase = ((y * kUploadWidth) + x) * 4u;
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        rawToUpload[rawBase + c] = static_cast<uint16_t>(uploadBase + c);
                    }
                }
            }

            bool inverseComplete = true;
            for (uint16_t byteOff : rawToUpload)
            {
                if (byteOff == 0xFFFFu)
                {
                    inverseComplete = false;
                    break;
                }
            }
            t.IsTrue(inverseComplete,
                     "reference CT32 raw-to-upload map should cover every byte in a 64x32 CT32 page");

            std::vector<uint8_t> upload(kUploadWidth * kUploadHeight * 4u, 0u);
            for (uint32_t y = 0; y < kTexHeight; ++y)
            {
                for (uint32_t x = 0; x < kTexWidth; ++x)
                {
                    const uint32_t texelIndex = y * kTexWidth + x;
                    const uint32_t rawOff = referenceAddrPSMT8(kTexTbp, kTexTbw, x, y);
                    const uint32_t uploadOff = rawToUpload[rawOff];
                    upload[uploadOff] = source[texelIndex];
                }
            }

            const uint64_t bitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(1u) << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24) |
                (static_cast<uint64_t>(kTexTbp) << 32) |
                (static_cast<uint64_t>(1u) << 48) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 56);
            gs.writeRegister(GS_REG_BITBLTBUF, bitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, (static_cast<uint64_t>(kUploadWidth) << 0) |
                                            (static_cast<uint64_t>(kUploadHeight) << 32));
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(static_cast<uint16_t>(upload.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), upload.begin(), upload.end());
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            bool aliasOk = true;
            uint32_t badX = 0u;
            uint32_t badY = 0u;
            uint32_t got = 0u;
            uint32_t expected = 0u;
            for (uint32_t y = 0; y < kTexHeight && aliasOk; ++y)
            {
                for (uint32_t x = 0; x < kTexWidth; ++x)
                {
                    const uint32_t texelOff = GSPSMT8::addrPSMT8(kTexTbp, kTexTbw, x, y);
                    got = vram[texelOff];
                    expected = source[y * kTexWidth + x];
                    if (got != expected)
                    {
                        aliasOk = false;
                        badX = x;
                        badY = y;
                        break;
                    }
                }
            }

            if (!aliasOk)
            {
                t.Fail("CT32 image upload should preserve Veronica's later PSMT8 sampling layout "
                       "(first mismatch at x=" + std::to_string(badX) +
                       ", y=" + std::to_string(badY) +
                       ", got " + std::to_string(got) +
                       ", expected " + std::to_string(expected) + ")");
            }
        });

        tc.Run("GS PSMT4 local-local copy respects swizzled page layout", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kSrcBp = 64u;
            constexpr uint32_t kDstBp = 96u;
            constexpr uint64_t kUploadBitblt =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(kSrcBp) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kCopyBitblt =
                (static_cast<uint64_t>(kSrcBp) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(kDstBp) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kCopyPos =
                (static_cast<uint64_t>(0u) << 0) |
                (static_cast<uint64_t>(0u) << 16) |
                (static_cast<uint64_t>(32u) << 32) |
                (static_cast<uint64_t>(16u) << 48);
            constexpr uint64_t kReadBitblt =
                (static_cast<uint64_t>(kDstBp) << 0) |
                (static_cast<uint64_t>(2u) << 16) |
                (static_cast<uint64_t>(GS_PSM_T4) << 24) |
                (static_cast<uint64_t>(0u) << 32) |
                (static_cast<uint64_t>(2u) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4) << 56);
            constexpr uint64_t kReadPos =
                (static_cast<uint64_t>(32u) << 0) |
                (static_cast<uint64_t>(16u) << 16);
            constexpr uint64_t kRect = (8ull << 0) | (4ull << 32);
            const uint8_t packedSource[16] = {
                0x10u, 0x32u, 0x54u, 0x76u,
                0x98u, 0xBAu, 0xDCu, 0xFEu,
                0x01u, 0x23u, 0x45u, 0x67u,
                0x89u, 0xABu, 0xCDu, 0xEFu
            };

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(1u, GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            packet.insert(packet.end(), packedSource, packedSource + sizeof(packedSource));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_BITBLTBUF, kCopyBitblt);
            gs.writeRegister(GS_REG_TRXPOS, kCopyPos);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 2ull);

            gs.writeRegister(GS_REG_BITBLTBUF, kReadBitblt);
            gs.writeRegister(GS_REG_TRXPOS, kReadPos);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 1ull);

            uint8_t out[16] = {};
            const uint32_t outBytes = gs.consumeLocalToHostBytes(out, sizeof(out));
            t.Equals(outBytes, 16u, "PSMT4 local-local copy should preserve the full packed byte count");
            for (size_t i = 0; i < sizeof(packedSource); ++i)
            {
                t.Equals(out[i], packedSource[i], "PSMT4 local-local copy should preserve packed nibble order");
            }
        });

        tc.Run("GS T4 CSM1 CLUT cache survives source VRAM reuse", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint32_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (2ull << 61); // CLD=2: load and remember CBP0
            constexpr uint64_t kTex0LoadIfCbp0Changed =
                (kTex0 & ~(7ull << 61)) | (4ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST
            constexpr uint32_t kExpectedColor = 0x800000FFu; // RGBA = (255,0,0,128)
            constexpr uint32_t kWrongColor = 0x8000FF00u;    // RGBA = (0,255,0,128)

            const uint32_t texNibbleAddr = GSPSMT4::addrPSMT4(kTexTbp, 1u, 0u, 0u);
            const uint32_t texByteOff = texNibbleAddr >> 1;
            vram[texByteOff] = static_cast<uint8_t>((vram[texByteOff] & 0xF0u) | 0x08u);

            // CSM1 stores logical entry 8 at row 1, column 0 after the CLUT swizzle.
            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 8u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 0u, 1u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);

            // TEX0 loads the palette into the GS CLUT temporary buffer. The
            // source VRAM can subsequently be reused without changing the
            // palette seen by this draw.
            std::memcpy(vram.data() + expectedClutOff, &kWrongColor, sizeof(kWrongColor));
            gs.writeRegister(GS_REG_TEX0_1, kTex0LoadIfCbp0Changed);

            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T4 CSM1 lookup should keep the cached palette after its source VRAM is reused");
        });

        tc.Run("GS texture page buffer hides local-memory writes until TEXFLUSH", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTextureTbp = 32u; // Physical GS page 1.
            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor = 2ull << 16;
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTextureTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) | // TME
                (1ull << 8);  // FST
            constexpr uint32_t kInitialColor = 0x80112233u;
            constexpr uint32_t kUpdatedColor = 0x80445566u;

            gs.WriteVram(GS_PSM_CT32, kTextureTbp, 1u, 0u, 0u, kInitialColor);
            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);

            const auto drawPixel = [&gs](uint32_t x)
            {
                const uint64_t xy0 = static_cast<uint64_t>(x * 16u);
                const uint64_t xy1 = static_cast<uint64_t>((x + 1u) * 16u) |
                                     (static_cast<uint64_t>(16u) << 16u);
                gs.writeRegister(GS_REG_UV, 0ull);
                gs.writeRegister(GS_REG_XYZ2, xy0);
                gs.writeRegister(GS_REG_UV, 0ull);
                gs.writeRegister(GS_REG_XYZ2, xy1);
            };

            drawPixel(0u); // Fills the hardware texture page buffer.
            gs.WriteVram(GS_PSM_CT32, kTextureTbp, 1u, 0u, 0u, kUpdatedColor);
            drawPixel(1u);
            gs.writeRegister(GS_REG_TEXFLUSH, 0ull);
            drawPixel(2u);

            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 0u, 0u), kInitialColor,
                     "the first sample should read the original texture page");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 1u, 0u), kInitialColor,
                     "writes to local memory must remain hidden by the cached texture page");
            t.Equals(gs.ReadVram(GS_PSM_CT32, 0u, 1u, 2u, 0u), kUpdatedColor,
                     "TEXFLUSH must make the updated local-memory page visible to texture reads");
        });

        tc.Run("GS T8 CT32-uploaded CSM1 CLUT follows swizzled palette layout", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST
            constexpr uint64_t kClutBitblt =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24) |
                (static_cast<uint64_t>(kClutCbp) << 32) |
                (1ull << 48) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 56);
            constexpr uint64_t kClutRect =
                (16ull << 0) |
                (2ull << 32);
            constexpr uint32_t kExpectedColor = 0x80FFFFFFu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 8u;

            std::vector<uint32_t> clut(32u, 0u);
            clut[16] = kExpectedColor;

            gs.writeRegister(GS_REG_BITBLTBUF, kClutBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kClutRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet;
            appendU64(packet,
                      makeGifTag(static_cast<uint16_t>((clut.size() * sizeof(uint32_t)) / 16u),
                                 GIF_FMT_IMAGE,
                                 0u,
                                 true));
            appendU64(packet, 0ull);
            const size_t payloadOffset = packet.size();
            packet.resize(payloadOffset + clut.size() * sizeof(uint32_t));
            std::memcpy(packet.data() + payloadOffset, clut.data(), clut.size() * sizeof(uint32_t));
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T8 CSM1 CLUT sampling should read CT32-uploaded palette entries through GS swizzled addressing");
        });

        tc.Run("GS T8 CSM1 applies CSA and masks CSA bit 4 for CT32 CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (17ull << 56) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kExpectedColor = 0xFF204080u;
            constexpr uint32_t kWrongNoCsaColor = 0xFF00FF00u;
            constexpr uint32_t kWrongBit4Color = 0xFFFF0000u;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 0u;

            // CSA=17 is CSA=1 for a CT32 CLUT. Logical entry 16 is at
            // physical CSM1 entry 8 after address bits 3 and 4 are swapped.
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 0u, 0u, kWrongNoCsaColor);
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 8u, 0u, kExpectedColor);
            gs.WriteVram(GS_PSM_CT32, kClutCbp, 1u, 8u, 16u, kWrongBit4Color);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "T8 CSM1 should offset by CSA while CT32 ignores the fifth CSA bit");
        });

        tc.Run("GS T4 CSM1 preserves CSA bit 4 for CT16 CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT16) << 51) |
                (16ull << 56) |
                (1ull << 61);
            constexpr uint64_t kTexa = (0x80ull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint16_t kExpectedRed = 0x801Fu;
            constexpr uint16_t kWrongGreen = 0x83E0u;
            constexpr uint32_t kExpectedColor = 0x800000F8u;

            writePSMT4Texel(vram, kTexTbp, 1u, 0u, 0u, 1u);

            // CSA selects the destination in the temporary buffer, not a
            // different source coordinate. Seed the lower half first, then
            // replace the same source palette before loading CSA=16.
            gs.WriteVram(GS_PSM_CT16, kClutCbp, 1u, 1u, 0u, kWrongGreen);
            const uint64_t kTex0Lower = kTex0 & ~(0x1Full << 56);
            gs.writeRegister(GS_REG_TEX0_1, kTex0Lower);
            gs.WriteVram(GS_PSM_CT16, kClutCbp, 1u, 1u, 0u, kExpectedRed);
            gs.writeRegister(GS_REG_TEXFLUSH, 0ull);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEXA, kTexa);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "CT16 CSM1 should retain CSA[4] instead of aliasing the upper palette onto the lower one");
        });

        tc.Run("GS TEX0 dimensions saturate at 1024 pixels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (16ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (15ull << 26) |
                (15ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4);
            constexpr uint32_t kExpectedColor = 0xFF3366CCu;
            constexpr uint32_t kUnsaturatedColor = 0xFF00FF00u;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };
            auto packSt = [&](float s, float tValue) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tValue)) << 32u);
            };

            gs.WriteVram(GS_PSM_CT32, kTexTbp, 16u, 1u, 0u, kExpectedColor);
            gs.WriteVram(GS_PSM_CT32, kTexTbp, 16u, 32u, 0u, kUnsaturatedColor);
            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x3F80000080808080ull);
            gs.writeRegister(GS_REG_ST, packSt(1.0f / 1024.0f, 0.0f));
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_ST, packSt(1.0f / 1024.0f, 0.0f));
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t sampled = gs.ReadVram(GS_PSM_CT32, 0u, 1u, 0u, 0u);
            t.Equals(sampled, kExpectedColor,
                     "TW/TH values above 10 should address a 1024-pixel texture instead of growing beyond GS limits");
        });

        tc.Run("GS backend replacement preserves canonical local memory", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kColor = 0xA55A33CCu;
            gs.WriteVram(GS_PSM_CT32, 64u, 1u, 3u, 2u, kColor);
            gs.setRasterBackend(nullptr);

            t.Equals(gs.ReadVram(GS_PSM_CT32, 64u, 1u, 3u, 2u), kColor,
                     "switching raster backends must retain the logical 4 MiB GS local memory");
        });

        tc.Run("GS TEX2 updates CLUT state independently from TEX0", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kWrongClutCbp = 128u;
            constexpr uint32_t kExpectedClutCbp = 192u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kWrongClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kTex2 =
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (static_cast<uint64_t>(kExpectedClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kWrongColor = 0xFF00FF00u;
            constexpr uint32_t kExpectedColor = 0xFF0000FFu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 8u;

            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kWrongClutCbp, 1u, 8u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kExpectedClutCbp, 1u, 8u, 0u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEX2_1, kTex2);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "TEX2 should override the active CLUT base and format state without requiring a new TEX0 write");
        });

        tc.Run("GS TEXCLUT offsets T8 CLUT fetch coordinates", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbp = 128u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T8) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbp) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 55) |
                (1ull << 61);
            constexpr uint64_t kTexClut =
                (1ull << 0) |
                (3ull << 6) |
                (2ull << 12);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kWrongColor = 0xFF00FF00u;
            constexpr uint32_t kExpectedColor = 0xFF3366CCu;

            const uint32_t texOff = GSPSMT8::addrPSMT8(kTexTbp, 1u, 0u, 0u);
            vram[texOff] = 0u;

            const uint32_t wrongClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 0u, 0u);
            const uint32_t expectedClutOff = GSPSMCT32::addrPSMCT32(kClutCbp, 1u, 48u, 2u);
            std::memcpy(vram.data() + wrongClutOff, &kWrongColor, sizeof(kWrongColor));
            std::memcpy(vram.data() + expectedClutOff, &kExpectedColor, sizeof(kExpectedColor));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEXCLUT, kTexClut);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            uint32_t pixel = 0u;
            std::memcpy(&pixel, vram.data(), sizeof(pixel));
            t.Equals(pixel, kExpectedColor,
                     "TEXCLUT should offset the CLUT lookup coordinates instead of always starting from the CLUT base");
        });

        tc.Run("GS TEXA expands CT24 alpha and honors AEM for black texels", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (1ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT24) << 20) |
                (1ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kTexa =
                (0x55ull << 0) |
                (1ull << 15) |
                (0xAAull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kExpectedRed = 0x550000FFu;
            constexpr uint32_t kExpectedBlack = 0x00000000u;

            const uint32_t redOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            vram[redOff + 0u] = 0xFFu;
            vram[redOff + 1u] = 0x00u;
            vram[redOff + 2u] = 0x00u;
            vram[redOff + 3u] = 0x00u;

            const uint32_t blackOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 1u, 0u);
            vram[blackOff + 0u] = 0x00u;
            vram[blackOff + 1u] = 0x00u;
            vram[blackOff + 2u] = 0x00u;
            vram[blackOff + 3u] = 0x00u;

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_TEXA, kTexa);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);

            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            gs.writeRegister(GS_REG_UV, (16ull << 0));
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0));
            gs.writeRegister(GS_REG_UV, (16ull << 0));
            gs.writeRegister(GS_REG_XYZ2, (32ull << 0) | (16ull << 16));

            const uint32_t redPixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            const uint32_t blackPixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 0u);
            t.Equals(redPixel, kExpectedRed,
                     "TEXA should supply TA0 as the alpha for non-alpha CT24 texels");
            t.Equals(blackPixel, kExpectedBlack,
                     "TEXA AEM should force zero alpha when a CT24 texel is RGB=0");
        });

        tc.Run("GS TCC=0 MODULATE uses texture RGB and keeps vertex alpha", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (0ull << 34) |
                (0ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x78u << 24);
            constexpr uint32_t kExpectedPixel =
                0x12u |
                (0x34u << 8) |
                (0x56u << 16) |
                (0x44u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x44808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "TCC=0 MODULATE should still use texture RGB while sourcing alpha from the shaded vertex");
        });

        tc.Run("GS HIGHLIGHT adds vertex alpha into RGB and texture alpha into A", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (2ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x20u |
                (0x40u << 8) |
                (0x60u << 16) |
                (0x10u << 24);
            constexpr uint32_t kExpectedPixel =
                0x40u |
                (0x60u << 8) |
                (0x80u << 16) |
                (0x30u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x20808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "HIGHLIGHT should add the shaded vertex alpha into RGB and accumulate texture plus vertex alpha");
        });

        tc.Run("GS HIGHLIGHT2 keeps texture alpha while adding vertex alpha into RGB", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (0ull << 16) |
                (0ull << 32) |
                (0ull << 48);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (3ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |
                (1ull << 8);
            constexpr uint32_t kTexturePixel =
                0x20u |
                (0x40u << 8) |
                (0x60u << 16) |
                (0x10u << 24);
            constexpr uint32_t kExpectedPixel =
                0x40u |
                (0x60u << 8) |
                (0x80u << 16) |
                (0x10u << 24);

            const uint32_t texOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            std::memcpy(vram.data() + texOff, &kTexturePixel, sizeof(kTexturePixel));

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x20808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, (16ull << 0) | (16ull << 16));

            const uint32_t pixel = readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            t.Equals(pixel, kExpectedPixel,
                     "HIGHLIGHT2 should add the shaded vertex alpha into RGB while preserving the texture alpha");
        });

        tc.Run("GS TEX1 linear filter blends T4 STQ triangle samples", [](TestCase &t)
        {
            auto renderSamplePixel = [](uint64_t tex1Reg) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint32_t kTexTbp = 64u;
                constexpr uint32_t kClutCbp = 128u;
                constexpr uint64_t kFrame =
                    (0ull << 0) |
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kScissor =
                    (0ull << 0) |
                    (4ull << 16) |
                    (0ull << 32) |
                    (4ull << 48);
                constexpr uint64_t kTex0 =
                    (static_cast<uint64_t>(kTexTbp) << 0) |
                    (1ull << 14) |
                    (static_cast<uint64_t>(GS_PSM_T4) << 20) |
                    (1ull << 26) |
                    (0ull << 30) |
                    (1ull << 34) |
                    (1ull << 35) |
                    (static_cast<uint64_t>(kClutCbp) << 37) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                    (1ull << 61);
                constexpr uint64_t kPrim =
                    static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                    (1ull << 4) |
                    (0ull << 8);
                constexpr uint64_t kRgbaq = 0x3F80000080808080ull;
                constexpr uint32_t kBlack = 0x80000000u;
                constexpr uint32_t kWhite = 0x80FFFFFFu;

                writePSMT4Texel(vram, kTexTbp, 1u, 0u, 0u, 0u);
                writePSMT4Texel(vram, kTexTbp, 1u, 1u, 0u, 1u);
                std::memcpy(vram.data() + kClutCbp * 256u + 0u * 4u, &kBlack, sizeof(kBlack));
                std::memcpy(vram.data() + kClutCbp * 256u + 1u * 4u, &kWhite, sizeof(kWhite));

                auto packFloat = [](float value) -> uint32_t
                {
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &value, sizeof(bits));
                    return bits;
                };

                auto packSt = [&](float s, float tVal) -> uint64_t
                {
                    return static_cast<uint64_t>(packFloat(s)) |
                           (static_cast<uint64_t>(packFloat(tVal)) << 32);
                };

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_ALPHA_1, 0ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_TEX1_1, tex1Reg);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);
                gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_ST, packSt(1.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, (64ull << 0) | (0ull << 16));
                gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
                gs.writeRegister(GS_REG_XYZ2, (0ull << 0) | (64ull << 16));

                return readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
            };

            constexpr uint64_t kTex1Linear =
                (1ull << 5) |
                (1ull << 6);

            const uint32_t nearestPixel = renderSamplePixel(0ull);
            const uint32_t linearPixel = renderSamplePixel(kTex1Linear);

            t.Equals(nearestPixel, 0x80000000u,
                     "point sampling should keep the sampled STQ triangle pixel on texel 0");

            const uint8_t linearR = static_cast<uint8_t>(linearPixel & 0xFFu);
            const uint8_t linearA = static_cast<uint8_t>((linearPixel >> 24) & 0xFFu);
            t.IsTrue(linearR > 0x10u && linearR < 0x70u,
                     "linear filtering should blend the STQ triangle sample between black and white T4 texels");
            t.Equals(linearA, static_cast<uint8_t>(0x80u),
                     "linear filtering should preserve the shared opaque alpha from the CLUT entries");
        });

        tc.Run("GS CLAMP modes transform texture coordinates before sampling", [](TestCase &t)
        {
            auto renderConstantUv = [](uint64_t clampReg,
                                       uint16_t fixedU,
                                       uint16_t fixedV) -> uint32_t
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                GS gs;
                gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

                constexpr uint32_t kTexTbp = 64u;
                constexpr uint32_t kTexel0 = 0x800000FFu;
                constexpr uint32_t kTexel1 = 0x8000FF00u;
                constexpr uint32_t kTexel2 = 0x80FF0000u;
                constexpr uint32_t kTexel3 = 0x80FFFFFFu;
                constexpr uint32_t kTexelV3 = 0x80FFFF00u;
                constexpr uint64_t kFrame =
                    (1ull << 16) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 24);
                constexpr uint64_t kZbuf = (1ull << 32);
                constexpr uint64_t kTex0 =
                    (static_cast<uint64_t>(kTexTbp) << 0) |
                    (1ull << 14) |
                    (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                    (2ull << 26) |
                    (2ull << 30) |
                    (1ull << 34) |
                    (1ull << 35);
                constexpr uint64_t kPrim =
                    static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                    (1ull << 4) |
                    (1ull << 8);
                constexpr uint64_t kRgbaq = 0x3F80000080808080ull;

                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 0u, 0u, kTexel0);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 1u, 0u, kTexel1);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 2u, 0u, kTexel2);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 3u, 0u, kTexel3);
                writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 0u, 3u, kTexelV3);

                gs.writeRegister(GS_REG_FRAME_1, kFrame);
                gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
                gs.writeRegister(GS_REG_SCISSOR_1, (3ull << 16) | (3ull << 48));
                gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
                gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
                gs.writeRegister(GS_REG_TEX0_1, kTex0);
                gs.writeRegister(GS_REG_CLAMP_1, clampReg);
                gs.writeRegister(GS_REG_PRIM, kPrim);
                gs.writeRegister(GS_REG_RGBAQ, kRgbaq);

                const uint64_t uv =
                    static_cast<uint64_t>(fixedU) |
                    (static_cast<uint64_t>(fixedV) << 16);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, 0ull);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, 32ull);
                gs.writeRegister(GS_REG_UV, uv);
                gs.writeRegister(GS_REG_XYZ2, (32ull << 16));

                return readReferencePSMCT32Pixel(vram, 0u, 1u, 0u, 0u);
            };

            constexpr uint64_t kClamp = 1ull;
            constexpr uint64_t kRegionClamp =
                2ull |
                (1ull << 4) |
                (2ull << 14);
            constexpr uint64_t kRegionRepeat =
                3ull |
                (1ull << 4) |
                (2ull << 14);

            t.Equals(renderConstantUv(0ull, 4u * 16u, 0u), 0x800000FFu,
                     "REPEAT should wrap texel 4 to texel 0 for a four-wide texture");
            t.Equals(renderConstantUv(0ull, 0u, 4u * 16u), 0x800000FFu,
                     "REPEAT should wrap texel row 4 to row 0 for a four-high texture");
            t.Equals(renderConstantUv(kClamp, 4u * 16u, 0u), 0x80FFFFFFu,
                     "CLAMP should hold texel 4 at the last texel");
            t.Equals(renderConstantUv(kRegionClamp, 3u * 16u, 0u), 0x80FF0000u,
                     "REGION_CLAMP should hold texel 3 at MAXU=2");
            t.Equals(renderConstantUv(kRegionRepeat, 4u * 16u, 0u), 0x80FF0000u,
                     "REGION_REPEAT should calculate (U & UMSK) | UFIX");
        });

        tc.Run("GS STQ triangle interpolation divides homogeneous coordinates after DDA", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint64_t kFrame =
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kTex0 =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 20) |
                (2ull << 26) |
                (1ull << 34) |
                (1ull << 35);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIANGLE) |
                (1ull << 4);
            constexpr uint32_t kAffineTexel = 0x800000FFu;
            constexpr uint32_t kHomogeneousTexel = 0x8000FF00u;

            auto packFloat = [](float value) -> uint32_t
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };
            auto packSt = [&](float s, float tVal) -> uint64_t
            {
                return static_cast<uint64_t>(packFloat(s)) |
                       (static_cast<uint64_t>(packFloat(tVal)) << 32);
            };
            auto packRgbaq = [&](float q) -> uint64_t
            {
                return 0x80808080ull |
                       (static_cast<uint64_t>(packFloat(q)) << 32);
            };

            writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 1u, 0u, kAffineTexel);
            writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, 2u, 0u, kHomogeneousTexel);

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, (4ull << 16) | (4ull << 48));
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0);
            gs.writeRegister(GS_REG_CLAMP_1, 1ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);

            gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(1.0f));
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_ST, packSt(2.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(2.0f));
            gs.writeRegister(GS_REG_XYZ2, 64ull);
            gs.writeRegister(GS_REG_ST, packSt(0.0f, 0.0f));
            gs.writeRegister(GS_REG_RGBAQ, packRgbaq(1.0f));
            gs.writeRegister(GS_REG_XYZ2, (64ull << 16));

            const uint32_t pixel =
                readReferencePSMCT32Pixel(vram, 0u, 1u, 1u, 1u);
            t.Equals(pixel, kHomogeneousTexel,
                     "the DDA should interpolate S=0.75 and Q=1.375, selecting texel 2 after S/Q");
        });

        tc.Run("GS alpha-test AFAIL independently masks framebuffer and depth", [](TestCase &t)
        {
            constexpr uint32_t kInitialFramebuffer = 0xAB030201u;
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTestBase =
                1ull |                  // ATE
                (5ull << 1) |           // ATST = GEQUAL
                (0x80ull << 4) |       // AREF
                (1ull << 16) |         // ZTE
                (1ull << 17);          // ZTST = ALWAYS

            const GsPixelTestResult keep =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (0ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(keep.framebuffer, kInitialFramebuffer,
                     "AFAIL=KEEP should preserve the framebuffer");
            t.Equals(keep.depth, kInitialDepth,
                     "AFAIL=KEEP should preserve depth");

            const GsPixelTestResult framebufferOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (1ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(framebufferOnly.framebuffer, 0x00563412u,
                     "AFAIL=FB_ONLY should update RGBA");
            t.Equals(framebufferOnly.depth, kInitialDepth,
                     "AFAIL=FB_ONLY should preserve depth");

            const GsPixelTestResult depthOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (2ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(depthOnly.framebuffer, kInitialFramebuffer,
                     "AFAIL=ZB_ONLY should preserve the framebuffer");
            t.Equals(depthOnly.depth, 0x22222222u,
                     "AFAIL=ZB_ONLY should update depth");

            const GsPixelTestResult rgbOnly =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (3ull << 12), false,
                                    kInitialFramebuffer, kInitialDepth, 0x00u);
            t.Equals(rgbOnly.framebuffer, 0xAB563412u,
                     "AFAIL=RGB_ONLY should preserve destination alpha on CT32");
            t.Equals(rgbOnly.depth, kInitialDepth,
                     "AFAIL=RGB_ONLY should preserve depth");
        });

        tc.Run("GS RGB_ONLY falls back to FB_ONLY outside CT32", [](TestCase &t)
        {
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTest =
                1ull |
                (5ull << 1) |
                (0x80ull << 4) |
                (3ull << 12) |
                (1ull << 16) |
                (1ull << 17);

            const GsPixelTestResult ct24 =
                drawGsPixelForTests(GS_PSM_CT24, kTest, false,
                                    0x00030201u, kInitialDepth, 0x00u);
            t.Equals(ct24.framebuffer, 0x00563412u,
                     "RGB_ONLY should write the full CT24 framebuffer pixel");
            t.Equals(ct24.depth, kInitialDepth,
                     "RGB_ONLY-as-FB_ONLY should preserve CT24 depth");

            const GsPixelTestResult ct16 =
                drawGsPixelForTests(GS_PSM_CT16, kTest, false,
                                    0x8001u, kInitialDepth, 0x00u);
            t.Equals(ct16.framebuffer, 0x28C2u,
                     "RGB_ONLY should write RGB and alpha for CT16");
            t.Equals(ct16.depth, kInitialDepth,
                     "RGB_ONLY-as-FB_ONLY should preserve CT16 depth");
        });

        tc.Run("GS ZMSK suppresses depth without suppressing framebuffer writes", [](TestCase &t)
        {
            constexpr uint64_t kTest =
                1ull |
                (5ull << 1) |
                (0x80ull << 4) |
                (1ull << 16) |
                (1ull << 17);
            const GsPixelTestResult result =
                drawGsPixelForTests(GS_PSM_CT32, kTest, true,
                                    0xAB030201u, 0x11111111u, 0x80u);

            t.Equals(result.framebuffer, 0x80563412u,
                     "a passing alpha test should write the framebuffer");
            t.Equals(result.depth, 0x11111111u,
                     "ZMSK should preserve depth");
        });

        tc.Run("GS DATE and DATM inspect the framebuffer-format alpha bit", [](TestCase &t)
        {
            constexpr uint32_t kInitialDepth = 0x11111111u;
            constexpr uint64_t kTestBase =
                (1ull << 14) |          // DATE
                (1ull << 16) |          // ZTE
                (1ull << 17);           // ZTST = ALWAYS

            const GsPixelTestResult ct32ZeroPass =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase, false,
                                    0x00030201u, kInitialDepth, 0x80u);
            t.Equals(ct32ZeroPass.framebuffer, 0x80563412u,
                     "DATM=0 should accept a clear CT32 alpha bit");
            t.Equals(ct32ZeroPass.depth, 0x22222222u,
                     "a passing CT32 DATE should allow depth");

            const GsPixelTestResult ct32OneFail =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase, false,
                                    0x80030201u, kInitialDepth, 0x80u);
            t.Equals(ct32OneFail.framebuffer, 0x80030201u,
                     "DATM=0 should reject a set CT32 alpha bit");
            t.Equals(ct32OneFail.depth, kInitialDepth,
                     "a failing CT32 DATE should reject depth");

            const GsPixelTestResult ct32OnePass =
                drawGsPixelForTests(GS_PSM_CT32, kTestBase | (1ull << 15), false,
                                    0x80030201u, kInitialDepth, 0x80u);
            t.Equals(ct32OnePass.framebuffer, 0x80563412u,
                     "DATM=1 should accept a set CT32 alpha bit");

            const GsPixelTestResult ct16ZeroPass =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase, false,
                                    0x0001u, kInitialDepth, 0x80u);
            t.Equals(ct16ZeroPass.framebuffer, 0xA8C2u,
                     "DATM=0 should accept a clear CT16 alpha bit");

            const GsPixelTestResult ct16OneFail =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase, false,
                                    0x8001u, kInitialDepth, 0x80u);
            t.Equals(ct16OneFail.framebuffer, 0x8001u,
                     "DATM=0 should reject a set CT16 alpha bit");
            t.Equals(ct16OneFail.depth, kInitialDepth,
                     "a failing CT16 DATE should reject depth");

            const GsPixelTestResult ct16OnePass =
                drawGsPixelForTests(GS_PSM_CT16, kTestBase | (1ull << 15), false,
                                    0x8001u, kInitialDepth, 0x80u);
            t.Equals(ct16OnePass.framebuffer, 0xA8C2u,
                     "DATM=1 should accept a set CT16 alpha bit");

            const GsPixelTestResult ct24DatmZero =
                drawGsPixelForTests(GS_PSM_CT24, kTestBase, false,
                                    0x00030201u, kInitialDepth, 0x80u);
            const GsPixelTestResult ct24DatmOne =
                drawGsPixelForTests(GS_PSM_CT24, kTestBase | (1ull << 15), false,
                                    0x00030201u, kInitialDepth, 0x80u);
            t.Equals(ct24DatmZero.framebuffer, 0x00563412u,
                     "CT24 DATE should pass for DATM=0");
            t.Equals(ct24DatmOne.framebuffer, 0x00563412u,
                     "CT24 DATE should pass for DATM=1");
            t.Equals(ct24DatmOne.depth, 0x22222222u,
                     "CT24 DATE should not block depth");
        });

        tc.Run("GS triangle fan subpixel quad fills rows without interior holes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint64_t kFrame =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kScissor =
                (0ull << 0) |
                (31ull << 16) |
                (0ull << 32) |
                (31ull << 48);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_TRIFAN);
            constexpr uint64_t kRgbaq =
                0xFFull |
                (0xFFull << 8) |
                (0xFFull << 16) |
                (0x80ull << 24) |
                (0x3F800000ull << 32); // q = 1.0f
            auto makeXyzf = [](uint16_t x, uint16_t y) -> uint64_t
            {
                return static_cast<uint64_t>(x) |
                       (static_cast<uint64_t>(y) << 16);
            };

            gs.writeRegister(GS_REG_FRAME_1, kFrame);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, kScissor);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, kRgbaq);
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(102u, 102u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(420u, 102u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(420u, 420u));
            gs.writeRegister(GS_REG_XYZF2, makeXyzf(102u, 420u));

            bool sawFilledRow = false;
            for (uint32_t y = 6u; y <= 26u; ++y)
            {
                int first = -1;
                int last = -1;
                for (uint32_t x = 6u; x <= 26u; ++x)
                {
                    const size_t offset = (static_cast<size_t>(y) * 64u + static_cast<size_t>(x)) * 4u;
                    uint32_t pixel = 0u;
                    std::memcpy(&pixel, vram.data() + offset, sizeof(pixel));
                    if ((pixel & 0x00FFFFFFu) != 0u)
                    {
                        if (first < 0)
                        {
                            first = static_cast<int>(x);
                        }
                        last = static_cast<int>(x);
                    }
                }

                if (first < 0 || last < 0)
                {
                    continue;
                }

                sawFilledRow = true;
                for (int x = first; x <= last; ++x)
                {
                    const size_t offset = (static_cast<size_t>(y) * 64u + static_cast<size_t>(x)) * 4u;
                    uint32_t pixel = 0u;
                    std::memcpy(&pixel, vram.data() + offset, sizeof(pixel));
                    if ((pixel & 0x00FFFFFFu) == 0u)
                    {
                        t.Fail("triangle fan quad should not leave interior holes within a covered row");
                        break;
                    }
                }
            }

            t.IsTrue(sawFilledRow,
                     "triangle fan quad should light at least one framebuffer row");
        });

        tc.Run("sceGsExecLoadImage and sceGsExecStoreImage roundtrip and free guest packets", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            uint8_t *const rdram = runtime.memory().getRDRAM();
            constexpr uint32_t kImageAddr = 0x4000u;
            constexpr uint32_t kSrcAddr = 0x5000u;
            constexpr uint32_t kDstAddr = 0x6000u;

            const GsImageMem image{0u, 0u, 2u, 2u, 0u, 1u, 0u};
            const uint8_t pixels[16] = {
                0x10u, 0x20u, 0x30u, 0x40u,
                0x50u, 0x60u, 0x70u, 0x80u,
                0x90u, 0xA0u, 0xB0u, 0xC0u,
                0xD0u, 0xE0u, 0xF0u, 0xFFu,
            };

            writeGsImageTest(rdram, kImageAddr, image);
            std::memcpy(rdram + kSrcAddr, pixels, sizeof(pixels));

            R5900Context loadCtx{};
            setRegU32(loadCtx, 4, kImageAddr);
            setRegU32(loadCtx, 5, kSrcAddr);
            ps2_stubs::sceGsExecLoadImage(rdram, &loadCtx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(loadCtx, 2)), 0,
                     "sceGsExecLoadImage should succeed for a simple CT32 upload");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsExecLoadImage should leave the guest heap untouched");

            // sceGsExecLoadImage submits GIF setup directly from host memory (avoiding EE heap pressure).
            // Verify the GS register state and uploaded VRAM contents directly.
            const GSDebugSnapshot loadSnap = runtime.gs().getDebugSnapshot();
            t.Equals(loadSnap.bitbltbuf.dbp, 0u, "sceGsExecLoadImage should target VRAM DBP=0");
            t.Equals(static_cast<uint32_t>(loadSnap.bitbltbuf.dbw), 1u, "sceGsExecLoadImage should set DBW=1");
            t.Equals(static_cast<uint32_t>(loadSnap.bitbltbuf.dpsm), static_cast<uint32_t>(GS_PSM_CT32),
                     "sceGsExecLoadImage should set DPSM=GS_PSM_CT32");
            t.Equals(static_cast<uint32_t>(loadSnap.trxreg.rrw), 2u, "sceGsExecLoadImage should set TRXREG.RRW=2");
            t.Equals(static_cast<uint32_t>(loadSnap.trxreg.rrh), 2u, "sceGsExecLoadImage should set TRXREG.RRH=2");
            // Host->Local transfer completes all 4 pixels synchronously and resets TRXDIR to 3 (deactivated).
            t.Equals(loadSnap.trxdir, 3u, "sceGsExecLoadImage should complete Host->Local transfer and reset TRXDIR=3");
            t.Equals(loadSnap.transferCopiedPixels, 4u, "sceGsExecLoadImage should copy all 4 CT32 pixels");

            for (uint32_t y = 0u; y < 2u; ++y)
            {
                for (uint32_t x = 0u; x < 2u; ++x)
                {
                    uint32_t expectedPixel = 0u;
                    std::memcpy(&expectedPixel, pixels + (y * 2u + x) * 4u, sizeof(expectedPixel));
                    t.Equals(runtime.gs().ReadVram(GS_PSM_CT32, 0u, 1u, x, y), expectedPixel,
                             "sceGsExecLoadImage should commit uploaded CT32 pixels into GS VRAM");
                }
            }

            R5900Context storeCtx{};
            setRegU32(storeCtx, 4, kImageAddr);
            setRegU32(storeCtx, 5, kDstAddr);
            ps2_stubs::sceGsExecStoreImage(rdram, &storeCtx, &runtime);
            t.Equals(static_cast<int32_t>(getRegU32Test(storeCtx, 2)), 0,
                     "sceGsExecStoreImage should succeed for a matching CT32 readback");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsExecStoreImage should leave the guest heap untouched");

            const GSDebugSnapshot storeSnap = runtime.gs().getDebugSnapshot();
            t.Equals(storeSnap.bitbltbuf.sbp, 0u, "sceGsExecStoreImage should read VRAM SBP=0");
            t.Equals(static_cast<uint32_t>(storeSnap.bitbltbuf.sbw), 1u, "sceGsExecStoreImage should set SBW=1");
            t.Equals(static_cast<uint32_t>(storeSnap.bitbltbuf.spsm), static_cast<uint32_t>(GS_PSM_CT32),
                     "sceGsExecStoreImage should set SPSM=GS_PSM_CT32");
            t.Equals(static_cast<uint32_t>(storeSnap.trxreg.rrw), 2u, "sceGsExecStoreImage should set TRXREG.RRW=2");
            t.Equals(static_cast<uint32_t>(storeSnap.trxreg.rrh), 2u, "sceGsExecStoreImage should set TRXREG.RRH=2");
            t.Equals(storeSnap.trxdir, 1u, "sceGsExecStoreImage should program TRXDIR=1 (Local->Host)");

            bool roundtripOk = true;
            size_t mismatchIndex = 0u;
            for (size_t i = 0; i < sizeof(pixels); ++i)
            {
                if (rdram[kDstAddr + i] != pixels[i])
                {
                    roundtripOk = false;
                    mismatchIndex = i;
                    break;
                }
            }
            if (!roundtripOk)
            {
                t.Fail("sceGsExecLoadImage/sceGsExecStoreImage should roundtrip CT32 pixel data "
                       "(first mismatch at byte " + std::to_string(mismatchIndex) +
                       ", got " + std::to_string(rdram[kDstAddr + mismatchIndex]) +
                       ", expected " + std::to_string(pixels[mismatchIndex]) + ")");
            }
        });

        tc.Run("sceGifPkRefLoadImage seeds A+D GIFtag nloop once (no double-count)", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            PS2Runtime runtime;
            R5900Context ctx{};

            constexpr uint32_t stateAddr = 0x1000u;
            constexpr uint32_t baseAddr = 0x2000u;
            constexpr uint32_t spAddr = 0x8000u;

            setRegU32(ctx, 4, stateAddr);
            setRegU32(ctx, 5, baseAddr);
            ps2_stubs::sceGifPkInit(rdram.data(), &ctx, &runtime);

            setRegU32(ctx, 29, spAddr);
            const uint32_t width = 16u;
            const uint32_t height = 1u;
            std::memcpy(rdram.data() + spAddr, &width, sizeof(width));
            std::memcpy(rdram.data() + spAddr + 8u, &height, sizeof(height));

            const uint32_t dbp = 0x3fc0u;
            const uint32_t dpsm = 0u;
            const uint32_t dbw = 1u;
            const uint32_t dataAddr = 0u;
            const uint32_t dsax = 0u;
            const uint32_t dsay = 0u;

            setRegU32(ctx, 4, stateAddr);
            setRegU32(ctx, 5, dbp);
            setRegU32(ctx, 6, dpsm);
            setRegU32(ctx, 7, dbw);
            setRegU32(ctx, 8, dataAddr);
            setRegU32(ctx, 9, 0u); // qwcRemaining: setup only, no image body
            setRegU32(ctx, 10, dsax);
            setRegU32(ctx, 11, dsay);
            ps2_stubs::sceGifPkRefLoadImage(rdram.data(), &ctx, &runtime);

            uint64_t tagLo = 0u;
            uint64_t tagHi = 0u;
            std::memcpy(&tagLo, rdram.data() + baseAddr + 16u, sizeof(tagLo));
            std::memcpy(&tagHi, rdram.data() + baseAddr + 24u, sizeof(tagHi));
            t.Equals(tagLo, static_cast<uint64_t>(0x1000000000000004ULL),
                      "header GIFtag lo must be nloop=4 nreg=1 A+D eop=0 (double-count would give ...0008)");
            t.Equals(tagHi, static_cast<uint64_t>(0xEULL),
                      "header GIFtag hi must be A+D register descriptor 0xE");

            uint64_t reg1Desc = 0u;
            uint64_t reg2Desc = 0u;
            uint64_t reg3Desc = 0u;
            uint64_t reg4Desc = 0u;
            std::memcpy(&reg1Desc, rdram.data() + baseAddr + 32u + 0u * 16u + 8u, sizeof(reg1Desc));
            std::memcpy(&reg2Desc, rdram.data() + baseAddr + 32u + 1u * 16u + 8u, sizeof(reg2Desc));
            std::memcpy(&reg3Desc, rdram.data() + baseAddr + 32u + 2u * 16u + 8u, sizeof(reg3Desc));
            std::memcpy(&reg4Desc, rdram.data() + baseAddr + 32u + 3u * 16u + 8u, sizeof(reg4Desc));
            t.Equals(reg1Desc, static_cast<uint64_t>(0x50ULL), "first register qword should be BITBLTBUF (0x50)");
            t.Equals(reg2Desc, static_cast<uint64_t>(0x51ULL), "second register qword should be TRXPOS (0x51)");
            t.Equals(reg3Desc, static_cast<uint64_t>(0x52ULL), "third register qword should be TRXREG (0x52)");
            t.Equals(reg4Desc, static_cast<uint64_t>(0x53ULL), "fourth register qword should be TRXDIR (0x53)");

            uint64_t reg1Payload = 0u;
            uint64_t reg2Payload = 0u;
            uint64_t reg3Payload = 0u;
            uint64_t reg4Payload = 0u;
            std::memcpy(&reg1Payload, rdram.data() + baseAddr + 32u + 0u * 16u + 0u, sizeof(reg1Payload));
            std::memcpy(&reg2Payload, rdram.data() + baseAddr + 32u + 1u * 16u + 0u, sizeof(reg2Payload));
            std::memcpy(&reg3Payload, rdram.data() + baseAddr + 32u + 2u * 16u + 0u, sizeof(reg3Payload));
            std::memcpy(&reg4Payload, rdram.data() + baseAddr + 32u + 3u * 16u + 0u, sizeof(reg4Payload));
            // BITBLTBUF: dbp=0x3fc0 (bits 32-45), dbw=1 (bits 48-53), dpsm=0 (bits 56-61).
            t.Equals(reg1Payload, static_cast<uint64_t>(0x00013FC000000000ULL),
                      "BITBLTBUF payload must encode dbp=0x3fc0, dbw=1, dpsm=0");
            // TRXPOS: dsax=0, dsay=0.
            t.Equals(reg2Payload, static_cast<uint64_t>(0x0ULL),
                      "TRXPOS payload must encode dsax=0, dsay=0");
            // TRXREG: width=16 (bits 0-31), height=1 (bits 32-63).
            t.Equals(reg3Payload, static_cast<uint64_t>(0x0000000100000010ULL),
                      "TRXREG payload must encode width=16, height=1");
            // TRXDIR: host-to-local transfer, dir=0.
            t.Equals(reg4Payload, static_cast<uint64_t>(0x0ULL),
                      "TRXDIR payload must encode dir=0 (host-to-local)");
        });

        tc.Run("sceGsResetGraph frees its temporary GIF packet", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");

            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            R5900Context ctx{};
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 1u);
            setRegU32(ctx, 6, 2u);
            setRegU32(ctx, 7, 1u);
            ps2_stubs::sceGsResetGraph(rdram.data(), &ctx, &runtime);

            t.Equals(static_cast<int32_t>(getRegU32Test(ctx, 2)), 0,
                     "sceGsResetGraph should succeed in reset mode");
            expectGuestHeapReusable(t, runtime,
                                    "sceGsResetGraph should free its temporary GIF packet");
        });

        tc.Run("sceGsSyncV resumes through the scheduler with deterministic field parity", [](TestCase &t)
        {
            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);

            R5900Context resetCtx{};
            setRegU32(resetCtx, 4, 0u);
            setRegU32(resetCtx, 5, 1u);
            setRegU32(resetCtx, 6, 2u);
            setRegU32(resetCtx, 7, 1u);
            ps2_stubs::sceGsResetGraph(rdram.data(), &resetCtx, &runtime);
            runtime.registerFunction(kGsSyncWait0Pc, testGsSyncWait0);
            runtime.registerFunction(kGsSyncResume0Pc, testGsSyncResume0);
            runtime.registerFunction(kGsSyncWait1Pc, testGsSyncWait1);
            runtime.registerFunction(kGsSyncResume1Pc, testGsSyncResume1);
            g_gsSyncFirstField.store(-1, std::memory_order_release);
            g_gsSyncSecondField.store(-1, std::memory_order_release);

            R5900Context mainContext{};
            mainContext.pc = kGsSyncWait0Pc;
            runtime.eeScheduler().reset(rdram.data(), mainContext);
            runtime.eeScheduler().run();

            t.Equals(g_gsSyncFirstField.load(std::memory_order_acquire), 0,
                     "first interlaced VBlank should report even field");
            t.Equals(g_gsSyncSecondField.load(std::memory_order_acquire), 1,
                     "second interlaced VBlank should report odd field");
        });

        tc.Run("sceGsSyncVCallback runs as a scheduler invocation on its callback stack", [](TestCase &t)
        {
            g_gsSyncCallbackHits.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackLastTick.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackSp.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackGp.store(0u, std::memory_order_relaxed);
            g_gsSyncCallbackPrevious.store(0xFFFFFFFFu, std::memory_order_relaxed);

            PS2Runtime runtime;
            t.IsTrue(runtime.memory().initialize(), "runtime memory initialize should succeed");
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0u);
            runtime.configureGuestHeap(0x01F00000u, 0x01F00000u);
            runtime.registerFunction(kGsCallbackMainPc, testGsCallbackMain);
            runtime.registerFunction(kGsCallbackResumePc, testGsCallbackResume);
            runtime.registerFunction(kGsCallbackPc, testGsSyncVCallback);

            R5900Context mainContext{};
            mainContext.pc = kGsCallbackMainPc;
            runtime.eeScheduler().reset(rdram.data(), mainContext);
            runtime.eeScheduler().run();

            t.Equals(g_gsSyncCallbackPrevious.load(std::memory_order_acquire), 0u,
                     "first callback registration should return no previous callback");
            t.Equals(g_gsSyncCallbackHits.load(std::memory_order_acquire), 1u,
                     "the callback should execute once at the next VBlank boundary");
            t.IsTrue(g_gsSyncCallbackLastTick.load(std::memory_order_acquire) > 0u,
                     "VSync callback should receive a positive tick value");
            t.Equals(g_gsSyncCallbackGp.load(std::memory_order_acquire), kGsCallbackGp,
                     "callback invocation should preserve the registered GP");
            t.IsTrue(g_gsSyncCallbackSp.load(std::memory_order_acquire) >= 0x01F00000u,
                     "callback invocation should use the reserved async stack pool");
            t.IsTrue(g_gsSyncCallbackSp.load(std::memory_order_acquire) != kGsCallbackCallerSp,
                     "callback invocation must not reuse the caller stack");
        });

        tc.Run("GS T4HL/T4HH shared-plane upload preserves both index planes via RMW", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kDbp = 64u;
            constexpr uint32_t kDbw = 1u;
            constexpr uint32_t kRrw = 8u;
            constexpr uint32_t kRrh = 8u;
            constexpr uint64_t kRect = (static_cast<uint64_t>(kRrw) << 0) | (static_cast<uint64_t>(kRrh) << 32);

            // Two independent, differing index patterns for the T4HL and T4HH planes.
            auto indexA = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 3u + y * 5u + 1u) & 0xFu);
            };
            auto indexB = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 7u + y * 2u + 9u) & 0xFu);
            };

            auto buildPacked = [&](const auto &indexFn) -> std::vector<uint8_t>
            {
                std::vector<uint8_t> packed((kRrw * kRrh) / 2u, 0u);
                for (uint32_t y = 0; y < kRrh; ++y)
                {
                    for (uint32_t x = 0; x < kRrw; x += 2u)
                    {
                        const uint8_t lo = indexFn(x, y) & 0xFu;
                        const uint8_t hi = indexFn(x + 1u, y) & 0xFu;
                        packed[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                    }
                }
                return packed;
            };

            const std::vector<uint8_t> packedA = buildPacked(indexA);
            const std::vector<uint8_t> packedB = buildPacked(indexB);

            constexpr uint64_t kUploadHLBitblt =
                (static_cast<uint64_t>(kDbp) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);
            constexpr uint64_t kUploadHHBitblt =
                (static_cast<uint64_t>(kDbp) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HH) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadHLBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetA;
            appendU64(packetA, makeGifTag(static_cast<uint16_t>(packedA.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetA, 0ull);
            packetA.insert(packetA.end(), packedA.begin(), packedA.end());
            gs.processGIFPacket(packetA.data(), static_cast<uint32_t>(packetA.size()));

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadHHBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetB;
            appendU64(packetB, makeGifTag(static_cast<uint16_t>(packedB.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetB, 0ull);
            packetB.insert(packetB.end(), packedB.begin(), packedB.end());
            gs.processGIFPacket(packetB.data(), static_cast<uint32_t>(packetB.size()));

            bool planesMatch = true;
            bool memReadersMatch = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t expectedA = indexA(x, y);
                    const uint8_t expectedB = indexB(x, y);
                    const uint8_t gotA = static_cast<uint8_t>((word >> 24) & 0xFu);
                    const uint8_t gotB = static_cast<uint8_t>((word >> 28) & 0xFu);
                    if (gotA != expectedA || gotB != expectedB)
                        planesMatch = false;

                    const uint32_t memA = GSMem::ReadP4HL(vram.data(), kDbp, kDbw, x, y);
                    const uint32_t memB = GSMem::ReadP4HH(vram.data(), kDbp, kDbw, x, y);
                    if (memA != expectedA || memB != expectedB)
                        memReadersMatch = false;
                }
            }
            t.IsTrue(planesMatch,
                     "T4HL and T4HH uploads to the same shared CT32 word must not clobber each other's nibble");
            t.IsTrue(memReadersMatch,
                     "GSMem::ReadP4HL/ReadP4HH should agree with the raw shared-word nibble extraction");

            // --- T8H coverage: full-byte upload, round-trip via GSMem::ReadP8H, and the
            // --- clobber interaction when a later T4HL nibble upload lands on the same word.

            constexpr uint32_t kDbpT8H = 128u;
            constexpr uint32_t kDbwT8H = 1u;

            // Full 0..255 range so both nibbles of the uploaded byte vary independently.
            auto byteT8H = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 11u + y * 13u + 7u) & 0xFFu);
            };

            std::vector<uint8_t> packedT8H(kRrw * kRrh, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    packedT8H[y * kRrw + x] = byteT8H(x, y);
                }
            }

            constexpr uint64_t kUploadT8HBitblt =
                (static_cast<uint64_t>(kDbpT8H) << 32) |
                (static_cast<uint64_t>(kDbwT8H) << 48) |
                (static_cast<uint64_t>(GS_PSM_T8H) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadT8HBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetT8H;
            appendU64(packetT8H, makeGifTag(static_cast<uint16_t>(packedT8H.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetT8H, 0ull);
            packetT8H.insert(packetT8H.end(), packedT8H.begin(), packedT8H.end());
            gs.processGIFPacket(packetT8H.data(), static_cast<uint32_t>(packetT8H.size()));

            bool t8hByteMatches = true;
            bool t8hMemReaderMatches = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbpT8H, kDbwT8H, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t expected = byteT8H(x, y);
                    const uint8_t got = static_cast<uint8_t>((word >> 24) & 0xFFu);
                    if (got != expected)
                        t8hByteMatches = false;

                    const uint32_t memByte = GSMem::ReadP8H(vram.data(), kDbpT8H, kDbwT8H, x, y);
                    if (memByte != expected)
                        t8hMemReaderMatches = false;
                }
            }
            t.IsTrue(t8hByteMatches,
                     "T8H upload must land the full byte in bits 24-31 of the shared CT32 word");
            t.IsTrue(t8hMemReaderMatches,
                     "GSMem::ReadP8H should agree with the raw shared-word byte extraction after a T8H upload");

            // Clobber interaction: upload a T8H byte plane, then upload a T4HL nibble plane to
            // the same shared word. WriteP4HL's nibble RMW should overwrite bits 24-27 with the
            // new nibble while preserving bits 28-31 (the T8H byte's high nibble).
            constexpr uint32_t kDbpMix = 192u;
            constexpr uint32_t kDbwMix = 1u;

            auto byteMix = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 7u + y * 5u + 3u) & 0xFFu);
            };
            auto nibbleN = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 3u + y + 1u) & 0xFu);
            };

            std::vector<uint8_t> packedMixT8H(kRrw * kRrh, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    packedMixT8H[y * kRrw + x] = byteMix(x, y);
                }
            }

            constexpr uint64_t kUploadMixT8HBitblt =
                (static_cast<uint64_t>(kDbpMix) << 32) |
                (static_cast<uint64_t>(kDbwMix) << 48) |
                (static_cast<uint64_t>(GS_PSM_T8H) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadMixT8HBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetMixT8H;
            appendU64(packetMixT8H,
                      makeGifTag(static_cast<uint16_t>(packedMixT8H.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetMixT8H, 0ull);
            packetMixT8H.insert(packetMixT8H.end(), packedMixT8H.begin(), packedMixT8H.end());
            gs.processGIFPacket(packetMixT8H.data(), static_cast<uint32_t>(packetMixT8H.size()));

            std::vector<uint8_t> packedMixNibble((kRrw * kRrh) / 2u, 0u);
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; x += 2u)
                {
                    const uint8_t lo = nibbleN(x, y) & 0xFu;
                    const uint8_t hi = nibbleN(x + 1u, y) & 0xFu;
                    packedMixNibble[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                }
            }

            constexpr uint64_t kUploadMixHLBitblt =
                (static_cast<uint64_t>(kDbpMix) << 32) |
                (static_cast<uint64_t>(kDbwMix) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadMixHLBitblt);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packetMixNibble;
            appendU64(packetMixNibble,
                      makeGifTag(static_cast<uint16_t>(packedMixNibble.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packetMixNibble, 0ull);
            packetMixNibble.insert(packetMixNibble.end(), packedMixNibble.begin(), packedMixNibble.end());
            gs.processGIFPacket(packetMixNibble.data(), static_cast<uint32_t>(packetMixNibble.size()));

            bool mixClobberMatches = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbpMix, kDbwMix, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));

                    const uint8_t gotLow = static_cast<uint8_t>((word >> 24) & 0xFu);
                    const uint8_t gotHigh = static_cast<uint8_t>((word >> 28) & 0xFu);
                    const uint8_t expectedLow = nibbleN(x, y);
                    const uint8_t expectedHigh = static_cast<uint8_t>((byteMix(x, y) >> 4) & 0xFu);
                    if (gotLow != expectedLow || gotHigh != expectedHigh)
                        mixClobberMatches = false;
                }
            }
            t.IsTrue(mixClobberMatches,
                     "T4HL nibble upload over a T8H byte must overwrite bits 24-27 with the nibble and preserve "
                     "bits 28-31 from the T8H byte's high nibble");
        });

        tc.Run("GS T4HL/T4HH sampling reads only its own plane through independent CLUTs", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kTexTbp = 64u;
            constexpr uint32_t kClutCbpA = 128u;
            constexpr uint32_t kClutCbpB = 192u;
            constexpr uint8_t kIndexA = 4u; // T4HL plane index at the sampled texel (0..7 -> identity swizzle)
            constexpr uint8_t kIndexB = 0u; // T4HH plane index at the sampled texel; must differ from kIndexA

            // Shared CT32 word at texel (0,0): T4HL nibble occupies bits 24-27, T4HH bits 28-31.
            const uint32_t sharedWordOff = GSPSMCT32::addrPSMCT32(kTexTbp, 1u, 0u, 0u);
            const uint32_t sharedWord =
                (static_cast<uint32_t>(kIndexB) << 28) | (static_cast<uint32_t>(kIndexA) << 24);
            std::memcpy(vram.data() + sharedWordOff, &sharedWord, sizeof(sharedWord));

            constexpr uint32_t kExpectedColorA = 0x800000FFu; // RGBA = (255,0,0,128)
            constexpr uint32_t kExpectedColorB = 0x8000FF00u; // RGBA = (0,255,0,128)
            constexpr uint32_t kDistractorColor = 0x800000AAu;

            // Place each plane's expected color at its own CLUT's entry for the sampled index.
            const uint32_t clutAOff = GSPSMCT32::addrPSMCT32(kClutCbpA, 1u, kIndexA, 0u);
            const uint32_t clutBOff = GSPSMCT32::addrPSMCT32(kClutCbpB, 1u, kIndexB, 0u);
            std::memcpy(vram.data() + clutAOff, &kExpectedColorA, sizeof(kExpectedColorA));
            std::memcpy(vram.data() + clutBOff, &kExpectedColorB, sizeof(kExpectedColorB));

            // Seed distractor entries at the *other* plane's index in each CLUT so that a
            // cross-plane nibble read (a bug reading the wrong plane, or the wrong CLUT) would
            // resolve to a non-matching color instead of accidentally matching by coincidence.
            const uint32_t clutADistractorOff = GSPSMCT32::addrPSMCT32(kClutCbpA, 1u, kIndexB, 0u);
            const uint32_t clutBDistractorOff = GSPSMCT32::addrPSMCT32(kClutCbpB, 1u, kIndexA, 0u);
            std::memcpy(vram.data() + clutADistractorOff, &kDistractorColor, sizeof(kDistractorColor));
            std::memcpy(vram.data() + clutBDistractorOff, &kDistractorColor, sizeof(kDistractorColor));

            constexpr uint64_t kFrameReg =
                (0ull << 0) |
                (1ull << 16) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 24);
            constexpr uint64_t kZbuf = (1ull << 32);
            constexpr uint64_t kPrim =
                static_cast<uint64_t>(GS_PRIM_SPRITE) |
                (1ull << 4) |  // TME
                (1ull << 8);   // FST

            const uint64_t kTex0HL =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbpA) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);

            gs.writeRegister(GS_REG_FRAME_1, kFrameReg);
            gs.writeRegister(GS_REG_ZBUF_1, kZbuf);
            gs.writeRegister(GS_REG_SCISSOR_1, 0ull);
            gs.writeRegister(GS_REG_XYOFFSET_1, 0ull);
            gs.writeRegister(GS_REG_TEST_1, 0x30000ull);
            gs.writeRegister(GS_REG_ALPHA_1, 0ull);
            gs.writeRegister(GS_REG_TEX0_1, kTex0HL);
            gs.writeRegister(GS_REG_PRIM, kPrim);
            gs.writeRegister(GS_REG_RGBAQ, 0x80808080ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelHL = 0u;
            std::memcpy(&pixelHL, vram.data(), sizeof(pixelHL));
            t.Equals(pixelHL, kExpectedColorA,
                     "T4HL sampling should resolve through its own CLUT plane, unaffected by the co-resident T4HH nibble");

            const uint64_t kTex0HH =
                (static_cast<uint64_t>(kTexTbp) << 0) |
                (1ull << 14) |
                (static_cast<uint64_t>(GS_PSM_T4HH) << 20) |
                (0ull << 26) |
                (0ull << 30) |
                (1ull << 34) |
                (1ull << 35) |
                (static_cast<uint64_t>(kClutCbpB) << 37) |
                (static_cast<uint64_t>(GS_PSM_CT32) << 51) |
                (1ull << 61);

            gs.writeRegister(GS_REG_TEX0_1, kTex0HH);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);
            gs.writeRegister(GS_REG_UV, 0ull);
            gs.writeRegister(GS_REG_XYZ2, 0ull);

            uint32_t pixelHH = 0u;
            std::memcpy(&pixelHH, vram.data(), sizeof(pixelHH));
            t.Equals(pixelHH, kExpectedColorB,
                     "T4HH sampling should resolve through its own CLUT plane, unaffected by the co-resident T4HL nibble");
        });

        tc.Run("GS T4HL upload deactivates the transfer at total_pixels and discards excess bytes", [](TestCase &t)
        {
            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            GS gs;
            gs.init(vram.data(), static_cast<uint32_t>(vram.size()), nullptr);

            constexpr uint32_t kDbw = 1u;
            constexpr uint32_t kRrw = 8u;
            constexpr uint32_t kRrh = 8u;
            constexpr uint64_t kRect = (static_cast<uint64_t>(kRrw) << 0) | (static_cast<uint64_t>(kRrh) << 32);

            auto buildPacked = [&](const auto &indexFn) -> std::vector<uint8_t>
            {
                std::vector<uint8_t> packed((kRrw * kRrh) / 2u, 0u);
                for (uint32_t y = 0; y < kRrh; ++y)
                {
                    for (uint32_t x = 0; x < kRrw; x += 2u)
                    {
                        const uint8_t lo = indexFn(x, y) & 0xFu;
                        const uint8_t hi = indexFn(x + 1u, y) & 0xFu;
                        packed[(y * kRrw + x) / 2u] = static_cast<uint8_t>(lo | (hi << 4));
                    }
                }
                return packed;
            };

            // --- First transfer: an ~8x oversized IMAGE payload (256 bytes / 16 qwords) for a
            // rect that only needs 32 bytes (64 texels). The first 32 bytes carry a known
            // pattern; the remaining 224 bytes are a 0xFF sentinel that must be discarded.
            constexpr uint32_t kDbp1 = 0u;
            constexpr uint64_t kUploadBitblt1 =
                (static_cast<uint64_t>(kDbp1) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            auto indexPattern1 = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x + y * 3u + 2u) & 0xFu);
            };
            const std::vector<uint8_t> packed1 = buildPacked(indexPattern1);
            t.Equals(packed1.size(), static_cast<size_t>(32), "sanity: packed rect should be 32 bytes (64 texels)");

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt1);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            constexpr uint32_t kOversizedBytes = 256u; // 16 qwords, 8x the required 32 bytes
            std::vector<uint8_t> packet;
            appendU64(packet, makeGifTag(static_cast<uint16_t>(kOversizedBytes / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet, 0ull);
            const size_t payloadOffset = packet.size();
            packet.resize(payloadOffset + kOversizedBytes, 0xFFu);
            std::memcpy(packet.data() + payloadOffset, packed1.data(), packed1.size());
            gs.processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));

            const GSDebugSnapshot snap1 = gs.getDebugSnapshot();
            t.Equals(snap1.transferCopiedPixels, 64u, "T4HL transfer should stop after copying exactly rrw*rrh texels");
            t.Equals(snap1.trxdir, 3u, "T4HL transfer should deactivate (trxdir=3) once total_pixels is reached");

            bool pattern1Ok = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp1, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));
                    if (((word >> 24) & 0xFu) != indexPattern1(x, y))
                        pattern1Ok = false;
                }
            }
            t.IsTrue(pattern1Ok,
                     "the first 64 texels of the oversized T4HL transfer should match the known pattern; sentinel bytes must not leak in");

            // --- Second, correctly-sized transfer to a different DBP: proves the discarded
            // excess bytes from the first transfer were not mis-accounted into later state.
            constexpr uint32_t kDbp2 = 128u;
            constexpr uint64_t kUploadBitblt2 =
                (static_cast<uint64_t>(kDbp2) << 32) |
                (static_cast<uint64_t>(kDbw) << 48) |
                (static_cast<uint64_t>(GS_PSM_T4HL) << 56);

            auto indexPattern2 = [](uint32_t x, uint32_t y) -> uint8_t
            {
                return static_cast<uint8_t>((x * 5u + y + 3u) & 0xFu);
            };
            const std::vector<uint8_t> packed2 = buildPacked(indexPattern2);

            gs.writeRegister(GS_REG_BITBLTBUF, kUploadBitblt2);
            gs.writeRegister(GS_REG_TRXPOS, 0ull);
            gs.writeRegister(GS_REG_TRXREG, kRect);
            gs.writeRegister(GS_REG_TRXDIR, 0ull);

            std::vector<uint8_t> packet2;
            appendU64(packet2, makeGifTag(static_cast<uint16_t>(packed2.size() / 16u), GIF_FMT_IMAGE, 0u, true));
            appendU64(packet2, 0ull);
            packet2.insert(packet2.end(), packed2.begin(), packed2.end());
            gs.processGIFPacket(packet2.data(), static_cast<uint32_t>(packet2.size()));

            const GSDebugSnapshot snap2 = gs.getDebugSnapshot();
            t.Equals(snap2.transferCopiedPixels, 64u, "second, correctly-sized T4HL transfer should copy exactly rrw*rrh texels");
            t.Equals(snap2.trxdir, 3u, "second T4HL transfer should also deactivate cleanly");

            bool pattern2Ok = true;
            for (uint32_t y = 0; y < kRrh; ++y)
            {
                for (uint32_t x = 0; x < kRrw; ++x)
                {
                    const uint32_t off = GSPSMCT32::addrPSMCT32(kDbp2, kDbw, x, y);
                    uint32_t word = 0u;
                    std::memcpy(&word, vram.data() + off, sizeof(word));
                    if (((word >> 24) & 0xFu) != indexPattern2(x, y))
                        pattern2Ok = false;
                }
            }
            t.IsTrue(pattern2Ok,
                     "second T4HL transfer to a different DBP should be byte-correct, proving the discarded excess bytes from the first transfer did not leak into subsequent transfer state");
        });

        tc.Run("Vulkan GS shaders, reverse-Z depth, ATE discard, additive glow, and 2x framebuffer-as-texture", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly via volk without external Vulkan SDK");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));

            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (2ull << 17u);

            vk.ClearFramebuffer(ctx, 0x8028140Au);
            cpu.ClearFramebuffer(ctx, 0x8028140Au);
            PresentationFrame fClear = vk.Present(req);
            t.IsTrue(static_cast<bool>(fClear) && fClear.pixels[40] == 10u && fClear.pixels[41] == 20u && fClear.pixels[42] == 40u,
                     "ClearFramebuffer alone should produce exact clear color");

            GSPrimitiveBatch triFar{};
            triFar.vertexCount = 3u;
            triFar.state.context = ctx;
            triFar.state.prim = {GS_PRIM_TRIANGLE, false, false, false, false, false, true, false, false};
            triFar.vertices[0] = {40.0f, 40.0f, 100000.0, 0, 220, 0, 128};
            triFar.vertices[1] = {240.0f, 40.0f, 100000.0, 0, 220, 0, 128};
            triFar.vertices[2] = {40.0f, 240.0f, 100000.0, 0, 220, 0, 128};

            GSPrimitiveBatch triNear = triFar;
            triNear.vertices[0] = {80.0f, 40.0f, 500000.0, 230, 10, 10, 128};
            triNear.vertices[1] = {160.0f, 40.0f, 500000.0, 230, 10, 10, 128};
            triNear.vertices[2] = {80.0f, 160.0f, 500000.0, 230, 10, 10, 128};

            vk.Submit(triFar);
            vk.Submit(triNear);
            cpu.Submit(triFar);
            cpu.Submit(triNear);

            const uint32_t texPage = 200u;
            const uint32_t texBlock = texPage << 5u;
            GSTransferCommand cmd{};
            cmd.bitbltbuf = {0u, 1u, GS_PSM_CT32, texBlock, 1u, GS_PSM_CT32};
            cmd.trxpos = {0u, 0u, 0u, 0u, 0u};
            cmd.trxreg = {4u, 4u};
            cmd.direction = 0u;
            std::array<uint32_t, 16> texels{};
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x)
                    texels[static_cast<size_t>(y * 4 + x)] = (x < 2) ? 0x80F0C020u : 0x000000FFu;

            vk.BeginTransfer(cmd);
            vk.UploadImage(reinterpret_cast<const uint8_t *>(texels.data()), static_cast<uint32_t>(texels.size() * 4u));
            cpu.BeginTransfer(cmd);
            cpu.UploadImage(reinterpret_cast<const uint8_t *>(texels.data()), static_cast<uint32_t>(texels.size() * 4u));

            GSPrimitiveBatch spr{};
            spr.vertexCount = 2u;
            spr.state.context = ctx;
            spr.state.context.tex0 = {texBlock, 1u, GS_PSM_CT32, 2u, 2u, 1u, 0u, 0u, 0u, 0u, 0u, 0u};
            spr.state.textureWidth = 4u;
            spr.state.textureHeight = 4u;
            spr.state.context.clamp = 5ull;
            spr.state.context.test = 1ull | (6ull << 1u) | (0x40ull << 4u) | (1ull << 16u) | (2ull << 17u);
            spr.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            spr.vertices[0] = {300.0f, 100.0f, 600000.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            spr.vertices[1] = {364.0f, 164.0f, 600000.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 4u << 4u, 4u << 4u, 0u};
            vk.Submit(spr);
            cpu.Submit(spr);

            GSPrimitiveBatch glow{};
            glow.vertexCount = 2u;
            glow.state.context = ctx;
            glow.state.context.alpha = 0x48ull;
            glow.state.prim = {GS_PRIM_SPRITE, false, false, false, true, false, true, false, false};
            glow.vertices[0] = {400.0f, 100.0f, 700000.0, 120, 80, 40, 255};
            glow.vertices[1] = {440.0f, 140.0f, 700000.0, 120, 80, 40, 255};
            vk.Submit(glow);
            cpu.Submit(glow);

            PresentationFrame fVk = vk.Present(req);
            PresentationFrame fCpu = cpu.Present(req);
            t.IsTrue(static_cast<bool>(fVk) && fVk.width == 1280u && fVk.height == 896u,
                     "Vulkan 2x should present crisp 1280x896 frame");
            t.IsTrue(static_cast<bool>(fCpu) && fCpu.width == 640u && fCpu.height == 448u,
                     "CPU baseline should present 640x448 frame");

            auto sampleVk = [&](uint32_t lx, uint32_t ly) -> std::array<uint8_t, 3>
            {
                const size_t idx = (static_cast<size_t>(ly * 2u + 1u) * fVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                return {fVk.pixels[idx], fVk.pixels[idx + 1u], fVk.pixels[idx + 2u]};
            };

            const auto bg = sampleVk(10u, 10u);
            const auto farGreen = sampleVk(55u, 60u);
            const auto nearRed = sampleVk(100u, 60u);
            const auto texOpaque = sampleVk(310u, 120u);
            const auto texDiscard = sampleVk(350u, 120u);
            const auto glowPx = sampleVk(415u, 115u);
            t.IsTrue(bg[0] == 10u && bg[1] == 20u && bg[2] == 40u, "Background clear pixel should match");
            t.IsTrue(farGreen[1] >= 210u && farGreen[0] <= 10u, "Non-occluded far triangle pixel should be green");
            t.IsTrue(nearRed[0] >= 220u && nearRed[1] <= 15u, "Reverse-Z GEQUAL should let near red triangle occlude far green");
            t.IsTrue(texOpaque[0] <= 40u && texOpaque[1] >= 180u && texOpaque[2] >= 230u, "Textured left half should pass ATE");
            t.IsTrue(texDiscard[0] == 10u && texDiscard[1] == 20u && texDiscard[2] == 40u, "Transparent right half should discard via ATE");
            t.IsTrue(glowPx[0] >= 230u && glowPx[1] >= 165u, "Additive alpha=255 glow should exceed 1.0x modulation cleanly");

            GSPrimitiveBatch offscreen{};
            offscreen.vertexCount = 2u;
            offscreen.state.context = ctx;
            offscreen.state.context.frame = {128u, 10u, GS_PSM_CT32, 0u};
            offscreen.state.context.zbuf = {160u, GS_PSM_Z24, false};
            offscreen.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            offscreen.vertices[0] = {0.0f, 0.0f, 100.0, 250, 140, 20, 128};
            offscreen.vertices[1] = {128.0f, 128.0f, 100.0, 250, 140, 20, 128};
            vk.Submit(offscreen);

            GSPrimitiveBatch fbTexCopy{};
            fbTexCopy.vertexCount = 2u;
            fbTexCopy.state.context = ctx;
            fbTexCopy.state.context.tex0 = {128u << 5u, 10u, GS_PSM_CT32, 10u, 9u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            fbTexCopy.state.textureWidth = 1024u;
            fbTexCopy.state.textureHeight = 512u;
            fbTexCopy.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            fbTexCopy.vertices[0] = {460.0f, 200.0f, 800000.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            fbTexCopy.vertices[1] = {524.0f, 264.0f, 800000.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 128u << 4u, 128u << 4u, 0u};
            vk.Submit(fbTexCopy);

            PresentationFrame fVk2 = vk.Present(req);
            t.IsTrue(static_cast<bool>(fVk2) && fVk2.width == 1280u && fVk2.height == 896u, "2x frame after FB-as-tex should succeed");
            const size_t fbSampleIdx = (static_cast<size_t>(220u * 2u) * fVk2.width + static_cast<size_t>(480u * 2u)) * 4u;
            t.IsTrue(fVk2.pixels[fbSampleIdx] >= 240u && fVk2.pixels[fbSampleIdx + 1u] >= 130u && fVk2.pixels[fbSampleIdx + 2u] <= 30u,
                     "Framebuffer-as-texture sample should copy GPU target fbp=128 cleanly at 2x");
        });

        tc.Run("Vulkan fast-path coalescing, alternating VRAM textures, and CPU/Vulkan DrawTriangle TCC=1 vertex alpha=0 parity", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));

            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u); // Z ALWAYS

            vk.ClearFramebuffer(ctx, 0xFF102030u);
            cpu.ClearFramebuffer(ctx, 0xFF102030u);

            auto uploadSolidTex = [&](uint32_t texPage, uint32_t abgr)
            {
                GSTransferCommand cmd{};
                cmd.bitbltbuf = {0u, 1u, GS_PSM_CT32, texPage << 5u, 1u, GS_PSM_CT32};
                cmd.trxpos = {0u, 0u, 0u, 0u, 0u};
                cmd.trxreg = {4u, 4u};
                cmd.direction = 0u;
                std::array<uint32_t, 16> px{};
                px.fill(abgr);
                vk.BeginTransfer(cmd);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(px.data()), static_cast<uint32_t>(px.size() * 4u));
                cpu.BeginTransfer(cmd);
                cpu.UploadImage(reinterpret_cast<const uint8_t *>(px.data()), static_cast<uint32_t>(px.size() * 4u));
            };
            uploadSolidTex(200u, 0x802040E0u); // red
            uploadSolidTex(201u, 0x80E08020u); // blue
            vk.TextureFlush();
            cpu.TextureFlush();

            // Alternating textures (tbp 200, 201, 200)
            for (int i = 0; i < 3; ++i)
            {
                GSPrimitiveBatch sp{};
                sp.vertexCount = 2u;
                sp.state.context = ctx;
                sp.state.context.tex0 = {static_cast<uint32_t>(200 + (i & 1)) << 5u, 1u, GS_PSM_CT32, 2u, 2u, 1u, 0u, 0u, 0u, 0u, 0u, 0u};
                sp.state.textureWidth = 4u;
                sp.state.textureHeight = 4u;
                sp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                sp.vertices[0] = {static_cast<float>(20 + i * 20), 20.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                sp.vertices[1] = {static_cast<float>(36 + i * 20), 36.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 4u << 4u, 4u << 4u, 0u};
                vk.Submit(sp);
                cpu.Submit(sp);
            }

            // Consecutive identical-state untextured triangles (lastFast triangle path)
            for (int i = 0; i < 3; ++i)
            {
                GSPrimitiveBatch tri{};
                tri.vertexCount = 3u;
                tri.state.context = ctx;
                tri.state.prim = {GS_PRIM_TRIANGLE, false, false, false, false, false, true, false, false};
                tri.vertices[0] = {static_cast<float>(100 + i * 30), 20.0f, 100.0, 10, 200, 30, 128};
                tri.vertices[1] = {static_cast<float>(124 + i * 30), 20.0f, 100.0, 10, 200, 30, 128};
                tri.vertices[2] = {static_cast<float>(100 + i * 30), 44.0f, 100.0, 10, 200, 30, 128};
                vk.Submit(tri);
                cpu.Submit(tri);
            }

            // Consecutive identical-state sprites (lastFast sprite path)
            for (int i = 0; i < 3; ++i)
            {
                GSPrimitiveBatch sp{};
                sp.vertexCount = 2u;
                sp.state.context = ctx;
                sp.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                sp.vertices[0] = {static_cast<float>(100 + i * 25), 60.0f, 100.0, 20, 80, 230, 128};
                sp.vertices[1] = {static_cast<float>(118 + i * 25), 78.0f, 100.0, 20, 80, 230, 128};
                vk.Submit(sp);
                cpu.Submit(sp);
            }

            // DrawTriangle TCC=1 MODULATE flatA=0 must produce alpha=0 on BOTH CPU and Vulkan (no opaque leak)
            GSPrimitiveBatch hiddenArrow{};
            hiddenArrow.vertexCount = 3u;
            hiddenArrow.state.context = ctx;
            hiddenArrow.state.context.alpha = 0x44ull;
            hiddenArrow.state.context.tex0 = {200u << 5u, 1u, GS_PSM_CT32, 2u, 2u, 1u, 0u, 0u, 0u, 0u, 0u, 0u};
            hiddenArrow.state.textureWidth = 4u;
            hiddenArrow.state.textureHeight = 4u;
            hiddenArrow.state.prim = {GS_PRIM_TRIANGLE, false, true, false, true, false, true, false, false};
            hiddenArrow.vertices[0] = {240.0f, 40.0f, 100.0, 128, 128, 128, 0, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            hiddenArrow.vertices[1] = {300.0f, 40.0f, 100.0, 128, 128, 128, 0, 1.0f, 0.0f, 0.0f, 4u << 4u, 0u, 0u};
            hiddenArrow.vertices[2] = {240.0f, 100.0f, 100.0, 128, 128, 128, 0, 1.0f, 0.0f, 0.0f, 0u, 4u << 4u, 0u};
            vk.Submit(hiddenArrow);
            vk.Submit(hiddenArrow);
            cpu.Submit(hiddenArrow);
            cpu.Submit(hiddenArrow);

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);
            PresentationFrame fVk = vk.Present(req);
            PresentationFrame fCpu = cpu.Present(req);
            t.IsTrue(static_cast<bool>(fVk) && static_cast<bool>(fCpu), "Both Vulkan and CPU should present valid frames");

            auto pxVk = [&](uint32_t lx, uint32_t ly) -> std::array<uint8_t, 3>
            {
                const size_t idx = (static_cast<size_t>(ly * 2u + 1u) * fVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                return {fVk.pixels[idx], fVk.pixels[idx + 1u], fVk.pixels[idx + 2u]};
            };
            auto pxCpu = [&](uint32_t lx, uint32_t ly) -> std::array<uint8_t, 3>
            {
                const size_t idx = (static_cast<size_t>(ly) * fCpu.width + static_cast<size_t>(lx)) * 4u;
                return {fCpu.pixels[idx], fCpu.pixels[idx + 1u], fCpu.pixels[idx + 2u]};
            };

            const auto s0Vk = pxVk(28u, 28u);
            const auto s1Vk = pxVk(48u, 28u);
            const auto s2Vk = pxVk(68u, 28u);
            const auto t2Vk = pxVk(165u, 28u);
            const auto sp2Vk = pxVk(158u, 68u);
            t.IsTrue(s0Vk[0] >= 200u && s0Vk[2] <= 50u, "First sprite should sample red texture 200");
            t.IsTrue(s1Vk[2] >= 200u && s1Vk[0] <= 50u, "Second sprite should sample blue texture 201");
            t.IsTrue(s2Vk[0] >= 200u && s2Vk[2] <= 50u, "Third sprite should hit texture 200");
            t.IsTrue(t2Vk[1] >= 180u && t2Vk[0] <= 20u, "Third consecutive identical triangle should draw via lastFast");
            t.IsTrue(sp2Vk[2] >= 210u && sp2Vk[0] <= 30u, "Third consecutive identical sprite should draw via lastFast");

            const auto arrVk = pxVk(255u, 55u);
            const auto arrCpu = pxCpu(255u, 55u);
            t.IsTrue(arrVk[0] == 0x30u && arrVk[1] == 0x20u && arrVk[2] == 0x10u,
                     "Vulkan TCC=1 MODULATE triangle with vertex alpha=0 should stay background clear");
            t.IsTrue(arrCpu[0] == 0x30u && arrCpu[1] == 0x20u && arrCpu[2] == 0x10u,
                     "CPU TCC=1 MODULATE triangle with vertex alpha=0 should stay background clear");

            // ClearFramebuffer must invalidate lastFast so post-clear identical triangle draws cleanly
            GSPrimitiveBatch postClearTri{};
            postClearTri.vertexCount = 3u;
            postClearTri.state.context = ctx;
            postClearTri.state.prim = {GS_PRIM_TRIANGLE, false, false, false, false, false, true, false, false};
            postClearTri.vertices[0] = {300.0f, 200.0f, 100.0, 220, 40, 200, 128};
            postClearTri.vertices[1] = {350.0f, 200.0f, 100.0, 220, 40, 200, 128};
            postClearTri.vertices[2] = {300.0f, 250.0f, 100.0, 220, 40, 200, 128};
            vk.Submit(postClearTri);
            vk.ClearFramebuffer(ctx, 0xFF000000u);
            vk.Submit(postClearTri);
            PresentationFrame fVk2 = vk.Present(req);
            const size_t postIdx = (static_cast<size_t>(215u * 2u + 1u) * fVk2.width + static_cast<size_t>(315u * 2u + 1u)) * 4u;
            t.IsTrue(fVk2.pixels[postIdx] >= 210u && fVk2.pixels[postIdx + 1u] <= 50u && fVk2.pixels[postIdx + 2u] >= 190u,
                     "ClearFramebuffer should invalidate lastFast and render subsequent identical triangle cleanly");
        });

        tc.Run("Vulkan scale 2x, 3x, and 4x upscaling and ReadVram downsample parity", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);

            GSPrimitiveBatch tri{};
            tri.vertexCount = 3u;
            tri.state.context = ctx;
            tri.state.prim = {GS_PRIM_TRIANGLE, false, false, false, false, false, true, false, false};
            tri.vertices[0] = {60.0f, 40.0f, 100.0, 200, 60, 30, 128};
            tri.vertices[1] = {260.0f, 40.0f, 100.0, 200, 60, 30, 128};
            tri.vertices[2] = {60.0f, 240.0f, 100.0, 200, 60, 30, 128};

            cpu.ClearFramebuffer(ctx, 0xFF201008u);
            cpu.Submit(tri);
            PresentationFrame fCpu = cpu.Present(req);

            for (uint32_t sc : {2u, 3u, 4u})
            {
                if (sc != 2u)
                    vk.setScaleFactor(sc);
                t.IsTrue(vk.scaleFactor() == sc, "scaleFactor should reflect requested scale");
                vk.ClearFramebuffer(ctx, 0xFF201008u);
                vk.Submit(tri);
                PresentationFrame fVk = vk.Present(req);
                t.IsTrue(static_cast<bool>(fVk) && fVk.width == 640u * sc && fVk.height == 448u * sc,
                         "Present should return 640*scale x 448*scale frame");

                const size_t insideIdx = (static_cast<size_t>(80u * sc + sc / 2u) * fVk.width + static_cast<size_t>(90u * sc + sc / 2u)) * 4u;
                t.IsTrue(fVk.pixels[insideIdx] >= 195u && fVk.pixels[insideIdx + 1u] >= 55u && fVk.pixels[insideIdx + 2u] <= 35u,
                         "Triangle interior should render cleanly at 2x/3x/4x");

                const uint32_t vkPx = vk.ReadVram(GS_PSM_CT32, 0u, 10u, 90u, 80u);
                const uint32_t cpuPx = cpu.ReadVram(GS_PSM_CT32, 0u, 10u, 90u, 80u);
                auto chDiff = [&](int shift) {
                    const int a = static_cast<int>((vkPx >> shift) & 0xFFu);
                    const int b = static_cast<int>((cpuPx >> shift) & 0xFFu);
                    return std::abs(a - b);
                };
                t.IsTrue(chDiff(0) <= 2 && chDiff(8) <= 2 && chDiff(16) <= 2,
                         "ReadVram downsample at 2x/3x/4x should match GSCpuBackend within 2 LSB");
                const uint32_t vkBg = vk.ReadVram(GS_PSM_CT32, 0u, 10u, 10u, 10u);
                t.IsTrue((vkBg & 0x00FFFFFFu) == (cpu.ReadVram(GS_PSM_CT32, 0u, 10u, 10u, 10u) & 0x00FFFFFFu),
                         "Background ReadVram should match CPU");
            }
            (void)fCpu;
        });

        tc.Run("Vulkan PABE alpha bypass parity vs CPU", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);

            vk.ClearFramebuffer(ctx, 0x80504030u); // dr=0x30, dg=0x40, db=0x50, da=0x80
            cpu.ClearFramebuffer(ctx, 0x80504030u);

            auto submitPabePair = [&](uint32_t rowIdx, uint64_t alphaReg)
            {
                for (int col = 0; col < 2; ++col)
                {
                    const uint8_t alphaVal = (col == 0) ? 0x40u : 0x80u; // <0x80 bypasses, >=0x80 blends
                    GSPrimitiveBatch sp{};
                    sp.vertexCount = 2u;
                    sp.state.context = ctx;
                    sp.state.context.alpha = alphaReg;
                    sp.state.prim = {GS_PRIM_SPRITE, false, false, false, true, false, true, false, false};
                    sp.state.pabe = true;
                    const float x0 = static_cast<float>(20 + col * 40);
                    const float y0 = static_cast<float>(20 + rowIdx * 40);
                    sp.vertices[0] = {x0, y0, 100.0, 200, 100, 40, alphaVal};
                    sp.vertices[1] = {x0 + 30.0f, y0 + 30.0f, 100.0, 200, 100, 40, alphaVal};
                    vk.Submit(sp);
                    cpu.Submit(sp);
                }
            };

            // (0,1,1) c=2 fix=0x40; (0,2,1) additive c=0; (1,0,0) c=2 fix=0x40; (2,0,1) REV_SUB c=2 fix=0x40; (0,1,1) c=1 DST_ALPHA
            submitPabePair(0u, 0x44ull | (0x40ull << 32u));
            submitPabePair(1u, 0x48ull);
            submitPabePair(2u, 0x21ull | (0x40ull << 32u));
            submitPabePair(3u, 0x62ull | (0x40ull << 32u));
            submitPabePair(4u, 0x54ull);

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);
            PresentationFrame fVk = vk.Present(req);
            PresentationFrame fCpu = cpu.Present(req);
            t.IsTrue(static_cast<bool>(fVk) && static_cast<bool>(fCpu), "PABE frames should present");

            for (uint32_t row = 0u; row < 5u; ++row)
            {
                for (uint32_t col = 0u; col < 2u; ++col)
                {
                    const uint32_t lx = 35u + col * 40u;
                    const uint32_t ly = 35u + row * 40u;
                    const size_t iVk = (static_cast<size_t>(ly * 2u + 1u) * fVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                    const size_t iCpu = (static_cast<size_t>(ly) * fCpu.width + static_cast<size_t>(lx)) * 4u;
                    for (int ch = 0; ch < 3; ++ch)
                    {
                        const int diff = std::abs(static_cast<int>(fVk.pixels[iVk + ch]) - static_cast<int>(fCpu.pixels[iCpu + ch]));
                        t.IsTrue(diff <= 2, "PABE bypass/blend RGB channel should match CPU within 2 LSB");
                    }
                    if (col == 0u)
                    {
                        t.IsTrue(fVk.pixels[iVk + 0u] == 200u && fVk.pixels[iVk + 1u] == 100u && fVk.pixels[iVk + 2u] == 40u,
                                 "PABE with alpha=0x40 (<0x80) must write source RGB opaquely");
                    }
                }
            }
        });

        tc.Run("Vulkan resolveBlendAndMask all (a,b,d) and c/FBA parity vs CPU", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);

            vk.ClearFramebuffer(ctx, 0x40785028u); // R=40, G=80, B=120, A=0x40 (64)
            cpu.ClearFramebuffer(ctx, 0x40785028u);

            struct BlendCase { uint8_t a, b, c, d, srcA, fix; bool abe, fba; };
            const std::vector<BlendCase> cases = {
                {0, 1, 2, 0, 0x80, 0x40, true, false},
                {0, 2, 2, 0, 0x80, 0x40, true, false},
                {1, 0, 2, 1, 0x80, 0x40, true, false},
                {2, 1, 2, 0, 0x80, 0x40, true, false},
                {1, 2, 2, 1, 0x80, 0x40, true, false},
                {1, 2, 2, 2, 0x80, 0x40, true, false},
                {2, 0, 2, 1, 0x80, 0x40, true, false},
                {0, 1, 2, 2, 0x80, 0x40, true, false},
                {1, 0, 2, 2, 0x80, 0x40, true, false},
                {1, 2, 2, 0, 0x80, 0x40, true, false},
                {2, 0, 2, 0, 0x80, 0x40, true, false},
                {2, 1, 2, 1, 0x80, 0x40, true, false},
                {0, 0, 2, 0, 0x80, 0x40, true, false},
                {0, 0, 2, 1, 0x80, 0x40, true, false},
                {0, 0, 2, 2, 0x80, 0x40, true, false},
                {3, 1, 3, 3, 0x80, 0x40, true, false}, // a/c/d == 3 clamping
                {0, 1, 1, 1, 0x80, 0x00, true, false}, // c == 1 DST_ALPHA (Ad=0x40 -> 0.5)
                {0, 1, 0, 1, 0x40, 0x00, true, true},  // FBA=1 (a=0x40 -> 0xC0)
                {0, 1, 0, 1, 0x05, 0x00, false, true}, // abe=0, FBA=1 (a=0x05 -> 0x85)
            };

            for (size_t i = 0u; i < cases.size(); ++i)
            {
                const auto &bc = cases[i];
                const uint32_t col = static_cast<uint32_t>(i % 10u);
                const uint32_t row = static_cast<uint32_t>(i / 10u);
                GSPrimitiveBatch sp{};
                sp.vertexCount = 2u;
                sp.state.context = ctx;
                sp.state.context.fba = bc.fba ? 1ull : 0ull;
                sp.state.context.alpha = static_cast<uint64_t>(bc.a & 3u) |
                                         (static_cast<uint64_t>(bc.b & 3u) << 2u) |
                                         (static_cast<uint64_t>(bc.c & 3u) << 4u) |
                                         (static_cast<uint64_t>(bc.d & 3u) << 6u) |
                                         (static_cast<uint64_t>(bc.fix) << 32u);
                sp.state.prim = {GS_PRIM_SPRITE, false, false, false, bc.abe, false, true, false, false};
                const float x0 = static_cast<float>(10u + col * 50u);
                const float y0 = static_cast<float>(10u + row * 50u);
                sp.vertices[0] = {x0, y0, 100.0, 140, 90, 60, bc.srcA};
                sp.vertices[1] = {x0 + 40.0f, y0 + 40.0f, 100.0, 140, 90, 60, bc.srcA};
                vk.Submit(sp);
                cpu.Submit(sp);
            }

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);
            PresentationFrame fVk = vk.Present(req);
            PresentationFrame fCpu = cpu.Present(req);
            t.IsTrue(static_cast<bool>(fVk) && static_cast<bool>(fCpu), "Blend matrix frames should present");

            for (size_t i = 0u; i < cases.size(); ++i)
            {
                const uint32_t col = static_cast<uint32_t>(i % 10u);
                const uint32_t row = static_cast<uint32_t>(i / 10u);
                const uint32_t lx = 25u + col * 50u;
                const uint32_t ly = 25u + row * 50u;
                const size_t iVk = (static_cast<size_t>(ly * 2u + 1u) * fVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                const size_t iCpu = (static_cast<size_t>(ly) * fCpu.width + static_cast<size_t>(lx)) * 4u;
                for (int ch = 0; ch < 3; ++ch)
                {
                    const int diff = std::abs(static_cast<int>(fVk.pixels[iVk + ch]) - static_cast<int>(fCpu.pixels[iCpu + ch]));
                    t.IsTrue(diff <= 2, "Blend matrix RGB must match CPU within 2 LSB");
                }
                if (cases[i].fba)
                {
                    const uint32_t vkA = (vk.ReadVram(GS_PSM_CT32, 0u, 10u, lx, ly) >> 24u) & 0xFFu;
                    const uint32_t cpuA = (cpu.ReadVram(GS_PSM_CT32, 0u, 10u, lx, ly) >> 24u) & 0xFFu;
                    t.IsTrue(vkA == cpuA && (vkA & 0x80u) == 0x80u,
                             "FBA=1 must preserve bitwise (a | 0x80) in VRAM");
                }
            }

            // CT24 c==1 (DST_ALPHA = 0x80 -> 1.0)
            GSContext ctx24 = ctx;
            ctx24.frame = {200u, 10u, GS_PSM_CT24, 0u};
            vk.ClearFramebuffer(ctx24, 0x00402010u);
            cpu.ClearFramebuffer(ctx24, 0x00402010u);
            GSPrimitiveBatch b24{};
            b24.vertexCount = 2u;
            b24.state.context = ctx24;
            b24.state.context.alpha = 0x54ull; // (0,1,1,1) DST_ALPHA
            b24.state.prim = {GS_PRIM_SPRITE, false, false, false, true, false, true, false, false};
            b24.vertices[0] = {10.0f, 10.0f, 100.0, 200, 100, 50, 0x20};
            b24.vertices[1] = {50.0f, 50.0f, 100.0, 200, 100, 50, 0x20};
            vk.Submit(b24);
            cpu.Submit(b24);
            const uint32_t vk24 = vk.ReadVram(GS_PSM_CT24, 200u << 5u, 10u, 25u, 25u);
            const uint32_t cpu24 = cpu.ReadVram(GS_PSM_CT24, 200u << 5u, 10u, 25u, 25u);
            t.IsTrue(std::abs(static_cast<int>(vk24 & 0xFFu) - static_cast<int>(cpu24 & 0xFFu)) <= 2 &&
                     std::abs(static_cast<int>((vk24 >> 8) & 0xFFu) - static_cast<int>((cpu24 >> 8) & 0xFFu)) <= 2 &&
                     std::abs(static_cast<int>((vk24 >> 16) & 0xFFu) - static_cast<int>((cpu24 >> 16) & 0xFFu)) <= 2,
                     "CT24 DST_ALPHA c==1 must treat destination alpha as 0x80 (1.0)");
        });

        tc.Run("Vulkan RegionClamp and RegionRepeat parity on VRAM textures and 2x/4x texFromTarget", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            const uint32_t texBlock = 200u << 5u;
            std::array<uint32_t, 64> tex8x8{};
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x)
                    tex8x8[static_cast<size_t>(y * 8 + x)] = 0x80000000u | (static_cast<uint32_t>(x * 32) << 0u) | (static_cast<uint32_t>(y * 32) << 8u) | 0x400000u;

            GSTransferCommand cmd{};
            cmd.bitbltbuf = {0u, 1u, GS_PSM_CT32, texBlock, 1u, GS_PSM_CT32};
            cmd.trxreg = {8u, 8u};
            vk.BeginTransfer(cmd);
            vk.UploadImage(reinterpret_cast<const uint8_t *>(tex8x8.data()), static_cast<uint32_t>(tex8x8.size() * 4u));
            cpu.BeginTransfer(cmd);
            cpu.UploadImage(reinterpret_cast<const uint8_t *>(tex8x8.data()), static_cast<uint32_t>(tex8x8.size() * 4u));
            vk.TextureFlush();
            cpu.TextureFlush();

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);
            ctx.tex0 = {texBlock, 1u, GS_PSM_CT32, 3u, 3u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};

            vk.ClearFramebuffer(ctx, 0xFF000000u);
            cpu.ClearFramebuffer(ctx, 0xFF000000u);

            // RegionClamp: minU=2, maxU=5, minV=1, maxV=6
            GSPrimitiveBatch rc{};
            rc.vertexCount = 2u;
            rc.state.context = ctx;
            rc.state.context.clamp = 2ull | (2ull << 2u) | (2ull << 4u) | (5ull << 14u) | (1ull << 24u) | (6ull << 34u);
            rc.state.textureWidth = 8;
            rc.state.textureHeight = 8;
            rc.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            rc.vertices[0] = {20.0f, 20.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            rc.vertices[1] = {100.0f, 100.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 8u << 4u, 8u << 4u, 0u};
            vk.Submit(rc);
            cpu.Submit(rc);

            // RegionRepeat: minU=3, maxU=2 (reads 2,3,2,3), minV=3, maxV=0
            GSPrimitiveBatch rr = rc;
            rr.state.context.clamp = 3ull | (3ull << 2u) | (3ull << 4u) | (2ull << 14u) | (3ull << 24u) | (0ull << 34u);
            rr.vertices[0].x = 120.0f; rr.vertices[1].x = 200.0f;
            vk.Submit(rr);
            cpu.Submit(rr);

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);
            PresentationFrame fVk = vk.Present(req);
            PresentationFrame fCpu = cpu.Present(req);
            t.IsTrue(static_cast<bool>(fVk) && static_cast<bool>(fCpu), "RegionClamp/Repeat frames should present");

            auto cmpPx = [&](uint32_t lx, uint32_t ly, const char *msg) {
                const size_t iVk = (static_cast<size_t>(ly * 2u + 1u) * fVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                const size_t iCpu = (static_cast<size_t>(ly) * fCpu.width + static_cast<size_t>(lx)) * 4u;
                t.IsTrue(std::abs(static_cast<int>(fVk.pixels[iVk]) - static_cast<int>(fCpu.pixels[iCpu])) <= 2 &&
                         std::abs(static_cast<int>(fVk.pixels[iVk + 1u]) - static_cast<int>(fCpu.pixels[iCpu + 1u])) <= 2,
                         msg);
            };
            cmpPx(25u, 25u, "RegionClamp left should clamp to minU=2");
            cmpPx(95u, 95u, "RegionClamp right should clamp to maxU=5");
            cmpPx(125u, 25u, "RegionRepeat should wrap/OR to u=2");
            cmpPx(135u, 25u, "RegionRepeat should wrap/OR to u=3");

            // 2x & 4x texFromTarget sub-texel sharpness & boundary check
            for (uint32_t sc : {2u, 4u})
            {
                vk.setScaleFactor(sc);
                vk.ClearFramebuffer(ctx, 0xFF000000u);
                GSContext rtCtx = ctx;
                rtCtx.frame = {280u, 10u, GS_PSM_CT32, 0u};
                vk.ClearFramebuffer(rtCtx, 0xFF000000u);
                GSPrimitiveBatch gradTri{};
                gradTri.vertexCount = 3u;
                gradTri.state.context = rtCtx;
                gradTri.state.prim = {GS_PRIM_TRIANGLE, true, false, false, false, false, true, false, false};
                gradTri.vertices[0] = {0.0f, 0.0f, 100.0, 20, 20, 20, 128};
                gradTri.vertices[1] = {64.0f, 0.0f, 100.0, 240, 20, 20, 128};
                gradTri.vertices[2] = {0.0f, 64.0f, 100.0, 20, 240, 20, 128};
                vk.Submit(gradTri);
                GSPrimitiveBatch gradTri2 = gradTri;
                gradTri2.vertices[0] = {64.0f, 0.0f, 100.0, 240, 20, 20, 128};
                gradTri2.vertices[1] = {64.0f, 64.0f, 100.0, 240, 240, 20, 128};
                gradTri2.vertices[2] = {0.0f, 64.0f, 100.0, 20, 240, 20, 128};
                vk.Submit(gradTri2);

                GSPrimitiveBatch ft{};
                ft.vertexCount = 2u;
                ft.state.context = ctx;
                ft.state.context.tex0 = {280u << 5u, 10u, GS_PSM_CT32, 6u, 6u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                ft.state.context.clamp = 0ull; // REPEAT -> rewritten to RegionRepeat on sub-allocated RT
                ft.state.textureWidth = 64;
                ft.state.textureHeight = 64;
                ft.state.linearFilter = true;
                ft.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                ft.vertices[0] = {0.0f, 0.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                ft.vertices[1] = {64.0f, 64.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 64u << 4u, 64u << 4u, 0u};
                vk.Submit(ft);

                PresentationFrame fSub = vk.Present(req);
                const size_t pA = (static_cast<size_t>(20u * sc) * fSub.width + static_cast<size_t>(30u * sc)) * 4u;
                const size_t pB = (static_cast<size_t>(20u * sc) * fSub.width + static_cast<size_t>(30u * sc + sc - 1u)) * 4u;
                t.IsTrue(fSub.pixels[pB] > fSub.pixels[pA],
                         "texFromTarget RegionRepeat at 2x/4x must preserve sub-texel gradient sharpness");
                const size_t pEdge = (static_cast<size_t>(20u * sc) * fSub.width + static_cast<size_t>(64u * sc - 1u)) * 4u;
                t.IsTrue(fSub.pixels[pEdge] >= 220u,
                         "texFromTarget right boundary sub-pixel must not bleed into uninitialized RT padding");
            }
        });

        tc.Run("Vulkan DrawSprite flipped corners (x0>x1, y0>y1) and STQ q0!=q1 parity", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            const uint32_t texBlock = 200u << 5u;
            std::array<uint32_t, 64> quadTex{};
            for (int y = 0; y < 8; ++y)
            {
                for (int x = 0; x < 8; ++x)
                {
                    uint32_t c = 0x800000FFu;
                    if (x >= 4 && y < 4) c = 0x8000FF00u;
                    else if (x < 4 && y >= 4) c = 0x80FF0000u;
                    else if (x >= 4 && y >= 4) c = 0x8000FFFFu;
                    quadTex[static_cast<size_t>(y * 8 + x)] = c;
                }
            }
            GSTransferCommand cmd{};
            cmd.bitbltbuf = {0u, 1u, GS_PSM_CT32, texBlock, 1u, GS_PSM_CT32};
            cmd.trxreg = {8u, 8u};
            vk.BeginTransfer(cmd);
            vk.UploadImage(reinterpret_cast<const uint8_t *>(quadTex.data()), static_cast<uint32_t>(quadTex.size() * 4u));
            cpu.BeginTransfer(cmd);
            cpu.UploadImage(reinterpret_cast<const uint8_t *>(quadTex.data()), static_cast<uint32_t>(quadTex.size() * 4u));
            vk.TextureFlush();
            cpu.TextureFlush();

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);
            ctx.tex0 = {texBlock, 1u, GS_PSM_CT32, 3u, 3u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            ctx.clamp = 5ull;

            vk.ClearFramebuffer(ctx, 0xFF000000u);
            cpu.ClearFramebuffer(ctx, 0xFF000000u);

            for (int mode = 0; mode < 4; ++mode)
            {
                const bool flipX = (mode & 1) != 0;
                const bool flipY = (mode & 2) != 0;
                for (int rep = 0; rep < 3; ++rep)
                {
                    GSPrimitiveBatch sp{};
                    sp.vertexCount = 2u;
                    sp.state.context = ctx;
                    sp.state.textureWidth = 8;
                    sp.state.textureHeight = 8;
                    sp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                    const float bx = static_cast<float>(20 + rep * 40);
                    const float by = static_cast<float>(20 + mode * 40);
                    sp.vertices[0] = {flipX ? bx + 32.0f : bx, flipY ? by + 32.0f : by, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                    sp.vertices[1] = {flipX ? bx : bx + 32.0f, flipY ? by : by + 32.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 8u << 4u, 8u << 4u, 0u};
                    vk.Submit(sp);
                    cpu.Submit(sp);

                    GSPrimitiveBatch spQ = sp;
                    spQ.state.prim.fst = false;
                    const float qx = static_cast<float>(200 + rep * 40);
                    spQ.vertices[0] = {flipX ? qx + 32.0f : qx, flipY ? by + 32.0f : by, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                    spQ.vertices[1] = {flipX ? qx : qx + 32.0f, flipY ? by : by + 32.0f, 100.0, 128, 128, 128, 128, 2.0f, 2.0f, 2.0f, 0u, 0u, 0u};
                    vk.Submit(spQ);
                    cpu.Submit(spQ);
                }
            }

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);
            PresentationFrame fVk = vk.Present(req);
            PresentationFrame fCpu = cpu.Present(req);
            t.IsTrue(static_cast<bool>(fVk) && static_cast<bool>(fCpu), "DrawSprite flip/STQ frames should present");

            for (int mode = 0; mode < 4; ++mode)
            {
                for (int isStq = 0; isStq < 2; ++isStq)
                {
                    const uint32_t baseX = (isStq ? 200u : 20u) + 2u * 40u;
                    const uint32_t baseY = 20u + static_cast<uint32_t>(mode) * 40u;
                    for (uint32_t qy = 0u; qy < 2u; ++qy)
                    {
                        for (uint32_t qx = 0u; qx < 2u; ++qx)
                        {
                            const uint32_t lx = baseX + 8u + qx * 16u;
                            const uint32_t ly = baseY + 8u + qy * 16u;
                            const size_t iVk = (static_cast<size_t>(ly * 2u + 1u) * fVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                            const size_t iCpu = (static_cast<size_t>(ly) * fCpu.width + static_cast<size_t>(lx)) * 4u;
                            t.IsTrue(std::abs(static_cast<int>(fVk.pixels[iVk]) - static_cast<int>(fCpu.pixels[iCpu])) <= 2 &&
                                     std::abs(static_cast<int>(fVk.pixels[iVk + 1u]) - static_cast<int>(fCpu.pixels[iCpu + 1u])) <= 2 &&
                                     std::abs(static_cast<int>(fVk.pixels[iVk + 2u]) - static_cast<int>(fCpu.pixels[iCpu + 2u])) <= 2,
                                     "Flipped/STQ DrawSprite quadrant must match CPU");
                        }
                    }
                }
            }
        });

        tc.Run("Vulkan CLUT-on-RT, non-clobbering fbp=448/tbp0=452b4, sub-page RT, and ColorTarget resize preservation", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);

            const uint32_t clutPage = 160u;
            const uint32_t t8Block = 200u << 5u;
            std::array<uint8_t, 64> t8Idx{};
            t8Idx.fill(0u);
            GSTransferCommand t8Up{};
            t8Up.bitbltbuf = {0u, 1u, GS_PSM_T8, t8Block, 1u, GS_PSM_T8};
            t8Up.trxreg = {8u, 8u};
            t8Up.direction = 0u;
            vk.BeginTransfer(t8Up);
            vk.UploadImage(t8Idx.data(), static_cast<uint32_t>(t8Idx.size()));
            vk.TextureFlush();

            auto drawPaletteOnRt = [&](uint8_t r, uint8_t g, uint8_t b)
            {
                GSContext cCtx = ctx;
                cCtx.frame = {clutPage, 1u, GS_PSM_CT32, 0u};
                cCtx.scissor = {0u, 63u, 0u, 31u};
                vk.ClearFramebuffer(cCtx, 0x80000000u | (static_cast<uint32_t>(b) << 16u) | (static_cast<uint32_t>(g) << 8u) | r);
            };
            GSTex0Reg t8Tex0{t8Block, 1u, GS_PSM_T8, 3u, 3u, 1u, 1u, clutPage << 5u, GS_PSM_CT32, 0u, 0u, 1u};
            GSTexClutReg t8Clut{1u, 0u, 0u};

            vk.ClearFramebuffer(ctx, 0xFF000000u);
            drawPaletteOnRt(220u, 20u, 20u);
            vk.LoadClut(t8Tex0, t8Clut);
            GSPrimitiveBatch t8Draw{};
            t8Draw.vertexCount = 2u;
            t8Draw.state.context = ctx;
            t8Draw.state.context.tex0 = t8Tex0;
            t8Draw.state.textureWidth = 8;
            t8Draw.state.textureHeight = 8;
            t8Draw.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            t8Draw.vertices[0] = {20.0f, 20.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            t8Draw.vertices[1] = {52.0f, 52.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 8u << 4u, 8u << 4u, 0u};
            vk.Submit(t8Draw);

            drawPaletteOnRt(20u, 220u, 30u);
            vk.LoadClut(t8Tex0, t8Clut);
            t8Draw.vertices[0].x = 70.0f; t8Draw.vertices[1].x = 102.0f;
            vk.Submit(t8Draw);

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);
            PresentationFrame fA = vk.Present(req);
            const size_t iA1 = (static_cast<size_t>(35u * 2u) * fA.width + static_cast<size_t>(35u * 2u)) * 4u;
            const size_t iA2 = (static_cast<size_t>(35u * 2u) * fA.width + static_cast<size_t>(85u * 2u)) * 4u;
            t.IsTrue(fA.pixels[iA1] >= 200u && fA.pixels[iA1 + 1u] <= 40u, "First CLUT-on-RT draw must be red");
            t.IsTrue(fA.pixels[iA2 + 1u] >= 200u && fA.pixels[iA2] <= 40u, "Mutated CLUT-on-RT draw must invalidate lvt and be green");

            // Non-clobbering fbp=448 / tbp0=452b4
            const uint32_t t452Block = (452u << 5u) + 4u;
            const uint32_t c459Block = 459u << 5u;
            std::array<uint32_t, 64> c459Data{};
            c459Data.fill(0x80E0A030u);
            GSTransferCommand c459Up{};
            c459Up.bitbltbuf = {0u, 1u, GS_PSM_CT32, c459Block, 1u, GS_PSM_CT32};
            c459Up.trxreg = {8u, 8u};
            c459Up.direction = 0u;
            vk.BeginTransfer(c459Up);
            vk.UploadImage(reinterpret_cast<const uint8_t *>(c459Data.data()), static_cast<uint32_t>(c459Data.size() * 4u));
            std::array<uint8_t, 64> t452Idx{};
            t452Idx.fill(1u);
            GSTransferCommand t452Up{};
            t452Up.bitbltbuf = {0u, 2u, GS_PSM_T8, t452Block, 2u, GS_PSM_T8};
            t452Up.trxreg = {8u, 8u};
            t452Up.direction = 0u;
            vk.BeginTransfer(t452Up);
            vk.UploadImage(t452Idx.data(), static_cast<uint32_t>(t452Idx.size()));
            vk.TextureFlush();

            GSContext rt448 = ctx;
            rt448.frame = {448u, 2u, GS_PSM_CT32, 0u};
            rt448.scissor = {0u, 127u, 0u, 447u};
            GSPrimitiveBatch sp448{};
            sp448.vertexCount = 2u;
            sp448.state.context = rt448;
            sp448.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            sp448.vertices[0] = {0.0f, 0.0f, 100.0, 10, 20, 30, 128};
            sp448.vertices[1] = {64.0f, 64.0f, 100.0, 10, 20, 30, 128};
            vk.Submit(sp448);

            (void)vk.ReadVram(GS_PSM_CT32, 448u << 5u, 2u, 0u, 0u);
            GSTex0Reg t452Tex0{t452Block, 2u, GS_PSM_T8, 3u, 3u, 1u, 1u, c459Block, GS_PSM_CT32, 0u, 0u, 1u};
            vk.LoadClut(t452Tex0, {1u, 0u, 0u});
            vk.ClearFramebuffer(ctx, 0xFF000000u);
            GSPrimitiveBatch draw452{};
            draw452.vertexCount = 2u;
            draw452.state.context = ctx;
            draw452.state.context.tex0 = t452Tex0;
            draw452.state.textureWidth = 8;
            draw452.state.textureHeight = 8;
            draw452.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            draw452.vertices[0] = {150.0f, 20.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            draw452.vertices[1] = {182.0f, 52.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 8u << 4u, 8u << 4u, 0u};
            vk.Submit(draw452);
            PresentationFrame f452 = vk.Present(req);
            const size_t i452 = (static_cast<size_t>(35u * 2u) * f452.width + static_cast<size_t>(165u * 2u)) * 4u;
            t.IsTrue(f452.pixels[i452] == 0x30u && f452.pixels[i452 + 1u] == 0xA0u && f452.pixels[i452 + 2u] == 0xE0u,
                     "fbp=448 RT sync must not clobber untouched tbp0=452b4 texture");

            // Interior / sub-page RT sampling
            GSContext subCtx = ctx;
            subCtx.frame = {128u, 2u, GS_PSM_CT32, 0u};
            subCtx.scissor = {0u, 127u, 0u, 63u};
            GSPrimitiveBatch subSpr{};
            subSpr.vertexCount = 2u;
            subSpr.state.context = subCtx;
            subSpr.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            subSpr.vertices[0] = {64.0f, 0.0f, 100.0, 210, 40, 180, 128};
            subSpr.vertices[1] = {96.0f, 32.0f, 100.0, 210, 40, 180, 128};
            vk.Submit(subSpr);

            GSPrimitiveBatch subSamp{};
            subSamp.vertexCount = 2u;
            subSamp.state.context = ctx;
            subSamp.state.context.tex0 = {129u << 5u, 2u, GS_PSM_CT32, 5u, 5u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            subSamp.state.textureWidth = 32;
            subSamp.state.textureHeight = 32;
            subSamp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            subSamp.vertices[0] = {220.0f, 20.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            subSamp.vertices[1] = {252.0f, 52.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 32u << 4u, 32u << 4u, 0u};
            vk.Submit(subSamp);
            PresentationFrame fSub = vk.Present(req);
            const size_t iSub = (static_cast<size_t>(35u * 2u) * fSub.width + static_cast<size_t>(235u * 2u)) * 4u;
            t.IsTrue(fSub.pixels[iSub] >= 200u && fSub.pixels[iSub + 1u] <= 50u && fSub.pixels[iSub + 2u] >= 170u,
                     "Interior page 129 sampling from fbp=128 RT must sync and match rendered color");

            // ColorTarget resize dirty preservation (fbw=2 -> fbw=6)
            GSContext rCtx = ctx;
            rCtx.frame = {220u, 2u, GS_PSM_CT32, 0u};
            rCtx.scissor = {0u, 127u, 0u, 447u};
            vk.ClearFramebuffer(rCtx, 0xFF000000u);
            GSPrimitiveBatch rSpr1{};
            rSpr1.vertexCount = 2u;
            rSpr1.state.context = rCtx;
            rSpr1.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            rSpr1.vertices[0] = {10.0f, 10.0f, 100.0, 240, 20, 20, 128};
            rSpr1.vertices[1] = {40.0f, 40.0f, 100.0, 240, 20, 20, 128};
            vk.Submit(rSpr1);

            rCtx.frame = {220u, 6u, GS_PSM_CT32, 0u};
            rCtx.scissor = {0u, 383u, 0u, 447u};
            GSPrimitiveBatch rSpr2 = rSpr1;
            rSpr2.state.context = rCtx;
            rSpr2.vertices[0] = {200.0f, 10.0f, 100.0, 20, 240, 20, 128};
            rSpr2.vertices[1] = {230.0f, 40.0f, 100.0, 20, 240, 20, 128};
            vk.Submit(rSpr2);

            GSPresentationRequest rReq{};
            rReq.pmode = 0x1ull;
            rReq.dispfb1 = (220ull) | (6ull << 9u);
            rReq.display1 = ((383ull) << 32u) | ((447ull) << 44u);
            PresentationFrame fRes = vk.Present(rReq);
            const size_t iR1 = (static_cast<size_t>(25u * 2u) * fRes.width + static_cast<size_t>(25u * 2u)) * 4u;
            const size_t iR2 = (static_cast<size_t>(25u * 2u) * fRes.width + static_cast<size_t>(215u * 2u)) * 4u;
            t.IsTrue(fRes.pixels[iR1] >= 230u && fRes.pixels[iR1 + 1u] <= 30u,
                     "ColorTarget resize must preserve prior dirty GPU sprite");
            t.IsTrue(fRes.pixels[iR2 + 1u] >= 230u && fRes.pixels[iR2] <= 30u,
                     "ColorTarget resize must render new sprite cleanly");
        });

        tc.Run("Vulkan ClearFramebuffer bit-level fbmsk parity (CT32, CT24, CT16)", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx{};
            ctx.scissor = {0u, 63u, 0u, 63u};

            ctx.frame = {0u, 1u, GS_PSM_CT32, 0u};
            vk.ClearFramebuffer(ctx, 0xA51122FFu);
            cpu.ClearFramebuffer(ctx, 0xA51122FFu);
            ctx.frame.fbmsk = 0x7FFFFFFFu;
            vk.ClearFramebuffer(ctx, 0x00000000u);
            cpu.ClearFramebuffer(ctx, 0x00000000u);
            t.IsTrue(vk.ReadVram(GS_PSM_CT32, 0u, 1u, 10u, 10u) == cpu.ReadVram(GS_PSM_CT32, 0u, 1u, 10u, 10u),
                     "CT32 ClearFramebuffer fbmsk=0x7FFFFFFF must match CPU bit-for-bit");

            ctx.frame.fbmsk = 0x000000F0u;
            vk.ClearFramebuffer(ctx, 0x10443305u);
            cpu.ClearFramebuffer(ctx, 0x10443305u);
            t.IsTrue(vk.ReadVram(GS_PSM_CT32, 0u, 1u, 10u, 10u) == cpu.ReadVram(GS_PSM_CT32, 0u, 1u, 10u, 10u),
                     "CT32 ClearFramebuffer fbmsk=0x000000F0 must match CPU bit-for-bit");

            ctx.frame = {10u, 1u, GS_PSM_CT32, 0u};
            vk.ClearFramebuffer(ctx, 0xAA445566u);
            cpu.ClearFramebuffer(ctx, 0xAA445566u);
            ctx.frame = {10u, 1u, GS_PSM_CT24, 0x0000FF00u};
            vk.ClearFramebuffer(ctx, 0x12998877u);
            cpu.ClearFramebuffer(ctx, 0x12998877u);
            ctx.frame.fbmsk = 0x00FFFFFFu;
            vk.ClearFramebuffer(ctx, 0xFFFFFFFFu);
            cpu.ClearFramebuffer(ctx, 0xFFFFFFFFu);
            t.IsTrue(vk.ReadVram(GS_PSM_CT32, 10u << 5u, 1u, 10u, 10u) == cpu.ReadVram(GS_PSM_CT32, 10u << 5u, 1u, 10u, 10u),
                     "CT24 ClearFramebuffer must preserve byte-3 and honor CT24 fbmsk parity");

            ctx.frame = {20u, 1u, GS_PSM_CT16, 0u};
            vk.ClearFramebuffer(ctx, 0x804080C0u);
            cpu.ClearFramebuffer(ctx, 0x804080C0u);
            ctx.frame.fbmsk = 0x8000u;
            vk.ClearFramebuffer(ctx, 0x00102030u);
            cpu.ClearFramebuffer(ctx, 0x00102030u);
            ctx.frame.fbmsk = 0xFFFFu;
            vk.ClearFramebuffer(ctx, 0x00FFFFFFu);
            cpu.ClearFramebuffer(ctx, 0x00FFFFFFu);
            t.IsTrue(vk.ReadVram(GS_PSM_CT16, 20u << 5u, 1u, 10u, 10u) == cpu.ReadVram(GS_PSM_CT16, 20u << 5u, 1u, 10u, 10u),
                     "CT16 ClearFramebuffer fbmsk=0x8000/0xFFFF must match CPU bit-for-bit");
        });

        tc.Run("Vulkan SPIR-V shader array structural integrity (gs_vulkan_shaders.h)", [](TestCase &t)
        {
            auto checkSpv = [&](const uint32_t *words, size_t count, const char *label)
            {
                t.IsTrue(count >= 5u, label);
                t.IsTrue(words[0] == 0x07230203u, "SPIR-V magic must be 0x07230203");
                t.IsTrue(words[1] == 0x00010000u, "SPIR-V version must be 1.0");
                t.IsTrue(words[3] > 0u, "SPIR-V ID bound must be > 0");
                t.IsTrue(words[4] == 0u, "SPIR-V schema must be 0");

                size_t idx = 5u;
                uint16_t lastOp = 0u;
                while (idx < count)
                {
                    const uint32_t opWord = words[idx];
                    const uint16_t wordCount = static_cast<uint16_t>(opWord >> 16u);
                    lastOp = static_cast<uint16_t>(opWord & 0xFFFFu);
                    t.IsTrue(wordCount >= 1u && idx + wordCount <= count,
                             "SPIR-V instruction wordCount must be valid and fit inside array");
                    if (wordCount == 0u || idx + wordCount > count)
                        break;
                    idx += wordCount;
                }
                t.IsTrue(idx == count && lastOp == 56u, "SPIR-V stream must terminate cleanly with OpFunctionEnd");
            };

            checkSpv(kGsVertSpv, sizeof(kGsVertSpv) / sizeof(kGsVertSpv[0]), "kGsVertSpv must be valid SPIR-V");
            checkSpv(kGsFragSpv, sizeof(kGsFragSpv) / sizeof(kGsFragSpv[0]), "kGsFragSpv must be valid SPIR-V");
            checkSpv(kFlowGuideDepth1xFragSpv, sizeof(kFlowGuideDepth1xFragSpv) / sizeof(kFlowGuideDepth1xFragSpv[0]),
                     "kFlowGuideDepth1xFragSpv must be valid SPIR-V");
            checkSpv(kFlowGuideDepthMsFragSpv, sizeof(kFlowGuideDepthMsFragSpv) / sizeof(kFlowGuideDepthMsFragSpv[0]),
                     "kFlowGuideDepthMsFragSpv must be valid SPIR-V");
            checkSpv(kFlowGuideHudFragSpv, sizeof(kFlowGuideHudFragSpv) / sizeof(kFlowGuideHudFragSpv[0]),
                     "kFlowGuideHudFragSpv must be valid SPIR-V");
        });

        tc.Run("Vulkan C > 1.0 (cAlpha > 0x80) alpha blend parity vs CPU across hardware and Mode 7 modes", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);

            auto makeAlpha = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint8_t fix) -> uint64_t
            {
                return static_cast<uint64_t>(a & 3u) |
                       (static_cast<uint64_t>(b & 3u) << 2u) |
                       (static_cast<uint64_t>(c & 3u) << 4u) |
                       (static_cast<uint64_t>(d & 3u) << 6u) |
                       (static_cast<uint64_t>(fix) << 32u);
            };

            struct BlendCase { uint8_t a, b, c, d, srcA, fix; };
            std::vector<BlendCase> cases;
            const std::array<std::array<uint8_t, 3>, 13> abdModes = {{
                {{0, 1, 1}}, {{0, 1, 2}}, {{1, 0, 0}}, {{1, 0, 2}}, {{1, 2, 0}}, {{1, 2, 2}}, {{2, 1, 0}},
                {{0, 2, 0}}, {{0, 2, 1}}, {{0, 2, 2}}, {{2, 0, 1}}, {{2, 0, 0}}, {{2, 1, 1}}
            }};
            for (const auto &m : abdModes)
            {
                cases.push_back({m[0], m[1], 0u, m[2], 0xFFu, 0x40u});
                cases.push_back({m[0], m[1], 2u, m[2], 0x40u, 0xFFu});
            }

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);

            for (uint8_t fpsm : {GS_PSM_CT32, GS_PSM_CT24})
            {
                ctx.frame.psm = fpsm;
                vk.ClearFramebuffer(ctx, 0x40305070u);
                cpu.ClearFramebuffer(ctx, 0x40305070u);

                for (size_t i = 0u; i < cases.size(); ++i)
                {
                    const uint32_t col = static_cast<uint32_t>(i % 10u);
                    const uint32_t row = static_cast<uint32_t>(i / 10u);
                    const float x0 = static_cast<float>(col * 50u + 5u);
                    const float y0 = static_cast<float>(row * 50u + 5u);
                    GSPrimitiveBatch b{};
                    b.vertexCount = 2u;
                    b.state.context = ctx;
                    b.state.context.alpha = makeAlpha(cases[i].a, cases[i].b, cases[i].c, cases[i].d, cases[i].fix);
                    b.state.prim = {GS_PRIM_SPRITE, false, false, false, true, false, true, false, false};
                    b.vertices[0] = {x0, y0, 100.0, 140, 90, 60, cases[i].srcA};
                    b.vertices[1] = {x0 + 40.0f, y0 + 40.0f, 100.0, 140, 90, 60, cases[i].srcA};
                    vk.Submit(b);
                    cpu.Submit(b);
                }
                PresentationFrame fVk = vk.Present(req);
                PresentationFrame fCpu = cpu.Present(req);
                t.IsTrue(static_cast<bool>(fVk) && static_cast<bool>(fCpu), "C > 1.0 untextured frames should present");
                for (size_t i = 0u; i < cases.size(); ++i)
                {
                    const uint32_t lx = 25u + static_cast<uint32_t>(i % 10u) * 50u;
                    const uint32_t ly = 25u + static_cast<uint32_t>(i / 10u) * 50u;
                    const size_t iVk = (static_cast<size_t>(ly * 2u + 1u) * fVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                    const size_t iCpu = (static_cast<size_t>(ly) * fCpu.width + static_cast<size_t>(lx)) * 4u;
                    for (int ch = 0; ch < 3; ++ch)
                    {
                        const int diff = std::abs(static_cast<int>(fVk.pixels[iVk + ch]) - static_cast<int>(fCpu.pixels[iCpu + ch]));
                        t.IsTrue(diff <= 2, "C > 1.0 untextured RGB must match CPU within 2 LSB");
                    }
                }
            }

            // Textured tme=1, csel=0 across MODULATE, DECAL, HIGHLIGHT, HIGHLIGHT2, tcc=0
            ctx.frame.psm = GS_PSM_CT32;
            vk.ClearFramebuffer(ctx, 0x40305070u);
            cpu.ClearFramebuffer(ctx, 0x40305070u);
            struct TexCase { uint8_t tcc, tfx, texA, vertA; };
            const std::array<TexCase, 7> texCases = {{
                {1u, 0u, 0xFFu, 0x80u},
                {1u, 0u, 0x80u, 0xFFu},
                {1u, 0u, 0xFFu, 0x40u},
                {1u, 1u, 0xFFu, 0x20u},
                {1u, 3u, 0xFFu, 0x20u},
                {1u, 2u, 0x60u, 0x60u},
                {0u, 0u, 0xFFu, 0x40u}
            }};
            for (size_t ti = 0u; ti < texCases.size(); ++ti)
            {
                const uint32_t tbp = (200u + static_cast<uint32_t>(ti) * 4u) << 5u;
                std::array<uint32_t, 64> tPx{};
                tPx.fill((static_cast<uint32_t>(texCases[ti].texA) << 24u) | 0x00405078u);
                GSTransferCommand up{};
                up.bitbltbuf = {0u, 1u, GS_PSM_CT32, tbp, 1u, GS_PSM_CT32};
                up.trxreg = {8u, 8u};
                up.direction = 0u;
                vk.BeginTransfer(up);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(tPx.data()), static_cast<uint32_t>(tPx.size() * 4u));
                cpu.BeginTransfer(up);
                cpu.UploadImage(reinterpret_cast<const uint8_t *>(tPx.data()), static_cast<uint32_t>(tPx.size() * 4u));
            }
            vk.TextureFlush();
            cpu.TextureFlush();

            for (size_t ti = 0u; ti < texCases.size(); ++ti)
            {
                const uint32_t tbp = (200u + static_cast<uint32_t>(ti) * 4u) << 5u;
                const float x0 = static_cast<float>(ti * 50u + 5u);
                GSPrimitiveBatch b{};
                b.vertexCount = 2u;
                b.state.context = ctx;
                b.state.context.alpha = makeAlpha(0u, 1u, 0u, 1u, 0x40u); // (0,1,0,1)
                b.state.context.tex0 = {tbp, 1u, GS_PSM_CT32, 3u, 3u, texCases[ti].tcc, texCases[ti].tfx, 0u, 0u, 0u, 0u, 0u};
                b.state.context.clamp = 5ull;
                b.state.textureWidth = 8;
                b.state.textureHeight = 8;
                b.state.prim = {GS_PRIM_SPRITE, false, true, false, true, false, true, false, false};
                b.vertices[0] = {x0, 10.0f, 100.0, 160, 110, 70, texCases[ti].vertA, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                b.vertices[1] = {x0 + 40.0f, 50.0f, 100.0, 160, 110, 70, texCases[ti].vertA, 1.0f, 0.0f, 0.0f, 8u << 4u, 8u << 4u, 0u};
                vk.Submit(b);
                cpu.Submit(b);
            }
            PresentationFrame fTexVk = vk.Present(req);
            PresentationFrame fTexCpu = cpu.Present(req);
            for (size_t ti = 0u; ti < texCases.size(); ++ti)
            {
                const uint32_t lx = static_cast<uint32_t>(ti * 50u + 25u);
                const uint32_t ly = 30u;
                const size_t iVk = (static_cast<size_t>(ly * 2u + 1u) * fTexVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                const size_t iCpu = (static_cast<size_t>(ly) * fTexCpu.width + static_cast<size_t>(lx)) * 4u;
                for (int ch = 0; ch < 3; ++ch)
                {
                    const int diff = std::abs(static_cast<int>(fTexVk.pixels[iVk + ch]) - static_cast<int>(fTexCpu.pixels[iCpu + ch]));
                    t.IsTrue(diff <= 2, "C > 1.0 textured RGB must match CPU within 2 LSB");
                }
            }

            // lastFast transition: consecutive identical-state (0,1,0,1) sprites & triangles with v.a = 0x80 then 0xFF
            vk.ClearFramebuffer(ctx, 0x40305070u);
            cpu.ClearFramebuffer(ctx, 0x40305070u);
            GSPrimitiveBatch lfSpr{};
            lfSpr.vertexCount = 2u;
            lfSpr.state.context = ctx;
            lfSpr.state.context.alpha = makeAlpha(0u, 1u, 0u, 1u, 0x40u);
            lfSpr.state.prim = {GS_PRIM_SPRITE, false, false, false, true, false, true, false, false};
            lfSpr.vertices[0] = {10.0f, 10.0f, 100.0, 140, 90, 60, 0x80u};
            lfSpr.vertices[1] = {50.0f, 50.0f, 100.0, 140, 90, 60, 0x80u};
            vk.Submit(lfSpr); cpu.Submit(lfSpr);
            lfSpr.vertices[0].x = 60.0f; lfSpr.vertices[1].x = 100.0f; lfSpr.vertices[1].a = 0xFFu;
            vk.Submit(lfSpr); cpu.Submit(lfSpr);

            GSPrimitiveBatch lfTri{};
            lfTri.vertexCount = 3u;
            lfTri.state.context = ctx;
            lfTri.state.context.alpha = makeAlpha(0u, 1u, 0u, 1u, 0x40u);
            lfTri.state.prim = {GS_PRIM_TRIANGLE, false, false, false, true, false, true, false, false};
            lfTri.vertices[0] = {120.0f, 10.0f, 100.0, 140, 90, 60, 0x80u};
            lfTri.vertices[1] = {170.0f, 10.0f, 100.0, 140, 90, 60, 0x80u};
            lfTri.vertices[2] = {120.0f, 60.0f, 100.0, 140, 90, 60, 0x80u};
            vk.Submit(lfTri); cpu.Submit(lfTri);
            lfTri.vertices[0].x = 180.0f; lfTri.vertices[1].x = 230.0f; lfTri.vertices[2].x = 180.0f; lfTri.vertices[2].a = 0xFFu;
            vk.Submit(lfTri); cpu.Submit(lfTri);

            PresentationFrame fLfVk = vk.Present(req);
            PresentationFrame fLfCpu = cpu.Present(req);
            for (uint32_t lx : {30u, 80u, 130u, 190u})
            {
                const size_t iVk = (static_cast<size_t>(20u * 2u + 1u) * fLfVk.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                const size_t iCpu = (static_cast<size_t>(20u) * fLfCpu.width + static_cast<size_t>(lx)) * 4u;
                for (int ch = 0; ch < 3; ++ch)
                {
                    t.IsTrue(std::abs(static_cast<int>(fLfVk.pixels[iVk + ch]) - static_cast<int>(fLfCpu.pixels[iCpu + ch])) <= 2,
                             "lastFast 0x80 -> 0xFF transition must match CPU");
                }
            }

            // CT24 c==1 with fix=0xFF in alphaReg must ignore fix=0xFF and use 1.0f
            ctx.frame = {250u, 10u, GS_PSM_CT24, 0u};
            vk.ClearFramebuffer(ctx, 0x00402010u);
            cpu.ClearFramebuffer(ctx, 0x00402010u);
            GSPrimitiveBatch b24{};
            b24.vertexCount = 2u;
            b24.state.context = ctx;
            b24.state.context.alpha = makeAlpha(0u, 1u, 1u, 1u, 0xFFu); // c==1 DST_ALPHA with fix=0xFF
            b24.state.prim = {GS_PRIM_SPRITE, false, false, false, true, false, true, false, false};
            b24.vertices[0] = {10.0f, 10.0f, 100.0, 200, 100, 50, 0x20u};
            b24.vertices[1] = {50.0f, 50.0f, 100.0, 200, 100, 50, 0x20u};
            vk.Submit(b24);
            cpu.Submit(b24);
            const uint32_t vk24 = vk.ReadVram(GS_PSM_CT24, 250u << 5u, 10u, 25u, 25u);
            const uint32_t cpu24 = cpu.ReadVram(GS_PSM_CT24, 250u << 5u, 10u, 25u, 25u);
            for (int sh : {0, 8, 16})
            {
                t.IsTrue(std::abs(static_cast<int>((vk24 >> sh) & 0xFFu) - static_cast<int>((cpu24 >> sh) & 0xFFu)) <= 2,
                         "CT24 DST_ALPHA c==1 with fix=0xFF must use 1.0f and match CPU");
            }
        });

        tc.Run("Vulkan exactCt overlapping RT-B/RT-A, tbw!=fbw stride, and height mismatch parity vs CPU", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx{};
            ctx.zbuf = {400u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);

            // 1. Overlapping RT-B (fbp=5, fbw=4) over RT-A (fbp=0, fbw=10)
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            vk.ClearFramebuffer(ctx, 0x80FF0000u); // Blue
            cpu.ClearFramebuffer(ctx, 0x80FF0000u);

            GSContext ctxB = ctx;
            ctxB.frame = {5u, 4u, GS_PSM_CT32, 0u};
            ctxB.scissor = {0u, 255u, 0u, 255u};
            GSPrimitiveBatch sprB{};
            sprB.vertexCount = 2u;
            sprB.state.context = ctxB;
            sprB.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            sprB.vertices[0] = {20.0f, 10.0f, 100.0, 230, 20, 20, 128}; // Red
            sprB.vertices[1] = {60.0f, 50.0f, 100.0, 230, 20, 20, 128};
            vk.Submit(sprB);
            cpu.Submit(sprB);

            GSContext dstCtx = ctx;
            dstCtx.frame = {200u, 10u, GS_PSM_CT32, 0u};
            vk.ClearFramebuffer(dstCtx, 0x80000000u);
            cpu.ClearFramebuffer(dstCtx, 0x80000000u);
            GSPrimitiveBatch sampA{};
            sampA.vertexCount = 2u;
            sampA.state.context = dstCtx;
            sampA.state.context.tex0 = {0u, 10u, GS_PSM_CT32, 9u, 7u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            sampA.state.context.clamp = 5ull;
            sampA.state.textureWidth = 512;
            sampA.state.textureHeight = 128;
            sampA.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            sampA.vertices[0] = {0.0f, 0.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            sampA.vertices[1] = {512.0f, 128.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 512u << 4u, 128u << 4u, 0u};
            vk.Submit(sampA);
            cpu.Submit(sampA);
            const uint32_t vkOv = vk.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 340u, 20u);
            const uint32_t cpuOv = cpu.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 340u, 20u);
            t.IsTrue((vkOv & 0xFFFFFFu) == (cpuOv & 0xFFFFFFu) && (vkOv & 0xFFu) >= 200u,
                     "Overlapping RT-B (fbp=5) must be visible when sampling RT-A (tbp0=0)");

            // 2. Stride mismatch: RT-A (fbp=0, fbw=10) sampled with tbw=4
            vk.Reset();
            cpu.Reset();
            vk.ClearFramebuffer(ctx, 0x80FF0000u);
            cpu.ClearFramebuffer(ctx, 0x80FF0000u);
            GSPrimitiveBatch sprG{};
            sprG.vertexCount = 2u;
            sprG.state.context = ctx;
            sprG.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            sprG.vertices[0] = {256.0f, 0.0f, 100.0, 20, 230, 20, 128}; // Green in pages 4..5
            sprG.vertices[1] = {384.0f, 32.0f, 100.0, 20, 230, 20, 128};
            vk.Submit(sprG);
            cpu.Submit(sprG);

            vk.ClearFramebuffer(dstCtx, 0x80000000u);
            cpu.ClearFramebuffer(dstCtx, 0x80000000u);
            GSPrimitiveBatch sampStride = sampA;
            sampStride.state.context.tex0 = {0u, 4u, GS_PSM_CT32, 8u, 6u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            sampStride.state.textureWidth = 256;
            sampStride.state.textureHeight = 64;
            sampStride.vertices[1] = {256.0f, 64.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 256u << 4u, 64u << 4u, 0u};
            vk.Submit(sampStride);
            cpu.Submit(sampStride);
            const uint32_t vkSt = vk.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 80u, 40u);
            const uint32_t cpuSt = cpu.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 80u, 40u);
            t.IsTrue((vkSt & 0xFFFFFFu) == (cpuSt & 0xFFFFFFu) && ((vkSt >> 8u) & 0xFFu) >= 200u,
                     "exactCt tbw!=fbw stride mismatch must sync and match CPU");

            // 3. Height mismatch: RT-A drawnMaxY=64 (fbp=0, fbw=10) + RT-B (fbp=20, fbw=10) sampled as 512x128
            vk.Reset();
            cpu.Reset();
            GSContext ctxH = ctx;
            ctxH.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctxH.scissor = {0u, 639u, 0u, 63u};
            vk.ClearFramebuffer(ctxH, 0x80FF0000u); // Blue
            cpu.ClearFramebuffer(ctxH, 0x80FF0000u);

            GSContext ctxHB = ctxH;
            ctxHB.frame = {20u, 10u, GS_PSM_CT32, 0u};
            vk.ClearFramebuffer(ctxHB, 0x800000FFu); // Red
            cpu.ClearFramebuffer(ctxHB, 0x800000FFu);

            vk.ClearFramebuffer(dstCtx, 0x80000000u);
            cpu.ClearFramebuffer(dstCtx, 0x80000000u);
            vk.Submit(sampA);
            cpu.Submit(sampA);
            const uint32_t vkTop = vk.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 50u, 20u);
            const uint32_t cpuTop = cpu.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 50u, 20u);
            const uint32_t vkBot = vk.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 50u, 80u);
            const uint32_t cpuBot = cpu.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 50u, 80u);
            t.IsTrue((vkTop & 0xFFFFFFu) == (cpuTop & 0xFFFFFFu) && ((vkTop >> 16u) & 0xFFu) >= 200u,
                     "Height mismatch top row must match RT-A blue");
            t.IsTrue((vkBot & 0xFFFFFFu) == (cpuBot & 0xFFFFFFu) && (vkBot & 0xFFu) >= 200u,
                     "Height mismatch row y=80 must reflect RT-B red matching CPU");
        });

        tc.Run("Vulkan DrawSprite sub-pixel <1px rasterization parity at 1x, 2x, 4x vs CPU", [](TestCase &t)
        {
            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx{};
            ctx.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx.zbuf = {140u, GS_PSM_Z24, false};
            ctx.scissor = {0u, 639u, 0u, 447u};
            ctx.test = (1ull << 16u) | (1ull << 17u);

            struct SubSpr { float x0, y0, x1, y1; uint32_t px, py; };
            const std::array<SubSpr, 6> sprites = {{
                {10.2f, 10.2f, 10.4f, 10.4f, 10u, 10u},
                {20.6f, 20.6f, 20.8f, 20.8f, 21u, 21u},
                {30.4f, 30.4f, 30.6f, 30.6f, 30u, 30u},
                {40.0f, 40.0f, 40.0f, 40.0f, 40u, 40u},
                {50.2f, 50.2f, 50.4f, 50.4f, 50u, 50u},
                {60.2f, 60.2f, 60.4f, 60.4f, 60u, 60u}
            }};

            cpu.ClearFramebuffer(ctx, 0xFF101010u);
            for (const auto &s : sprites)
            {
                GSPrimitiveBatch b{};
                b.vertexCount = 2u;
                b.state.context = ctx;
                b.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                b.vertices[0] = {s.x0, s.y0, 100.0, 220, 40, 30, 128};
                b.vertices[1] = {s.x1, s.y1, 100.0, 220, 40, 30, 128};
                cpu.Submit(b);
            }
            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (0ull) | (10ull << 9u);
            req.display1 = ((639ull) << 32u) | ((447ull) << 44u);
            PresentationFrame fCpu = cpu.Present(req);

            for (uint32_t sc : {1u, 2u, 4u})
            {
                GSVulkanBackend vk(sc);
                t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
                if (!vk.isReady())
                    return;
                std::fill(vramVk.begin(), vramVk.end(), 0u);
                vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
                vk.ClearFramebuffer(ctx, 0xFF101010u);
                for (const auto &s : sprites)
                {
                    GSPrimitiveBatch b{};
                    b.vertexCount = 2u;
                    b.state.context = ctx;
                    b.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                    b.vertices[0] = {s.x0, s.y0, 100.0, 220, 40, 30, 128};
                    b.vertices[1] = {s.x1, s.y1, 100.0, 220, 40, 30, 128};
                    vk.Submit(b);
                }
                PresentationFrame fVk = vk.Present(req);
                for (const auto &s : sprites)
                {
                    const uint32_t vkPx = vk.ReadVram(GS_PSM_CT32, 0u, 10u, s.px, s.py);
                    const uint32_t cpuPx = cpu.ReadVram(GS_PSM_CT32, 0u, 10u, s.px, s.py);
                    t.IsTrue((vkPx & 0xFFFFFFu) == (cpuPx & 0xFFFFFFu) && (vkPx & 0xFFu) >= 200u,
                             "Sub-pixel <1px DrawSprite ReadVram must match CPU");
                    const size_t iVk = (static_cast<size_t>(s.py * sc) * fVk.width + static_cast<size_t>(s.px * sc)) * 4u;
                    const size_t iCpu = (static_cast<size_t>(s.py) * fCpu.width + static_cast<size_t>(s.px)) * 4u;
                    t.IsTrue(fVk.pixels[iVk] == fCpu.pixels[iCpu] &&
                             fVk.pixels[iVk + 1u] == fCpu.pixels[iCpu + 1u] &&
                             fVk.pixels[iVk + 2u] == fCpu.pixels[iCpu + 2u],
                             "Sub-pixel <1px DrawSprite Present must match CPU at 1x/2x/4x");
                }
                t.IsTrue((vk.ReadVram(GS_PSM_CT32, 0u, 10u, 20u, 20u) & 0xFFu) <= 30u,
                         "Sub-pixel sprite (20.6..20.8) must snap to (21,21) and not light (20,20)");
            }
        });

        tc.Run("Vulkan alternating fbw=4 <-> fbw=2 on fbp=448 parity vs CPU", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctx4{};
            ctx4.frame = {448u, 4u, GS_PSM_CT32, 0u};
            ctx4.zbuf = {400u, GS_PSM_Z24, false};
            ctx4.scissor = {0u, 255u, 0u, 255u};
            ctx4.test = (1ull << 16u) | (1ull << 17u);

            GSContext ctx2 = ctx4;
            ctx2.frame = {448u, 2u, GS_PSM_CT32, 0u};
            ctx2.scissor = {0u, 127u, 0u, 127u};

            // Cycle 1: Draw (448, 4) -> full-overwrite (448, 2) -> partial-blend (448, 2)
            GSPrimitiveBatch b4{};
            b4.vertexCount = 2u;
            b4.state.context = ctx4;
            b4.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            b4.vertices[0] = {0.0f, 0.0f, 100.0, 20, 40, 220, 128}; // Blue
            b4.vertices[1] = {256.0f, 256.0f, 100.0, 20, 40, 220, 128};
            vk.Submit(b4); cpu.Submit(b4);

            GSPrimitiveBatch b2Full{};
            b2Full.vertexCount = 2u;
            b2Full.state.context = ctx2;
            b2Full.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            b2Full.vertices[0] = {0.0f, 0.0f, 100.0, 40, 200, 40, 128}; // Green
            b2Full.vertices[1] = {128.0f, 128.0f, 100.0, 40, 200, 40, 128};
            vk.Submit(b2Full); cpu.Submit(b2Full);

            GSPrimitiveBatch b2Blend{};
            b2Blend.vertexCount = 2u;
            b2Blend.state.context = ctx2;
            b2Blend.state.context.alpha = 0x44ull; // (0,1,0,1)
            b2Blend.state.prim = {GS_PRIM_SPRITE, false, false, false, true, false, true, false, false};
            b2Blend.vertices[0] = {16.0f, 16.0f, 100.0, 220, 20, 20, 0x40u}; // 50% Red over Green
            b2Blend.vertices[1] = {64.0f, 64.0f, 100.0, 220, 20, 20, 0x40u};
            vk.Submit(b2Blend); cpu.Submit(b2Blend);

            GSPresentationRequest req{};
            req.pmode = 0x1ull;
            req.dispfb1 = (448ull) | (2ull << 9u);
            req.display1 = ((127ull) << 32u) | ((127ull) << 44u);
            PresentationFrame fVk1 = vk.Present(req);
            PresentationFrame fCpu1 = cpu.Present(req);
            const uint32_t cpuStride1 = std::max<uint32_t>(fCpu1.width, 640u);
            for (uint32_t lx : {8u, 32u, 96u})
            {
                const size_t iVk = (static_cast<size_t>(lx * 2u + 1u) * fVk1.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                const size_t iCpu = (static_cast<size_t>(lx) * cpuStride1 + static_cast<size_t>(lx)) * 4u;
                for (int ch = 0; ch < 3; ++ch)
                {
                    t.IsTrue(std::abs(static_cast<int>(fVk1.pixels[iVk + ch]) - static_cast<int>(fCpu1.pixels[iCpu + ch])) <= 2,
                             "Alternating fbw=4 -> fbw=2 Present must match CPU");
                }
                t.IsTrue(vk.ReadVram(GS_PSM_CT32, 448u << 5u, 2u, lx, lx) == cpu.ReadVram(GS_PSM_CT32, 448u << 5u, 2u, lx, lx),
                         "Alternating fbw=4 -> fbw=2 ReadVram must match CPU");
            }

            // Cycle 2: Draw dirty (448, 4) -> partial-blend (448, 2) directly on top without full overwrite
            vk.Submit(b4); cpu.Submit(b4);
            vk.Submit(b2Blend); cpu.Submit(b2Blend);

            PresentationFrame fVk2 = vk.Present(req);
            PresentationFrame fCpu2 = cpu.Present(req);
            const uint32_t cpuStride2 = std::max<uint32_t>(fCpu2.width, 640u);
            for (uint32_t lx : {8u, 32u, 96u})
            {
                const size_t iVk = (static_cast<size_t>(lx * 2u + 1u) * fVk2.width + static_cast<size_t>(lx * 2u + 1u)) * 4u;
                const size_t iCpu = (static_cast<size_t>(lx) * cpuStride2 + static_cast<size_t>(lx)) * 4u;
                for (int ch = 0; ch < 3; ++ch)
                {
                    t.IsTrue(std::abs(static_cast<int>(fVk2.pixels[iVk + ch]) - static_cast<int>(fCpu2.pixels[iCpu + ch])) <= 2,
                             "Partial-blend (448,2) onto dirty (448,4) must composite accurately");
                }
            }
            const uint32_t vkEdge4 = vk.ReadVram(GS_PSM_CT32, 448u << 5u, 4u, 200u, 200u);
            const uint32_t cpuEdge4 = cpu.ReadVram(GS_PSM_CT32, 448u << 5u, 4u, 200u, 200u);
            t.IsTrue((vkEdge4 & 0xFFFFFFu) == (cpuEdge4 & 0xFFFFFFu),
                     "Non-overwritten pages of (448,4) must remain preserved");
        });

        tc.Run("Vulkan wrapped TEX0 UV sub-rect non-aliasing parity vs CPU", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            // Dirty RT at fbp=0, fbw=10
            GSContext ctx0{};
            ctx0.frame = {0u, 10u, GS_PSM_CT32, 0u};
            ctx0.zbuf = {140u, GS_PSM_Z24, false};
            ctx0.scissor = {0u, 639u, 0u, 447u};
            ctx0.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(ctx0, 0x80FF2010u); // Blue
            cpu.ClearFramebuffer(ctx0, 0x80FF2010u);

            // Upload FMV-like 642x450 texture into tbp0=5120 (page 160), tbw=12
            std::vector<uint32_t> fmvPx(642u * 450u, 0x802030E0u); // Red
            GSTransferCommand up{};
            up.bitbltbuf = {0u, 12u, GS_PSM_CT32, 5120u, 12u, GS_PSM_CT32};
            up.trxreg = {642u, 450u};
            up.direction = 0u;
            vk.BeginTransfer(up);
            vk.UploadImage(reinterpret_cast<const uint8_t *>(fmvPx.data()), static_cast<uint32_t>(fmvPx.size() * 4u));
            cpu.BeginTransfer(up);
            cpu.UploadImage(reinterpret_cast<const uint8_t *>(fmvPx.data()), static_cast<uint32_t>(fmvPx.size() * 4u));
            vk.TextureFlush();
            cpu.TextureFlush();

            // Sample with 1024x1024 TEX0 (tw=10, th=10), fst=1 over [0.5, 640.5] x [0.5, 448.5] into fbp=350
            GSContext ctxOut = ctx0;
            ctxOut.frame = {350u, 10u, GS_PSM_CT32, 0u};
            vk.ClearFramebuffer(ctxOut, 0x80000000u);
            cpu.ClearFramebuffer(ctxOut, 0x80000000u);

            GSPrimitiveBatch b{};
            b.vertexCount = 2u;
            b.state.context = ctxOut;
            b.state.context.tex0 = {5120u, 12u, GS_PSM_CT32, 10u, 10u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            b.state.context.clamp = 0ull; // REPEAT with UVs inside [0, 1024)
            b.state.textureWidth = 1024;
            b.state.textureHeight = 1024;
            b.state.linearFilter = true;
            b.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            b.vertices[0] = {0.0f, 0.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, 8u, 8u, 0u};
            b.vertices[1] = {640.0f, 448.0f, 100.0, 128, 128, 128, 128, 1.0f, 0.0f, 0.0f, static_cast<uint16_t>(640u * 16u + 8u), static_cast<uint16_t>(448u * 16u + 8u), 0u};
            vk.Submit(b);
            cpu.Submit(b);

            const uint32_t vkOut = vk.ReadVram(GS_PSM_CT32, 350u << 5u, 10u, 320u, 224u);
            const uint32_t cpuOut = cpu.ReadVram(GS_PSM_CT32, 350u << 5u, 10u, 320u, 224u);
            t.IsTrue((vkOut & 0xFFFFFFu) == (cpuOut & 0xFFFFFFu) && (vkOut & 0xFFu) >= 200u,
                     "Wrapped TEX0 UV sub-rect output must match CPU red");

            const uint32_t vkRt0 = vk.ReadVram(GS_PSM_CT32, 0u, 10u, 100u, 100u);
            const uint32_t cpuRt0 = cpu.ReadVram(GS_PSM_CT32, 0u, 10u, 100u, 100u);
            t.IsTrue((vkRt0 & 0xFFFFFFu) == (cpuRt0 & 0xFFFFFFu) && ((vkRt0 >> 16u) & 0xFFu) >= 200u,
                     "fbp=0 RT must remain intact without false wrap aliasing");
        });

        tc.Run("Vulkan coalesced drawOpSeq retirement and sync parity vs CPU", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            GSContext ctxA{};
            ctxA.frame = {0u, 4u, GS_PSM_CT32, 0u};
            ctxA.zbuf = {140u, GS_PSM_Z24, false};
            ctxA.scissor = {0u, 255u, 0u, 127u};
            ctxA.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(ctxA, 0x80101010u);
            cpu.ClearFramebuffer(ctxA, 0x80101010u);

            // 1. lastFast single-pass coalescing: 4 consecutive identical-state sprites
            struct SprCol { float x0, x1; uint8_t r, g, b; uint32_t cx; };
            const std::array<SprCol, 4> sprs = {{
                {0.0f, 16.0f, 220u, 20u, 20u, 8u},
                {16.0f, 32.0f, 20u, 220u, 20u, 24u},
                {32.0f, 48.0f, 20u, 20u, 220u, 40u},
                {48.0f, 64.0f, 220u, 220u, 20u, 56u}
            }};
            for (const auto &s : sprs)
            {
                GSPrimitiveBatch b{};
                b.vertexCount = 2u;
                b.state.context = ctxA;
                b.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                b.vertices[0] = {s.x0, 0.0f, 100.0, s.r, s.g, s.b, 128u};
                b.vertices[1] = {s.x1, 32.0f, 100.0, s.r, s.g, s.b, 128u};
                vk.Submit(b);
                cpu.Submit(b);
            }

            // 2. General emitPass coalescing: 4 consecutive identical-state GS_PRIM_LINE draws (lastFast disabled for lines)
            GSContext ctxB = ctxA;
            ctxB.frame = {10u, 4u, GS_PSM_CT32, 0u};
            vk.ClearFramebuffer(ctxB, 0x80000000u);
            cpu.ClearFramebuffer(ctxB, 0x80000000u);
            for (uint32_t li = 0u; li < 4u; ++li)
            {
                const float y = 10.5f + static_cast<float>(li * 4u);
                GSPrimitiveBatch b{};
                b.vertexCount = 2u;
                b.state.context = ctxB;
                b.state.prim = {GS_PRIM_LINE, false, false, false, false, false, true, false, false};
                b.vertices[0] = {10.5f, y, 100.0, 20u, static_cast<uint8_t>(100u + li * 40u), 230u, 128u};
                b.vertices[1] = {50.5f, y, 100.0, 20u, static_cast<uint8_t>(100u + li * 40u), 230u, 128u};
                vk.Submit(b);
                cpu.Submit(b);
            }

            // 3. General emitPass coalescing on self-sampled triangles (texOverlapsOwnCt forces lastFast.valid = false)
            GSContext ctxC = ctxA;
            ctxC.frame = {20u, 4u, GS_PSM_CT32, 0u};
            vk.ClearFramebuffer(ctxC, 0x80302010u);
            cpu.ClearFramebuffer(ctxC, 0x80302010u);
            vk.Flush();
            for (uint32_t ti = 0u; ti < 3u; ++ti)
            {
                const float x0 = static_cast<float>(ti * 24u);
                GSPrimitiveBatch b{};
                b.vertexCount = 3u;
                b.state.context = ctxC;
                b.state.context.tex0 = {20u << 5u, 4u, GS_PSM_CT32, 8u, 7u, 1u, 0u, 0u, 0u, 0u, 0u, 0u};
                b.state.textureWidth = 256;
                b.state.textureHeight = 128;
                b.state.prim = {GS_PRIM_TRIANGLE, false, true, false, false, false, true, false, false};
                b.vertices[0] = {x0, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                b.vertices[1] = {x0 + 20.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 16u << 4u, 0u, 0u};
                b.vertices[2] = {x0 + 10.0f, 20.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 8u << 4u, 16u << 4u, 0u};
                vk.Submit(b);
                cpu.Submit(b);
            }

            // Sync and verify all coalesced draws retired cleanly
            vk.Sync(GSSyncReason::LocalToHost);
            cpu.Sync(GSSyncReason::LocalToHost);
            for (const auto &s : sprs)
            {
                t.IsTrue(vk.ReadVram(GS_PSM_CT32, 0u, 4u, s.cx, 16u) == cpu.ReadVram(GS_PSM_CT32, 0u, 4u, s.cx, 16u),
                         "Coalesced lastFast sprite ReadVram must match CPU");
            }
            for (uint32_t li = 0u; li < 4u; ++li)
            {
                const uint32_t ly = 10u + li * 4u;
                t.IsTrue(vk.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 30u, ly) == cpu.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 30u, ly),
                         "Coalesced emitPass line ReadVram must match CPU");
            }

            // Overwrite sub-rect of fbp=0 from CPU and draw overlapping target fbp=1 -> sample into fbp=200
            std::vector<uint32_t> cyanPatch(16u * 16u, 0x80FFFF00u);
            GSTransferCommand up{};
            up.bitbltbuf = {0u, 4u, GS_PSM_CT32, 0u, 4u, GS_PSM_CT32};
            up.trxreg = {16u, 16u};
            up.direction = 0u;
            vk.BeginTransfer(up);
            vk.UploadImage(reinterpret_cast<const uint8_t *>(cyanPatch.data()), static_cast<uint32_t>(cyanPatch.size() * 4u));
            cpu.BeginTransfer(up);
            cpu.UploadImage(reinterpret_cast<const uint8_t *>(cyanPatch.data()), static_cast<uint32_t>(cyanPatch.size() * 4u));
            vk.TextureFlush();
            cpu.TextureFlush();

            GSContext ctxOverlap = ctxA;
            ctxOverlap.frame = {4u, 4u, GS_PSM_CT32, 0u}; // overlaps fbp=0 page 4 (y=32..63)
            GSPrimitiveBatch bOv{};
            bOv.vertexCount = 2u;
            bOv.state.context = ctxOverlap;
            bOv.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            bOv.vertices[0] = {0.0f, 0.0f, 100.0, 230u, 20u, 230u, 128u};
            bOv.vertices[1] = {64.0f, 32.0f, 100.0, 230u, 20u, 230u, 128u};
            vk.Submit(bOv);
            cpu.Submit(bOv);

            GSContext ctxOut = ctxA;
            ctxOut.frame = {200u, 10u, GS_PSM_CT32, 0u};
            ctxOut.scissor = {0u, 639u, 0u, 447u};
            vk.ClearFramebuffer(ctxOut, 0x80000000u);
            cpu.ClearFramebuffer(ctxOut, 0x80000000u);
            GSPrimitiveBatch bSamp{};
            bSamp.vertexCount = 2u;
            bSamp.state.context = ctxOut;
            bSamp.state.context.tex0 = {0u, 4u, GS_PSM_CT32, 8u, 7u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            bSamp.state.context.clamp = 5ull;
            bSamp.state.textureWidth = 256;
            bSamp.state.textureHeight = 128;
            bSamp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            bSamp.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            bSamp.vertices[1] = {256.0f, 128.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 256u << 4u, 128u << 4u, 0u};
            vk.Submit(bSamp);
            cpu.Submit(bSamp);

            t.IsTrue(vk.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 8u, 8u) == cpu.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 8u, 8u),
                     "Post-retirement UploadImage patch sampled from fbp=0 must match CPU");
            t.IsTrue(vk.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 56u, 8u) == cpu.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 56u, 8u),
                     "Post-retirement coalesced sprite pixel sampled from fbp=0 must match CPU");
            t.IsTrue(vk.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 8u, 40u) == cpu.ReadVram(GS_PSM_CT32, 200u << 5u, 10u, 8u, 40u),
                     "Overlapping target fbp=4 sampled via fbp=0 must match CPU");

            // 4. Eviction stress after coalesced draws + Sync across >64 targets
            vk.Reset();
            cpu.Reset();
            for (uint32_t tIdx = 0u; tIdx < 68u; ++tIdx)
            {
                GSContext ctxEv{};
                ctxEv.frame = {tIdx * 2u, 1u, GS_PSM_CT32, 0u};
                ctxEv.zbuf = {400u, GS_PSM_Z24, false};
                ctxEv.scissor = {0u, 63u, 0u, 31u};
                ctxEv.test = (1ull << 16u) | (1ull << 17u);
                for (uint32_t dIdx = 0u; dIdx < 3u; ++dIdx)
                {
                    GSPrimitiveBatch bd{};
                    bd.vertexCount = 2u;
                    bd.state.context = ctxEv;
                    bd.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                    bd.vertices[0] = {static_cast<float>(dIdx * 16u), 0.0f, 100.0, static_cast<uint8_t>(40u + tIdx * 2u), 120u, 200u, 128u};
                    bd.vertices[1] = {static_cast<float>(dIdx * 16u + 16u), 16.0f, 100.0, static_cast<uint8_t>(40u + tIdx * 2u), 120u, 200u, 128u};
                    vk.Submit(bd);
                    cpu.Submit(bd);
                }
                if ((tIdx % 16u) == 15u)
                {
                    vk.Sync(GSSyncReason::LocalToHost);
                    cpu.Sync(GSSyncReason::LocalToHost);
                }
            }
            t.IsTrue(vk.ReadVram(GS_PSM_CT32, 0u, 1u, 40u, 8u) == cpu.ReadVram(GS_PSM_CT32, 0u, 1u, 40u, 8u),
                     "Coalesced target 0 after >64 target eviction cycle must match CPU");
            t.IsTrue(vk.ReadVram(GS_PSM_CT32, 134u << 5u, 1u, 40u, 8u) == cpu.ReadVram(GS_PSM_CT32, 134u << 5u, 1u, 40u, 8u),
                     "Coalesced target 67 after >64 target eviction cycle must match CPU");
        });

        tc.Run("Vulkan REGION_CLAMP UV sub-rect clamping parity vs CPU", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            auto uploadBlock = [&](uint32_t dbp, uint32_t dbw, uint32_t w, uint32_t h, uint32_t rgba)
            {
                std::vector<uint32_t> px(w * h, rgba);
                GSTransferCommand up{};
                up.bitbltbuf = {0u, static_cast<uint8_t>(dbw), GS_PSM_CT32, dbp, static_cast<uint8_t>(dbw), GS_PSM_CT32};
                up.trxreg = {static_cast<uint16_t>(w), static_cast<uint16_t>(h)};
                up.direction = 0u;
                vk.BeginTransfer(up);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(px.data()), static_cast<uint32_t>(px.size() * 4u));
                cpu.BeginTransfer(up);
                cpu.UploadImage(reinterpret_cast<const uint8_t *>(px.data()), static_cast<uint32_t>(px.size() * 4u));
                vk.TextureFlush();
                cpu.TextureFlush();
            };

            auto makeClamp = [](uint32_t wmu, uint32_t wmv, uint32_t minU, uint32_t maxU, uint32_t minV, uint32_t maxV) -> uint64_t
            {
                return (static_cast<uint64_t>(wmu & 3u)) |
                       (static_cast<uint64_t>(wmv & 3u) << 2u) |
                       (static_cast<uint64_t>(minU & 0x3FFu) << 4u) |
                       (static_cast<uint64_t>(maxU & 0x3FFu) << 14u) |
                       (static_cast<uint64_t>(minV & 0x3FFu) << 24u) |
                       (static_cast<uint64_t>(maxV & 0x3FFu) << 34u);
            };

            for (bool linear : {false, true})
            {
                // Case B1: v=[0..8] < MINV=32 (MAXV=63) with dirty RT at fbp=1 (y=32..63 green), VRAM fbp=0 (y=0..31 blue)
                vk.Reset();
                cpu.Reset();
                uploadBlock(0u, 1u, 64u, 32u, 0x80FF0000u); // Blue on page 0

                GSContext ctxDirty{};
                ctxDirty.frame = {1u, 1u, GS_PSM_CT32, 0u};
                ctxDirty.zbuf = {140u, GS_PSM_Z24, false};
                ctxDirty.scissor = {0u, 63u, 0u, 31u};
                ctxDirty.test = (1ull << 16u) | (1ull << 17u);
                GSPrimitiveBatch bGreen{};
                bGreen.vertexCount = 2u;
                bGreen.state.context = ctxDirty;
                bGreen.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                bGreen.vertices[0] = {0.0f, 0.0f, 100.0, 0u, 255u, 0u, 128u};
                bGreen.vertices[1] = {64.0f, 32.0f, 100.0, 0u, 255u, 0u, 128u};
                vk.Submit(bGreen);
                cpu.Submit(bGreen);

                GSContext ctxOut{};
                ctxOut.frame = {10u, 4u, GS_PSM_CT32, 0u};
                ctxOut.zbuf = {140u, GS_PSM_Z24, false};
                ctxOut.scissor = {0u, 255u, 0u, 127u};
                ctxOut.test = (1ull << 16u) | (1ull << 17u);
                vk.ClearFramebuffer(ctxOut, 0x80000000u);
                cpu.ClearFramebuffer(ctxOut, 0x80000000u);

                GSPrimitiveBatch bSamp{};
                bSamp.vertexCount = 2u;
                bSamp.state.context = ctxOut;
                bSamp.state.context.tex0 = {0u, 1u, GS_PSM_CT32, 6u, 6u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                bSamp.state.context.clamp = makeClamp(2u, 2u, 0u, 63u, 32u, 63u);
                bSamp.state.textureWidth = 64;
                bSamp.state.textureHeight = 64;
                bSamp.state.linearFilter = linear;
                bSamp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                bSamp.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                bSamp.vertices[1] = {64.0f, 64.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 64u << 4u, 8u << 4u, 0u};
                vk.Submit(bSamp);
                cpu.Submit(bSamp);

                const uint32_t vkB1 = vk.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 32u, 32u);
                const uint32_t cpuB1 = cpu.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 32u, 32u);
                t.IsTrue(vkB1 == cpuB1 && vkB1 == 0x8000FF00u,
                         "REGION_CLAMP Case B1 (v=[0..8] < MINV=32) must sync dirty fbp=1 green matching CPU");

                // Case B2: v=[40..56] > MAXV=31 (MINV=0) with dirty RT at fbp=0 (y=0..31 green), VRAM fbp=1 (y=32..63 blue)
                vk.Reset();
                cpu.Reset();
                uploadBlock(32u, 1u, 64u, 32u, 0x80FF0000u); // Blue on page 1
                ctxDirty.frame = {0u, 1u, GS_PSM_CT32, 0u};
                bGreen.state.context = ctxDirty;
                vk.Submit(bGreen);
                cpu.Submit(bGreen);

                vk.ClearFramebuffer(ctxOut, 0x80000000u);
                cpu.ClearFramebuffer(ctxOut, 0x80000000u);
                bSamp.state.context.clamp = makeClamp(2u, 2u, 0u, 63u, 0u, 31u);
                bSamp.vertices[0].v = 40u << 4u;
                bSamp.vertices[1].v = 56u << 4u;
                vk.Submit(bSamp);
                cpu.Submit(bSamp);

                const uint32_t vkB2 = vk.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 32u, 32u);
                const uint32_t cpuB2 = cpu.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 32u, 32u);
                t.IsTrue(vkB2 == cpuB2 && vkB2 == 0x8000FF00u,
                         "REGION_CLAMP Case B2 (v=[40..56] > MAXV=31) must sync dirty fbp=0 green matching CPU");
            }

            // Case B3: Horizontal REGION_CLAMP + lastFast transition (1st in-bounds, 2nd out-of-bounds clamping to MINU=64)
            vk.Reset();
            cpu.Reset();
            uploadBlock(0u, 2u, 128u, 32u, 0x80FF0000u); // Blue across pages 0..1
            GSContext ctxDirtyU{};
            ctxDirtyU.frame = {1u, 1u, GS_PSM_CT32, 0u};
            ctxDirtyU.zbuf = {140u, GS_PSM_Z24, false};
            ctxDirtyU.scissor = {0u, 63u, 0u, 31u};
            ctxDirtyU.test = (1ull << 16u) | (1ull << 17u);
            GSPrimitiveBatch bGreenU{};
            bGreenU.vertexCount = 2u;
            bGreenU.state.context = ctxDirtyU;
            bGreenU.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            bGreenU.vertices[0] = {0.0f, 0.0f, 100.0, 0u, 255u, 0u, 128u};
            bGreenU.vertices[1] = {64.0f, 32.0f, 100.0, 0u, 255u, 0u, 128u};
            vk.Submit(bGreenU);
            cpu.Submit(bGreenU);

            GSContext ctxOutU{};
            ctxOutU.frame = {10u, 4u, GS_PSM_CT32, 0u};
            ctxOutU.zbuf = {140u, GS_PSM_Z24, false};
            ctxOutU.scissor = {0u, 255u, 0u, 127u};
            ctxOutU.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(ctxOutU, 0x80000000u);
            cpu.ClearFramebuffer(ctxOutU, 0x80000000u);

            GSPrimitiveBatch bU1{};
            bU1.vertexCount = 2u;
            bU1.state.context = ctxOutU;
            bU1.state.context.tex0 = {0u, 2u, GS_PSM_CT32, 7u, 5u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            bU1.state.context.clamp = makeClamp(2u, 2u, 64u, 127u, 0u, 31u);
            bU1.state.textureWidth = 128;
            bU1.state.textureHeight = 32;
            bU1.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            bU1.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 70u << 4u, 0u, 0u};
            bU1.vertices[1] = {32.0f, 32.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 80u << 4u, 32u << 4u, 0u};
            vk.Submit(bU1);
            cpu.Submit(bU1);

            // Second identical-state draw with u=[0..16] (< MINU=64) hits lastFastAllowsBatch
            GSPrimitiveBatch bU2 = bU1;
            bU2.vertices[0] = {32.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            bU2.vertices[1] = {64.0f, 32.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 16u << 4u, 32u << 4u, 0u};
            vk.Submit(bU2);
            cpu.Submit(bU2);

            const uint32_t vkB3a = vk.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 16u, 16u);
            const uint32_t cpuB3a = cpu.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 16u, 16u);
            const uint32_t vkB3b = vk.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 48u, 16u);
            const uint32_t cpuB3b = cpu.ReadVram(GS_PSM_CT32, 10u << 5u, 4u, 48u, 16u);
            t.IsTrue(vkB3a == cpuB3a && vkB3a == 0x8000FF00u,
                     "Horizontal REGION_CLAMP first draw must sync dirty fbp=1 green");
            t.IsTrue(vkB3b == cpuB3b && vkB3b == 0x8000FF00u,
                     "Horizontal REGION_CLAMP lastFast follow-up (u=[0..16] < MINU=64) must match CPU green");
        });

        tc.Run("Vulkan coherency parity for twoPass lastFast, self-sampled triangles, and exactCt undrawn region vs CPU", [](TestCase &t)
        {
            GSVulkanBackend vk(2u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vramVk(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> vramCpu(4u * 1024u * 1024u, 0u);
            vk.Initialize(vramVk.data(), static_cast<uint32_t>(vramVk.size()));
            GSCpuBackend cpu;
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));

            // (a) lastFast.twoPass (ate=1, atst=EQUAL, aref=128, afail=RGB_ONLY) drawMaxY & pendingWritePages growth
            {
                GSContext ctx{};
                ctx.frame = {0u, 4u, GS_PSM_CT32, 0u};
                ctx.zbuf = {140u, GS_PSM_Z24, false};
                ctx.scissor = {0u, 255u, 0u, 255u};
                ctx.test = 1ull | (4ull << 1u) | (128ull << 4u) | (3ull << 12u) | (1ull << 16u) | (1ull << 17u);
                vk.ClearFramebuffer(ctx, 0x80000000u);
                cpu.ClearFramebuffer(ctx, 0x80000000u);

                auto submitTwoPassSprite = [&](float x0, float y0, float x1, float y1)
                {
                    GSPrimitiveBatch b{};
                    b.vertexCount = 2u;
                    b.state.context = ctx;
                    b.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                    b.vertices[0] = {x0, y0, 100.0, 200u, 10u, 10u, 128u};
                    b.vertices[1] = {x1, y1, 100.0, 200u, 10u, 10u, 128u};
                    vk.Submit(b);
                    cpu.Submit(b);
                };

                submitTwoPassSprite(0.0f, 0.0f, 16.0f, 10.0f);     // Establishes lastFast.twoPass with small drawMaxY
                submitTwoPassSprite(0.0f, 200.0f, 32.0f, 220.0f); // Grows into y=200..220 (pages 24..27)

                std::vector<uint32_t> cyanPatch(16u * 16u, 0x80FFFF00u);
                GSTransferCommand up{};
                up.bitbltbuf = {0u, 4u, GS_PSM_CT32, 0u, 4u, GS_PSM_CT32};
                up.trxpos = {0u, 0u, 0u, 200u, 0u};
                up.trxreg = {16u, 16u};
                up.direction = 0u;
                vk.BeginTransfer(up);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(cyanPatch.data()), static_cast<uint32_t>(cyanPatch.size() * 4u));
                cpu.BeginTransfer(up);
                cpu.UploadImage(reinterpret_cast<const uint8_t *>(cyanPatch.data()), static_cast<uint32_t>(cyanPatch.size() * 4u));
                vk.TextureFlush();
                cpu.TextureFlush();

                submitTwoPassSprite(0.0f, 0.0f, 16.0f, 10.0f); // Restores ct->gpuSeq > ct->cpuSeq without touching y=200..220

                GSContext ctxOut{};
                ctxOut.frame = {100u, 4u, GS_PSM_CT32, 0u};
                ctxOut.zbuf = {140u, GS_PSM_Z24, false};
                ctxOut.scissor = {0u, 255u, 0u, 63u};
                ctxOut.test = (1ull << 16u) | (1ull << 17u);
                vk.ClearFramebuffer(ctxOut, 0x80000000u);
                cpu.ClearFramebuffer(ctxOut, 0x80000000u);

                GSPrimitiveBatch bSamp{};
                bSamp.vertexCount = 2u;
                bSamp.state.context = ctxOut;
                bSamp.state.context.tex0 = {0u, 4u, GS_PSM_CT32, 8u, 8u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                bSamp.state.context.clamp = 5ull;
                bSamp.state.textureWidth = 256;
                bSamp.state.textureHeight = 256;
                bSamp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                bSamp.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 200u << 4u, 0u};
                bSamp.vertices[1] = {16.0f, 16.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 16u << 4u, 216u << 4u, 0u};
                vk.Submit(bSamp);
                cpu.Submit(bSamp);

                const uint32_t vkA = vk.ReadVram(GS_PSM_CT32, 100u << 5u, 4u, 8u, 8u);
                const uint32_t cpuA = cpu.ReadVram(GS_PSM_CT32, 100u << 5u, 4u, 8u, 8u);
                t.IsTrue(vkA == cpuA && vkA == 0x80FFFF00u,
                         "lastFast.twoPass grown Y pages must flush before UploadImage and sample cyan matching CPU");
            }

            // (b) Sequential self-sampled GS_PRIM_TRIANGLE (tbp0 == fbp << 5) must not coalesce across draws
            {
                vk.Reset();
                cpu.Reset();

                GSContext ctx{};
                ctx.frame = {0u, 4u, GS_PSM_CT32, 0u};
                ctx.zbuf = {140u, GS_PSM_Z24, false};
                ctx.scissor = {0u, 255u, 0u, 127u};
                ctx.test = (1ull << 16u) | (1ull << 17u);
                vk.ClearFramebuffer(ctx, 0x800000FFu); // Red background
                cpu.ClearFramebuffer(ctx, 0x800000FFu);

                GSPrimitiveBatch bWhite{};
                bWhite.vertexCount = 2u;
                bWhite.state.context = ctx;
                bWhite.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                bWhite.vertices[0] = {32.0f, 32.0f, 100.0, 255u, 255u, 255u, 128u};
                bWhite.vertices[1] = {64.0f, 64.0f, 100.0, 255u, 255u, 255u, 128u};
                vk.Submit(bWhite);
                cpu.Submit(bWhite);

                auto makeSelfTri = [&](float x0, float x1, float xm, uint8_t r, uint8_t g, uint8_t bCol, uint16_t u, uint16_t v)
                {
                    GSPrimitiveBatch b{};
                    b.vertexCount = 3u;
                    b.state.context = ctx;
                    b.state.context.tex0 = {0u, 4u, GS_PSM_CT32, 8u, 7u, 1u, 0u, 0u, 0u, 0u, 0u, 0u};
                    b.state.context.clamp = 5ull;
                    b.state.textureWidth = 256;
                    b.state.textureHeight = 128;
                    b.state.prim = {GS_PRIM_TRIANGLE, false, true, false, false, false, true, false, false};
                    b.vertices[0] = {x0, 0.0f, 100.0, r, g, bCol, 128u, 1.0f, 0.0f, 0.0f, u, v, 0u};
                    b.vertices[1] = {x1, 0.0f, 100.0, r, g, bCol, 128u, 1.0f, 0.0f, 0.0f, u, v, 0u};
                    b.vertices[2] = {xm, 30.0f, 100.0, r, g, bCol, 128u, 1.0f, 0.0f, 0.0f, u, v, 0u};
                    return b;
                };

                // Draw 1: writes green (0x8000FF00) at (16, 10) by modulating white at (48, 48)
                GSPrimitiveBatch b1 = makeSelfTri(0.0f, 40.0f, 20.0f, 0u, 255u, 0u, 48u << 4u, 48u << 4u);
                // Draw 2: identical state, samples (16, 10) and writes to (80, 10)
                GSPrimitiveBatch b2 = makeSelfTri(64.0f, 104.0f, 84.0f, 128u, 128u, 128u, 16u << 4u, 10u << 4u);
                vk.Submit(b1);
                cpu.Submit(b1);
                vk.Submit(b2);
                cpu.Submit(b2);

                const uint32_t vkB = vk.ReadVram(GS_PSM_CT32, 0u, 4u, 80u, 10u);
                const uint32_t cpuB = cpu.ReadVram(GS_PSM_CT32, 0u, 4u, 80u, 10u);
                t.IsTrue(vkB == cpuB && vkB == 0x8000FF00u,
                         "Sequential self-sampled GS_PRIM_TRIANGLE Draw 2 must observe Draw 1 green matching CPU");
            }

            // (c) exactCt [drawnMaxY, allocH) must not skip older synced otherCt overlapping undrawn region
            {
                vk.Reset();
                cpu.Reset();

                GSContext ctxExact{};
                ctxExact.frame = {0u, 4u, GS_PSM_CT32, 0u};
                ctxExact.zbuf = {200u, GS_PSM_Z24, false};
                ctxExact.scissor = {0u, 255u, 0u, 511u};
                ctxExact.test = (1ull << 16u) | (1ull << 17u);

                auto drawExact = [&]()
                {
                    GSPrimitiveBatch b{};
                    b.vertexCount = 2u;
                    b.state.context = ctxExact;
                    b.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                    b.vertices[0] = {0.0f, 0.0f, 100.0, 0u, 0u, 255u, 128u};
                    b.vertices[1] = {256.0f, 448.0f, 100.0, 0u, 0u, 255u, 128u};
                    vk.Submit(b);
                    cpu.Submit(b);
                };
                drawExact(); // exactCt: fbp=0, fbw=4, drawnMaxY=448, allocH=512

                GSContext ctxOther{};
                ctxOther.frame = {56u, 4u, GS_PSM_CT32, 0u};
                ctxOther.zbuf = {200u, GS_PSM_Z24, false};
                ctxOther.scissor = {0u, 255u, 0u, 31u};
                ctxOther.test = (1ull << 16u) | (1ull << 17u);
                GSPrimitiveBatch bOther{};
                bOther.vertexCount = 2u;
                bOther.state.context = ctxOther;
                bOther.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                bOther.vertices[0] = {0.0f, 0.0f, 100.0, 0u, 255u, 0u, 128u};
                bOther.vertices[1] = {256.0f, 32.0f, 100.0, 0u, 255u, 0u, 128u};
                vk.Submit(bOther);
                cpu.Submit(bOther);

                // Sync otherCt to VRAM via T8 sample on fbp=56 (otherCt.gpuSeq <= otherCt.syncedGpuSeq)
                GSContext ctxSync{};
                ctxSync.frame = {120u, 4u, GS_PSM_CT32, 0u};
                ctxSync.zbuf = {200u, GS_PSM_Z24, false};
                ctxSync.scissor = {0u, 255u, 0u, 31u};
                ctxSync.test = (1ull << 16u) | (1ull << 17u);
                GSPrimitiveBatch bSync{};
                bSync.vertexCount = 2u;
                bSync.state.context = ctxSync;
                bSync.state.context.tex0 = {56u << 5u, 4u, GS_PSM_T8, 8u, 5u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                bSync.state.textureWidth = 256;
                bSync.state.textureHeight = 32;
                bSync.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                bSync.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                bSync.vertices[1] = {32.0f, 32.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 32u << 4u, 32u << 4u, 0u};
                vk.Submit(bSync);
                cpu.Submit(bSync);

                // Redraw exactCt in y=0..448 so exactCt.gpuSeq > otherCt.gpuSeq
                drawExact();

                // Sample tbp0=0, tbw=4 at v=[448..480] (undrawn region of exactCt, owned by otherCt in VRAM)
                GSContext ctxOut{};
                ctxOut.frame = {140u, 4u, GS_PSM_CT32, 0u};
                ctxOut.zbuf = {200u, GS_PSM_Z24, false};
                ctxOut.scissor = {0u, 255u, 0u, 63u};
                ctxOut.test = (1ull << 16u) | (1ull << 17u);
                vk.ClearFramebuffer(ctxOut, 0x80000000u);
                cpu.ClearFramebuffer(ctxOut, 0x80000000u);

                GSPrimitiveBatch bSamp{};
                bSamp.vertexCount = 2u;
                bSamp.state.context = ctxOut;
                bSamp.state.context.tex0 = {0u, 4u, GS_PSM_CT32, 8u, 9u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                bSamp.state.context.clamp = 5ull;
                bSamp.state.textureWidth = 256;
                bSamp.state.textureHeight = 512;
                bSamp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                bSamp.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 448u << 4u, 0u};
                bSamp.vertices[1] = {64.0f, 32.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 64u << 4u, 480u << 4u, 0u};
                vk.Submit(bSamp);
                cpu.Submit(bSamp);

                const uint32_t vkC = vk.ReadVram(GS_PSM_CT32, 140u << 5u, 4u, 32u, 16u);
                const uint32_t cpuC = cpu.ReadVram(GS_PSM_CT32, 140u << 5u, 4u, 32u, 16u);
                t.IsTrue(vkC == cpuC && vkC == 0x8000FF00u,
                         "exactCt undrawn [448, 512) must not skip older synced otherCt at fbp=56");
            }

            // (d) exactCt [drawnMaxY, allocH) CPU UploadImage both after exactCt draw and before exactCt creation
            for (int order = 0; order < 2; ++order)
            {
                vk.Reset();
                cpu.Reset();

                GSContext ctxExact{};
                ctxExact.frame = {0u, 4u, GS_PSM_CT32, 0u};
                ctxExact.zbuf = {200u, GS_PSM_Z24, false};
                ctxExact.scissor = {0u, 255u, 0u, 511u};
                ctxExact.test = (1ull << 16u) | (1ull << 17u);

                auto drawExact = [&]()
                {
                    GSPrimitiveBatch b{};
                    b.vertexCount = 2u;
                    b.state.context = ctxExact;
                    b.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                    b.vertices[0] = {0.0f, 0.0f, 100.0, 0u, 0u, 255u, 128u};
                    b.vertices[1] = {256.0f, 448.0f, 100.0, 0u, 0u, 255u, 128u};
                    vk.Submit(b);
                    cpu.Submit(b);
                };

                auto uploadTail = [&]()
                {
                    std::vector<uint32_t> greenTail(64u * 32u, 0x8000FF00u);
                    GSTransferCommand up{};
                    up.bitbltbuf = {0u, 4u, GS_PSM_CT32, 56u << 5u, 4u, GS_PSM_CT32};
                    up.trxpos = {0u, 0u, 0u, 0u, 0u};
                    up.trxreg = {64u, 32u};
                    up.direction = 0u;
                    vk.BeginTransfer(up);
                    vk.UploadImage(reinterpret_cast<const uint8_t *>(greenTail.data()),
                                   static_cast<uint32_t>(greenTail.size() * 4u));
                    cpu.BeginTransfer(up);
                    cpu.UploadImage(reinterpret_cast<const uint8_t *>(greenTail.data()),
                                    static_cast<uint32_t>(greenTail.size() * 4u));
                    vk.TextureFlush();
                    cpu.TextureFlush();
                };

                if (order == 0)
                {
                    drawExact();
                    uploadTail();
                }
                else
                {
                    uploadTail();
                    drawExact();
                }

                GSContext ctxOut{};
                ctxOut.frame = {140u, 4u, GS_PSM_CT32, 0u};
                ctxOut.zbuf = {200u, GS_PSM_Z24, false};
                ctxOut.scissor = {0u, 255u, 0u, 127u};
                ctxOut.test = (1ull << 16u) | (1ull << 17u);
                vk.ClearFramebuffer(ctxOut, 0x80000000u);
                cpu.ClearFramebuffer(ctxOut, 0x80000000u);

                GSPrimitiveBatch bSamp{};
                bSamp.vertexCount = 2u;
                bSamp.state.context = ctxOut;
                bSamp.state.context.tex0 = {0u, 4u, GS_PSM_CT32, 8u, 9u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                bSamp.state.context.clamp = 5ull;
                bSamp.state.textureWidth = 256;
                bSamp.state.textureHeight = 512;
                bSamp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                bSamp.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 400u << 4u, 0u};
                bSamp.vertices[1] = {64.0f, 80.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 64u << 4u, 480u << 4u, 0u};
                vk.Submit(bSamp);
                cpu.Submit(bSamp);

                const uint32_t vkTop = vk.ReadVram(GS_PSM_CT32, 140u << 5u, 4u, 32u, 16u);
                const uint32_t cpuTop = cpu.ReadVram(GS_PSM_CT32, 140u << 5u, 4u, 32u, 16u);
                const uint32_t vkBot = vk.ReadVram(GS_PSM_CT32, 140u << 5u, 4u, 32u, 64u);
                const uint32_t cpuBot = cpu.ReadVram(GS_PSM_CT32, 140u << 5u, 4u, 32u, 64u);
                t.IsTrue(vkTop == cpuTop && vkTop == 0x80FF0000u &&
                             vkBot == cpuBot && vkBot == 0x8000FF00u,
                         order == 0
                             ? "exactCt undrawn [448, 512) must observe CPU UploadImage performed after exactCt draw"
                             : "exactCt undrawn [448, 512) must observe CPU UploadImage performed before exactCt creation");
            }

            // (e) lastFast CT Y-expansion into sampled srcCt (2f-2) and CPU-uploaded VRAM texture pages (2f-3)
            for (int srcMode = 0; srcMode < 2; ++srcMode)
            {
                vk.Reset();
                cpu.Reset();

                if (srcMode == 0)
                {
                    GSContext ctxSrc{};
                    ctxSrc.frame = {4u, 4u, GS_PSM_CT32, 0u};
                    ctxSrc.zbuf = {200u, GS_PSM_Z24, false};
                    ctxSrc.scissor = {0u, 255u, 0u, 31u};
                    ctxSrc.test = (1ull << 16u) | (1ull << 17u);
                    GSPrimitiveBatch bSrc{};
                    bSrc.vertexCount = 2u;
                    bSrc.state.context = ctxSrc;
                    bSrc.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                    bSrc.vertices[0] = {0.0f, 0.0f, 100.0, 255u, 255u, 255u, 128u};
                    bSrc.vertices[1] = {256.0f, 32.0f, 100.0, 255u, 255u, 255u, 128u};
                    vk.Submit(bSrc);
                    cpu.Submit(bSrc);
                }
                else
                {
                    std::vector<uint32_t> whiteTex(256u * 32u, 0x80FFFFFFu);
                    GSTransferCommand up{};
                    up.bitbltbuf = {0u, 4u, GS_PSM_CT32, 4u << 5u, 4u, GS_PSM_CT32};
                    up.trxpos = {0u, 0u, 0u, 0u, 0u};
                    up.trxreg = {256u, 32u};
                    up.direction = 0u;
                    vk.BeginTransfer(up);
                    vk.UploadImage(reinterpret_cast<const uint8_t *>(whiteTex.data()),
                                   static_cast<uint32_t>(whiteTex.size() * 4u));
                    cpu.BeginTransfer(up);
                    cpu.UploadImage(reinterpret_cast<const uint8_t *>(whiteTex.data()),
                                    static_cast<uint32_t>(whiteTex.size() * 4u));
                    vk.TextureFlush();
                    cpu.TextureFlush();
                }

                GSContext ctx{};
                ctx.frame = {0u, 4u, GS_PSM_CT32, 0u};
                ctx.zbuf = {200u, GS_PSM_Z24, false};
                ctx.scissor = {0u, 255u, 0u, 127u};
                ctx.test = (1ull << 16u) | (1ull << 17u);
                ctx.tex0 = {4u << 5u, 4u, GS_PSM_CT32, 8u, 5u, 1u, 0u, 0u, 0u, 0u, 0u, 0u};
                ctx.clamp = 5ull;

                auto submitTexturedRect = [&](float x0, float y0, float x1, float y1, uint8_t r, uint8_t g, uint8_t bCol)
                {
                    GSPrimitiveBatch b{};
                    b.vertexCount = 2u;
                    b.state.context = ctx;
                    b.state.textureWidth = 256;
                    b.state.textureHeight = 32;
                    b.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                    b.vertices[0] = {x0, y0, 100.0, r, g, bCol, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                    b.vertices[1] = {x1, y1, 100.0, r, g, bCol, 128u, 1.0f, 0.0f, 0.0f, 16u << 4u, 16u << 4u, 0u};
                    vk.Submit(b);
                    cpu.Submit(b);
                };

                submitTexturedRect(0.0f, 0.0f, 256.0f, 16.0f, 128u, 128u, 128u);   // Seeds lastFast on ct pages [0, 4)
                submitTexturedRect(0.0f, 32.0f, 256.0f, 64.0f, 0u, 0u, 255u);     // Expands ct into [4, 8) with blue
                submitTexturedRect(0.0f, 64.0f, 64.0f, 96.0f, 128u, 128u, 128u);  // Must sample overwritten blue at tbp0=4<<5

                const uint32_t vkE = vk.ReadVram(GS_PSM_CT32, 0u, 4u, 8u, 72u);
                const uint32_t cpuE = cpu.ReadVram(GS_PSM_CT32, 0u, 4u, 8u, 72u);
                t.IsTrue(vkE == cpuE && vkE == 0x80FF0000u,
                         srcMode == 0
                             ? "lastFast CT Y-expansion into sampled srcCt pages must break coalescing and observe blue"
                             : "lastFast CT Y-expansion into CPU-uploaded VRAM texture pages must break coalescing and observe blue");
            }
        });

        tc.Run("Vulkan MSAA 4x anti-aliasing, live toggle, Mode 7 blend, and Z32 MSAA depth blit", [](TestCase &t)
        {
            GSVulkanBackend vk(2u, 4u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly with MSAA 4x");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));

            const uint32_t maxMsaa = vk.maxMsaaSamples();
            t.IsTrue(maxMsaa >= 1u, "maxMsaaSamples must be >= 1");
            t.IsTrue(vk.msaaSamples() == maxMsaa, "Requested 4x MSAA should activate max supported MSAA");

            // Draw a diagonal white triangle over black background and verify MSAA produces smooth edge coverage when supported
            GSContext ctx{};
            ctx.frame = {0u, 8u, GS_PSM_CT32, 0u};
            ctx.zbuf = {160u, GS_PSM_Z32, false};
            ctx.scissor = {0u, 511u, 0u, 447u};
            ctx.test = (1ull << 16u) | (2ull << 17u); // ZTE=1, ZTST=GEQUAL

            auto renderDiagAndCountPartialEdges = [&](uint32_t samples) -> uint32_t
            {
                vk.setMsaaSamples(samples);
                vk.ClearFramebuffer(ctx, 0x80000000u);
                GSPrimitiveBatch tri{};
                tri.vertexCount = 3u;
                tri.state.context = ctx;
                tri.state.prim = {GS_PRIM_TRIANGLE, false, false, false, false, false, false, false, false};
                tri.vertices[0] = {10.0f, 10.0f, 50000.0, 255u, 255u, 255u, 128u};
                tri.vertices[1] = {110.0f, 35.0f, 50000.0, 255u, 255u, 255u, 128u};
                tri.vertices[2] = {20.0f, 95.0f, 50000.0, 255u, 255u, 255u, 128u};
                vk.Submit(tri);
                vk.Flush();

                GSPresentationRequest req{};
                req.pmode = 1ull;
                req.dispfb1 = 0ull | (8ull << 9u);
                req.display1 = ((255ull) << 32u) | ((127ull) << 44u);
                PresentationFrame frame = vk.Present(req);
                t.IsTrue(frame.width == 512u && frame.height == 256u, "Present at 2x should produce 512x256");
                uint32_t partialEdges = 0u;
                for (size_t i = 0u; i + 3u < frame.pixels.size(); i += 4u)
                {
                    const uint8_t r = frame.pixels[i];
                    if (r > 0u && r < 255u)
                        ++partialEdges;
                }
                return partialEdges;
            };

            const uint32_t edges1x = renderDiagAndCountPartialEdges(1u);
            t.Equals(edges1x, 0u, "1x single-sampled triangle should have zero intermediate anti-aliased edge pixels");
            if (maxMsaa >= 2u)
            {
                const uint32_t edges2x = renderDiagAndCountPartialEdges(2u);
                t.IsTrue(edges2x > 0u, "2x MSAA must produce anti-aliased intermediate coverage pixels on diagonal edges");
            }
            if (maxMsaa >= 4u)
            {
                const uint32_t edges4x = renderDiagAndCountPartialEdges(4u);
                t.IsTrue(edges4x > 0u, "4x MSAA must produce anti-aliased intermediate coverage pixels on diagonal edges");
            }

            // Z32 MSAA depth blit from zbp=160 -> zbp=224 must preserve occlusion exactly
            vk.setMsaaSamples(maxMsaa);
            GSContext zCtx{};
            zCtx.frame = {0u, 8u, GS_PSM_CT32, 0u};
            zCtx.zbuf = {160u, GS_PSM_Z32, false};
            zCtx.scissor = {0u, 255u, 0u, 127u};
            zCtx.test = (1ull << 16u) | (1ull << 17u); // ZTE=1, ZTST=ALWAYS
            vk.ClearFramebuffer(zCtx, 0x80000000u);

            GSPrimitiveBatch zWriter{};
            zWriter.vertexCount = 2u;
            zWriter.state.context = zCtx;
            zWriter.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            zWriter.vertices[0] = {0.0f, 0.0f, 1000000.0, 0u, 255u, 0u, 128u};
            zWriter.vertices[1] = {64.0f, 64.0f, 1000000.0, 0u, 255u, 0u, 128u};
            vk.Submit(zWriter);

            // Copy Z32 depth from zbp=160 -> zbp=224 via GS Z32 sprite blit
            GSPrimitiveBatch zBlit{};
            zBlit.vertexCount = 2u;
            zBlit.state.context.frame = {224u, 8u, GS_PSM_Z32, 0u};
            zBlit.state.context.tex0 = {160u << 5u, 8u, GS_PSM_Z32, 9u, 8u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            zBlit.state.context.scissor = {0u, 255u, 0u, 127u};
            zBlit.state.textureWidth = 512;
            zBlit.state.textureHeight = 256;
            zBlit.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            zBlit.vertices[0] = {0.0f, 0.0f, 0.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            zBlit.vertices[1] = {64.0f, 64.0f, 0.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 64u << 4u, 64u << 4u, 0u};
            vk.Submit(zBlit);

            // Draw into fbp=64 using copied zbp=224 with ZTST=GEQUAL:
            // Behind (z=500000) must be occluded over [0..64, 0..64], visible at [80..120, 0..64]
            GSContext testCtx{};
            testCtx.frame = {64u, 8u, GS_PSM_CT32, 0u};
            testCtx.zbuf = {224u, GS_PSM_Z32, false};
            testCtx.scissor = {0u, 255u, 0u, 127u};
            testCtx.test = (1ull << 16u) | (2ull << 17u); // ZTE=1, ZTST=GEQUAL
            vk.ClearFramebuffer(testCtx, 0x80FF0000u); // Blue background

            GSPrimitiveBatch behind{};
            behind.vertexCount = 2u;
            behind.state.context = testCtx;
            behind.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            behind.vertices[0] = {0.0f, 0.0f, 500000.0, 255u, 0u, 0u, 128u};
            behind.vertices[1] = {120.0f, 64.0f, 500000.0, 255u, 0u, 0u, 128u};
            vk.Submit(behind);

            const uint32_t occludedPx = vk.ReadVram(GS_PSM_CT32, 64u << 5u, 8u, 32u, 32u);
            const uint32_t visiblePx = vk.ReadVram(GS_PSM_CT32, 64u << 5u, 8u, 96u, 32u);
            t.Equals(occludedPx, 0x80FF0000u, "MSAA Z32 depth blit must occlude geometry behind copied depth");
            t.Equals(visiblePx, 0x800000FFu, "MSAA Z32 depth blit must leave uncopied depth regions passable");
        });

        tc.Run("Vulkan anisotropic 21:9 scaleX, texFromTarget REGION_CLAMP, and pipeline cache persistence", [](TestCase &t)
        {
            GSVulkanBackend vk(2u, 4u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));

            t.Equals(vk.scaleFactor(), 2u, "Vertical scaleFactor should be 2");
            t.Equals(vk.horizontalScaleFactor(), 2u, "Default 4:3 horizontalScaleFactor should equal scaleFactor");

            vk.setDisplayAspectRatio(3440.0f / 1440.0f);
            t.Equals(vk.horizontalScaleFactor(), 4u, "21:9 (3440x1440) at 2x scale must expand scaleX to 4");
            vk.setScaleFactor(3u);
            t.Equals(vk.horizontalScaleFactor(), 6u, "21:9 (3440x1440) at 3x scale must expand scaleX to 6");
            vk.setScaleFactor(2u);
            t.Equals(vk.horizontalScaleFactor(), 4u, "Switching back to 2x scale at 21:9 must set scaleX to 4");

            // Render colored half-bars to fbp=0, sample via REGION_CLAMP into fbp=64, and verify Present resolution
            GSContext srcCtx{};
            srcCtx.frame = {0u, 8u, GS_PSM_CT32, 0u};
            srcCtx.zbuf = {160u, GS_PSM_Z24, false};
            srcCtx.scissor = {0u, 511u, 0u, 255u};
            srcCtx.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(srcCtx, 0x8000FF00u); // Green

            GSPrimitiveBatch redHalf{};
            redHalf.vertexCount = 2u;
            redHalf.state.context = srcCtx;
            redHalf.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            redHalf.vertices[0] = {64.0f, 0.0f, 100.0, 255u, 0u, 0u, 128u};
            redHalf.vertices[1] = {128.0f, 64.0f, 100.0, 255u, 0u, 0u, 128u};
            vk.Submit(redHalf);

            GSContext dstCtx{};
            dstCtx.frame = {64u, 8u, GS_PSM_CT32, 0u};
            dstCtx.zbuf = {160u, GS_PSM_Z24, false};
            dstCtx.scissor = {0u, 511u, 0u, 255u};
            dstCtx.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(dstCtx, 0x80000000u);

            // REGION_CLAMP U=[0..63], V=[0..63] with bilinear filtering must stay strictly green (no bleed from red at x=64)
            GSPrimitiveBatch samp{};
            samp.vertexCount = 2u;
            samp.state.context = dstCtx;
            samp.state.context.tex0 = {0u, 8u, GS_PSM_CT32, 9u, 8u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            samp.state.context.clamp = 2ull | (2ull << 2u) | (63ull << 14u) | (63ull << 34u);
            samp.state.textureWidth = 512;
            samp.state.textureHeight = 256;
            samp.state.linearFilter = true;
            samp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            samp.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 56u << 4u, 0u, 0u};
            samp.vertices[1] = {64.0f, 64.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 80u << 4u, 64u << 4u, 0u};
            vk.Submit(samp);

            GSPresentationRequest req{};
            req.pmode = 1ull;
            req.dispfb1 = 64ull | (8ull << 9u);
            req.display1 = ((511ull) << 32u) | ((255ull) << 44u);
            PresentationFrame frame = vk.Present(req);
            t.Equals(frame.width, 512u * 4u, "21:9 2x Present width must use horizontalScaleFactor=4 (2048)");
            t.Equals(frame.height, 256u * 2u, "21:9 2x Present height must use scaleFactor=2 (512)");

            const uint32_t edgePx = vk.ReadVram(GS_PSM_CT32, 64u << 5u, 8u, 60u, 32u);
            t.Equals(edgePx, 0x8000FF00u, "Anisotropic scaleX!=scaleY REGION_CLAMP must not bleed across U=63 boundary");

            // Flush pipeline cache and verify a second backend initializes cleanly with cached pipelines
            vk.flushPipelineCache();
            GSVulkanBackend vkReload(2u, 4u);
            t.IsTrue(vkReload.isReady(), "Second GSVulkanBackend must load disk VkPipelineCache cleanly");
        });

        tc.Run("Vulkan 2-triangle full-quad overwrite, partial-height vramUploadMinY, and overlapping fbw reuse parity", [](TestCase &t)
        {
            GSVulkanBackend vk(2u, 4u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vkVram(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> cpuVram(4u * 1024u * 1024u, 0u);
            GSCpuBackend cpu;
            vk.Initialize(vkVram.data(), static_cast<uint32_t>(vkVram.size()));
            cpu.Initialize(cpuVram.data(), static_cast<uint32_t>(cpuVram.size()));

            auto submitBoth = [&](const GSPrimitiveBatch &b)
            {
                vk.Submit(b);
                cpu.Submit(b);
            };
            auto submitTriQuadBoth = [&](const GSContext &ctx, float w, float h, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
            {
                GSPrimitiveBatch t1{};
                t1.vertexCount = 3u;
                t1.state.context = ctx;
                t1.state.prim = {GS_PRIM_TRISTRIP, false, false, false, false, false, false, false, false};
                t1.vertices[0] = {-0.5f, -0.5f, 100.0, r, g, b, a};
                t1.vertices[1] = {w - 0.5f, -0.5f, 100.0, r, g, b, a};
                t1.vertices[2] = {-0.5f, h - 0.5f, 100.0, r, g, b, a};
                GSPrimitiveBatch t2 = t1;
                t2.vertices[0] = {w - 0.5f, -0.5f, 100.0, r, g, b, a};
                t2.vertices[1] = {-0.5f, h - 0.5f, 100.0, r, g, b, a};
                t2.vertices[2] = {w - 0.5f, h - 0.5f, 100.0, r, g, b, a};
                submitBoth(t1);
                submitBoth(t2);
            };

            // 1) Fill CT_A (fbp=448, fbw=4, 256x256) with Cyan (0x80FFFF00)
            GSContext ctACtx{};
            ctACtx.frame = {448u, 4u, GS_PSM_CT32, 0u};
            ctACtx.zbuf = {320u, GS_PSM_Z24, true};
            ctACtx.scissor = {0u, 255u, 0u, 255u};
            ctACtx.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(ctACtx, 0x80FFFF00u);
            cpu.ClearFramebuffer(ctACtx, 0x80FFFF00u);

            // 2) CPU upload Magenta (0x80FF00FF) over middle band y=128..191 (pages 464..471) of CT_A
            {
                GSTransferCommand cmd{};
                cmd.direction = 0u;
                cmd.bitbltbuf = {0u, 0u, 0u, 448u << 5u, 4u, GS_PSM_CT32};
                cmd.trxpos = {0u, 0u, 0u, 128u, 0u};
                cmd.trxreg = {256u, 64u};
                std::vector<uint32_t> mag(256u * 64u, 0x80FF00FFu);
                vk.BeginTransfer(cmd);
                cpu.BeginTransfer(cmd);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(mag.data()), static_cast<uint32_t>(mag.size() * 4u));
                cpu.UploadImage(reinterpret_cast<const uint8_t *>(mag.data()), static_cast<uint32_t>(mag.size() * 4u));
            }

            // 3) 2-triangle TRISTRIP full-width overwrite of CT_A top half [0..255, 0..127] with Green (0x8000FF00)
            //    This exercises 2-triangle quad pairing + vramUploadMinY=128 deferral.
            GSContext ctAHalf = ctACtx;
            ctAHalf.scissor = {0u, 255u, 0u, 127u};
            submitTriQuadBoth(ctAHalf, 256.0f, 128.0f, 0u, 255u, 0u, 128u);

            // 4) Sample CT_A [0..127] into fbp=0 -> must read Green
            GSContext dst0{};
            dst0.frame = {0u, 4u, GS_PSM_CT32, 0u};
            dst0.zbuf = {320u, GS_PSM_Z24, true};
            dst0.scissor = {0u, 255u, 0u, 127u};
            dst0.test = (1ull << 16u) | (1ull << 17u);
            dst0.tex0 = {448u << 5u, 4u, GS_PSM_CT32, 8u, 7u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            GSPrimitiveBatch sA{};
            sA.vertexCount = 2u;
            sA.state.context = dst0;
            sA.state.textureWidth = 256;
            sA.state.textureHeight = 128;
            sA.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            sA.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
            sA.vertices[1] = {64.0f, 64.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 64u << 4u, 64u << 4u, 0u};
            submitBoth(sA);

            // 5) Overwrite overlapping CT_B (fbp=448, fbw=2, 128x64, pages 448..451) via 2-triangle TRISTRIP with Red
            GSContext ctBCtx{};
            ctBCtx.frame = {448u, 2u, GS_PSM_CT32, 0u};
            ctBCtx.zbuf = {320u, GS_PSM_Z24, true};
            ctBCtx.scissor = {0u, 127u, 0u, 63u};
            ctBCtx.test = (1ull << 16u) | (1ull << 17u);
            submitTriQuadBoth(ctBCtx, 128.0f, 64.0f, 255u, 0u, 0u, 128u);

            // 6) Sample CT_B (tbp=448, tbw=2, 128x64) into fbp=64 -> must read Red directly from CT_B
            GSContext dst1 = dst0;
            dst1.frame = {64u, 4u, GS_PSM_CT32, 0u};
            dst1.tex0 = {448u << 5u, 2u, GS_PSM_CT32, 7u, 6u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            GSPrimitiveBatch sB = sA;
            sB.state.context = dst1;
            sB.state.textureWidth = 128;
            sB.state.textureHeight = 64;
            submitBoth(sB);

            const uint32_t vkSampleA = vk.ReadVram(GS_PSM_CT32, 0u, 4u, 16u, 16u);
            const uint32_t cpuSampleA = cpu.ReadVram(GS_PSM_CT32, 0u, 4u, 16u, 16u);
            t.Equals(vkSampleA, cpuSampleA, "Sampled CT_A top half after 2-triangle quad overwrite must match CPU");
            t.Equals(vkSampleA, 0x8000FF00u, "Sampled CT_A top half must be Green");

            const uint32_t vkSampleB = vk.ReadVram(GS_PSM_CT32, 64u << 5u, 4u, 16u, 16u);
            const uint32_t cpuSampleB = cpu.ReadVram(GS_PSM_CT32, 64u << 5u, 4u, 16u, 16u);
            t.Equals(vkSampleB, cpuSampleB, "Sampled CT_B overlapping CT_A must match CPU");
            t.Equals(vkSampleB, 0x800000FFu, "Sampled CT_B must be Red");

            // 7) Verify untouched CT_A rows: y=160 must preserve CPU Magenta, y=220 must preserve original GPU Cyan!
            const uint32_t vkMid = vk.ReadVram(GS_PSM_CT32, 448u << 5u, 4u, 32u, 160u);
            const uint32_t cpuMid = cpu.ReadVram(GS_PSM_CT32, 448u << 5u, 4u, 32u, 160u);
            t.Equals(vkMid, cpuMid, "CT_A middle band y=160 must preserve CPU-uploaded Magenta");
            t.Equals(vkMid, 0x80FF00FFu, "CT_A middle band y=160 must be Magenta");

            const uint32_t vkBot = vk.ReadVram(GS_PSM_CT32, 448u << 5u, 4u, 32u, 220u);
            const uint32_t cpuBot = cpu.ReadVram(GS_PSM_CT32, 448u << 5u, 4u, 32u, 220u);
            t.Equals(vkBot, cpuBot, "CT_A bottom band y=220 must preserve original GPU Cyan");
            t.Equals(vkBot, 0x80FFFF00u, "CT_A bottom band y=220 must be Cyan");
        });

        tc.Run("Vulkan GPU mipmap generation, runtime toggle, and zero 2D sprite atlas bleed", [](TestCase &t)
        {
            GSVulkanBackend vk(1u, 1u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
            vk.setMipmapsEnabled(true);
            t.IsTrue(vk.mipmapsEnabled(), "mipmapsEnabled() should report true after enabling");

            // Upload a 32x32 1x1-texel black/white checkerboard at tbp=128 pages (block 4096)
            constexpr uint32_t kCheckerBlock = 128u << 5u;
            {
                GSTransferCommand cmd{};
                cmd.direction = 0u;
                cmd.bitbltbuf = {0u, 0u, 0u, kCheckerBlock, 1u, GS_PSM_CT32};
                cmd.trxreg = {32u, 32u};
                std::vector<uint32_t> checker(32u * 32u, 0u);
                for (uint32_t y = 0u; y < 32u; ++y)
                {
                    for (uint32_t x = 0u; x < 32u; ++x)
                    {
                        checker[y * 32u + x] = (((x ^ y) & 1u) != 0u) ? 0x80FFFFFFu : 0x80000000u;
                    }
                }
                vk.BeginTransfer(cmd);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(checker.data()),
                               static_cast<uint32_t>(checker.size() * 4u));
            }

            // Upload a 32x32 split atlas (left 16px red, right 16px blue) at tbp=136 pages
            constexpr uint32_t kAtlasBlock = 136u << 5u;
            {
                GSTransferCommand cmd{};
                cmd.direction = 0u;
                cmd.bitbltbuf = {0u, 0u, 0u, kAtlasBlock, 1u, GS_PSM_CT32};
                cmd.trxreg = {32u, 32u};
                std::vector<uint32_t> atlas(32u * 32u, 0u);
                for (uint32_t y = 0u; y < 32u; ++y)
                {
                    for (uint32_t x = 0u; x < 32u; ++x)
                        atlas[y * 32u + x] = (x < 16u) ? 0x800000FFu : 0x80FF0000u;
                }
                vk.BeginTransfer(cmd);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(atlas.data()),
                               static_cast<uint32_t>(atlas.size() * 4u));
            }

            GSContext ctx{};
            ctx.frame = {0u, 4u, GS_PSM_CT32, 0u};
            ctx.zbuf = {64u, GS_PSM_Z24, true};
            ctx.scissor = {0u, 255u, 0u, 127u};
            ctx.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(ctx, 0x80102030u);

            // Draw heavily minified 2x2 3D STQ (fst=0, linear) quad sampling full 32x32 checkerboard
            auto drawMinified3D = [&](float ox)
            {
                GSPrimitiveBatch tri1{};
                tri1.vertexCount = 3u;
                tri1.state.context = ctx;
                tri1.state.context.tex0 = {kCheckerBlock, 1u, GS_PSM_CT32, 5u, 5u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                tri1.state.textureWidth = 32;
                tri1.state.textureHeight = 32;
                tri1.state.linearFilter = true;
                tri1.state.prim = {GS_PRIM_TRIANGLE, false, true, false, false, false, false, false, false};
                tri1.vertices[0] = {ox,        0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                tri1.vertices[1] = {ox + 2.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 1.0f, 0.0f, 0u, 0u, 0u};
                tri1.vertices[2] = {ox,        2.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 1.0f, 0u, 0u, 0u};
                GSPrimitiveBatch tri2 = tri1;
                tri2.vertices[0] = tri1.vertices[1];
                tri2.vertices[1] = {ox + 2.0f, 2.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 1.0f, 1.0f, 0u, 0u, 0u};
                tri2.vertices[2] = tri1.vertices[2];
                vk.Submit(tri1);
                vk.Submit(tri2);
            };
            drawMinified3D(8.0f);

            // Toggle mipmaps off at runtime and draw a second copy at x=16
            vk.setMipmapsEnabled(false);
            t.IsFalse(vk.mipmapsEnabled(), "mipmapsEnabled() should report false after disabling");
            drawMinified3D(16.0f);

            // Re-enable mipmaps and draw a heavily minified 2D SPRITE (fst=1) from the left (red) half of atlas
            vk.setMipmapsEnabled(true);
            GSPrimitiveBatch sp{};
            sp.vertexCount = 2u;
            sp.state.context = ctx;
            sp.state.context.tex0 = {kAtlasBlock, 1u, GS_PSM_CT32, 5u, 5u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
            sp.state.textureWidth = 32;
            sp.state.textureHeight = 32;
            sp.state.linearFilter = true;
            sp.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            sp.vertices[0] = {32.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 1u << 4u, 1u << 4u, 0u};
            sp.vertices[1] = {36.0f, 4.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 15u << 4u, 15u << 4u, 0u};
            vk.Submit(sp);

            // Mipmapped 3D minified checkerboard should average smoothly near gray (~128)
            const uint32_t mipPx = vk.ReadVram(GS_PSM_CT32, 0u, 4u, 8u, 0u);
            const uint32_t mipR = mipPx & 0xFFu;
            const uint32_t mipG = (mipPx >> 8u) & 0xFFu;
            const uint32_t mipB = (mipPx >> 16u) & 0xFFu;
            t.IsTrue(mipR >= 96u && mipR <= 160u && mipG >= 96u && mipG <= 160u && mipB >= 96u && mipB <= 160u,
                     "Mipmapped minified 3D checkerboard should filter to mid-gray instead of aliasing to 0/255");

            // 2D SPRITE sampling left half of atlas must NEVER bleed blue from the right half
            const uint32_t spPx = vk.ReadVram(GS_PSM_CT32, 0u, 4u, 35u, 2u);
            const uint32_t spR = spPx & 0xFFu;
            const uint32_t spB = (spPx >> 16u) & 0xFFu;
            t.IsTrue(spR >= 240u && spB == 0u,
                     "2D SPRITE sampling atlas sub-rect must stay at mip 0 with zero blue bleed");
        });

        tc.Run("Vulkan sub-column T8 CPU upload over dirty CT32 target preserves byte-exact parity", [](TestCase &t)
        {
            GSVulkanBackend vk(1u, 1u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vkVram(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> cpuVram(4u * 1024u * 1024u, 0u);
            GSCpuBackend cpu;
            vk.Initialize(vkVram.data(), static_cast<uint32_t>(vkVram.size()));
            cpu.Initialize(cpuVram.data(), static_cast<uint32_t>(cpuVram.size()));

            // 1) Draw a rich non-uniform CT32 pattern into fbp=448, fbw=4 (256x128, pages 448..463) on GPU
            GSContext ctCtx{};
            ctCtx.frame = {448u, 4u, GS_PSM_CT32, 0u};
            ctCtx.zbuf = {320u, GS_PSM_Z24, true};
            ctCtx.scissor = {0u, 255u, 0u, 127u};
            ctCtx.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(ctCtx, 0x8055AA33u);
            cpu.ClearFramebuffer(ctCtx, 0x8055AA33u);

            GSPrimitiveBatch stripe{};
            stripe.vertexCount = 2u;
            stripe.state.context = ctCtx;
            stripe.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
            stripe.vertices[0] = {128.0f, 0.0f, 100.0, 0x22u, 0x77u, 0xCCu, 0x80u};
            stripe.vertices[1] = {256.0f, 64.0f, 100.0, 0x22u, 0x77u, 0xCCu, 0x80u};
            vk.Submit(stripe);
            cpu.Submit(stripe);
            vk.Flush();
            cpu.Flush();

            // 2) Upload a sub-column-aligned T8 texture (bw=2, dsax=3, dsay=1, 10x5) into page 450 (inside CT_A!)
            //    T8 columns are 16x4, so (3..12, 1..5) partially modifies columns while leaving adjacent bytes GPU-owned.
            GSTransferCommand t8Cmd{};
            t8Cmd.direction = 0u;
            t8Cmd.bitbltbuf = {0u, 0u, 0u, 450u << 5u, 2u, GS_PSM_T8};
            t8Cmd.trxpos = {0u, 0u, 3u, 1u, 0u};
            t8Cmd.trxreg = {10u, 5u};
            std::vector<uint8_t> t8Pixels(10u * 5u, 0u);
            for (size_t i = 0u; i < t8Pixels.size(); ++i)
                t8Pixels[i] = static_cast<uint8_t>((i * 17u + 5u) & 0xFFu);
            vk.BeginTransfer(t8Cmd);
            cpu.BeginTransfer(t8Cmd);
            vk.UploadImage(t8Pixels.data(), static_cast<uint32_t>(t8Pixels.size()));
            cpu.UploadImage(t8Pixels.data(), static_cast<uint32_t>(t8Pixels.size()));

            // 3) Upload CLUT at page 480 (outside CT_A) and draw sampling ONLY the uploaded T8 sub-rect
            {
                GSTransferCommand clutCmd{};
                clutCmd.direction = 0u;
                clutCmd.bitbltbuf = {0u, 0u, 0u, 480u << 5u, 1u, GS_PSM_CT32};
                clutCmd.trxreg = {16u, 16u};
                std::vector<uint32_t> pal(256u, 0u);
                for (uint32_t i = 0u; i < 256u; ++i)
                    pal[i] = 0x80000000u | (i & 0xFFu) | (((i * 3u) & 0xFFu) << 8u) | (((255u - i) & 0xFFu) << 16u);
                vk.BeginTransfer(clutCmd);
                cpu.BeginTransfer(clutCmd);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(pal.data()), static_cast<uint32_t>(pal.size() * 4u));
                cpu.UploadImage(reinterpret_cast<const uint8_t *>(pal.data()), static_cast<uint32_t>(pal.size() * 4u));
            }

            GSContext outCtx{};
            outCtx.frame = {0u, 2u, GS_PSM_CT32, 0u};
            outCtx.zbuf = {320u, GS_PSM_Z24, true};
            outCtx.scissor = {0u, 127u, 0u, 63u};
            outCtx.test = (1ull << 16u) | (1ull << 17u);
            outCtx.tex0 = {450u << 5u, 2u, GS_PSM_T8, 4u, 4u, 1u, 1u, 480u << 5u, GS_PSM_CT32, 0u, 0u, 1u};
            vk.LoadClut(outCtx.tex0, GSTexClutReg{});
            cpu.LoadClut(outCtx.tex0, GSTexClutReg{});
            vk.ClearFramebuffer(outCtx, 0x80000000u);
            cpu.ClearFramebuffer(outCtx, 0x80000000u);

            GSPrimitiveBatch drawT8{};
            drawT8.vertexCount = 2u;
            drawT8.state.context = outCtx;
            drawT8.state.textureWidth = 16;
            drawT8.state.textureHeight = 16;
            drawT8.state.linearFilter = false;
            drawT8.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            drawT8.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 3u << 4u, 1u << 4u, 0u};
            drawT8.vertices[1] = {10.0f, 5.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 13u << 4u, 6u << 4u, 0u};
            vk.Submit(drawT8);
            cpu.Submit(drawT8);

            // Verify rendered T8 pixels match CPU
            for (uint32_t y = 0u; y < 5u; ++y)
            {
                for (uint32_t x = 0u; x < 10u; ++x)
                {
                    const uint32_t vp = vk.ReadVram(GS_PSM_CT32, 0u, 2u, x, y);
                    const uint32_t cp = cpu.ReadVram(GS_PSM_CT32, 0u, 2u, x, y);
                    t.Equals(vp, cp, "Rendered T8 sub-column texture must match CPU reference");
                }
            }

            // 4) Snapshot full VRAM and verify EVERY SINGLE BYTE in pages 448..463 matches CPU bit-for-bit!
            //    This verifies partial-column restore preserves CPU T8 bytes while GPU readback fills untouched CT32 bytes.
            std::vector<uint8_t> vkSnap, cpuSnap;
            vk.SnapshotVram(vkSnap);
            cpu.SnapshotVram(cpuSnap);
            const size_t startByte = 448u * 8192u;
            const size_t checkBytes = 16u * 8192u;
            size_t mismatches = 0u;
            for (size_t bi = 0u; bi < checkBytes; ++bi)
            {
                if (vkSnap[startByte + bi] != cpuSnap[startByte + bi])
                    ++mismatches;
            }
            t.Equals(mismatches, static_cast<size_t>(0u),
                     "Merged VRAM across pages 448..463 after sub-column T8 upload + CT32 readback must match CPU bit-for-bit");
        });

        tc.Run("Vulkan Win32 external-memory shared GL presentation export, caching, and resize teardown", [](TestCase &t)
        {
            GSVulkanBackend vk(2u, 4u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady() || !vk.supportsSharedGlPresent())
                return;

            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));

            GSContext ctx{};
            ctx.frame = {0u, 8u, GS_PSM_CT32, 0u};
            ctx.zbuf = {160u, GS_PSM_Z24, true};
            ctx.scissor = {0u, 511u, 0u, 255u};
            ctx.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(ctx, 0x80224488u);

            GSPresentationRequest req{};
            req.pmode = 1ull;
            req.dispfb1 = 0ull | (8ull << 9u);
            req.display1 = ((511ull) << 32u) | ((255ull) << 44u);

            GSVulkanBackend::SharedGlFrameExport exp1{};
            t.IsTrue(vk.presentToSharedGlImage(req, exp1), "First shared GL export should succeed");
            t.IsTrue(exp1.valid && exp1.memHandle != nullptr && exp1.vkReadySemHandle != nullptr && exp1.glDoneSemHandle != nullptr,
                     "Shared GL export must provide valid memory and semaphore handles");
            t.IsTrue(exp1.signaledReady, "First shared GL export must signal ready semaphore");
            t.Equals(exp1.width, 512u * 2u, "Shared GL export width must match 2x scale (1024)");
            t.Equals(exp1.height, 256u * 2u, "Shared GL export height must match 2x scale (512)");
            t.IsTrue(exp1.generation >= 1u, "Shared GL generation must be non-zero");

            // Calling again with identical scene must hit cache with signaledReady == false
            GSVulkanBackend::SharedGlFrameExport expCached{};
            t.IsTrue(vk.presentToSharedGlImage(req, expCached), "Cached shared GL export should succeed");
            t.IsFalse(expCached.signaledReady, "Cached shared GL export must not re-signal semaphore");
            t.Equals(expCached.generation, exp1.generation, "Cached export must keep same generation");

            // Resize via 21:9 aspect ratio must bump generation and expand width
            vk.setDisplayAspectRatio(3440.0f / 1440.0f);
            vk.ClearFramebuffer(ctx, 0x80336699u);
            GSVulkanBackend::SharedGlFrameExport exp2{};
            t.IsTrue(vk.presentToSharedGlImage(req, exp2), "Resized 21:9 shared GL export should succeed");
            t.IsTrue(exp2.generation > exp1.generation, "Resized shared GL export must bump generation");
            t.Equals(exp2.width, 512u * 4u, "21:9 2x shared GL export width must expand to 2048");
            t.Equals(exp2.height, 256u * 2u, "21:9 2x shared GL export height must remain 512");

            vk.releaseSharedGlResources();
        });

        tc.Run("Vulkan anisotropy level switching clamps to GPU max and renders cleanly", [](TestCase &t)
        {
            GSVulkanBackend vk(1u, 1u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            const uint32_t maxAf = vk.maxAnisotropyLevel();
            t.IsTrue(maxAf == 1u || maxAf == 2u || maxAf == 4u || maxAf == 8u || maxAf == 16u,
                     "maxAnisotropyLevel must be a valid power-of-two tier");
            for (uint32_t req : {1u, 2u, 4u, 8u, 16u})
            {
                vk.setAnisotropyLevel(req);
                t.Equals(vk.anisotropyLevel(), std::min(req, maxAf),
                         "anisotropyLevel must equal min(requested, maxSupported)");
            }

            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
            GSContext ctx{};
            ctx.frame = {0u, 2u, GS_PSM_CT32, 0u};
            ctx.zbuf = {160u, GS_PSM_Z24, true};
            ctx.scissor = {0u, 63u, 0u, 63u};
            ctx.test = (1ull << 16u) | (1ull << 17u);
            vk.ClearFramebuffer(ctx, 0x80102030u);
            const uint32_t px = vk.ReadVram(GS_PSM_CT32, 0u, 2u, 8u, 8u);
            t.Equals(px & 0xFFFFFFu, 0x102030u, "Rendered frame after AF switching must stay intact");
        });

        tc.Run("Vulkan HD texture dump and upscaled 2x PNG replacement override render replaced pixels", [](TestCase &t)
        {
            GSVulkanBackend vk(1u, 1u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            const auto baseTmp = std::filesystem::temp_directory_path() / "ps2x_test_hd_texpack";
            const auto dumpDir = baseTmp / "dump";
            const auto packDir = baseTmp / "pack";
            std::error_code ec;
            std::filesystem::remove_all(baseTmp, ec);
            std::filesystem::create_directories(packDir, ec);

            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));

            // Upload a 16x16 solid blue PS2 texture (R=0, G=0, B=240, A=0x80) at page 200
            constexpr uint32_t kTexW = 16u;
            constexpr uint32_t kTexH = 16u;
            std::vector<uint32_t> blueTex(kTexW * kTexH, 0x80F00000u);
            const uint64_t expectedHash = GSVulkanBackend::computeTextureContentHash(kTexW, kTexH, blueTex.data());

            GSTransferCommand up{};
            up.direction = 0u;
            up.bitbltbuf = {0u, 0u, 0u, 200u << 5u, 1u, GS_PSM_CT32};
            up.trxreg = {kTexW, kTexH};
            vk.BeginTransfer(up);
            vk.UploadImage(reinterpret_cast<const uint8_t *>(blueTex.data()),
                           static_cast<uint32_t>(blueTex.size() * sizeof(uint32_t)));

            vk.setTextureDumpDirectory(dumpDir.string());

            GSContext ctx{};
            ctx.frame = {0u, 2u, GS_PSM_CT32, 0u};
            ctx.zbuf = {160u, GS_PSM_Z24, true};
            ctx.scissor = {0u, 63u, 0u, 63u};
            ctx.test = (1ull << 16u) | (1ull << 17u);
            ctx.tex0 = {200u << 5u, 1u, GS_PSM_CT32, 4u, 4u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};

            auto drawQuad = [&]()
            {
                vk.ClearFramebuffer(ctx, 0x80000000u);
                GSPrimitiveBatch quad{};
                quad.vertexCount = 2u;
                quad.state.context = ctx;
                quad.state.textureWidth = static_cast<int>(kTexW);
                quad.state.textureHeight = static_cast<int>(kTexH);
                quad.state.linearFilter = true;
                quad.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                quad.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                quad.vertices[1] = {32.0f, 32.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, kTexW << 4u, kTexH << 4u, 0u};
                vk.Submit(quad);
                vk.Flush();
            };

            drawQuad();
            const uint32_t beforePx = vk.ReadVram(GS_PSM_CT32, 0u, 2u, 16u, 16u);
            t.IsTrue(((beforePx >> 16u) & 0xFFu) >= 230u && ((beforePx >> 8u) & 0xFFu) <= 10u,
                     "Before HD override, rendered pixel should be blue");
            t.Equals(vk.textureDumpedCount(), static_cast<size_t>(1u),
                     "Texture dump should export 1 PNG file");

            char hashBuf[24];
            std::snprintf(hashBuf, sizeof(hashBuf), "%016llx", static_cast<unsigned long long>(expectedHash));
            const auto dumpedFile = dumpDir / (std::string(hashBuf) + "_16x16.png");
            t.IsTrue(std::filesystem::exists(dumpedFile), "Dumped PNG must exist with <16hex>_16x16.png filename");

            // Create a 2x upscaled (32x32) bright green HD override PNG for the same content hash!
            const auto overrideFile = packDir / (std::string(hashBuf) + "_32x32_hd.png");
            std::vector<uint8_t> greenHd(32u * 32u * 4u, 0u);
            for (size_t i = 0u; i < 32u * 32u; ++i)
            {
                greenHd[i * 4u + 0u] = 10u;
                greenHd[i * 4u + 1u] = 240u;
                greenHd[i * 4u + 2u] = 20u;
                greenHd[i * 4u + 3u] = 255u;
            }
            vk.setTextureDumpDirectory("");
            t.IsTrue(ps2x_png::savePngRgba8(overrideFile.string().c_str(), 32u, 32u, greenHd.data()),
                     "Saving 32x32 green override PNG should succeed");

            vk.setTexturePackDirectory(packDir.string());
            t.Equals(vk.texturePackEntryCount(), static_cast<size_t>(1u),
                     "Texture pack scanner should index 1 PNG override");

            drawQuad();
            const uint32_t afterPx = vk.ReadVram(GS_PSM_CT32, 0u, 2u, 16u, 16u);
            const uint32_t afterR = afterPx & 0xFFu;
            const uint32_t afterG = (afterPx >> 8u) & 0xFFu;
            const uint32_t afterB = (afterPx >> 16u) & 0xFFu;
            t.IsTrue(afterG >= 230u && afterR <= 20u && afterB <= 30u,
                     "With HD texture pack active, rendered pixel must come from 2x green PNG override");
            t.Equals(vk.texturePackLoadedCount(), static_cast<size_t>(1u),
                     "Texture pack should record 1 loaded override");

            vk.setTexturePackDirectory("");
            std::filesystem::remove_all(baseTmp, ec);
        });

        tc.Run("Vulkan dynamic state-cache deduplication and persistent descriptor reuse preserve mid-frame switches", [](TestCase &t)
        {
            GSVulkanBackend vk(2u, 4u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vkVram(4u * 1024u * 1024u, 0u);
            std::vector<uint8_t> cpuVram(4u * 1024u * 1024u, 0u);
            GSCpuBackend cpu;
            vk.Initialize(vkVram.data(), static_cast<uint32_t>(vkVram.size()));
            cpu.Initialize(cpuVram.data(), static_cast<uint32_t>(cpuVram.size()));

            auto uploadSolidTex = [&](uint32_t page, uint32_t abgr)
            {
                std::vector<uint32_t> px(16u * 16u, abgr);
                GSTransferCommand cmd{};
                cmd.direction = 0u;
                cmd.bitbltbuf = {0u, 0u, 0u, page << 5u, 1u, GS_PSM_CT32};
                cmd.trxreg = {16u, 16u};
                vk.BeginTransfer(cmd);
                cpu.BeginTransfer(cmd);
                vk.UploadImage(reinterpret_cast<const uint8_t *>(px.data()), static_cast<uint32_t>(px.size() * 4u));
                cpu.UploadImage(reinterpret_cast<const uint8_t *>(px.data()), static_cast<uint32_t>(px.size() * 4u));
            };
            // Tex A = bright Red (page 200), Tex B = bright Blue (page 204)
            uploadSolidTex(200u, 0x800000F0u);
            uploadSolidTex(204u, 0x80F00000u);

            GSContext baseCtx{};
            baseCtx.frame = {0u, 4u, GS_PSM_CT32, 0u};
            baseCtx.zbuf = {160u, GS_PSM_Z24, true};
            baseCtx.scissor = {0u, 255u, 0u, 127u};
            baseCtx.test = (1ull << 16u) | (1ull << 17u); // ZTE=1, ZTST=ALWAYS
            vk.ClearFramebuffer(baseCtx, 0x80202020u);
            cpu.ClearFramebuffer(baseCtx, 0x80202020u);

            auto submitBoth = [&](const GSPrimitiveBatch &b)
            {
                vk.Submit(b);
                cpu.Submit(b);
            };

            // Draw 1: Tex A + Scissor A [0..63, 0..63] + opaque (quad extends to x=128, must clip at x=64)
            {
                GSPrimitiveBatch d1{};
                d1.vertexCount = 2u;
                d1.state.context = baseCtx;
                d1.state.context.scissor = {0u, 63u, 0u, 63u};
                d1.state.context.tex0 = {200u << 5u, 1u, GS_PSM_CT32, 4u, 4u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                d1.state.textureWidth = 16;
                d1.state.textureHeight = 16;
                d1.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                d1.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                d1.vertices[1] = {128.0f, 64.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 16u << 4u, 16u << 4u, 0u};
                submitBoth(d1);
            }

            // Draw 2: Tex B + Scissor B [32..127, 0..63] + 50% FIX alpha blend (Cs-Cd)*0.5 + Cd
            {
                GSPrimitiveBatch d2{};
                d2.vertexCount = 2u;
                d2.state.context = baseCtx;
                d2.state.context.scissor = {32u, 127u, 0u, 63u};
                d2.state.context.tex0 = {204u << 5u, 1u, GS_PSM_CT32, 4u, 4u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                d2.state.context.alpha = 0ull | (1ull << 2u) | (2ull << 4u) | (1ull << 6u) | (0x40ull << 32u);
                d2.state.textureWidth = 16;
                d2.state.textureHeight = 16;
                d2.state.prim = {GS_PRIM_SPRITE, false, true, false, true, false, true, false, false};
                d2.vertices[0] = {0.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                d2.vertices[1] = {128.0f, 64.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 16u << 4u, 16u << 4u, 0u};
                submitBoth(d2);
            }

            // Draw 3 & Draw 4: Switch BACK to Tex A + Scissor C [128..191, 0..63] + opaque (contiguous identical state)
            {
                GSPrimitiveBatch d3{};
                d3.vertexCount = 2u;
                d3.state.context = baseCtx;
                d3.state.context.scissor = {128u, 191u, 0u, 63u};
                d3.state.context.tex0 = {200u << 5u, 1u, GS_PSM_CT32, 4u, 4u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
                d3.state.textureWidth = 16;
                d3.state.textureHeight = 16;
                d3.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                d3.vertices[0] = {128.0f, 0.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 0u, 0u, 0u};
                d3.vertices[1] = {160.0f, 64.0f, 100.0, 128u, 128u, 128u, 128u, 1.0f, 0.0f, 0.0f, 16u << 4u, 16u << 4u, 0u};
                submitBoth(d3);

                GSPrimitiveBatch d4 = d3;
                d4.vertices[0].x = 160.0f;
                d4.vertices[1].x = 192.0f;
                submitBoth(d4);
            }

            // Draw 5: Untextured Green + 25% FIX alpha blend (exercises dummyWhiteDescSet + push constant fixAlpha switch)
            {
                GSPrimitiveBatch d5{};
                d5.vertexCount = 2u;
                d5.state.context = baseCtx;
                d5.state.context.scissor = {0u, 63u, 64u, 127u};
                d5.state.context.alpha = 0ull | (1ull << 2u) | (2ull << 4u) | (1ull << 6u) | (0x20ull << 32u);
                d5.state.prim = {GS_PRIM_SPRITE, false, false, false, true, false, true, false, false};
                d5.vertices[0] = {0.0f, 64.0f, 100.0, 0u, 240u, 0u, 128u};
                d5.vertices[1] = {64.0f, 128.0f, 100.0, 0u, 240u, 0u, 128u};
                submitBoth(d5);
            }

            auto checkNearRgb = [&](uint32_t x, uint32_t y, const char *label)
            {
                const uint32_t vp = vk.ReadVram(GS_PSM_CT32, 0u, 4u, x, y);
                const uint32_t cp = cpu.ReadVram(GS_PSM_CT32, 0u, 4u, x, y);
                const int dR = std::abs(static_cast<int>(vp & 0xFFu) - static_cast<int>(cp & 0xFFu));
                const int dG = std::abs(static_cast<int>((vp >> 8u) & 0xFFu) - static_cast<int>((cp >> 8u) & 0xFFu));
                const int dB = std::abs(static_cast<int>((vp >> 16u) & 0xFFu) - static_cast<int>((cp >> 16u) & 0xFFu));
                t.IsTrue(dR <= 2 && dG <= 2 && dB <= 2, label);
            };

            checkNearRgb(16u, 16u, "Draw 1 opaque Tex A inside Scissor A must match CPU (untouched by Scissor B)");
            checkNearRgb(48u, 16u, "Draw 2 blended Tex B over Tex A must match CPU");
            checkNearRgb(96u, 16u, "Draw 2 blended Tex B over clipped background must match CPU (proving Scissor A clipped Draw 1)");
            checkNearRgb(144u, 16u, "Draw 3 switched back to persistent Tex A + opaque + Scissor C must match CPU");
            checkNearRgb(176u, 16u, "Draw 4 coalesced identical-state Tex A draw must match CPU");
            checkNearRgb(32u, 96u, "Draw 5 untextured 25% FIX alpha blend must match CPU");
            checkNearRgb(100u, 96u, "Untouched background region must remain dark gray");
        });

        tc.Run("Vulkan flow guide lifecycle, zero allocation when off, 3D depth vs 2D HUD separation, and shared-Z double-buffer preservation", [](TestCase &t)
        {
            GSVulkanBackend vk(2u, 4u);
            t.IsTrue(vk.isReady(), "GSVulkanBackend should initialize cleanly");
            if (!vk.isReady())
                return;

            std::vector<uint8_t> vram(4u * 1024u * 1024u, 0u);
            vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));

            t.IsFalse(vk.flowGuideEnabled(), "Flow guide must default to disabled");
            t.IsFalse(vk.hasFlowGuideResourcesAllocated(), "No flow guide GPU resources may exist before opt-in");

            auto makeReq = [](uint32_t fbp, uint32_t fbw, uint32_t w, uint32_t h) -> GSPresentationRequest
            {
                GSPresentationRequest req{};
                req.pmode = 1ull;
                req.dispfb1 = static_cast<uint64_t>(fbp) | (static_cast<uint64_t>(fbw) << 9u);
                req.display1 = (static_cast<uint64_t>(w - 1u) << 32u) | (static_cast<uint64_t>(h - 1u) << 44u);
                return req;
            };

            auto submitSolidQuad3D = [&](const GSContext &ctx, float x0, float y0, float x1, float y1,
                                         double zVal, uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool abe)
            {
                GSPrimitiveBatch tri1{};
                tri1.vertexCount = 3u;
                tri1.state.context = ctx;
                tri1.state.prim = {GS_PRIM_TRIANGLE, false, false, false, abe, false, false, false, false};
                tri1.vertices[0] = {x0, y0, zVal, r, g, b, a};
                tri1.vertices[1] = {x1, y0, zVal, r, g, b, a};
                tri1.vertices[2] = {x0, y1, zVal, r, g, b, a};
                GSPrimitiveBatch tri2 = tri1;
                tri2.vertices[0] = {x1, y0, zVal, r, g, b, a};
                tri2.vertices[1] = {x1, y1, zVal, r, g, b, a};
                tri2.vertices[2] = {x0, y1, zVal, r, g, b, a};
                vk.Submit(tri1);
                vk.Submit(tri2);
            };

            auto submitFullColorZClear = [&](uint32_t fbp, uint32_t zbp)
            {
                GSPrimitiveBatch clr{};
                clr.vertexCount = 2u;
                clr.state.context.frame = {fbp, 4u, GS_PSM_CT32, 0u};
                clr.state.context.zbuf = {zbp, GS_PSM_Z24, false};
                clr.state.context.scissor = {0u, 255u, 0u, 127u};
                clr.state.context.test = (1ull << 16u) | (1ull << 17u); // ZTE=1, ZTST=ALWAYS
                clr.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                clr.vertices[0] = {0.0f, 0.0f, 0.0, 20u, 40u, 80u, 128u};
                clr.vertices[1] = {256.0f, 128.0f, 0.0, 20u, 40u, 80u, 128u};
                vk.Submit(clr);
            };

            // 1) Render & present while disabled: zero guide allocations and no shared-GL flow guide
            submitFullColorZClear(0u, 160u);
            {
                GSContext ctx3d{};
                ctx3d.frame = {0u, 4u, GS_PSM_CT32, 0u};
                ctx3d.zbuf = {160u, GS_PSM_Z24, false};
                ctx3d.scissor = {0u, 255u, 0u, 127u};
                ctx3d.test = (1ull << 16u) | (2ull << 17u); // ZTE=1, ZTST=GEQUAL
                submitSolidQuad3D(ctx3d, 32.0f, 32.0f, 96.0f, 96.0f, 2000000.0, 200u, 100u, 50u, 128u, false);
            }
            const GSPresentationRequest req0 = makeReq(0u, 4u, 256u, 128u);
            const PresentationFrame offFrame = vk.Present(req0);
            t.Equals(offFrame.width, 512u, "Normal Present width while flow guide is off");
            t.IsFalse(vk.hasFlowGuideResourcesAllocated(), "Rendering & presenting with flow guide off must allocate zero guide resources");
            std::vector<uint8_t> guideRgba;
            uint32_t gw = 0u, gh = 0u;
            t.IsFalse(vk.readFlowGuideRgba(req0, guideRgba, gw, gh), "readFlowGuideRgba must return false when flow guide is disabled");
            if (vk.supportsSharedGlPresent())
            {
                GSVulkanBackend::SharedGlFrameExport expOff{};
                t.IsTrue(vk.presentToSharedGlImage(req0, expOff), "Shared GL export while flow guide is off should succeed");
                t.IsFalse(expOff.hasFlowGuide, "Shared GL export must not attach flow guide when disabled");
                vk.releaseSharedGlResources();
            }

            // 2) Enable flow guide, render Frame 1 on fbp=0 (using shared zbp=160), then IMMEDIATELY
            //    render Frame 2 on fbp=64 clearing and overwriting the SAME zbp=160 before reading Frame 1!
            vk.setFlowGuideEnabled(true);
            t.IsTrue(vk.flowGuideEnabled(), "flowGuideEnabled() should report true after opt-in");

            // Frame 1 on fbp=0, zbp=160
            submitFullColorZClear(0u, 160u);
            {
                GSContext ctx3d{};
                ctx3d.frame = {0u, 4u, GS_PSM_CT32, 0u};
                ctx3d.zbuf = {160u, GS_PSM_Z24, false};
                ctx3d.scissor = {0u, 255u, 0u, 127u};
                ctx3d.test = (1ull << 16u) | (2ull << 17u); // ZTE=1, ZTST=GEQUAL

                // Far 3D quad (z=100,000 / 16,777,215)
                submitSolidQuad3D(ctx3d, 16.0f, 16.0f, 112.0f, 112.0f, 100000.0, 40u, 80u, 200u, 128u, false);
                // Near 3D quad (z=2,000,000 / 16,777,215)
                submitSolidQuad3D(ctx3d, 32.0f, 32.0f, 80.0f, 80.0f, 2000000.0, 220u, 120u, 40u, 128u, false);

                // 3D depth-tested translucent particle (ZTST=GEQUAL, ZMSK=1, ABE=1) -> must NOT be tagged as 2D HUD!
                GSContext ctxVfx = ctx3d;
                ctxVfx.zbuf.zmask = true;
                ctxVfx.alpha = 0ull | (1ull << 2u) | (2ull << 4u) | (1ull << 6u) | (0x40ull << 32u);
                submitSolidQuad3D(ctxVfx, 88.0f, 32.0f, 108.0f, 64.0f, 1500000.0, 255u, 255u, 80u, 128u, true);

                // 2D HUD sprites (ZTST=ALWAYS, ZMSK=1): one over sky [160..224, 16..64], one over near 3D [40..56, 40..56]
                GSContext ctxHud = ctx3d;
                ctxHud.zbuf.zmask = true;
                ctxHud.test = (1ull << 16u) | (1ull << 17u); // ZTE=1, ZTST=ALWAYS
                GSPrimitiveBatch hudSky{};
                hudSky.vertexCount = 2u;
                hudSky.state.context = ctxHud;
                hudSky.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                hudSky.vertices[0] = {160.0f, 16.0f, 0.0, 240u, 240u, 240u, 128u};
                hudSky.vertices[1] = {224.0f, 64.0f, 0.0, 240u, 240u, 240u, 128u};
                vk.Submit(hudSky);

                GSPrimitiveBatch hudOver3d = hudSky;
                hudOver3d.vertices[0] = {40.0f, 40.0f, 0.0, 255u, 220u, 60u, 128u};
                hudOver3d.vertices[1] = {56.0f, 56.0f, 0.0, 255u, 220u, 60u, 128u};
                vk.Submit(hudOver3d);
            }

            // Frame 2 on fbp=64 sharing zbp=160: wipes zbp=160 and draws a very near 3D quad (z=12,000,000)
            submitFullColorZClear(64u, 160u);
            {
                GSContext ctx2{};
                ctx2.frame = {64u, 4u, GS_PSM_CT32, 0u};
                ctx2.zbuf = {160u, GS_PSM_Z24, false};
                ctx2.scissor = {0u, 255u, 0u, 127u};
                ctx2.test = (1ull << 16u) | (2ull << 17u);
                submitSolidQuad3D(ctx2, 0.0f, 0.0f, 256.0f, 128.0f, 12000000.0, 60u, 220u, 120u, 128u, false);
            }

            // Read Frame 1 guide (fbp=0) AFTER Frame 2 overwrote shared zbp=160!
            t.IsTrue(vk.readFlowGuideRgba(req0, guideRgba, gw, gh), "readFlowGuideRgba for Frame 1 should succeed");
            t.Equals(gw, 256u, "Flow guide width should match logical display width");
            t.Equals(gh, 128u, "Flow guide height should match logical display height");
            t.IsTrue(vk.hasFlowGuideResourcesAllocated(), "Flow guide GPU resources should be allocated after active frame");

            auto pxAt = [&](const std::vector<uint8_t> &buf, uint32_t w, uint32_t x, uint32_t y) -> std::array<uint8_t, 4>
            {
                const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
                return {buf[off + 0u], buf[off + 1u], buf[off + 2u], buf[off + 3u]};
            };

            const auto skyPx = pxAt(guideRgba, gw, 240u, 112u);
            const auto farPx = pxAt(guideRgba, gw, 24u, 24u);
            const auto nearPx = pxAt(guideRgba, gw, 68u, 68u);
            const auto vfxPx = pxAt(guideRgba, gw, 96u, 48u);
            const auto hudSkyPx = pxAt(guideRgba, gw, 192u, 40u);
            const auto hud3dPx = pxAt(guideRgba, gw, 48u, 48u);

            t.IsTrue(skyPx[0] == 0u && skyPx[1] == 0u && skyPx[2] == 0u,
                     "Cleared sky pixel must have R=0, G=0, B=0 (no depth, no HUD)");
            t.IsTrue(farPx[0] >= 15u && farPx[0] <= 110u && farPx[1] == 0u && farPx[2] >= 240u,
                     "Far 3D pixel must encode perceptual depth in R, hasDepth in B, and G=0");
            t.IsTrue(nearPx[0] > static_cast<uint8_t>(farPx[0] + 40u) && nearPx[1] == 0u && nearPx[2] >= 240u,
                     "Near 3D pixel must encode strictly larger perceptual depth than far 3D and survive Frame 2 Z overwrite");
            t.IsTrue(vfxPx[1] == 0u && vfxPx[2] >= 240u,
                     "3D depth-tested translucent particle (ZTST=GEQUAL, ZMSK=1) must NOT set 2D HUD bit");
            t.IsTrue(hudSkyPx[0] == 0u && hudSkyPx[1] >= 240u && hudSkyPx[2] == 0u,
                     "2D HUD sprite over sky must set G=255 while keeping R=0, B=0");
            t.IsTrue(hud3dPx[1] >= 240u && hud3dPx[0] > static_cast<uint8_t>(farPx[0] + 40u) && hud3dPx[2] >= 240u,
                     "2D HUD sprite over near 3D must preserve near 3D depth in R/B while setting HUD mask in G");

            // Read Frame 2 guide (fbp=64) and verify it holds Frame 2's even closer depth!
            const GSPresentationRequest req1 = makeReq(64u, 4u, 256u, 128u);
            std::vector<uint8_t> guide2Rgba;
            uint32_t gw2 = 0u, gh2 = 0u;
            t.IsTrue(vk.readFlowGuideRgba(req1, guide2Rgba, gw2, gh2), "readFlowGuideRgba for Frame 2 should succeed");
            const auto f2Px = pxAt(guide2Rgba, gw2, 68u, 68u);
            t.IsTrue(f2Px[0] > static_cast<uint8_t>(nearPx[0] + 20u) && f2Px[1] == 0u && f2Px[2] >= 240u,
                     "Frame 2 must record its own deeper Z independently from Frame 1's snapshotted depth");

            if (vk.supportsSharedGlPresent())
            {
                GSVulkanBackend::SharedGlFrameExport expOn{};
                t.IsTrue(vk.presentToSharedGlImage(req0, expOn), "Shared GL export with flow guide enabled should succeed");
                t.IsTrue(expOn.hasFlowGuide, "Shared GL export must report hasFlowGuide=true when enabled");
                t.Equals(expOn.flowGuideWidth, 256u, "Shared GL flow guide width must match logical width");
                t.Equals(expOn.flowGuideHeight, 128u, "Shared GL flow guide height must match logical height");
                t.IsTrue(expOn.flowGuideMemHandles[0] != nullptr && expOn.flowGuideMemHandles[1] != nullptr &&
                             expOn.flowGuideMemSizes[0] > 0u && expOn.flowGuideMemSizes[1] > 0u,
                         "Shared GL export must provide valid double-buffered Win32 flow guide memory handles");
                vk.releaseSharedGlResources();
            }

            // 3) Disable flow guide and confirm all GPU guide resources are released cleanly
            vk.setFlowGuideEnabled(false);
            t.IsFalse(vk.flowGuideEnabled(), "flowGuideEnabled() should report false after disabling");
            t.IsFalse(vk.hasFlowGuideResourcesAllocated(), "Disabling flow guide must free all flow-guide Vulkan resources");
        });

        tc.Run("FST=1 NEAREST W+1 sprites and AVX2 leadOffset=3 never bleed adjacent texels (CPU and Vulkan 1x/2x/4x)", [](TestCase &t)
        {
            // Build a 128x32 CT32 texture at TBP=128 (pages 4..7):
            //   x in [0..47] and [49..119] = (10, 20, 30, 0x80)
            //   x == 48  = bright magenta (255, 0, 255, 0x80)  [bleed sentinel for W=48, UV=0..49]
            //   x == 120 = bright red     (255, 0,   0, 0x80)  [bleed sentinel for W=120, UV=0..121]
            //   x == 127 = bright green   (  0, 255, 0, 0x80)  [wrap sentinel for AVX2 leadOffset=3 FMA underflow]
            constexpr uint32_t kBgColor = 0x801E140Au;      // RGBA(10, 20, 30, 128)
            constexpr uint32_t kCol48Sentinel = 0x80FF00FFu;
            constexpr uint32_t kCol120Sentinel = 0x800000FFu;
            constexpr uint32_t kCol127Sentinel = 0x8000FF00u;
            constexpr uint32_t kTexTbp = 128u;
            constexpr uint32_t kFbp = 0u;
            constexpr uint32_t kFbw = 8u; // 512px wide

            auto buildVram = [&]() -> std::vector<uint8_t>
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                for (uint32_t y = 0u; y < 32u; ++y)
                {
                    for (uint32_t x = 0u; x < 128u; ++x)
                    {
                        uint32_t col = kBgColor;
                        if (x == 48u) col = kCol48Sentinel;
                        else if (x == 120u) col = kCol120Sentinel;
                        else if (x == 127u) col = kCol127Sentinel;
                        writeReferencePSMCT32Pixel(vram, kTexTbp, 2u, x, y, col);
                    }
                }
                return vram;
            };

            auto makeSpriteBatch = [&](float x0, float x1, float y0, float y1, uint16_t u1Px) -> GSPrimitiveBatch
            {
                GSPrimitiveBatch b{};
                b.vertexCount = 2u;
                b.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                b.state.linearFilter = false;
                b.state.context.frame = {kFbp, kFbw, GS_PSM_CT32, 0u};
                b.state.context.zbuf = {256u, GS_PSM_Z24, true};
                b.state.context.scissor = {0u, 511u, 0u, 63u};
                b.state.context.test = (1ull << 16u) | (1ull << 17u); // ZTE=1, ZTST=ALWAYS
                b.state.context.tex0.tbp0 = kTexTbp;
                b.state.context.tex0.tbw = 2u;
                b.state.context.tex0.psm = GS_PSM_CT32;
                b.state.context.tex0.tw = 7u; // 128
                b.state.context.tex0.th = 5u; // 32
                b.state.context.tex0.tcc = 1u;
                b.state.context.tex0.tfx = 1u; // DECAL
                b.state.context.clamp = 0ull;  // REPEAT (exposes both +1 and -1 wrap bleed!)
                b.vertices[0].x = x0;
                b.vertices[0].y = y0;
                b.vertices[0].r = 128u; b.vertices[0].g = 128u; b.vertices[0].b = 128u; b.vertices[0].a = 128u;
                b.vertices[0].u = 0u;
                b.vertices[0].v = 0u;
                b.vertices[1].x = x1;
                b.vertices[1].y = y1;
                b.vertices[1].r = 128u; b.vertices[1].g = 128u; b.vertices[1].b = 128u; b.vertices[1].a = 128u;
                b.vertices[1].u = static_cast<uint16_t>(u1Px * 16u);
                b.vertices[1].v = static_cast<uint16_t>(16u * 16u);
                return b;
            };

            auto makeReq = [](uint32_t fbp, uint32_t fbw, uint32_t w, uint32_t h) -> GSPresentationRequest
            {
                GSPresentationRequest req{};
                req.pmode = 1ull;
                req.dispfb1 = static_cast<uint64_t>(fbp) | (static_cast<uint64_t>(fbw) << 9u);
                req.display1 = (static_cast<uint64_t>(w - 1u) << 32u) | (static_cast<uint64_t>(h - 1u) << 44u);
                return req;
            };

            // 1) CPU backend verification (including x0=355 leadOffset=3 AVX2 FMA path)
            {
                std::vector<uint8_t> vram = buildVram();
                GSCpuBackend cpu;
                cpu.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                cpu.Submit(makeSpriteBatch(355.0f, 475.0f, 4.0f, 20.0f, 121u));
                cpu.Submit(makeSpriteBatch(10.0f, 58.0f, 4.0f, 20.0f, 49u));
                cpu.Flush();

                uint32_t badCpu = 0u;
                for (uint32_t y = 4u; y < 20u; ++y)
                {
                    for (uint32_t x = 355u; x < 475u; ++x)
                    {
                        const uint32_t px = readReferenceFramePSMCT32Pixel(vram, kFbp, kFbw, x, y);
                        if ((px & 0x00FFFFFFu) != (kBgColor & 0x00FFFFFFu))
                            ++badCpu;
                    }
                    for (uint32_t x = 10u; x < 58u; ++x)
                    {
                        const uint32_t px = readReferenceFramePSMCT32Pixel(vram, kFbp, kFbw, x, y);
                        if ((px & 0x00FFFFFFu) != (kBgColor & 0x00FFFFFFu))
                            ++badCpu;
                    }
                }
                t.Equals(badCpu, 0u, "CPU FST=1 NEAREST W+1 sprites (including leadOffset=3) must have zero bleed");
            }

            // 2) Vulkan backend verification across 1x, 2x, 4x scales
            for (uint32_t sc : {1u, 2u, 4u})
            {
                std::vector<uint8_t> vram = buildVram();
                GSVulkanBackend vk(sc, 1u);
                if (!vk.isReady())
                    break;
                vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                vk.Submit(makeSpriteBatch(355.0f, 475.0f, 4.0f, 20.0f, 121u));
                vk.Submit(makeSpriteBatch(10.0f, 58.0f, 4.0f, 20.0f, 49u));
                const PresentationFrame pf = vk.Present(makeReq(kFbp, kFbw, 512u, 64u));
                t.Equals(pf.width, 512u * sc, "Vulkan FST=1 NEAREST Present width should match scale");
                t.Equals(pf.height, 64u * sc, "Vulkan FST=1 NEAREST Present height should match scale");
                uint32_t badVk = 0u;
                auto checkSpan = [&](uint32_t x0, uint32_t x1)
                {
                    for (uint32_t y = 4u * sc; y < 20u * sc; ++y)
                    {
                        for (uint32_t x = x0 * sc; x < x1 * sc; ++x)
                        {
                            const size_t off = (static_cast<size_t>(y) * pf.width + x) * 4u;
                            if (pf.pixels[off + 0u] != 10u || pf.pixels[off + 1u] != 20u || pf.pixels[off + 2u] != 30u)
                                ++badVk;
                        }
                    }
                };
                checkSpan(355u, 475u);
                checkSpan(10u, 58u);
                t.Equals(badVk, 0u, "Vulkan FST=1 NEAREST W+1 sprites must have zero bleed at 1x/2x/4x");
            }
        });

        tc.Run("FST=1 LINEAR half-texel-offset sprites preserve uniform edges without dark border (CPU and Vulkan 1x/2x/4x)", [](TestCase &t)
        {
            // 256x128 display with a 128x128 CT32 texture where [0..63]x[0..63] is uniform (96,96,96,0x80)
            // and padding texels (x>=64 or y>=64) are black (0,0,0,0x80), matching boot logo / PSS VRAM layout.
            constexpr uint32_t kGray = 0x80606060u;
            constexpr uint32_t kBlack = 0x80000000u;
            constexpr uint32_t kTexTbp = 128u;
            constexpr uint32_t kFbp = 0u;
            constexpr uint32_t kFbw = 4u; // 256px wide

            auto buildVram = [&]() -> std::vector<uint8_t>
            {
                std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
                for (uint32_t y = 0u; y < 128u; ++y)
                {
                    for (uint32_t x = 0u; x < 128u; ++x)
                    {
                        const uint32_t col = (x < 64u && y < 64u) ? kGray : kBlack;
                        writeReferencePSMCT32Pixel(vram, kTexTbp, 2u, x, y, col);
                    }
                }
                return vram;
            };

            auto makeReq = [](uint32_t fbp, uint32_t fbw, uint32_t w, uint32_t h) -> GSPresentationRequest
            {
                GSPresentationRequest req{};
                req.pmode = 1ull;
                req.dispfb1 = static_cast<uint64_t>(fbp) | (static_cast<uint64_t>(fbw) << 9u);
                req.display1 = (static_cast<uint64_t>(w - 1u) << 32u) | (static_cast<uint64_t>(h - 1u) << 44u);
                return req;
            };

            GSPrimitiveBatch b{};
            b.vertexCount = 2u;
            b.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
            b.state.linearFilter = true;
            b.state.context.frame = {kFbp, kFbw, GS_PSM_CT32, 0u};
            b.state.context.zbuf = {256u, GS_PSM_Z24, true};
            b.state.context.scissor = {0u, 255u, 0u, 127u};
            b.state.context.test = (1ull << 16u) | (1ull << 17u);
            b.state.context.tex0.tbp0 = kTexTbp;
            b.state.context.tex0.tbw = 2u;
            b.state.context.tex0.psm = GS_PSM_CT32;
            b.state.context.tex0.tw = 7u; // 128
            b.state.context.tex0.th = 7u; // 128
            b.state.context.tex0.tcc = 1u;
            b.state.context.tex0.tfx = 1u; // DECAL
            b.state.context.tex1 = (1ull << 5u) | (1ull << 6u); // MMAG=LINEAR, MMIN=LINEAR
            b.state.context.clamp = 0ull; // REPEAT
            // PS2 SDK half-texel-offset bilinear UV0=(0.5, 0.5), UV1=(64.5, 64.5) drawn over 64x64
            b.vertices[0].x = 0.0f;
            b.vertices[0].y = 0.0f;
            b.vertices[0].r = 128u; b.vertices[0].g = 128u; b.vertices[0].b = 128u; b.vertices[0].a = 128u;
            b.vertices[0].u = 8u;
            b.vertices[0].v = 8u;
            b.vertices[1].x = 64.0f;
            b.vertices[1].y = 64.0f;
            b.vertices[1].r = 128u; b.vertices[1].g = 128u; b.vertices[1].b = 128u; b.vertices[1].a = 128u;
            b.vertices[1].u = static_cast<uint16_t>(64u * 16u + 8u);
            b.vertices[1].v = static_cast<uint16_t>(64u * 16u + 8u);

            // 1) CPU backend
            {
                std::vector<uint8_t> vram = buildVram();
                GSCpuBackend cpu;
                cpu.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                cpu.Submit(b);
                cpu.Flush();
                uint32_t badCpu = 0u;
                for (uint32_t y = 0u; y < 64u; ++y)
                {
                    for (uint32_t x = 0u; x < 64u; ++x)
                    {
                        const uint32_t px = readReferenceFramePSMCT32Pixel(vram, kFbp, kFbw, x, y);
                        if ((px & 0x00FFFFFFu) != (kGray & 0x00FFFFFFu))
                            ++badCpu;
                    }
                }
                t.Equals(badCpu, 0u, "CPU FST=1 LINEAR half-texel sprite must have zero dark edge pixels");
            }

            // 2) Vulkan backend at 1x, 2x, 4x
            for (uint32_t sc : {1u, 2u, 4u})
            {
                std::vector<uint8_t> vram = buildVram();
                GSVulkanBackend vk(sc, 1u);
                if (!vk.isReady())
                    break;
                vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));
                vk.Submit(b);
                const PresentationFrame pf = vk.Present(makeReq(kFbp, kFbw, 256u, 128u));
                t.Equals(pf.width, 256u * sc, "Vulkan FST=1 LINEAR Present width should match scale");
                t.Equals(pf.height, 128u * sc, "Vulkan FST=1 LINEAR Present height should match scale");
                uint32_t badVk = 0u;
                for (uint32_t y = 0u; y < 64u * sc; ++y)
                {
                    for (uint32_t x = 0u; x < 64u * sc; ++x)
                    {
                        const size_t off = (static_cast<size_t>(y) * pf.width + x) * 4u;
                        if (pf.pixels[off + 0u] != 96u || pf.pixels[off + 1u] != 96u || pf.pixels[off + 2u] != 96u)
                            ++badVk;
                    }
                }
                t.Equals(badVk, 0u, "Vulkan FST=1 LINEAR half-texel sprite must have zero dark edge pixels at 1x/2x/4x");
            }
        });

        tc.Run("Vulkan MSAA 4x centroid UV interpolation prevents subpixel quad underline bleed", [](TestCase &t)
        {
            constexpr uint32_t kTexTbp = 128u;
            constexpr uint32_t kFbp = 0u;
            constexpr uint32_t kFbw = 2u; // 128px wide
            constexpr uint32_t kDark = 0x80181008u; // RGBA(8, 16, 24, 128)
            constexpr uint32_t kBrightWhite = 0x80FFFFFFu;

            std::vector<uint8_t> vram(PS2_GS_VRAM_SIZE, 0u);
            // Rows 0..14 are dark; row 15 is bright white (adjacent glyph row sentinel!)
            for (uint32_t y = 0u; y < 32u; ++y)
            {
                for (uint32_t x = 0u; x < 64u; ++x)
                {
                    writeReferencePSMCT32Pixel(vram, kTexTbp, 1u, x, y, (y == 15u) ? kBrightWhite : kDark);
                }
            }

            GSVulkanBackend vk(2u, 4u);
            if (!vk.isReady())
                return;
            vk.Initialize(vram.data(), static_cast<uint32_t>(vram.size()));

            // Clear framebuffer to dark first
            {
                GSPrimitiveBatch clr{};
                clr.vertexCount = 2u;
                clr.state.prim = {GS_PRIM_SPRITE, false, false, false, false, false, true, false, false};
                clr.state.context.frame = {kFbp, kFbw, GS_PSM_CT32, 0u};
                clr.state.context.zbuf = {256u, GS_PSM_Z24, true};
                clr.state.context.scissor = {0u, 127u, 0u, 63u};
                clr.state.context.test = (1ull << 16u) | (1ull << 17u);
                clr.vertices[0] = {0.0f, 0.0f, 0.0, 8u, 16u, 24u, 128u};
                clr.vertices[1] = {128.0f, 64.0f, 0.0, 8u, 16u, 24u, 128u};
                vk.Submit(clr);
            }

            // Draw subpixel-height quad [32.0 .. 46.625] with V=[0 .. 15] (exact Name Entry prompt scenario).
            // Without Centroid decoration on in_stq, MSAA 4x extrapolates pixel-center V > 15.0 on the
            // bottom partial-coverage pixel (y=46.625 -> device y=93.25) and bleeds row 15's bright white!
            {
                GSPrimitiveBatch quad{};
                quad.vertexCount = 2u;
                quad.state.prim = {GS_PRIM_SPRITE, false, true, false, false, false, true, false, false};
                quad.state.linearFilter = false;
                quad.state.context.frame = {kFbp, kFbw, GS_PSM_CT32, 0u};
                quad.state.context.zbuf = {256u, GS_PSM_Z24, true};
                quad.state.context.scissor = {0u, 127u, 0u, 63u};
                quad.state.context.test = (1ull << 16u) | (1ull << 17u);
                quad.state.context.tex0.tbp0 = kTexTbp;
                quad.state.context.tex0.tbw = 1u;
                quad.state.context.tex0.psm = GS_PSM_CT32;
                quad.state.context.tex0.tw = 6u; // 64
                quad.state.context.tex0.th = 5u; // 32
                quad.state.context.tex0.tcc = 1u;
                quad.state.context.tex0.tfx = 1u; // DECAL
                quad.state.context.clamp = 0ull;
                quad.vertices[0].x = 16.0f;
                quad.vertices[0].y = 32.0f;
                quad.vertices[0].r = 128u; quad.vertices[0].g = 128u; quad.vertices[0].b = 128u; quad.vertices[0].a = 128u;
                quad.vertices[0].u = 0u;
                quad.vertices[0].v = 0u;
                quad.vertices[1].x = 80.0f;
                quad.vertices[1].y = 46.625f;
                quad.vertices[1].r = 128u; quad.vertices[1].g = 128u; quad.vertices[1].b = 128u; quad.vertices[1].a = 128u;
                quad.vertices[1].u = static_cast<uint16_t>(64u * 16u);
                quad.vertices[1].v = static_cast<uint16_t>(15u * 16u);
                vk.Submit(quad);
            }

            GSPresentationRequest req{};
            req.pmode = 1ull;
            req.dispfb1 = static_cast<uint64_t>(kFbp) | (static_cast<uint64_t>(kFbw) << 9u);
            req.display1 = (static_cast<uint64_t>(127u) << 32u) | (static_cast<uint64_t>(63u) << 44u);
            const PresentationFrame pf = vk.Present(req);
            t.Equals(pf.width, 256u, "Vulkan MSAA 4x centroid test width");
            t.Equals(pf.height, 128u, "Vulkan MSAA 4x centroid test height");
            uint32_t brightBleed = 0u;
            for (uint32_t y = 0u; y < pf.height; ++y)
            {
                for (uint32_t x = 0u; x < pf.width; ++x)
                {
                    const size_t off = (static_cast<size_t>(y) * pf.width + x) * 4u;
                    if (pf.pixels[off + 0u] > 40u || pf.pixels[off + 1u] > 40u || pf.pixels[off + 2u] > 40u)
                        ++brightBleed;
                }
            }
            t.Equals(brightBleed, 0u, "MSAA 4x centroid UV interpolation must never extrapolate into adjacent texel row 15");
        });
    });
}
