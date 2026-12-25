#include "MiniTest.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "Stubs/Pad.h"
#include "Stubs/SonyHidWin32.h"
#include "runtime/ps2_frame_interp.h"
#include "runtime/ps2_save_state.h"
#include "runtime/ps2_settings.h"

#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>
#include <cstdint>
#include <string>


namespace
{
    constexpr uint32_t kPadDataAddr = 0x1000;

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

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    void openPadPort(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0, uint32_t slot = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, slot);
        setRegU32(ctx, 6, kPadDataAddr + 0x200u);
        ps2_stubs::scePadPortOpen(rdram.data(), &ctx, nullptr);
    }

    void closePadPort(R5900Context &ctx, std::vector<uint8_t> &rdram, uint32_t port = 0, uint32_t slot = 0)
    {
        setRegU32(ctx, 4, port);
        setRegU32(ctx, 5, slot);
        ps2_stubs::scePadPortClose(rdram.data(), &ctx, nullptr);
    }

    void runPadRead(R5900Context &ctx, std::vector<uint8_t> &rdram)
    {
        setRegU32(ctx, 4, 0u);
        setRegU32(ctx, 5, 0u);
        setRegU32(ctx, 6, kPadDataAddr); // a2
        ps2_stubs::scePadRead(rdram.data(), &ctx, nullptr);
    }

    uint16_t readButtons(const std::vector<uint8_t> &rdram)
    {
        const uint8_t *data = rdram.data() + kPadDataAddr;
        return static_cast<uint16_t>(data[2] | (data[3] << 8));
    }
}

void register_pad_input_tests()
{
    MiniTest::Case("PadInput", [](TestCase &tc)
                   {
        tc.Run("scePadRead uses override state", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCross & ~kPadBtnStart);
            ps2_stubs::setPadOverrideState(buttons, 0x00, 0xFF, 0x10, 0xEE);

            runPadRead(ctx, rdram);

            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadRead should return 1");
            t.Equals(readButtons(rdram), buttons, "button bitmask should match override state");
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[4], static_cast<uint8_t>(0x10), "rx should match override");
            t.Equals(data[5], static_cast<uint8_t>(0xEE), "ry should match override");
            t.Equals(data[6], static_cast<uint8_t>(0x00), "lx should match override");
            t.Equals(data[7], static_cast<uint8_t>(0xFF), "ly should match override");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("scePadRead button bits are active-low", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            struct ButtonCase
            {
                uint16_t mask;
                const char *name;
            };

            const ButtonCase cases[] = {
                {kPadBtnSelect, "select"},
                {kPadBtnL3, "l3"},
                {kPadBtnR3, "r3"},
                {kPadBtnStart, "start"},
                {kPadBtnUp, "up"},
                {kPadBtnRight, "right"},
                {kPadBtnDown, "down"},
                {kPadBtnLeft, "left"},
                {kPadBtnL2, "l2"},
                {kPadBtnR2, "r2"},
                {kPadBtnL1, "l1"},
                {kPadBtnR1, "r1"},
                {kPadBtnTriangle, "triangle"},
                {kPadBtnCircle, "circle"},
                {kPadBtnCross, "cross"},
                {kPadBtnSquare, "square"}};

            for (const auto &entry : cases)
            {
                const uint16_t buttons = static_cast<uint16_t>(0xFFFFu & ~entry.mask);
                ps2_stubs::setPadOverrideState(buttons, 0x80, 0x80, 0x80, 0x80);
                runPadRead(ctx, rdram);

                t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadRead should succeed for opened ports");
                const uint16_t mask = readButtons(rdram);
                t.IsTrue((mask & entry.mask) == 0, std::string("button should be active-low: ").append(entry.name));
            }

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("scePadGetButtonMask returns all buttons", [](TestCase &t)
               {
            R5900Context ctx;
            ps2_stubs::scePadGetButtonMask(nullptr, &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0xFFFF), "button mask should be 0xFFFF");
        });

        tc.Run("basic pad init/port/state functions return expected values", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInit should succeed");

            ps2_stubs::scePadInit2(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInit2 should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "closed port should report DISCONNECTED");

            openPadPort(ctx, rdram);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadPortOpen should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "scePadGetState should return STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetReqState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadGetReqState should return completed");

            ps2_stubs::scePadGetPortMax(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(2), "scePadGetPortMax should be 2");

            setRegU32(ctx, 4, 0u);
            ps2_stubs::scePadGetSlotMax(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadGetSlotMax should be 1");

            ps2_stubs::scePadGetModVersion(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0x0200), "scePadGetModVersion should be 0x0200");

            closePadPort(ctx, rdram);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadPortClose should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "closed port should return DISCONNECTED after close");
        });

        tc.Run("pad command state reports EXECCMD once before returning STABLE", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(5), "first state after mode command should be EXECCMD");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "second state after mode command should return STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(5), "first state after press-mode command should be EXECCMD");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "second state after press-mode command should return STABLE");

            closePadPort(ctx, rdram);
        });

        tc.Run("pad info and mode helpers return consistent values", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 6, static_cast<uint32_t>(-1));
            ps2_stubs::scePadInfoAct(rdram.data(), &ctx, nullptr);
            t.IsTrue(static_cast<uint32_t>(getRegU32(&ctx, 2)) >= 1u, "scePadInfoAct should report at least one actuator descriptor");

            ps2_stubs::scePadInfoComb(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadInfoComb should return 0");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "scePadInfoMode CURID should return digital at open");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, static_cast<uint32_t>(-1));
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(2), "scePadInfoMode PAD_MODETABLE(-1) should report 2 entries (Digital and DualShock)");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "PAD_MODETABLE(0) should report Digital (4)");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, 1u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "PAD_MODETABLE(1) should report DualShock (7)");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadInfoPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadInfoPressMode should report pressure support");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should accept digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "CURID should switch to digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 3u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "PAD_MODECUROFFS should be 0 in digital mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should accept analog mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "PAD_MODECURID should return DualShock (7) in analog mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 2u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "PAD_MODECUREXID should return DualShock (7)");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 3u);
            setRegU32(ctx, 7, 0u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "PAD_MODECUROFFS should be 1 in analog mode");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 4);
            setRegU32(ctx, 7, 1u);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "PAD_MODETABLE(1) should remain DualShock (7) in analog mode");

            closePadPort(ctx, rdram);
        });

        tc.Run("pads open in digital mode and switch to analog on scePadSetMainMode", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(6), "freshly opened port should report STABLE");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(4), "scePadInfoMode CURID should return digital at open");

            runPadRead(ctx, rdram);
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[1], static_cast<uint8_t>(0x41), "mode byte should be 0x41 (digital) at open");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 3);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed switching to analog");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1);
            setRegU32(ctx, 7, 0);
            ps2_stubs::scePadInfoMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(7), "scePadInfoMode CURID should return analog after SetMainMode");

            // scePadSetMainMode queues a one-shot EXECCMD transient state; pump scePadGetState
            // once so the port settles back to STABLE before reading, mirroring the existing
            // "pad command state reports EXECCMD once before returning STABLE" test.
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadGetState(rdram.data(), &ctx, nullptr);

            runPadRead(ctx, rdram);
            t.Equals(data[1], static_cast<uint8_t>(0x73), "mode byte should be 0x73 (analog) after SetMainMode");

            closePadPort(ctx, rdram);
        });

        tc.Run("pad setters return success", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetActAlign(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActAlign should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActDirect should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xFFFFu);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetMainMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetReqState(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetReqState should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetVrefParam(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetVrefParam should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadSetWarningLevel(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(0), "scePadSetWarningLevel should return 0");

            ps2_stubs::scePadEnd(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnd should succeed");

            openPadPort(ctx, rdram);
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should succeed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadExitPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadExitPressMode should succeed");

            closePadPort(ctx, rdram);
        });

        tc.Run("scePadRead fills pressure bytes and honors button info mask", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xFFFFu);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should accept all buttons");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadEnterPressMode should enable pressure data");

            const uint16_t pressedButtons = static_cast<uint16_t>(0xFFFFu &
                                                                   ~kPadBtnLeft &
                                                                   ~kPadBtnUp &
                                                                   ~kPadBtnTriangle &
                                                                   ~kPadBtnCross &
                                                                   ~kPadBtnL1 &
                                                                   ~kPadBtnR2);
            ps2_stubs::setPadOverrideState(pressedButtons, 0x80, 0x80, 0x80, 0x80);
            runPadRead(ctx, rdram);

            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[8], static_cast<uint8_t>(0x00), "right pressure should be clear when not pressed");
            t.Equals(data[9], static_cast<uint8_t>(0xFF), "left pressure should be populated when pressed");
            t.Equals(data[10], static_cast<uint8_t>(0xFF), "up pressure should be populated when pressed");
            t.Equals(data[11], static_cast<uint8_t>(0x00), "down pressure should be clear when not pressed");
            t.Equals(data[12], static_cast<uint8_t>(0xFF), "triangle pressure should be populated when pressed");
            t.Equals(data[13], static_cast<uint8_t>(0x00), "circle pressure should be clear when not pressed");
            t.Equals(data[14], static_cast<uint8_t>(0xFF), "cross pressure should be populated when pressed");
            t.Equals(data[15], static_cast<uint8_t>(0x00), "square pressure should be clear when not pressed");
            t.Equals(data[16], static_cast<uint8_t>(0xFF), "L1 pressure should be populated when pressed");
            t.Equals(data[17], static_cast<uint8_t>(0x00), "L2 pressure should be clear when not pressed");
            t.Equals(data[18], static_cast<uint8_t>(0x00), "R1 pressure should be clear when not pressed");
            t.Equals(data[19], static_cast<uint8_t>(0xFF), "R2 pressure should be populated when pressed");

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, static_cast<uint32_t>(kPadBtnL1 | kPadBtnR2));
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetButtonInfo should narrow the enabled pressure mask");

            runPadRead(ctx, rdram);

            t.Equals(data[9], static_cast<uint8_t>(0x00), "masked-out direction pressure should clear");
            t.Equals(data[10], static_cast<uint8_t>(0x00), "masked-out direction pressure should clear");
            t.Equals(data[12], static_cast<uint8_t>(0x00), "masked-out face-button pressure should clear");
            t.Equals(data[14], static_cast<uint8_t>(0x00), "masked-out face-button pressure should clear");
            t.Equals(data[16], static_cast<uint8_t>(0xFF), "enabled L1 pressure should remain populated");
            t.Equals(data[19], static_cast<uint8_t>(0xFF), "enabled R2 pressure should remain populated");

            ps2_stubs::clearPadOverrideState();
            closePadPort(ctx, rdram);
        });

        tc.Run("pad string helpers map state codes", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            setRegU32(ctx, 4, 1);
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr)).find("FINDPAD") != std::string::npos,
                     "state 1 should map to FINDPAD");

            setRegU32(ctx, 4, 0);
            setRegU32(ctx, 5, kPadDataAddr + 64);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 64)).find("DISCONNECTED") != std::string::npos,
                     "state 0 should map to DISCONNECTED");

            setRegU32(ctx, 4, 1);
            setRegU32(ctx, 5, kPadDataAddr + 128);
            ps2_stubs::scePadReqIntToStr(rdram.data(), &ctx, nullptr);
            t.IsTrue(std::string(reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 128)).find("BUSY") != std::string::npos,
                     "req state 1 should map to BUSY");
        });
        tc.Run("scePadGetFrameCount increments", [](TestCase &t)
               {
            R5900Context ctx;
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t first = getRegU32(&ctx, 2);
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t second = getRegU32(&ctx, 2);
            t.Equals(second, first + 1, "frame count should increment");
        });

        tc.Run("scePadStateIntToStr and scePadReqIntToStr write strings", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            setRegU32(ctx, 4, 6);
            setRegU32(ctx, 5, kPadDataAddr);
            ps2_stubs::scePadStateIntToStr(rdram.data(), &ctx, nullptr);
            const char *stateStr = reinterpret_cast<const char *>(rdram.data() + kPadDataAddr);
            t.IsTrue(std::string(stateStr).find("STABLE") != std::string::npos, "state string should include STABLE");

            setRegU32(ctx, 4, 0);
            setRegU32(ctx, 5, kPadDataAddr + 64);
            ps2_stubs::scePadReqIntToStr(rdram.data(), &ctx, nullptr);
            const char *reqStr = reinterpret_cast<const char *>(rdram.data() + kPadDataAddr + 64);
            t.IsTrue(std::string(reqStr).find("COMPLETE") != std::string::npos, "req string should include COMPLETE");
        });

        tc.Run("scePadSetActAlign and scePadSetActDirect track rumble motors and stop cleanly", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            ps2_stubs::setPadRumbleEnabled(true);
            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            // Reversed alignment: byte 0 = large motor (id 1), byte 1 = small motor (id 0).
            const uint32_t alignAddr = kPadDataAddr + 0x100u;
            rdram[alignAddr + 0] = 1u;
            rdram[alignAddr + 1] = 0u;
            rdram[alignAddr + 2] = 0xFFu;
            rdram[alignAddr + 3] = 0xFFu;
            rdram[alignAddr + 4] = 0xFFu;
            rdram[alignAddr + 5] = 0xFFu;
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, alignAddr);
            ps2_stubs::scePadSetActAlign(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActAlign should succeed");

            const uint32_t actAddr = kPadDataAddr + 0x140u;
            rdram[actAddr + 0] = 180u; // large motor
            rdram[actAddr + 1] = 1u;   // small motor binary on -> 255
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, actAddr);
            ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, nullptr);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1), "scePadSetActDirect should succeed");

            const auto st1 = ps2_stubs::getPadRumbleState(0);
            t.Equals(st1.largeMotor, static_cast<uint8_t>(180u), "large motor should track byte 0");
            t.Equals(st1.smallMotor, static_cast<uint8_t>(255u), "binary small motor 1 should expand to 255");

            ps2_stubs::stopPadRumble();
            const auto st2 = ps2_stubs::getPadRumbleState(0);
            t.Equals(st2.largeMotor, static_cast<uint8_t>(0u), "stopPadRumble should zero large motor");
            t.Equals(st2.smallMotor, static_cast<uint8_t>(0u), "stopPadRumble should zero small motor");

            // Verify port close also zeroes active rumble.
            ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, nullptr);
            closePadPort(ctx, rdram);
            const auto st3 = ps2_stubs::getPadRumbleState(0);
            t.Equals(st3.largeMotor, static_cast<uint8_t>(0u), "scePadPortClose should zero large motor");
            t.Equals(st3.smallMotor, static_cast<uint8_t>(0u), "scePadPortClose should zero small motor");
        });

        tc.Run("applyPadRadialDeadzone zeroes inside deadzone and rescales smoothly outside", [](TestCase &t)
               {
            uint8_t ox = 0u, oy = 0u;
            ps2_stubs::applyPadRadialDeadzone(0.08f, -0.07f, 0.12f, ox, oy);
            t.Equals(ox, static_cast<uint8_t>(0x80u), "inside deadzone X should center to 0x80");
            t.Equals(oy, static_cast<uint8_t>(0x80u), "inside deadzone Y should center to 0x80");

            // Full deflection right should reach 0xFF and Y centered at 0x80.
            ps2_stubs::applyPadRadialDeadzone(1.0f, 0.0f, 0.12f, ox, oy);
            t.Equals(ox, static_cast<uint8_t>(0xFFu), "full +X should map to 0xFF");
            t.Equals(oy, static_cast<uint8_t>(0x80u), "zero Y should stay at 0x80");

            // Halfway past deadzone (0.56 with dz=0.12 -> (0.56-0.12)/0.88 = 0.5 -> ~191..192)
            ps2_stubs::applyPadRadialDeadzone(0.56f, 0.0f, 0.12f, ox, oy);
            t.IsTrue(ox >= 190u && ox <= 193u, "half-deflection past deadzone should rescale smoothly to ~191");
            t.Equals(oy, static_cast<uint8_t>(0x80u), "Y should stay centered");
        });

        tc.Run("ps2_settings INI save/load round-trips all fields cleanly", [](TestCase &t)
               {
            const auto tmpPath = std::filesystem::temp_directory_path() / "ps2x_test_settings_roundtrip.ini";
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);

            ps2_settings::RuntimeSettings src{};
            src.aspect = "21:9";
            src.hudAspect = "4:3";
            src.gsScale = 3;
            src.msaa = 2;
            src.mipmaps = false;
            src.filter = "bilinear";
            src.fps = 120;
            src.vsync = true;
            src.vsyncHz = 60;
            src.fullscreen = true;
            src.windowSize = "3440x1440";
            src.rumble = false;
            src.mouseCamera = true;
            src.mouseSensitivity = 1.60f;
            src.mouseInvertY = true;
            src.deadzone = 0.18f;

            t.IsTrue(ps2_settings::saveSettingsFile(tmpPath, src), "saveSettingsFile should succeed");

            ps2_settings::RuntimeSettings loaded{};
            t.IsTrue(ps2_settings::loadSettingsFile(tmpPath, loaded), "loadSettingsFile should succeed");
            t.Equals(loaded.aspect, src.aspect, "aspect should round-trip");
            t.Equals(loaded.hudAspect, src.hudAspect, "hudAspect should round-trip");
            t.Equals(loaded.gsScale, src.gsScale, "gsScale should round-trip");
            t.Equals(loaded.msaa, src.msaa, "msaa should round-trip");
            t.Equals(loaded.mipmaps, src.mipmaps, "mipmaps should round-trip");
            t.Equals(loaded.filter, src.filter, "filter should round-trip");
            t.Equals(loaded.fps, src.fps, "fps should round-trip");
            t.Equals(loaded.vsync, src.vsync, "vsync should round-trip");
            t.Equals(loaded.vsyncHz, src.vsyncHz, "vsyncHz should round-trip");
            t.Equals(loaded.fullscreen, src.fullscreen, "fullscreen should round-trip");
            t.Equals(loaded.windowSize, src.windowSize, "windowSize should round-trip");
            t.Equals(loaded.rumble, src.rumble, "rumble should round-trip");
            t.Equals(loaded.mouseCamera, src.mouseCamera, "mouseCamera should round-trip");
            t.IsTrue(std::fabs(loaded.mouseSensitivity - src.mouseSensitivity) < 0.01f, "mouseSensitivity should round-trip");
            t.Equals(loaded.mouseInvertY, src.mouseInvertY, "mouseInvertY should round-trip");
            t.IsTrue(std::fabs(loaded.deadzone - src.deadzone) < 0.01f, "deadzone should round-trip");

            std::filesystem::remove(tmpPath, ec);
        });

        tc.Run("ps2_settings resolution parsing, monitor presets, and 16:10 aspect work cleanly", [](TestCase &t)
               {
            int w = 0, h = 0;
            t.IsTrue(ps2_settings::parseResolutionString("3440x1440", w, h), "3440x1440 should parse");
            t.Equals(w, 3440, "width should be 3440");
            t.Equals(h, 1440, "height should be 1440");
            t.IsTrue(ps2_settings::parseResolutionString("3440:1440", w, h), "3440:1440 colon separator should parse");
            t.Equals(w, 3440, "colon width should be 3440");
            t.Equals(h, 1440, "colon height should be 1440");
            t.IsTrue(ps2_settings::parseResolutionString("1920X1080", w, h), "uppercase X should parse");
            t.Equals(w, 1920, "width should be 1920");
            t.Equals(h, 1080, "height should be 1080");
            t.IsFalse(ps2_settings::parseResolutionString("320x240", w, h), "below 640x480 should fail");
            t.IsFalse(ps2_settings::parseResolutionString("9999x1080", w, h), "above 7680 width should fail");
            t.IsFalse(ps2_settings::parseResolutionString("1920x1080x2", w, h), "extra separator should fail");
            t.IsFalse(ps2_settings::parseResolutionString("abc", w, h), "non-numeric should fail");

            const auto ultrawidePresets = ps2_settings::buildResolutionPresets(3440, 1440);
            bool saw3440Native = false;
            bool saw2560x1440 = false;
            bool saw1920x1200 = false;
            bool sawOversized4k = false;
            for (const auto &p : ultrawidePresets)
            {
                if (p.width == 3440 && p.height == 1440 && p.native)
                    saw3440Native = true;
                if (p.width == 2560 && p.height == 1440)
                    saw2560x1440 = true;
                if (p.width == 1920 && p.height == 1200)
                    saw1920x1200 = true;
                if (p.width > 3440 || p.height > 1440)
                    sawOversized4k = true;
            }
            t.IsTrue(saw3440Native, "3440x1440 monitor presets should mark 3440x1440 as native");
            t.IsTrue(saw2560x1440, "3440x1440 monitor presets should include 2560x1440 (16:9)");
            t.IsTrue(saw1920x1200, "3440x1440 monitor presets should include 1920x1200 (16:10)");
            t.IsFalse(sawOversized4k, "presets must not exceed monitor bounds");
            t.Equals(ps2_settings::formatResolutionLabel(3440, 1440, true), std::string("3440x1440 (21:9 Native)"),
                     "3440x1440 native label should include aspect tag and Native");

            const auto customMonPresets = ps2_settings::buildResolutionPresets(2200, 1200);
            bool sawCustomNative = false;
            for (const auto &p : customMonPresets)
            {
                if (p.width == 2200 && p.height == 1200 && p.native)
                    sawCustomNative = true;
            }
            t.IsTrue(sawCustomNative, "non-standard monitor size should be auto-inserted as native");

            const auto tmpPath = std::filesystem::temp_directory_path() / "ps2x_test_settings_16x10.ini";
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);
            ps2_settings::RuntimeSettings src{};
            src.aspect = "16:10";
            src.windowSize = "1920x1200";
            t.IsTrue(ps2_settings::saveSettingsFile(tmpPath, src), "saveSettingsFile 16:10 should succeed");
            ps2_settings::RuntimeSettings loaded{};
            t.IsTrue(ps2_settings::loadSettingsFile(tmpPath, loaded), "loadSettingsFile 16:10 should succeed");
            t.Equals(loaded.aspect, std::string("16:10"), "16:10 aspect should round-trip");
            t.Equals(loaded.windowSize, std::string("1920x1200"), "1920x1200 window_size should round-trip");
            std::filesystem::remove(tmpPath, ec);

            PS2Runtime rt;
            rt.setDisplayAspectMode(PS2Runtime::DisplayAspectMode::Wide16x10);
            t.IsTrue(std::fabs(rt.effectiveDisplayAspect() - 1.6f) < 0.001f, "Wide16x10 effective aspect should be 1.6");
            t.IsTrue(std::fabs(rt.widescreenHorizontalScale() - ((4.0f / 3.0f) / 1.6f)) < 0.001f,
                     "Wide16x10 widescreen scale should be (4/3)/1.6");
        });

        tc.Run("RECOMPLAUNCHER_DATA moves settings and save states, explicit overrides still win", [](TestCase &t)
        {
            auto setEnv = [](const char *name, const char *value)
            {
#if defined(_WIN32)
                _putenv_s(name, value);
#else
                if (value[0] != '\0')
                    setenv(name, value, 1);
                else
                    unsetenv(name);
#endif
            };
            const char *names[] = {"RECOMPLAUNCHER_DATA", "DOTHACK_SETTINGS_PATH", "DOTHACK_SAVESTATE_DIR"};
            std::string saved[3];
            for (int i = 0; i < 3; ++i)
            {
                const char *value = std::getenv(names[i]);
                saved[i] = value ? value : "";
                setEnv(names[i], "");
            }

            PS2Runtime rt;
            const std::filesystem::path data = "launcher-data";
            const auto usualSettings = ps2_settings::settingsFilePath();
            const auto usualSlot = rt.saveStateSlotPath(1);
            t.IsTrue(usualSettings != data / "settings.ini", "settings.ini stays in its usual place by default");

            setEnv("RECOMPLAUNCHER_DATA", "launcher-data");
            t.IsTrue(ps2_settings::settingsFilePath() == data / "settings.ini", "settings.ini moves into the data folder");
            t.IsTrue(rt.saveStateSlotPath(1).parent_path().parent_path() == data / "savestates", "save states move into the data folder");

            setEnv("DOTHACK_SETTINGS_PATH", "own.ini");
            setEnv("DOTHACK_SAVESTATE_DIR", "own-states");
            t.IsTrue(ps2_settings::settingsFilePath() == std::filesystem::path("own.ini"), "DOTHACK_SETTINGS_PATH still wins");
            t.IsTrue(rt.saveStateSlotPath(1).parent_path().parent_path() == std::filesystem::path("own-states"), "DOTHACK_SAVESTATE_DIR still wins");

            for (const char *name : names)
                setEnv(name, "");
            t.IsTrue(ps2_settings::settingsFilePath() == usualSettings, "unset, settings.ini is back in its usual place");
            t.IsTrue(rt.saveStateSlotPath(1) == usualSlot, "unset, save states are back in their usual place");
            for (int i = 0; i < 3; ++i)
                setEnv(names[i], saved[i].c_str());
        });

        tc.Run("customizable controls, Modern KB+M preset, wheel pulses, and full INI persistence", [](TestCase &t)
               {
            ps2_stubs::PadAction act = ps2_stubs::PadAction::Count;
            t.IsTrue(ps2_stubs::parsePadActionName("cross", act) && act == ps2_stubs::PadAction::Cross, "cross action should parse");
            t.IsTrue(ps2_stubs::parsePadActionName("ls_up", act) && act == ps2_stubs::PadAction::LsUp, "ls_up action should parse");
            t.IsFalse(ps2_stubs::parsePadActionName("not_a_button", act), "invalid action should fail");

            ps2_stubs::PadHostBinding b{};
            t.IsTrue(ps2_stubs::parsePadHostToken("MouseLeft", b) && b.kind == ps2_stubs::PadHostBinding::Kind::MouseButton,
                     "MouseLeft token should parse");
            t.Equals(ps2_stubs::formatPadHostToken(b), std::string("MouseLeft"), "MouseLeft should format back");
            t.IsTrue(ps2_stubs::parsePadHostToken("WheelUp", b) && b.kind == ps2_stubs::PadHostBinding::Kind::WheelUp,
                     "WheelUp token should parse");
            t.IsTrue(ps2_stubs::parsePadHostToken("Tab", b) && b.kind == ps2_stubs::PadHostBinding::Kind::Key,
                     "Tab token should parse");

            ps2_stubs::clearPadCustomBindings();
            ps2_stubs::setPadControlPreset(ps2_stubs::PadControlPreset::ModernKbm);
            const auto kbmCross = ps2_stubs::getEffectivePadBindings(ps2_stubs::PadAction::Cross);
            const auto kbmL1 = ps2_stubs::getEffectivePadBindings(ps2_stubs::PadAction::L1);
            const auto kbmSelect = ps2_stubs::getEffectivePadBindings(ps2_stubs::PadAction::Select);
            t.IsTrue(!kbmCross.empty() && kbmCross[0].kind == ps2_stubs::PadHostBinding::Kind::MouseButton,
                     "Modern KB+M Cross should include MouseLeft");
            t.IsTrue(!kbmL1.empty() && kbmL1[0].kind == ps2_stubs::PadHostBinding::Kind::WheelUp,
                     "Modern KB+M L1 should include WheelUp");
            t.IsTrue(!kbmSelect.empty() && ps2_stubs::formatPadHostToken(kbmSelect[0]) == "Tab",
                     "Modern KB+M Select (Minimap) should include Tab");

            // Custom [controls] override takes precedence over preset
            ps2_stubs::setPadCustomBindings({{"cross", "J,MouseExtra"}});
            const auto customCross = ps2_stubs::getEffectivePadBindings(ps2_stubs::PadAction::Cross);
            t.Equals(customCross.size(), static_cast<size_t>(2u), "custom Cross override should have 2 bindings");
            t.Equals(ps2_stubs::formatPadHostToken(customCross[0]), std::string("J"), "first custom Cross token should be J");
            t.Equals(ps2_stubs::formatPadHostToken(customCross[1]), std::string("MouseExtra"), "second custom Cross token should be MouseExtra");

            ps2_stubs::feedPadHostMouseWheel(1.0f);
            t.IsTrue(ps2_stubs::padIsHostWheelPulseActive(true), "positive wheel delta should trigger WheelUp pulse");
            ps2_stubs::feedPadHostMouseWheel(-1.0f);
            t.IsTrue(ps2_stubs::padIsHostWheelPulseActive(false), "negative wheel delta should trigger WheelDown pulse");

            // Clean up global Pad state
            ps2_stubs::clearPadCustomBindings();
            ps2_stubs::setPadControlPreset(ps2_stubs::PadControlPreset::Classic);

            // Round-trip new [display], [audio], [input], [controls] fields in settings.ini
            const auto tmpPath = std::filesystem::temp_directory_path() / "ps2x_test_settings_full_v2.ini";
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);

            ps2_settings::RuntimeSettings src{};
            src.aniso = 8;
            src.texturePack = "C:/packs/dothack_hd";
            src.volume = 75;
            src.muted = true;
            src.muteUnfocused = true;
            src.controlPreset = "kbm";
            src.controlBindings["cross"] = "MouseLeft,Space";
            src.controlBindings["select"] = "Tab";
            t.IsTrue(ps2_settings::saveSettingsFile(tmpPath, src), "saveSettingsFile v2 should succeed");

            ps2_settings::RuntimeSettings loaded{};
            t.IsTrue(ps2_settings::loadSettingsFile(tmpPath, loaded), "loadSettingsFile v2 should succeed");
            t.Equals(loaded.aniso, 8, "aniso should round-trip");
            t.Equals(loaded.texturePack, src.texturePack, "texture_pack should round-trip");
            t.Equals(loaded.volume, 75, "volume should round-trip");
            t.Equals(loaded.muted, true, "muted should round-trip");
            t.Equals(loaded.muteUnfocused, true, "mute_unfocused should round-trip");
            t.Equals(loaded.controlPreset, std::string("kbm"), "control_preset should round-trip");
            t.Equals(loaded.controlBindings["cross"], std::string("MouseLeft,Space"), "[controls] cross should round-trip");
            t.Equals(loaded.controlBindings["select"], std::string("Tab"), "[controls] select should round-trip");
            std::filesystem::remove(tmpPath, ec);
        });

        tc.Run("scePadRead with real PS2Runtime is not shadowed by ps2_pad and honors setPadUiCapturesInput", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;
            PS2Runtime runtime;

            // Verify PSPadBackend::readState returns false on desktop so Pad.cpp is authoritative.
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            uint8_t backendProbe[32]{};
            t.IsFalse(runtime.padBackend().readState(0, 0, backendProbe, sizeof(backendProbe)),
                      "PSPadBackend::readState must return false on desktop");
#endif

            ps2_stubs::clearPadOverrideState();
            ps2_stubs::clearPadTestHostState();
            ps2_stubs::setPadUiCapturesInput(false);
            ps2_stubs::scePadInit(rdram.data(), &ctx, &runtime);
            openPadPort(ctx, rdram);

            // Switch to analog + pressure mode.
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, &runtime);
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, &runtime);

            const uint16_t activeButtons = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCross & ~kPadBtnL1 & ~kPadBtnL2 & ~kPadBtnUp);
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::DualSense,
                                             ps2_stubs::PadControllerTransport::Bluetooth,
                                             "DualSense",
                                             activeButtons,
                                             0x20u, 0xE0u, 0x40u, 0xC0u,
                                             200u, 40u, true);

            const auto info = ps2_stubs::getPadControllerInfo(0);
            t.IsTrue(info.kind == ps2_stubs::PadControllerKind::DualSense, "controller kind should be DualSense");
            t.IsTrue(info.transport == ps2_stubs::PadControllerTransport::Bluetooth, "controller transport should be Bluetooth");
            t.Equals(info.name, std::string("DualSense"), "controller name should match");
            t.IsTrue(ps2_stubs::isPlayStationController(0), "DualSense should report as PlayStation controller");

            // Read with REAL non-null PS2Runtime.
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, kPadDataAddr);
            ps2_stubs::scePadRead(rdram.data(), &ctx, &runtime);
            t.Equals(static_cast<uint32_t>(getRegU32(&ctx, 2)), static_cast<uint32_t>(1u), "scePadRead with real runtime should succeed");

            const auto dbg1 = ps2_stubs::getPadDebugSnapshot();
            t.IsFalse(dbg1.ports[0][0].lastUsedBackend, "desktop scePadRead must not be shadowed by PSPadBackend");
            t.IsFalse(dbg1.ports[0][0].lastUsedOverride, "should read host snapshot, not override");
            t.Equals(readButtons(rdram), activeButtons, "buttons should match host DualSense state");
            const uint8_t *data = rdram.data() + kPadDataAddr;
            t.Equals(data[4], static_cast<uint8_t>(0x40u), "rx should match host snapshot");
            t.Equals(data[5], static_cast<uint8_t>(0xC0u), "ry should match host snapshot");
            t.Equals(data[6], static_cast<uint8_t>(0x20u), "lx should match host snapshot");
            t.Equals(data[7], static_cast<uint8_t>(0xE0u), "ly should match host snapshot");
            t.Equals(data[17], static_cast<uint8_t>(200u), "L2 analog pressure should propagate");
            t.Equals(data[19], static_cast<uint8_t>(40u), "R2 analog pressure should propagate");

            // Verify setPadUiCapturesInput(true) suppresses buttons, sticks, and analog triggers cleanly.
            ps2_stubs::setPadUiCapturesInput(true);
            t.IsTrue(ps2_stubs::padUiCapturesInput(), "padUiCapturesInput should reflect true");
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, kPadDataAddr);
            ps2_stubs::scePadRead(rdram.data(), &ctx, &runtime);
            t.Equals(readButtons(rdram), static_cast<uint16_t>(0xFFFFu), "UI capture must suppress all buttons to 0xFFFF");
            t.Equals(data[4], static_cast<uint8_t>(0x80u), "UI capture must center rx");
            t.Equals(data[5], static_cast<uint8_t>(0x80u), "UI capture must center ry");
            t.Equals(data[6], static_cast<uint8_t>(0x80u), "UI capture must center lx");
            t.Equals(data[7], static_cast<uint8_t>(0x80u), "UI capture must center ly");
            t.Equals(data[17], static_cast<uint8_t>(0x00u), "UI capture must zero L2 pressure");
            t.Equals(data[19], static_cast<uint8_t>(0x00u), "UI capture must zero R2 pressure");

            // Verify pollPadMenuNav fires rising-edge menu events cleanly even while UI captures guest input.
            const auto nav1 = ps2_stubs::pollPadMenuNav();
            t.IsTrue(nav1.up, "menu nav should fire up on rising edge");
            t.IsTrue(nav1.confirm, "menu nav should fire confirm (Cross) on rising edge");
            t.IsTrue(nav1.tabPrev, "menu nav should fire tabPrev (L1) on rising edge");
            t.IsTrue(nav1.toggleMenu, "menu nav should fire toggleMenu (PS button) on rising edge");

            const auto nav2 = ps2_stubs::pollPadMenuNav();
            t.IsFalse(nav2.confirm, "confirm must not repeat while held");
            t.IsFalse(nav2.tabPrev, "tabPrev must not repeat while held");
            t.IsFalse(nav2.toggleMenu, "toggleMenu must not repeat while held");

            // Release UI capture and verify input resumes immediately.
            ps2_stubs::setPadUiCapturesInput(false);
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, kPadDataAddr);
            ps2_stubs::scePadRead(rdram.data(), &ctx, &runtime);
            t.Equals(readButtons(rdram), activeButtons, "buttons should resume after releasing UI capture");

            ps2_stubs::clearPadTestHostState();
            closePadPort(ctx, rdram);
        });

        tc.Run("SonyHidWin32 pure parsers handle DS4 USB/BT and DualSense USB/BT enhanced & fallback reports", [](TestCase &t)
               {
            using Model = ps2_stubs::SonyControllerModel;
            using Transport = ps2_stubs::SonyHidTransport;

            t.IsTrue(ps2_stubs::classifySonyProductId(0x054Cu, 0x05C4u) == Model::DualShock4, "DS4 v1 PID should classify");
            t.IsTrue(ps2_stubs::classifySonyProductId(0x054Cu, 0x09CCu) == Model::DualShock4, "DS4 v2 PID should classify");
            t.IsTrue(ps2_stubs::classifySonyProductId(0x054Cu, 0x0BA0u) == Model::DualShock4, "DS4 USB adapter PID should classify");
            t.IsTrue(ps2_stubs::classifySonyProductId(0x054Cu, 0x0CE6u) == Model::DualSense, "DualSense PID should classify");
            t.IsTrue(ps2_stubs::classifySonyProductId(0x054Cu, 0x0DF2u) == Model::DualSenseEdge, "DualSense Edge PID should classify");
            t.IsTrue(ps2_stubs::classifySonyProductId(0x045Eu, 0x028Eu) == Model::None, "non-Sony VID must be rejected");

            t.IsTrue(ps2_stubs::detectSonyHidTransport(0x09CCu, 64u) == Transport::USB, "64B input report -> USB");
            t.IsTrue(ps2_stubs::detectSonyHidTransport(0x09CCu, 547u) == Transport::Bluetooth, ">64B input report -> Bluetooth");
            t.IsTrue(ps2_stubs::detectSonyHidTransport(0x0CE6u, 78u) == Transport::Bluetooth, "78B DualSense report -> Bluetooth");
            t.IsTrue(ps2_stubs::detectSonyHidTransport(0x0BA0u, 64u) == Transport::USB, "DS4 adapter -> USB");
            t.IsTrue(ps2_stubs::detectSonyHidTransport(0x0CE6u, 32u) == Transport::None, "<64B report -> None");

            // 1. DS4 USB (0x01, o=0)
            std::array<uint8_t, 64> ds4Usb{};
            ds4Usb[0] = 0x01u;
            ds4Usb[1] = 0x10u; // lx
            ds4Usb[2] = 0x20u; // ly
            ds4Usb[3] = 0x30u; // rx
            ds4Usb[4] = 0x40u; // ry
            ds4Usb[5] = static_cast<uint8_t>(1u | 0x20u | 0x80u); // NE (Up+Right) + Cross + Triangle
            ds4Usb[6] = static_cast<uint8_t>(0x01u | 0x20u | 0x40u); // L1 + Options(Start) + L3
            ds4Usb[7] = static_cast<uint8_t>(0x01u | 0x02u); // PS + Touchpad
            ds4Usb[8] = 0xC8u; // L2 analog = 200 (>= 64 -> L2 digital pressed)
            ds4Usb[9] = 0x10u; // R2 analog = 16 (< 64 -> R2 digital not pressed)
            ps2_stubs::SonyHidParsedState parsed{};
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualShock4, Transport::USB, ds4Usb.data(), ds4Usb.size(), parsed),
                     "DS4 USB report should parse");
            const uint16_t expectedDs4Usb = static_cast<uint16_t>(
                0xFFFFu & ~kPadBtnUp & ~kPadBtnRight & ~kPadBtnCross & ~kPadBtnTriangle &
                ~kPadBtnL1 & ~kPadBtnStart & ~kPadBtnL3 & ~kPadBtnL2);
            t.Equals(parsed.buttons, expectedDs4Usb, "DS4 USB active-low buttons should match");
            t.Equals(parsed.lx, static_cast<uint8_t>(0x10u), "DS4 USB lx");
            t.Equals(parsed.ly, static_cast<uint8_t>(0x20u), "DS4 USB ly");
            t.Equals(parsed.rx, static_cast<uint8_t>(0x30u), "DS4 USB rx");
            t.Equals(parsed.ry, static_cast<uint8_t>(0x40u), "DS4 USB ry");
            t.Equals(parsed.l2Pressure, static_cast<uint8_t>(0xC8u), "DS4 USB L2 pressure");
            t.Equals(parsed.r2Pressure, static_cast<uint8_t>(0x10u), "DS4 USB R2 pressure");
            t.IsTrue(parsed.psButton, "DS4 USB PS button");
            t.IsTrue(parsed.touchpadClick, "DS4 USB touchpad click");

            // 2. DS4 BT enhanced (0x11, o=2)
            std::array<uint8_t, 78> ds4Bt{};
            ds4Bt[0] = 0x11u;
            ds4Bt[1] = 0xC0u;
            ds4Bt[2] = 0x00u;
            ds4Bt[3] = 0xAAu; // lx
            ds4Bt[4] = 0xBBu; // ly
            ds4Bt[5] = 0xCCu; // rx
            ds4Bt[6] = 0xDDu; // ry
            ds4Bt[7] = static_cast<uint8_t>(5u | 0x10u | 0x40u); // SW (Down+Left) + Square + Circle
            ds4Bt[8] = static_cast<uint8_t>(0x02u | 0x10u | 0x80u); // R1 + Share(Select) + R3
            ds4Bt[9] = 0x00u;
            ds4Bt[10] = 0x00u; // L2
            ds4Bt[11] = 0xFFu; // R2
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualShock4, Transport::Bluetooth, ds4Bt.data(), ds4Bt.size(), parsed),
                     "DS4 BT 0x11 report should parse");
            const uint16_t expectedDs4Bt = static_cast<uint16_t>(
                0xFFFFu & ~kPadBtnDown & ~kPadBtnLeft & ~kPadBtnSquare & ~kPadBtnCircle &
                ~kPadBtnR1 & ~kPadBtnSelect & ~kPadBtnR3 & ~kPadBtnR2);
            t.Equals(parsed.buttons, expectedDs4Bt, "DS4 BT active-low buttons should match");
            t.Equals(parsed.lx, static_cast<uint8_t>(0xAAu), "DS4 BT lx");
            t.Equals(parsed.ry, static_cast<uint8_t>(0xDDu), "DS4 BT ry");
            t.Equals(parsed.r2Pressure, static_cast<uint8_t>(0xFFu), "DS4 BT R2 pressure");
            t.IsFalse(parsed.psButton, "DS4 BT PS button clear");

            // 3. DualSense USB (0x01, o=0: triggers precede buttons!)
            std::array<uint8_t, 64> ds5Usb{};
            ds5Usb[0] = 0x01u;
            ds5Usb[1] = 0x11u; // lx
            ds5Usb[2] = 0x22u; // ly
            ds5Usb[3] = 0x33u; // rx
            ds5Usb[4] = 0x44u; // ry
            ds5Usb[5] = 0x90u; // L2 analog
            ds5Usb[6] = 0x20u; // R2 analog
            ds5Usb[7] = 0x55u; // seq
            ds5Usb[8] = static_cast<uint8_t>(0u | 0x20u); // North (Up) + Cross
            ds5Usb[9] = static_cast<uint8_t>(0x02u | 0x20u); // R1 + Options(Start)
            ds5Usb[10] = 0x01u; // PS
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualSense, Transport::USB, ds5Usb.data(), ds5Usb.size(), parsed),
                     "DualSense USB report should parse");
            const uint16_t expectedDs5Usb = static_cast<uint16_t>(
                0xFFFFu & ~kPadBtnUp & ~kPadBtnCross & ~kPadBtnR1 & ~kPadBtnStart & ~kPadBtnL2);
            t.Equals(parsed.buttons, expectedDs5Usb, "DualSense USB buttons should match");
            t.Equals(parsed.l2Pressure, static_cast<uint8_t>(0x90u), "DualSense USB L2 pressure");
            t.Equals(parsed.r2Pressure, static_cast<uint8_t>(0x20u), "DualSense USB R2 pressure");
            t.IsTrue(parsed.psButton, "DualSense USB PS button");

            // 4. DualSense Edge BT enhanced (0x31, o=1)
            std::array<uint8_t, 78> ds5Bt{};
            ds5Bt[0] = 0x31u;
            ds5Bt[1] = 0x02u; // BT header
            ds5Bt[2] = 0x51u; // lx
            ds5Bt[3] = 0x62u; // ly
            ds5Bt[4] = 0x73u; // rx
            ds5Bt[5] = 0x84u; // ry
            ds5Bt[6] = 0x10u; // L2
            ds5Bt[7] = 0xE0u; // R2
            ds5Bt[8] = 0x99u; // seq
            ds5Bt[9] = static_cast<uint8_t>(6u | 0x80u); // West (Left) + Triangle
            ds5Bt[10] = static_cast<uint8_t>(0x01u | 0x10u | 0x40u); // L1 + Create(Select) + L3
            ds5Bt[11] = 0x02u; // Touchpad
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualSenseEdge, Transport::Bluetooth, ds5Bt.data(), ds5Bt.size(), parsed),
                     "DualSense Edge BT 0x31 report should parse");
            const uint16_t expectedDs5Bt = static_cast<uint16_t>(
                0xFFFFu & ~kPadBtnLeft & ~kPadBtnTriangle & ~kPadBtnL1 & ~kPadBtnSelect & ~kPadBtnL3 & ~kPadBtnR2);
            t.Equals(parsed.buttons, expectedDs5Bt, "DualSense Edge BT 0x31 buttons should match");
            t.Equals(parsed.lx, static_cast<uint8_t>(0x51u), "DualSense Edge BT lx");
            t.Equals(parsed.r2Pressure, static_cast<uint8_t>(0xE0u), "DualSense Edge BT R2 pressure");
            t.IsTrue(parsed.touchpadClick, "DualSense Edge BT touchpad click");

            // 5. DualSense BT unenhanced fallback (0x01, DS4-compatible layout)
            std::array<uint8_t, 10> ds5BtFallback{};
            ds5BtFallback[0] = 0x01u;
            ds5BtFallback[1] = 0x70u;
            ds5BtFallback[2] = 0x90u;
            ds5BtFallback[3] = 0x80u;
            ds5BtFallback[4] = 0x80u;
            ds5BtFallback[5] = static_cast<uint8_t>(8u | 0x40u); // neutral hat + Circle
            ds5BtFallback[6] = 0x08u; // R2 digital bit
            ds5BtFallback[7] = 0x00u;
            ds5BtFallback[8] = 0x00u;
            ds5BtFallback[9] = 0x7Fu;
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualSense, Transport::Bluetooth, ds5BtFallback.data(), ds5BtFallback.size(), parsed),
                     "DualSense BT unenhanced 0x01 fallback should parse");
            const uint16_t expectedFallback = static_cast<uint16_t>(0xFFFFu & ~kPadBtnCircle & ~kPadBtnR2);
            t.Equals(parsed.buttons, expectedFallback, "DualSense BT fallback buttons should match");
            t.Equals(parsed.r2Pressure, static_cast<uint8_t>(0x7Fu), "DualSense BT fallback R2 pressure");

            // Truncated / unknown report ID must fail cleanly.
            t.IsFalse(ps2_stubs::parseSonyInputReport(Model::DualSense, Transport::USB, ds5Usb.data(), 5u, parsed),
                      "truncated report must return false");
            ds5Bt[0] = 0x99u;
            t.IsFalse(ps2_stubs::parseSonyInputReport(Model::DualSense, Transport::Bluetooth, ds5Bt.data(), ds5Bt.size(), parsed),
                      "unknown report ID must return false");
        });

        tc.Run("SonyHidWin32 rumble packet builders and exact IEEE 802.3 CRC-32 verification", [](TestCase &t)
               {
            using Model = ps2_stubs::SonyControllerModel;
            using Transport = ps2_stubs::SonyHidTransport;

            auto readLe32 = [](const uint8_t *p) -> uint32_t
            {
                return static_cast<uint32_t>(p[0]) |
                       (static_cast<uint32_t>(p[1]) << 8u) |
                       (static_cast<uint32_t>(p[2]) << 16u) |
                       (static_cast<uint32_t>(p[3]) << 24u);
            };

            // Independent IEEE 802.3 CRC-32 check: zlib.crc32(b'\xA2' + b'123456789') == 0x63DA9F12
            const uint8_t digits[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
            t.Equals(ps2_stubs::computeSonyBtOutputCrc32(digits, sizeof(digits)),
                     static_cast<uint32_t>(0x63DA9F12u),
                     "0xA2-seeded IEEE 802.3 CRC-32 must match reference vector");

            std::array<uint8_t, 78> pkt{};

            // DS4 USB (32B, 0x05)
            const size_t ds4UsbLen = ps2_stubs::buildSonyRumbleReport(
                Model::DualShock4, Transport::USB, 0x44u, 0xBBu, 0u, pkt.data(), pkt.size());
            t.Equals(ds4UsbLen, static_cast<size_t>(32u), "DS4 USB rumble packet should be 32 bytes");
            t.Equals(pkt[0], static_cast<uint8_t>(0x05u), "DS4 USB report ID");
            t.Equals(pkt[1], static_cast<uint8_t>(0x01u), "DS4 USB rumble-only flag");
            t.Equals(pkt[4], static_cast<uint8_t>(0x44u), "DS4 USB small/right motor");
            t.Equals(pkt[5], static_cast<uint8_t>(0xBBu), "DS4 USB large/left motor");

            // DS4 BT (78B, 0x11 + IEEE 802.3 CRC-32 == 0xA8381D04)
            const size_t ds4BtLen = ps2_stubs::buildSonyRumbleReport(
                Model::DualShock4, Transport::Bluetooth, 0x44u, 0xBBu, 0u, pkt.data(), pkt.size());
            t.Equals(ds4BtLen, static_cast<size_t>(78u), "DS4 BT rumble packet should be 78 bytes");
            t.Equals(pkt[0], static_cast<uint8_t>(0x11u), "DS4 BT report ID");
            t.Equals(pkt[1], static_cast<uint8_t>(0xC0u), "DS4 BT HID+CRC header");
            t.Equals(pkt[3], static_cast<uint8_t>(0x01u), "DS4 BT rumble-only flag");
            t.Equals(pkt[6], static_cast<uint8_t>(0x44u), "DS4 BT small/right motor");
            t.Equals(pkt[7], static_cast<uint8_t>(0xBBu), "DS4 BT large/left motor");
            t.Equals(readLe32(pkt.data() + 74u), static_cast<uint32_t>(0xA8381D04u),
                     "DS4 BT trailing CRC-32 must match exact IEEE 802.3 reference");

            // DualSense USB (48B, 0x02)
            const size_t ds5UsbLen = ps2_stubs::buildSonyRumbleReport(
                Model::DualSense, Transport::USB, 0x22u, 0xCCu, 0u, pkt.data(), pkt.size());
            t.Equals(ds5UsbLen, static_cast<size_t>(48u), "DualSense USB rumble packet should be 48 bytes");
            t.Equals(pkt[0], static_cast<uint8_t>(0x02u), "DualSense USB report ID");
            t.Equals(pkt[1], static_cast<uint8_t>(0x03u), "DualSense USB compatible vibration flags");
            t.Equals(pkt[3], static_cast<uint8_t>(0x22u), "DualSense USB small/right motor");
            t.Equals(pkt[4], static_cast<uint8_t>(0xCCu), "DualSense USB large/left motor");

            // DualSense Edge BT (78B, 0x31, seq=5 -> 0x50, CRC-32 == 0x7FE968CC)
            const size_t ds5BtLen = ps2_stubs::buildSonyRumbleReport(
                Model::DualSenseEdge, Transport::Bluetooth, 0x22u, 0xCCu, 5u, pkt.data(), pkt.size());
            t.Equals(ds5BtLen, static_cast<size_t>(78u), "DualSense BT rumble packet should be 78 bytes");
            t.Equals(pkt[0], static_cast<uint8_t>(0x31u), "DualSense BT report ID");
            t.Equals(pkt[1], static_cast<uint8_t>(0x50u), "DualSense BT 4-bit sequence in upper nibble");
            t.Equals(pkt[2], static_cast<uint8_t>(0x10u), "DualSense BT output tag");
            t.Equals(pkt[3], static_cast<uint8_t>(0x03u), "DualSense BT compatible vibration flags");
            t.Equals(pkt[5], static_cast<uint8_t>(0x22u), "DualSense BT small/right motor");
            t.Equals(pkt[6], static_cast<uint8_t>(0xCCu), "DualSense BT large/left motor");
            t.Equals(readLe32(pkt.data() + 74u), static_cast<uint32_t>(0x7FE968CCu),
                     "DualSense BT seq=5 CRC-32 must match exact IEEE 802.3 reference");

            // DualSense BT 4-bit sequence wrapping (0x1F -> 0x0F -> 0xF0, CRC-32 == 0xD0952854)
            const size_t ds5BtWrapLen = ps2_stubs::buildSonyRumbleReport(
                Model::DualSense, Transport::Bluetooth, 0x22u, 0xCCu, 0x1Fu, pkt.data(), pkt.size());
            t.Equals(ds5BtWrapLen, static_cast<size_t>(78u), "DualSense BT wrapped seq packet should be 78 bytes");
            t.Equals(pkt[1], static_cast<uint8_t>(0xF0u), "DualSense BT sequence must mask to 4 bits");
            t.Equals(readLe32(pkt.data() + 74u), static_cast<uint32_t>(0xD0952854u),
                     "DualSense BT seq=15 CRC-32 must match exact IEEE 802.3 reference");

            // Insufficient buffer capacity returns 0.
            t.Equals(ps2_stubs::buildSonyRumbleReport(Model::DualSense, Transport::Bluetooth, 1u, 1u, 0u, pkt.data(), 40u),
                     static_cast<size_t>(0u), "undersized buffer must fail cleanly");
        });

        tc.Run("live F2 controls remapper APIs set, reset, get, format, and safely handle headless capture", [](TestCase &t)
               {
            ps2_stubs::clearPadCustomBindings();
            ps2_stubs::setPadControlPreset(ps2_stubs::PadControlPreset::Classic);

            t.Equals(ps2_stubs::formatPadBindingsSummary(ps2_stubs::PadAction::Cross),
                     std::string("X, Space"),
                     "Classic Cross summary should list X, Space");
            t.IsTrue(ps2_stubs::getPadCustomBindings().empty(), "custom bindings should start empty");

            ps2_stubs::setPadActionCustomBinding(ps2_stubs::PadAction::Cross, "KP0, MouseSide");
            ps2_stubs::setPadActionCustomBinding(ps2_stubs::PadAction::L1, "WheelUp");
            t.Equals(ps2_stubs::formatPadBindingsSummary(ps2_stubs::PadAction::Cross),
                     std::string("KP0, MouseSide"),
                     "custom Cross summary should reflect new binding");

            auto custom = ps2_stubs::getPadCustomBindings();
            t.Equals(custom.size(), static_cast<size_t>(2u), "should report 2 custom bindings");
            t.Equals(custom["cross"], std::string("KP0,MouseSide"), "custom cross CSV should round-trip KP0");
            t.Equals(custom["l1"], std::string("WheelUp"), "custom l1 CSV should report WheelUp");

            ps2_stubs::resetPadActionCustomBinding(ps2_stubs::PadAction::Cross);
            custom = ps2_stubs::getPadCustomBindings();
            t.Equals(custom.size(), static_cast<size_t>(1u), "resetting Cross should leave only l1 custom");
            t.IsTrue(custom.find("cross") == custom.end(), "cross override should be cleared");
            t.Equals(ps2_stubs::formatPadBindingsSummary(ps2_stubs::PadAction::Cross),
                     std::string("X, Space"),
                     "Cross summary should revert to Classic preset");

            ps2_stubs::PadHostBinding captured{};
            bool cancelled = true;
            t.IsFalse(ps2_stubs::captureNextHostBinding(captured, cancelled),
                      "headless captureNextHostBinding should return false");
            t.IsFalse(cancelled, "headless captureNextHostBinding should clear cancelled flag");

            ps2_stubs::clearPadCustomBindings();
        });

        tc.Run("savePadRuntimeState and loadPadRuntimeState round-trip guest state without overwriting host settings", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;

            // Set initial host user settings + guest pad state.
            ps2_stubs::clearPadOverrideState();
            ps2_stubs::clearPadCustomBindings();
            ps2_stubs::setPadControlPreset(ps2_stubs::PadControlPreset::ModernKbm);
            ps2_stubs::setPadDeadzone(0.24f);
            ps2_stubs::setPadRumbleEnabled(true);
            ps2_stubs::setPadMouseCameraOptions(true, 1.8f, true);
            ps2_stubs::setPadActionCustomBinding(ps2_stubs::PadAction::Square, "G");

            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
            openPadPort(ctx, rdram);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 1u);
            setRegU32(ctx, 7, 3u);
            ps2_stubs::scePadSetMainMode(rdram.data(), &ctx, nullptr);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            ps2_stubs::scePadEnterPressMode(rdram.data(), &ctx, nullptr);

            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, 0xAA55u);
            ps2_stubs::scePadSetButtonInfo(rdram.data(), &ctx, nullptr);

            const uint32_t alignAddr = kPadDataAddr + 0x100u;
            rdram[alignAddr + 0] = 1u;
            rdram[alignAddr + 1] = 0u;
            rdram[alignAddr + 2] = 0xFFu;
            rdram[alignAddr + 3] = 0xFFu;
            rdram[alignAddr + 4] = 0xFFu;
            rdram[alignAddr + 5] = 0xFFu;
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, alignAddr);
            ps2_stubs::scePadSetActAlign(rdram.data(), &ctx, nullptr);

            const uint32_t actAddr = kPadDataAddr + 0x140u;
            rdram[actAddr + 0] = 200u;
            rdram[actAddr + 1] = 1u;
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, actAddr);
            ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, nullptr);

            runPadRead(ctx, rdram);
            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            const uint32_t expectedNextFrame = getRegU32(&ctx, 2) + 1u;

            // Prefix with 4 sentinel bytes to ensure append + offset semantics work cleanly.
            std::vector<uint8_t> blob{0xDEu, 0xADu, 0xBEu, 0xEFu};
            ps2_stubs::savePadRuntimeState(blob);
            t.IsTrue(blob.size() > 4u, "savePadRuntimeState should append serialized state");

            // Mutate BOTH guest state and host user settings.
            ps2_stubs::scePadEnd(rdram.data(), &ctx, nullptr);
            for (int i = 0; i < 5; ++i)
                ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);

            ps2_stubs::setPadControlPreset(ps2_stubs::PadControlPreset::Classic);
            ps2_stubs::setPadDeadzone(0.06f);
            ps2_stubs::setPadRumbleEnabled(false);
            ps2_stubs::setPadMouseCameraOptions(false, 0.7f, false);
            ps2_stubs::setPadActionCustomBinding(ps2_stubs::PadAction::Square, "H");

            // Truncated payload must fail cleanly without advancing offset.
            size_t badOffset = 4u;
            t.IsFalse(ps2_stubs::loadPadRuntimeState(blob.data(), blob.size() - 5u, badOffset),
                      "truncated payload must fail cleanly");
            t.Equals(badOffset, static_cast<size_t>(4u), "failed load must not advance offset");

            // Restore from offset 4.
            size_t offset = 4u;
            t.IsTrue(ps2_stubs::loadPadRuntimeState(blob.data(), blob.size(), offset),
                     "loadPadRuntimeState should succeed");
            t.Equals(offset, blob.size(), "loadPadRuntimeState should consume exact serialized span");

            // Verify guest state restored + rumble stopped on restore.
            const auto dbg = ps2_stubs::getPadDebugSnapshot();
            t.IsTrue(dbg.ports[0][0].open, "port 0 should be restored open");
            t.IsTrue(dbg.ports[0][0].analogMode, "port 0 analogMode should be restored");
            t.IsTrue(dbg.ports[0][0].pressureEnabled, "port 0 pressureEnabled should be restored");
            t.Equals(dbg.ports[0][0].buttonMask, static_cast<uint16_t>(0xAA55u), "buttonMask should be restored");
            t.Equals(dbg.ports[0][0].dmaAddr, static_cast<uint32_t>(kPadDataAddr + 0x200u), "dmaAddr should be restored");
            t.IsTrue(dbg.ports[0][0].readCount >= 1u, "readCount should be restored");

            const auto rumble = ps2_stubs::getPadRumbleState(0);
            t.Equals(rumble.actAlign[0], static_cast<uint8_t>(1u), "actAlign[0] should be restored");
            t.Equals(rumble.actAlign[1], static_cast<uint8_t>(0u), "actAlign[1] should be restored");
            t.Equals(rumble.smallMotor, static_cast<uint8_t>(0u), "small motor should be stopped on restore");
            t.Equals(rumble.largeMotor, static_cast<uint8_t>(0u), "large motor should be stopped on restore");

            ps2_stubs::scePadGetFrameCount(nullptr, &ctx, nullptr);
            t.Equals(getRegU32(&ctx, 2), expectedNextFrame, "pad frame counter should be restored");

            // Verify host user settings were NOT overwritten by save-state restore.
            t.IsTrue(ps2_stubs::padControlPreset() == ps2_stubs::PadControlPreset::Classic,
                     "host control preset must not be overwritten");
            t.IsTrue(std::fabs(ps2_stubs::padDeadzone() - 0.06f) < 0.001f,
                     "host deadzone must not be overwritten");
            t.IsFalse(ps2_stubs::padRumbleEnabled(), "host rumble preference must not be overwritten");
            t.IsFalse(ps2_stubs::padMouseCameraEnabled(), "host mouse camera toggle must not be overwritten");
            t.Equals(ps2_stubs::formatPadBindingsSummary(ps2_stubs::PadAction::Square),
                     std::string("H"),
                     "host custom bindings must not be overwritten");

            // Restore clean default Pad settings for any subsequent tests.
            ps2_stubs::clearPadCustomBindings();
            ps2_stubs::setPadControlPreset(ps2_stubs::PadControlPreset::Classic);
            ps2_stubs::setPadDeadzone(0.12f);
            ps2_stubs::setPadRumbleEnabled(true);
            ps2_stubs::setPadMouseCameraOptions(false, 1.0f, false);
            closePadPort(ctx, rdram);
            ps2_stubs::scePadInit(rdram.data(), &ctx, nullptr);
        });

        tc.Run("ps2_present phase-locked interpolation cadence, flow grid sizing, and new settings round-trip", [](TestCase &t)
               {
            using Mode = ps2_present::FrameInterpMode;

            // 1. Bypass gates (Off, !is3dGameplay, !hasValidHistory, 60 FPS desktop >= 45 FPS, < 10 FPS)
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Off, true, true, 30.0, 0.0, 60.0, 0) - 1.0f) < 1e-4f,
                     "Mode::Off must bypass interpolation (alpha=1.0)");
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Fixed60, false, true, 30.0, 0.0, 60.0, 0) - 1.0f) < 1e-4f,
                     "!is3dGameplay must bypass interpolation (alpha=1.0)");
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Fixed60, true, false, 30.0, 0.0, 60.0, 0) - 1.0f) < 1e-4f,
                     "!hasValidHistory must bypass interpolation (alpha=1.0)");
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Fixed60, true, true, 60.0, 0.0, 60.0, 0) - 1.0f) < 1e-4f,
                     "60 FPS desktop/2D cadence must bypass interpolation");
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 5.0, 0.0, 120.0, 0) - 1.0f) < 1e-4f,
                     "<10 FPS paused/loading cadence must bypass interpolation");

            // 2. Fixed60 & Auto on 60 Hz host: phase-locked 0.5 / 1.0 alternation
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Fixed60, true, true, 30.0, 0.0, 60.0, 0) - 0.5f) < 1e-4f,
                     "Fixed60 60Hz subframe 0 should emit 0.5");
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Fixed60, true, true, 30.0, 16.67, 60.0, 1) - 1.0f) < 1e-4f,
                     "Fixed60 60Hz subframe 1 should emit 1.0");
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 0.0, 60.0, 0) - 0.5f) < 1e-4f,
                     "Auto 60Hz subframe 0 should emit 0.5");
            t.IsTrue(std::fabs(ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 16.67, 60.0, 1) - 1.0f) < 1e-4f,
                     "Auto 60Hz subframe 1 should emit 1.0");

            // 3. Auto on 120 Hz & 144 Hz VRR displays: smooth monotonic progression to 1.0
            const float a120_0 = ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 0.0, 120.0, 0);
            const float a120_1 = ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 8.33, 120.0, 1);
            const float a120_2 = ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 16.67, 120.0, 2);
            const float a120_3 = ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 25.0, 120.0, 3);
            t.IsTrue(a120_0 > 0.20f && a120_0 < 0.30f, "Auto 120Hz step 0 should be ~0.25");
            t.IsTrue(a120_1 > a120_0 && a120_1 < 0.55f, "Auto 120Hz step 1 should be ~0.50");
            t.IsTrue(a120_2 > a120_1 && a120_2 < 0.80f, "Auto 120Hz step 2 should be ~0.75");
            t.IsTrue(std::fabs(a120_3 - 1.0f) < 1e-4f, "Auto 120Hz step 3 should settle at 1.0");

            const float a144_0 = ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 0.0, 144.0, 0);
            const float a144_2 = ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 13.89, 144.0, 2);
            const float a144_4 = ps2_present::computePhaseLockedInterpAlpha(Mode::Auto, true, true, 30.0, 27.78, 144.0, 4);
            t.IsTrue(a144_0 > 0.15f && a144_0 < 0.30f, "Auto 144Hz step 0 should be ~0.21");
            t.IsTrue(a144_2 > a144_0 && a144_2 < 0.75f, "Auto 144Hz step 2 should advance smoothly");
            t.IsTrue(std::fabs(a144_4 - 1.0f) < 1e-4f, "Auto 144Hz final step should settle at 1.0");

            // 4. computeFlowGridSize capping and aspect preservation
            int fw = 0, fh = 0;
            ps2_present::computeFlowGridSize(640, 448, fw, fh);
            t.Equals(fw, 320, "640x448 flow width should be 320");
            t.Equals(fh, 224, "640x448 flow height should be 224");

            ps2_present::computeFlowGridSize(1920, 1080, fw, fh);
            t.Equals(fw, 960, "1920x1080 flow width should be 960");
            t.Equals(fh, 540, "1920x1080 flow height should be 540");

            ps2_present::computeFlowGridSize(3840, 2160, fw, fh);
            t.IsTrue(fw <= 960 && fh <= 540, "4K flow grid must stay capped at <= 960x540");
            t.Equals(fw, 960, "4K flow width should cap at 960");
            t.Equals(fh, 540, "4K flow height should cap at 540");

            ps2_present::computeFlowGridSize(3440, 1440, fw, fh);
            t.IsTrue(fw <= 960 && fh <= 540, "ultrawide flow grid must stay capped at <= 960x540");
            t.Equals(fw, 960, "3440x1440 flow width should cap at 960");
            t.IsTrue(fh >= 398 && fh <= 406, "3440x1440 flow height should preserve 21:9 aspect (~402)");

            // 5. Wave 2/3 ps2_settings.h fields INI round-trip
            const auto tmpPath = std::filesystem::temp_directory_path() / "ps2x_test_settings_wave3.ini";
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);

            ps2_settings::RuntimeSettings src{};
            src.frameInterp = "auto";
            src.sharpness = 64;
            src.dither = false;
            src.gamma = 1.15f;
            src.postFx = "vibrant";
            src.pauseUnfocused = true;
            src.fastForwardSpeed = 3;

            t.IsTrue(ps2_settings::saveSettingsFile(tmpPath, src), "saveSettingsFile wave3 fields should succeed");

            ps2_settings::RuntimeSettings loaded{};
            t.IsTrue(ps2_settings::loadSettingsFile(tmpPath, loaded), "loadSettingsFile wave3 fields should succeed");
            t.Equals(loaded.frameInterp, std::string("auto"), "frame_interp should round-trip");
            t.Equals(loaded.sharpness, 64, "sharpness should round-trip");
            t.Equals(loaded.dither, false, "dither should round-trip");
            t.IsTrue(std::fabs(loaded.gamma - 1.15f) < 0.01f, "gamma should round-trip");
            t.Equals(loaded.postFx, std::string("vibrant"), "post_fx should round-trip");
            t.Equals(loaded.pauseUnfocused, true, "pause_unfocused should round-trip");
            t.Equals(loaded.fastForwardSpeed, 3, "fast_forward_speed should round-trip");

            std::filesystem::remove(tmpPath, ec);
        });

        tc.Run("ps2_settings full 30-field round-trip, applySettingsFileToEnvIfUnset, and parseFrameInterpMode/parsePostFxMode edge cases", [](TestCase &t)
               {
            const auto tmpPath = std::filesystem::temp_directory_path() / "ps2x_test_settings_all_30_fields.ini";
            const auto aliasPath = std::filesystem::temp_directory_path() / "ps2x_test_settings_aliases.ini";
            const auto missingPath = std::filesystem::temp_directory_path() / "ps2x_test_settings_does_not_exist.ini";
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);
            std::filesystem::remove(aliasPath, ec);
            std::filesystem::remove(missingPath, ec);

            // 1. Populate ALL 30 RuntimeSettings fields with non-default values + [controls] overrides.
            ps2_settings::RuntimeSettings src{};
            src.aspect = "16:10";
            src.hudAspect = "stretch";
            src.gsScale = 4;
            src.msaa = 2;
            src.mipmaps = false;
            src.aniso = 8;
            src.filter = "nearest";
            src.fps = 144;
            src.vsync = true;
            src.vsyncHz = 50;
            src.fullscreen = true;
            src.windowSize = "2560x1440";
            src.texturePack = "D:/dothack/hd_textures";
            src.frameInterp = "auto";
            src.sharpness = 72;
            src.dither = false;
            src.gamma = 1.22f;
            src.postFx = "crt";
            src.pauseUnfocused = true;
            src.fastForwardSpeed = 3;
            src.volume = 63;
            src.muted = true;
            src.muteUnfocused = true;
            src.rumble = false;
            src.mouseCamera = true;
            src.mouseSensitivity = 2.35f;
            src.mouseInvertY = true;
            src.deadzone = 0.27f;
            src.controlPreset = "kbm";
            src.controlBindings = {
                {"circle", "MouseRight,E"},
                {"cross", "MouseLeft,Space"},
                {"l1", "WheelUp"},
                {"ls_up", "W"},
                {"r1", "WheelDown"},
            };

            t.IsTrue(ps2_settings::saveSettingsFile(tmpPath, src), "saveSettingsFile should succeed for all 30 fields");

            ps2_settings::RuntimeSettings loaded{};
            t.IsTrue(ps2_settings::loadSettingsFile(tmpPath, loaded), "loadSettingsFile should succeed for all 30 fields");
            t.Equals(loaded.aspect, src.aspect, "field 1: aspect");
            t.Equals(loaded.hudAspect, src.hudAspect, "field 2: hudAspect");
            t.Equals(loaded.gsScale, src.gsScale, "field 3: gsScale");
            t.Equals(loaded.msaa, src.msaa, "field 4: msaa");
            t.Equals(loaded.mipmaps, src.mipmaps, "field 5: mipmaps");
            t.Equals(loaded.aniso, src.aniso, "field 6: aniso");
            t.Equals(loaded.filter, src.filter, "field 7: filter");
            t.Equals(loaded.fps, src.fps, "field 8: fps");
            t.Equals(loaded.vsync, src.vsync, "field 9: vsync");
            t.Equals(loaded.vsyncHz, src.vsyncHz, "field 10: vsyncHz");
            t.Equals(loaded.fullscreen, src.fullscreen, "field 11: fullscreen");
            t.Equals(loaded.windowSize, src.windowSize, "field 12: windowSize");
            t.Equals(loaded.texturePack, src.texturePack, "field 13: texturePack");
            t.Equals(loaded.frameInterp, src.frameInterp, "field 14: frameInterp");
            t.Equals(loaded.sharpness, src.sharpness, "field 15: sharpness");
            t.Equals(loaded.dither, src.dither, "field 16: dither");
            t.IsTrue(std::fabs(loaded.gamma - src.gamma) < 0.005f, "field 17: gamma");
            t.Equals(loaded.postFx, src.postFx, "field 18: postFx");
            t.Equals(loaded.pauseUnfocused, src.pauseUnfocused, "field 19: pauseUnfocused");
            t.Equals(loaded.fastForwardSpeed, src.fastForwardSpeed, "field 20: fastForwardSpeed");
            t.Equals(loaded.volume, src.volume, "field 21: volume");
            t.Equals(loaded.muted, src.muted, "field 22: muted");
            t.Equals(loaded.muteUnfocused, src.muteUnfocused, "field 23: muteUnfocused");
            t.Equals(loaded.rumble, src.rumble, "field 24: rumble");
            t.Equals(loaded.mouseCamera, src.mouseCamera, "field 25: mouseCamera");
            t.IsTrue(std::fabs(loaded.mouseSensitivity - src.mouseSensitivity) < 0.005f, "field 26: mouseSensitivity");
            t.Equals(loaded.mouseInvertY, src.mouseInvertY, "field 27: mouseInvertY");
            t.IsTrue(std::fabs(loaded.deadzone - src.deadzone) < 0.005f, "field 28: deadzone");
            t.Equals(loaded.controlPreset, src.controlPreset, "field 29: controlPreset");
            t.Equals(loaded.controlBindings.size(), src.controlBindings.size(), "field 30: controlBindings count");
            for (const auto &[action, binding] : src.controlBindings)
            {
                const auto it = loaded.controlBindings.find(action);
                t.IsTrue(it != loaded.controlBindings.end(), "field 30: missing [controls] key " + action);
                if (it != loaded.controlBindings.end())
                    t.Equals(it->second, binding, "field 30: [controls] binding for " + action);
            }

            // 2. Verify applySettingsFileToEnvIfUnset populates all unset vars and preserves pre-set overrides.
            struct ScopedEnvGuard
            {
                struct SavedVar
                {
                    const char *name = nullptr;
                    bool hadOriginal = false;
                    std::string originalValue;
                };
                std::vector<SavedVar> vars;

                static void setVar(const char *name, const std::string &value)
                {
#if defined(_WIN32)
                    _putenv_s(name, value.c_str());
#else
                    setenv(name, value.c_str(), 1);
#endif
                }

                static void unsetVar(const char *name)
                {
#if defined(_WIN32)
                    _putenv_s(name, "");
#else
                    unsetenv(name);
#endif
                }

                explicit ScopedEnvGuard(const std::vector<const char *> &names)
                {
                    vars.reserve(names.size());
                    for (const char *name : names)
                    {
                        SavedVar sv{};
                        sv.name = name;
                        if (const char *cur = std::getenv(name))
                        {
                            sv.hadOriginal = true;
                            sv.originalValue = cur;
                        }
                        vars.push_back(std::move(sv));
                        unsetVar(name);
                    }
                }

                ~ScopedEnvGuard()
                {
                    for (const auto &sv : vars)
                    {
                        if (sv.hadOriginal)
                            setVar(sv.name, sv.originalValue);
                        else
                            unsetVar(sv.name);
                    }
                }
            };

            {
                const std::vector<const char *> envNames = {
                    "DOTHACK_ASPECT",
                    "DOTHACK_HUD_ASPECT",
                    "DOTHACK_GS_SCALE",
                    "DOTHACK_GS_MSAA",
                    "DOTHACK_VK_MIPMAPS",
                    "DOTHACK_VK_ANISO",
                    "DOTHACK_DISPLAY_FILTER",
                    "DOTHACK_FRAME_INTERP",
                    "DOTHACK_SHARPNESS",
                    "DOTHACK_DITHER",
                    "DOTHACK_GAMMA",
                    "DOTHACK_POST_FX",
                    "DOTHACK_PAUSE_UNFOCUSED",
                    "DOTHACK_FAST_FORWARD_SPEED",
                    "DOTHACK_MAX_FPS",
                    "DOTHACK_VSYNC",
                    "DOTHACK_VSYNC_HZ",
                    "DOTHACK_FULLSCREEN",
                    "DOTHACK_WINDOW_SIZE",
                    "DOTHACK_TEXTURE_PACK",
                    "DOTHACK_VOLUME",
                    "DOTHACK_MUTE",
                    "DOTHACK_MUTE_UNFOCUSED",
                    "DOTHACK_CONTROL_PRESET",
                    "DOTHACK_RUMBLE",
                    "DOTHACK_MOUSE_CAMERA",
                    "DOTHACK_MOUSE_SENSITIVITY",
                    "DOTHACK_MOUSE_INVERT_Y",
                    "DOTHACK_DEADZONE",
                };
                ScopedEnvGuard envGuard(envNames);

                t.IsFalse(ps2_settings::applySettingsFileToEnvIfUnset(missingPath),
                          "applySettingsFileToEnvIfUnset should return false for missing file");

                // Pre-set two overrides that must NOT be clobbered by settings.ini.
                ScopedEnvGuard::setVar("DOTHACK_ASPECT", "21:9");
                ScopedEnvGuard::setVar("DOTHACK_VOLUME", "42");

                t.IsTrue(ps2_settings::applySettingsFileToEnvIfUnset(tmpPath),
                         "applySettingsFileToEnvIfUnset should succeed for saved settings.ini");

                auto envVal = [](const char *name) -> std::string
                {
                    const char *v = std::getenv(name);
                    return v ? std::string(v) : std::string("<unset>");
                };

                // Pre-set overrides preserved:
                t.Equals(envVal("DOTHACK_ASPECT"), std::string("21:9"), "pre-set DOTHACK_ASPECT must not be overwritten");
                t.Equals(envVal("DOTHACK_VOLUME"), std::string("42"), "pre-set DOTHACK_VOLUME must not be overwritten");

                // Unset env vars populated from settings.ini:
                t.Equals(envVal("DOTHACK_HUD_ASPECT"), std::string("stretch"), "env DOTHACK_HUD_ASPECT");
                t.Equals(envVal("DOTHACK_GS_SCALE"), std::string("4"), "env DOTHACK_GS_SCALE");
                t.Equals(envVal("DOTHACK_GS_MSAA"), std::string("2"), "env DOTHACK_GS_MSAA");
                t.Equals(envVal("DOTHACK_VK_MIPMAPS"), std::string("0"), "env DOTHACK_VK_MIPMAPS");
                t.Equals(envVal("DOTHACK_VK_ANISO"), std::string("8"), "env DOTHACK_VK_ANISO");
                t.Equals(envVal("DOTHACK_DISPLAY_FILTER"), std::string("nearest"), "env DOTHACK_DISPLAY_FILTER");
                t.Equals(envVal("DOTHACK_FRAME_INTERP"), std::string("auto"), "env DOTHACK_FRAME_INTERP");
                t.Equals(envVal("DOTHACK_SHARPNESS"), std::string("72"), "env DOTHACK_SHARPNESS");
                t.Equals(envVal("DOTHACK_DITHER"), std::string("0"), "env DOTHACK_DITHER");
                t.Equals(envVal("DOTHACK_GAMMA"), std::string("1.22"), "env DOTHACK_GAMMA");
                t.Equals(envVal("DOTHACK_POST_FX"), std::string("crt"), "env DOTHACK_POST_FX");
                t.Equals(envVal("DOTHACK_PAUSE_UNFOCUSED"), std::string("1"), "env DOTHACK_PAUSE_UNFOCUSED");
                t.Equals(envVal("DOTHACK_FAST_FORWARD_SPEED"), std::string("3"), "env DOTHACK_FAST_FORWARD_SPEED");
                t.Equals(envVal("DOTHACK_MAX_FPS"), std::string("144"), "env DOTHACK_MAX_FPS");
                t.Equals(envVal("DOTHACK_VSYNC"), std::string("1"), "env DOTHACK_VSYNC");
                t.Equals(envVal("DOTHACK_VSYNC_HZ"), std::string("50"), "env DOTHACK_VSYNC_HZ");
                t.Equals(envVal("DOTHACK_FULLSCREEN"), std::string("1"), "env DOTHACK_FULLSCREEN");
                t.Equals(envVal("DOTHACK_WINDOW_SIZE"), std::string("2560x1440"), "env DOTHACK_WINDOW_SIZE");
                t.Equals(envVal("DOTHACK_TEXTURE_PACK"), std::string("D:/dothack/hd_textures"), "env DOTHACK_TEXTURE_PACK");
                t.Equals(envVal("DOTHACK_MUTE"), std::string("1"), "env DOTHACK_MUTE");
                t.Equals(envVal("DOTHACK_MUTE_UNFOCUSED"), std::string("1"), "env DOTHACK_MUTE_UNFOCUSED");
                t.Equals(envVal("DOTHACK_CONTROL_PRESET"), std::string("kbm"), "env DOTHACK_CONTROL_PRESET");
                t.Equals(envVal("DOTHACK_RUMBLE"), std::string("0"), "env DOTHACK_RUMBLE");
                t.Equals(envVal("DOTHACK_MOUSE_CAMERA"), std::string("1"), "env DOTHACK_MOUSE_CAMERA");
                t.Equals(envVal("DOTHACK_MOUSE_SENSITIVITY"), std::string("2.35"), "env DOTHACK_MOUSE_SENSITIVITY");
                t.Equals(envVal("DOTHACK_MOUSE_INVERT_Y"), std::string("1"), "env DOTHACK_MOUSE_INVERT_Y");
                t.Equals(envVal("DOTHACK_DEADZONE"), std::string("0.27"), "env DOTHACK_DEADZONE");
            }

            // 3. Verify parseFrameInterpMode and parsePostFxMode edge cases (whitespace, case, aliases, invalid, overlong).
            using FIMode = ps2_present::FrameInterpMode;
            using PfxMode = ps2_present::PostFxMode;

            t.IsTrue(ps2_present::parseFrameInterpMode("") == FIMode::Off, "empty frame interp -> Off");
            t.IsTrue(ps2_present::parseFrameInterpMode("   \t\r\n") == FIMode::Off, "whitespace frame interp -> Off");
            t.IsTrue(ps2_present::parseFrameInterpMode("off") == FIMode::Off, "off -> Off");
            t.IsTrue(ps2_present::parseFrameInterpMode("OFF") == FIMode::Off, "OFF -> Off");
            t.IsTrue(ps2_present::parseFrameInterpMode("0") == FIMode::Off, "0 -> Off");
            t.IsTrue(ps2_present::parseFrameInterpMode("false") == FIMode::Off, "false -> Off");
            t.IsTrue(ps2_present::parseFrameInterpMode("120") == FIMode::Off, "unsupported 120 -> Off");
            t.IsTrue(ps2_present::parseFrameInterpMode("bogus") == FIMode::Off, "unknown token -> Off");
            t.IsTrue(ps2_present::parseFrameInterpMode(std::string(40, 'a')) == FIMode::Off, "overlong frame interp -> Off");

            t.IsTrue(ps2_present::parseFrameInterpMode("60") == FIMode::Fixed60, "60 -> Fixed60");
            t.IsTrue(ps2_present::parseFrameInterpMode("  60\t") == FIMode::Fixed60, "trimmed 60 -> Fixed60");
            t.IsTrue(ps2_present::parseFrameInterpMode("on") == FIMode::Fixed60, "on -> Fixed60");
            t.IsTrue(ps2_present::parseFrameInterpMode("ON") == FIMode::Fixed60, "ON -> Fixed60");
            t.IsTrue(ps2_present::parseFrameInterpMode("1") == FIMode::Fixed60, "1 -> Fixed60");
            t.IsTrue(ps2_present::parseFrameInterpMode("  TrUe \n") == FIMode::Fixed60, "mixed-case True -> Fixed60");

            t.IsTrue(ps2_present::parseFrameInterpMode("auto") == FIMode::Auto, "auto -> Auto");
            t.IsTrue(ps2_present::parseFrameInterpMode(" \tAuTo\r\n") == FIMode::Auto, "mixed-case whitespace Auto -> Auto");

            for (FIMode m : {FIMode::Off, FIMode::Fixed60, FIMode::Auto})
            {
                t.IsTrue(ps2_present::parseFrameInterpMode(ps2_present::frameInterpModeConfigValue(m)) == m,
                         "frameInterpModeConfigValue must round-trip through parseFrameInterpMode");
            }

            t.IsTrue(ps2_present::parsePostFxMode("") == PfxMode::Off, "empty post_fx -> Off");
            t.IsTrue(ps2_present::parsePostFxMode("   \t\r\n") == PfxMode::Off, "whitespace post_fx -> Off");
            t.IsTrue(ps2_present::parsePostFxMode("off") == PfxMode::Off, "off -> PostFx::Off");
            t.IsTrue(ps2_present::parsePostFxMode("OFF") == PfxMode::Off, "OFF -> PostFx::Off");
            t.IsTrue(ps2_present::parsePostFxMode("bloom") == PfxMode::Off, "unknown post_fx -> Off");
            t.IsTrue(ps2_present::parsePostFxMode(std::string(40, 'c')) == PfxMode::Off, "overlong post_fx -> Off");

            t.IsTrue(ps2_present::parsePostFxMode("crt") == PfxMode::Crt, "crt -> Crt");
            t.IsTrue(ps2_present::parsePostFxMode("  CrT\t") == PfxMode::Crt, "mixed-case whitespace CrT -> Crt");
            t.IsTrue(ps2_present::parsePostFxMode("scanlines") == PfxMode::Crt, "scanlines alias -> Crt");
            t.IsTrue(ps2_present::parsePostFxMode("ScanLines") == PfxMode::Crt, "mixed-case ScanLines alias -> Crt");

            t.IsTrue(ps2_present::parsePostFxMode("vibrant") == PfxMode::Vibrant, "vibrant -> Vibrant");
            t.IsTrue(ps2_present::parsePostFxMode("  ViBrAnT\n") == PfxMode::Vibrant, "mixed-case whitespace ViBrAnT -> Vibrant");

            for (PfxMode m : {PfxMode::Off, PfxMode::Crt, PfxMode::Vibrant})
            {
                t.IsTrue(ps2_present::parsePostFxMode(ps2_present::postFxModeConfigValue(m)) == m,
                         "postFxModeConfigValue must round-trip through parsePostFxMode");
            }

            // 4. Verify loadSettingsFile alias & clamping edge cases for frame_interp, post_fx, gamma, sharpness.
            {
                std::ofstream rawIni(aliasPath, std::ios::binary | std::ios::trunc);
                rawIni << "[display]\n"
                       << "frame_interp=true\n"
                       << "post_fx=bloom\n"
                       << "gamma=9.50\n"
                       << "sharpness=999\n"
                       << "fast_forward_speed=5\n";
            }
            ps2_settings::RuntimeSettings aliasLoaded{};
            t.IsTrue(ps2_settings::loadSettingsFile(aliasPath, aliasLoaded), "loadSettingsFile alias edge cases should succeed");
            t.Equals(aliasLoaded.frameInterp, std::string("60"), "INI frame_interp=true should normalize to 60");
            t.Equals(aliasLoaded.postFx, std::string("off"), "invalid INI post_fx should keep default off");
            t.IsTrue(std::fabs(aliasLoaded.gamma - 1.30f) < 0.005f, "out-of-range INI gamma should clamp to 1.30");
            t.Equals(aliasLoaded.sharpness, 28, "out-of-range INI sharpness should keep default 28");
            t.Equals(aliasLoaded.fastForwardSpeed, 2, "out-of-range INI fast_forward_speed should keep default 2");

            std::filesystem::remove(tmpPath, ec);
            std::filesystem::remove(aliasPath, ec);
            std::filesystem::remove(missingPath, ec);
        });

        tc.Run("SonyHidWin32 PS button parsing, lightbar packets with CRC32, pulse fade, and hot-plug neutral reset", [](TestCase &t)
               {
            using Model = ps2_stubs::SonyControllerModel;
            using Transport = ps2_stubs::SonyHidTransport;

            auto readLe32 = [](const uint8_t *p) -> uint32_t
            {
                return static_cast<uint32_t>(p[0]) |
                       (static_cast<uint32_t>(p[1]) << 8u) |
                       (static_cast<uint32_t>(p[2]) << 16u) |
                       (static_cast<uint32_t>(p[3]) << 24u);
            };

            // 1. Verify PS/Guide button bit across DS4 USB/BT and DualSense/Edge USB/BT/fallback reports.
            ps2_stubs::SonyHidParsedState parsed{};
            std::array<uint8_t, 78> rep{};

            rep.fill(0u);
            rep[0] = 0x01u;
            rep[5] = 0x08u; // neutral hat
            rep[7] = 0x01u; // DS4 USB PS button bit
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualShock4, Transport::USB, rep.data(), 64u, parsed),
                     "DS4 USB PS report should parse");
            t.IsTrue(parsed.psButton, "DS4 USB PS button bit should decode true");
            rep[7] = 0x00u;
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualShock4, Transport::USB, rep.data(), 64u, parsed),
                     "DS4 USB released PS report should parse");
            t.IsFalse(parsed.psButton, "DS4 USB PS button bit should decode false when released");

            rep.fill(0u);
            rep[0] = 0x11u;
            rep[7] = 0x08u;
            rep[9] = 0x01u; // DS4 BT enhanced (o=2) PS button bit at byte 7+2=9
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualShock4, Transport::Bluetooth, rep.data(), 78u, parsed),
                     "DS4 BT PS report should parse");
            t.IsTrue(parsed.psButton, "DS4 BT PS button bit should decode true");

            rep.fill(0u);
            rep[0] = 0x01u;
            rep[8] = 0x08u;
            rep[10] = 0x01u; // DualSense USB PS button bit at byte 10
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualSense, Transport::USB, rep.data(), 64u, parsed),
                     "DualSense USB PS report should parse");
            t.IsTrue(parsed.psButton, "DualSense USB PS button bit should decode true");

            rep.fill(0u);
            rep[0] = 0x31u;
            rep[9] = 0x08u;
            rep[11] = 0x01u; // DualSense Edge BT enhanced (o=1) PS button bit at byte 10+1=11
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualSenseEdge, Transport::Bluetooth, rep.data(), 78u, parsed),
                     "DualSense Edge BT PS report should parse");
            t.IsTrue(parsed.psButton, "DualSense Edge BT PS button bit should decode true");

            rep.fill(0u);
            rep[0] = 0x01u;
            rep[5] = 0x08u;
            rep[7] = 0x01u; // DualSense BT unenhanced fallback PS button bit
            t.IsTrue(ps2_stubs::parseSonyInputReport(Model::DualSense, Transport::Bluetooth, rep.data(), 10u, parsed),
                     "DualSense BT fallback PS report should parse");
            t.IsTrue(parsed.psButton, "DualSense BT fallback PS button bit should decode true");

            // 2. Verify lightbar color encoding + active rumble preservation + BT CRC-32 across all 4 outputs.
            std::array<uint8_t, 78> pkt{};
            ps2_stubs::SonyOutputReportParams params{};
            params.smallMotor = 0x33u;
            params.largeMotor = 0xAAu;
            params.updateLightbar = true;
            params.lightbar = ps2_stubs::SonyLightbarColor{0x10u, 0xD0u, 0x40u};

            const size_t ds4UsbLen = ps2_stubs::buildSonyOutputReport(
                Model::DualShock4, Transport::USB, params, pkt.data(), pkt.size());
            t.Equals(ds4UsbLen, static_cast<size_t>(32u), "DS4 USB lightbar packet should be 32 bytes");
            t.Equals(pkt[0], static_cast<uint8_t>(0x05u), "DS4 USB report ID");
            t.Equals(pkt[1], static_cast<uint8_t>(0x03u), "DS4 USB motor+lightbar valid_flag0");
            t.Equals(pkt[4], static_cast<uint8_t>(0x33u), "DS4 USB preserves small motor during lightbar update");
            t.Equals(pkt[5], static_cast<uint8_t>(0xAAu), "DS4 USB preserves large motor during lightbar update");
            t.Equals(pkt[6], static_cast<uint8_t>(0x10u), "DS4 USB lightbar R");
            t.Equals(pkt[7], static_cast<uint8_t>(0xD0u), "DS4 USB lightbar G");
            t.Equals(pkt[8], static_cast<uint8_t>(0x40u), "DS4 USB lightbar B");

            params.lightbar = ps2_stubs::SonyLightbarColor{0x18u, 0xA0u, 0xF0u};
            const size_t ds4BtLen = ps2_stubs::buildSonyOutputReport(
                Model::DualShock4, Transport::Bluetooth, params, pkt.data(), pkt.size());
            t.Equals(ds4BtLen, static_cast<size_t>(78u), "DS4 BT lightbar packet should be 78 bytes");
            t.Equals(pkt[0], static_cast<uint8_t>(0x11u), "DS4 BT report ID");
            t.Equals(pkt[1], static_cast<uint8_t>(0xC0u), "DS4 BT HID+CRC flag");
            t.Equals(pkt[3], static_cast<uint8_t>(0x03u), "DS4 BT motor+lightbar valid_flag0");
            t.Equals(pkt[6], static_cast<uint8_t>(0x33u), "DS4 BT preserves small motor");
            t.Equals(pkt[7], static_cast<uint8_t>(0xAAu), "DS4 BT preserves large motor");
            t.Equals(pkt[8], static_cast<uint8_t>(0x18u), "DS4 BT lightbar R");
            t.Equals(pkt[9], static_cast<uint8_t>(0xA0u), "DS4 BT lightbar G");
            t.Equals(pkt[10], static_cast<uint8_t>(0xF0u), "DS4 BT lightbar B");
            t.Equals(readLe32(pkt.data() + 74u), ps2_stubs::computeSonyBtOutputCrc32(pkt.data(), 74u),
                     "DS4 BT lightbar packet CRC-32 must match IEEE 802.3");

            params.smallMotor = 0x22u;
            params.largeMotor = 0x88u;
            params.updateLightbar = true;
            params.lightbar = ps2_stubs::SonyLightbarColor{0xE0u, 0x20u, 0x20u};
            params.updatePlayerLeds = true;
            params.playerLeds = 0x04u;
            const size_t ds5UsbLen = ps2_stubs::buildSonyOutputReport(
                Model::DualSense, Transport::USB, params, pkt.data(), pkt.size());
            t.Equals(ds5UsbLen, static_cast<size_t>(48u), "DualSense USB lightbar packet should be 48 bytes");
            t.Equals(pkt[0], static_cast<uint8_t>(0x02u), "DualSense USB report ID");
            t.Equals(pkt[1], static_cast<uint8_t>(0x03u), "DualSense USB compatible vibration flags");
            t.Equals(pkt[2], static_cast<uint8_t>(0x14u), "DualSense USB valid_flag1 (lightbar | player LEDs)");
            t.Equals(pkt[3], static_cast<uint8_t>(0x22u), "DualSense USB preserves small motor");
            t.Equals(pkt[4], static_cast<uint8_t>(0x88u), "DualSense USB preserves large motor");
            t.Equals(pkt[43], static_cast<uint8_t>(0x01u), "DualSense USB subtle LED brightness");
            t.Equals(pkt[44], static_cast<uint8_t>(0x04u), "DualSense USB Player 1 center LED");
            t.Equals(pkt[45], static_cast<uint8_t>(0xE0u), "DualSense USB lightbar R");
            t.Equals(pkt[46], static_cast<uint8_t>(0x20u), "DualSense USB lightbar G");
            t.Equals(pkt[47], static_cast<uint8_t>(0x20u), "DualSense USB lightbar B");

            params.btSequence4Bit = 7u;
            params.lightbar = ps2_stubs::SonyLightbarColor{0x00u, 0x20u, 0x70u};
            const size_t ds5BtLen = ps2_stubs::buildSonyOutputReport(
                Model::DualSenseEdge, Transport::Bluetooth, params, pkt.data(), pkt.size());
            t.Equals(ds5BtLen, static_cast<size_t>(78u), "DualSense BT lightbar packet should be 78 bytes");
            t.Equals(pkt[0], static_cast<uint8_t>(0x31u), "DualSense BT report ID");
            t.Equals(pkt[1], static_cast<uint8_t>(0x70u), "DualSense BT rolling sequence nibble");
            t.Equals(pkt[2], static_cast<uint8_t>(0x10u), "DualSense BT output tag");
            t.Equals(pkt[3], static_cast<uint8_t>(0x03u), "DualSense BT vibration flags");
            t.Equals(pkt[4], static_cast<uint8_t>(0x14u), "DualSense BT valid_flag1");
            t.Equals(pkt[5], static_cast<uint8_t>(0x22u), "DualSense BT preserves small motor");
            t.Equals(pkt[6], static_cast<uint8_t>(0x88u), "DualSense BT preserves large motor");
            t.Equals(pkt[45], static_cast<uint8_t>(0x01u), "DualSense BT LED brightness");
            t.Equals(pkt[46], static_cast<uint8_t>(0x04u), "DualSense BT Player 1 LED");
            t.Equals(pkt[47], static_cast<uint8_t>(0x00u), "DualSense BT lightbar R");
            t.Equals(pkt[48], static_cast<uint8_t>(0x20u), "DualSense BT lightbar G");
            t.Equals(pkt[49], static_cast<uint8_t>(0x70u), "DualSense BT lightbar B");
            t.Equals(readLe32(pkt.data() + 74u), ps2_stubs::computeSonyBtOutputCrc32(pkt.data(), 74u),
                     "DualSense BT lightbar packet CRC-32 must match IEEE 802.3");

            // DualSense 1-shot lightbar setup reset packet (USB & BT)
            ps2_stubs::SonyOutputReportParams setupParams{};
            setupParams.resetDualSenseLightbarSetup = true;
            setupParams.btSequence4Bit = 2u;
            t.Equals(ps2_stubs::buildSonyOutputReport(Model::DualSense, Transport::USB, setupParams, pkt.data(), pkt.size()),
                     static_cast<size_t>(48u), "DualSense USB setup packet length");
            t.Equals(pkt[39], static_cast<uint8_t>(0x02u), "DualSense USB valid_flag2 LIGHTBAR_SETUP");
            t.Equals(pkt[42], static_cast<uint8_t>(0x02u), "DualSense USB lightbar_setup LIGHT_OUT");
            t.Equals(ps2_stubs::buildSonyOutputReport(Model::DualSense, Transport::Bluetooth, setupParams, pkt.data(), pkt.size()),
                     static_cast<size_t>(78u), "DualSense BT setup packet length");
            t.Equals(pkt[41], static_cast<uint8_t>(0x02u), "DualSense BT valid_flag2 LIGHTBAR_SETUP");
            t.Equals(pkt[44], static_cast<uint8_t>(0x02u), "DualSense BT lightbar_setup LIGHT_OUT");
            t.Equals(readLe32(pkt.data() + 74u), ps2_stubs::computeSonyBtOutputCrc32(pkt.data(), 74u),
                     "DualSense BT setup packet CRC-32");

            // 3. Resting colors + smooth pulse hold/fade evaluation + safe headless no-op
            const auto ds4Rest = ps2_stubs::sonyDefaultRestingLightbar(Model::DualShock4);
            t.Equals(ds4Rest.r, static_cast<uint8_t>(0x00u), "DS4 resting R");
            t.Equals(ds4Rest.g, static_cast<uint8_t>(0x24u), "DS4 resting G");
            t.Equals(ds4Rest.b, static_cast<uint8_t>(0x80u), "DS4 resting B");

            bool active = false;
            const ps2_stubs::SonyLightbarColor green{0x10u, 0xD0u, 0x40u};
            const auto cStart = ps2_stubs::evaluateSonyLightbarPulse(ds4Rest, green, 0, 600u, active);
            t.IsTrue(active, "pulse should be active at t=0");
            t.Equals(cStart.r, green.r, "pulse R at t=0");
            t.Equals(cStart.g, green.g, "pulse G at t=0");
            t.Equals(cStart.b, green.b, "pulse B at t=0");

            const auto cHold = ps2_stubs::evaluateSonyLightbarPulse(ds4Rest, green, 250, 600u, active);
            t.IsTrue(active, "pulse should remain active during hold");
            t.Equals(cHold.g, green.g, "pulse should hold full green intensity");

            const auto cFade = ps2_stubs::evaluateSonyLightbarPulse(ds4Rest, green, 465, 600u, active);
            t.IsTrue(active, "pulse should remain active during fade");
            t.IsTrue(cFade.g > ds4Rest.g && cFade.g < green.g, "fade G should interpolate smoothly toward resting color");
            t.IsTrue(cFade.b > green.b && cFade.b < ds4Rest.b, "fade B should interpolate smoothly toward resting color");

            const auto cEnd = ps2_stubs::evaluateSonyLightbarPulse(ds4Rest, green, 600, 600u, active);
            t.IsFalse(active, "pulse should expire cleanly at elapsed == durationMs");
            t.Equals(cEnd.r, ds4Rest.r, "expired pulse should revert R to resting");
            t.Equals(cEnd.g, ds4Rest.g, "expired pulse should revert G to resting");
            t.Equals(cEnd.b, ds4Rest.b, "expired pulse should revert B to resting");

            // Safe no-op when headless / no physical Sony HID controller connected.
            ps2_stubs::pulsePadLightbar(0x10u, 0xD0u, 0x40u, 500u);

            // 4. Hot-plug disconnect error classification & snapshot neutral clearing.
            t.IsTrue(ps2_stubs::isSonyHidFatalDisconnectError(1167u), "ERROR_DEVICE_NOT_CONNECTED must be fatal");
            t.IsTrue(ps2_stubs::isSonyHidFatalDisconnectError(31u), "ERROR_GEN_FAILURE must be fatal");
            t.IsTrue(ps2_stubs::isSonyHidFatalDisconnectError(995u), "ERROR_OPERATION_ABORTED must be fatal");
            t.IsTrue(ps2_stubs::isSonyHidFatalDisconnectError(6u), "ERROR_INVALID_HANDLE must be fatal");
            t.IsFalse(ps2_stubs::isSonyHidFatalDisconnectError(0u), "ERROR_SUCCESS must not be fatal");
            t.IsFalse(ps2_stubs::isSonyHidFatalDisconnectError(997u), "ERROR_IO_PENDING must not be fatal");

            ps2_stubs::SonyHidDeviceSnapshot liveSnap{};
            liveSnap.connected = true;
            liveSnap.model = Model::DualSense;
            liveSnap.transport = Transport::Bluetooth;
            liveSnap.productId = ps2_stubs::kSonyPidDualSense;
            liveSnap.name = "DualSense";
            liveSnap.state.buttons = 0x0000u; // all buttons held
            liveSnap.state.lx = 0xFFu;
            liveSnap.state.ly = 0x00u;
            liveSnap.state.rx = 0x10u;
            liveSnap.state.ry = 0xF0u;
            liveSnap.state.l2Pressure = 255u;
            liveSnap.state.r2Pressure = 255u;
            liveSnap.state.psButton = true;
            liveSnap.state.touchpadClick = true;

            ps2_stubs::resetSonyHidDeviceSnapshot(liveSnap);
            t.IsFalse(liveSnap.connected, "disconnected snapshot must clear connected flag");
            t.IsTrue(liveSnap.model == Model::None, "disconnected snapshot must clear model");
            t.IsTrue(liveSnap.transport == Transport::None, "disconnected snapshot must clear transport");
            t.Equals(liveSnap.state.buttons, static_cast<uint16_t>(0xFFFFu), "disconnected snapshot must release all buttons");
            t.Equals(liveSnap.state.lx, static_cast<uint8_t>(0x80u), "disconnected snapshot must center lx");
            t.Equals(liveSnap.state.ly, static_cast<uint8_t>(0x80u), "disconnected snapshot must center ly");
            t.Equals(liveSnap.state.rx, static_cast<uint8_t>(0x80u), "disconnected snapshot must center rx");
            t.Equals(liveSnap.state.ry, static_cast<uint8_t>(0x80u), "disconnected snapshot must center ry");
            t.Equals(liveSnap.state.l2Pressure, static_cast<uint8_t>(0u), "disconnected snapshot must zero L2 trigger");
            t.Equals(liveSnap.state.r2Pressure, static_cast<uint8_t>(0u), "disconnected snapshot must zero R2 trigger");
            t.IsFalse(liveSnap.state.psButton, "disconnected snapshot must clear PS button");
            t.IsFalse(liveSnap.state.touchpadClick, "disconnected snapshot must clear touchpad click");
            t.IsTrue(liveSnap.name.empty(), "disconnected snapshot must clear device name");
        });

        tc.Run("consumePadMenuToggleChord edge-trigger, Select+R3 R3 suppression, and hot-plug disconnect clearing", [](TestCase &t)
               {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;
            PS2Runtime runtime;

            ps2_stubs::clearPadOverrideState();
            ps2_stubs::clearPadTestHostState();
            ps2_stubs::setPadUiCapturesInput(false);
            ps2_stubs::scePadInit(rdram.data(), &ctx, &runtime);
            openPadPort(ctx, rdram);

            t.IsFalse(ps2_stubs::consumePadMenuToggleChord(), "chord must be false with no controller");

            // 1. PS / Guide button edge-trigger: triggers once, does not repeat while held, re-arms on release.
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::XInput,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "Xbox Controller",
                                             0xFFFFu, 0x80u, 0x80u, 0x80u, 0x80u, 0u, 0u, true);
            t.IsTrue(ps2_stubs::consumePadMenuToggleChord(), "PS/Guide button must trigger on rising edge");
            t.IsFalse(ps2_stubs::consumePadMenuToggleChord(), "PS/Guide chord must not re-fire in same frame");

            // Next frame still held:
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::XInput,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "Xbox Controller",
                                             0xFFFFu, 0x80u, 0x80u, 0x80u, 0x80u, 0u, 0u, true);
            t.IsFalse(ps2_stubs::consumePadMenuToggleChord(), "PS/Guide chord must not repeat while held");

            // Release -> re-arms:
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::XInput,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "Xbox Controller",
                                             0xFFFFu, 0x80u, 0x80u, 0x80u, 0x80u, 0u, 0u, false);
            t.IsFalse(ps2_stubs::consumePadMenuToggleChord(), "released PS/Guide must not trigger");

            // Press again -> triggers cleanly once more:
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::XInput,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "Xbox Controller",
                                             0xFFFFu, 0x80u, 0x80u, 0x80u, 0x80u, 0u, 0u, true);
            t.IsTrue(ps2_stubs::consumePadMenuToggleChord(), "PS/Guide chord must re-trigger after release");

            // Release back to neutral.
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::DualSense,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "DualSense",
                                             0xFFFFu, 0x80u, 0x80u, 0x80u, 0x80u, 0u, 0u, false);

            // 2. Select alone must NOT trigger chord and must forward Select normally.
            const uint16_t selectOnly = static_cast<uint16_t>(0xFFFFu & ~kPadBtnSelect);
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::DualSense,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "DualSense",
                                             selectOnly, 0x80u, 0x80u, 0x80u, 0x80u, 0u, 0u, false);
            t.IsFalse(ps2_stubs::consumePadMenuToggleChord(), "Select alone must not trigger menu chord");
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, kPadDataAddr);
            ps2_stubs::scePadRead(rdram.data(), &ctx, &runtime);
            t.Equals(readButtons(rdram), selectOnly, "Select alone must reach guest unchanged");

            // 3. Select + R3 triggers chord once AND suppresses forwarding R3 to guest!
            const uint16_t selectAndR3 = static_cast<uint16_t>(0xFFFFu & ~kPadBtnSelect & ~kPadBtnR3);
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::DualSense,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "DualSense",
                                             selectAndR3, 0x20u, 0xE0u, 0x30u, 0xD0u, 0u, 0u, false);
            t.IsTrue(ps2_stubs::consumePadMenuToggleChord(), "Select + R3 must trigger menu chord on rising edge");
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, kPadDataAddr);
            ps2_stubs::scePadRead(rdram.data(), &ctx, &runtime);
            t.IsTrue((readButtons(rdram) & kPadBtnR3) != 0u, "R3 must be suppressed from guest during Select + R3 chord");

            // Still held next frame -> must not repeat.
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::DualSense,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "DualSense",
                                             selectAndR3, 0x20u, 0xE0u, 0x30u, 0xD0u, 0u, 0u, false);
            t.IsFalse(ps2_stubs::consumePadMenuToggleChord(), "Select + R3 must not repeat while held");

            // Release Select, keep R3 -> re-arms chord AND forwards R3 normally when pressed alone.
            const uint16_t r3Only = static_cast<uint16_t>(0xFFFFu & ~kPadBtnR3);
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::DualSense,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "DualSense",
                                             r3Only, 0x80u, 0x80u, 0x80u, 0x80u, 0u, 0u, false);
            t.IsFalse(ps2_stubs::consumePadMenuToggleChord(), "R3 alone must not trigger chord");
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, kPadDataAddr);
            ps2_stubs::scePadRead(rdram.data(), &ctx, &runtime);
            t.Equals(readButtons(rdram), r3Only, "R3 alone must forward to guest normally");

            // Re-press Select + R3 -> triggers again.
            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::DualSense,
                                             ps2_stubs::PadControllerTransport::USB,
                                             "DualSense",
                                             selectAndR3, 0x10u, 0xF0u, 0x20u, 0xE0u, 200u, 200u, false);
            t.IsTrue(ps2_stubs::consumePadMenuToggleChord(), "Select + R3 must re-trigger after release");

            // 4. Simulate controller hot-plug disconnect mid-action: neutral sticks/buttons & zero rumble!
            const uint32_t actAddr = kPadDataAddr + 0x140u;
            rdram[actAddr + 0] = 1u;
            rdram[actAddr + 1] = 220u;
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, actAddr);
            ps2_stubs::scePadSetActDirect(rdram.data(), &ctx, &runtime);
            t.Equals(ps2_stubs::getPadRumbleState(0).largeMotor, static_cast<uint8_t>(220u), "rumble active before disconnect");

            ps2_stubs::setPadTestHostGamepad(0,
                                             ps2_stubs::PadControllerKind::None,
                                             ps2_stubs::PadControllerTransport::None,
                                             "",
                                             0xFFFFu, 0x80u, 0x80u, 0x80u, 0x80u, 0u, 0u, false);
            t.Equals(ps2_stubs::getPadRumbleState(0).largeMotor, static_cast<uint8_t>(0u), "disconnect must clear active large rumble");
            t.Equals(ps2_stubs::getPadRumbleState(0).smallMotor, static_cast<uint8_t>(0u), "disconnect must clear active small rumble");
            setRegU32(ctx, 4, 0u);
            setRegU32(ctx, 5, 0u);
            setRegU32(ctx, 6, kPadDataAddr);
            ps2_stubs::scePadRead(rdram.data(), &ctx, &runtime);
            const uint8_t *padData = rdram.data() + kPadDataAddr;
            t.Equals(readButtons(rdram), static_cast<uint16_t>(0xFFFFu), "disconnect must leave zero stuck buttons");
            t.Equals(padData[4], static_cast<uint8_t>(0x80u), "disconnect must center rx");
            t.Equals(padData[5], static_cast<uint8_t>(0x80u), "disconnect must center ry");
            t.Equals(padData[6], static_cast<uint8_t>(0x80u), "disconnect must center lx");
            t.Equals(padData[7], static_cast<uint8_t>(0x80u), "disconnect must center ly");

            ps2_stubs::clearPadTestHostState();
            closePadPort(ctx, rdram);
        });

        tc.Run("PS2RSTAT THMB chunk codec, bilinear downsampler, fast inspectSaveStateFile, and v1 compatibility", [](TestCase &t)
               {
            const auto baseDir = std::filesystem::temp_directory_path();
            const auto withThumbPath = baseDir / "ps2x_test_savestate_with_thmb.ps2state";
            const auto noThumbPath = baseDir / "ps2x_test_savestate_v1_no_thmb.ps2state";
            const auto uncompThumbPath = baseDir / "ps2x_test_savestate_uncomp_thmb.ps2state";
            const auto badHdrPath = baseDir / "ps2x_test_savestate_bad_hdr.ps2state";
            const auto truncPath = baseDir / "ps2x_test_savestate_trunc.ps2state";
            const auto missingPath = baseDir / "ps2x_test_savestate_missing_xyz.ps2state";
            std::error_code ec;
            for (const auto &p : {withThumbPath, noThumbPath, uncompThumbPath, badHdrPath, truncPath, missingPath})
            {
                std::filesystem::remove(p, ec);
            }

            // 1. Bilinear downsampler: solid color, 2x2 average, default 240x120 gradient, invalid inputs.
            {
                std::vector<uint8_t> solid(32u * 16u * 4u);
                for (size_t i = 0u; i < solid.size(); i += 4u)
                {
                    solid[i + 0u] = 0x34u;
                    solid[i + 1u] = 0x78u;
                    solid[i + 2u] = 0xBCu;
                    solid[i + 3u] = 0xFFu;
                }
                const auto dsSolid = ps2_savestate::downsampleRgbaThumbnail(solid.data(), 32, 16, 16, 8);
                t.Equals(dsSolid.width, 16u, "solid downsample width");
                t.Equals(dsSolid.height, 8u, "solid downsample height");
                t.Equals(dsSolid.rgba.size(), static_cast<size_t>(16u * 8u * 4u), "solid downsample byte size");
                t.Equals(dsSolid.rgba[0], static_cast<uint8_t>(0x34u), "solid downsample preserves R");
                t.Equals(dsSolid.rgba[1], static_cast<uint8_t>(0x78u), "solid downsample preserves G");
                t.Equals(dsSolid.rgba[2], static_cast<uint8_t>(0xBCu), "solid downsample preserves B");
                t.Equals(dsSolid.rgba[3], static_cast<uint8_t>(0xFFu), "solid downsample preserves A");

                // 2x2 quad -> 1x1 exact average
                const uint8_t quad[16] = {
                    0u, 0u, 0u, 255u,       200u, 100u, 50u, 255u,
                    200u, 100u, 50u, 255u,  0u, 0u, 0u, 255u,
                };
                const auto dsAvg = ps2_savestate::downsampleRgbaThumbnail(quad, 2, 2, 1, 1);
                t.Equals(dsAvg.width, 1u, "2x2->1x1 width");
                t.Equals(dsAvg.height, 1u, "2x2->1x1 height");
                t.Equals(dsAvg.rgba[0], static_cast<uint8_t>(100u), "2x2->1x1 average R");
                t.Equals(dsAvg.rgba[1], static_cast<uint8_t>(50u), "2x2->1x1 average G");
                t.Equals(dsAvg.rgba[2], static_cast<uint8_t>(25u), "2x2->1x1 average B");
                t.Equals(dsAvg.rgba[3], static_cast<uint8_t>(255u), "2x2->1x1 average A");

                // Invalid inputs must return empty thumbnail cleanly.
                t.IsTrue(ps2_savestate::downsampleRgbaThumbnail(nullptr, 64, 64).rgba.empty(), "null src must fail cleanly");
                t.IsTrue(ps2_savestate::downsampleRgbaThumbnail(solid.data(), 0, 16).rgba.empty(), "zero srcW must fail cleanly");
                t.IsTrue(ps2_savestate::downsampleRgbaThumbnail(solid.data(), 32, 16, 600, 120).rgba.empty(), "dstW > 512 must fail cleanly");
            }

            // 2. Build a 640x448 gradient and downsample to default 240x120 thumbnail.
            std::vector<uint8_t> srcFb(640u * 448u * 4u);
            for (int y = 0; y < 448; ++y)
            {
                for (int x = 0; x < 640; ++x)
                {
                    const size_t idx = (static_cast<size_t>(y) * 640u + static_cast<size_t>(x)) * 4u;
                    srcFb[idx + 0u] = static_cast<uint8_t>((x * 255) / 639);
                    srcFb[idx + 1u] = static_cast<uint8_t>((y * 255) / 447);
                    srcFb[idx + 2u] = static_cast<uint8_t>(((x + y) * 255) / (639 + 447));
                    srcFb[idx + 3u] = 255u;
                }
            }
            const ps2_savestate::SaveStateThumbnail thumb =
                ps2_savestate::downsampleRgbaThumbnail(srcFb.data(), 640, 448);
            t.Equals(thumb.width, 240u, "default thumbnail width should be 240");
            t.Equals(thumb.height, 120u, "default thumbnail height should be 120");
            t.Equals(thumb.rgba.size(), static_cast<size_t>(240u * 120u * 4u), "default thumbnail RGBA byte size");
            t.IsTrue(thumb.rgba[0] < thumb.rgba[(239u) * 4u], "horizontal R gradient should increase left-to-right");
            t.IsTrue(thumb.rgba[1] < thumb.rgba[(119u * 240u) * 4u + 1u], "vertical G gradient should increase top-to-bottom");

            // 3. Encode/decode THMB chunk + strict bounds/overflow checks.
            const std::vector<uint8_t> encodedThumb = ps2_savestate::encodeThumbnailChunk(thumb);
            t.Equals(encodedThumb.size(), static_cast<size_t>(8u + 240u * 120u * 4u), "encoded THMB chunk size");

            ps2_savestate::SaveStateThumbnail decodedThumb{};
            t.IsTrue(ps2_savestate::decodeThumbnailChunk(encodedThumb.data(), encodedThumb.size(), decodedThumb),
                     "decodeThumbnailChunk should succeed");
            t.Equals(decodedThumb.width, thumb.width, "decoded thumbnail width");
            t.Equals(decodedThumb.height, thumb.height, "decoded thumbnail height");
            t.IsTrue(decodedThumb.rgba == thumb.rgba, "decoded thumbnail RGBA pixels must match bit-for-bit");

            // Reject malformed / oversized / overflow THMB buffers.
            t.IsFalse(ps2_savestate::decodeThumbnailChunk(encodedThumb.data(), 4u, decodedThumb), "truncated header must fail");
            t.IsFalse(ps2_savestate::decodeThumbnailChunk(encodedThumb.data(), encodedThumb.size() - 1u, decodedThumb),
                      "1-byte short THMB payload must fail");
            {
                std::vector<uint8_t> badDim;
                ps2_savestate::BinaryWriter bw(badDim);
                bw.writeU32(513u);
                bw.writeU32(10u);
                badDim.resize(8u + 513u * 10u * 4u, 0u);
                t.IsFalse(ps2_savestate::decodeThumbnailChunk(badDim.data(), badDim.size(), decodedThumb),
                          "width > 512 must be rejected");
            }
            {
                std::vector<uint8_t> overflowHdr;
                ps2_savestate::BinaryWriter bw(overflowHdr);
                bw.writeU32(0x40000000u);
                bw.writeU32(0x40000000u);
                t.IsFalse(ps2_savestate::decodeThumbnailChunk(overflowHdr.data(), overflowHdr.size(), decodedThumb),
                          "overflow dimensions must be rejected");
            }
            {
                ps2_savestate::SaveStateThumbnail badThumb{};
                badThumb.width = 4u;
                badThumb.height = 4u;
                badThumb.rgba.resize(10u); // wrong size
                t.IsTrue(ps2_savestate::encodeThumbnailChunk(badThumb).empty(), "mismatched RGBA size must fail encode");
            }

            // 4. Write compressed PS2RSTAT with large 2 MB MEM0 chunk added BEFORE THMB + unknown chunk.
            ps2_savestate::SaveStateContainer srcWithThumb{};
            srcWithThumb.header.setElfName("SLUS_202.67");
            srcWithThumb.header.elfEntryPoint = 0x00100008u;
            srcWithThumb.header.setActiveOverlay("town.prg");
            srcWithThumb.header.timestampUtc = 1775000000ull;

            std::vector<uint8_t> bigMem(2u * 1024u * 1024u);
            for (size_t i = 0u; i < bigMem.size(); ++i)
            {
                bigMem[i] = static_cast<uint8_t>((i * 131u) ^ (i >> 7u));
            }
            srcWithThumb.setChunk(ps2_savestate::kChunkMemory, 1u, bigMem);
            srcWithThumb.setChunk(ps2_savestate::makeFourCC('U', 'N', 'K', 'N'), 1u, {'t', 'e', 's', 't'});
            srcWithThumb.setChunk(ps2_savestate::kChunkThumb, 1u, encodedThumb);

            std::string err;
            t.IsTrue(ps2_savestate::writeSaveStateFile(withThumbPath, srcWithThumb, &err),
                     "writeSaveStateFile with THMB should succeed: " + err);

            // Fast header-only inspection (loadThumbnail = false)
            const auto infoNoLoad = ps2_savestate::inspectSaveStateFile(withThumbPath, false);
            t.IsTrue(infoNoLoad.exists, "inspect(false) exists");
            t.IsTrue(infoNoLoad.valid, "inspect(false) valid");
            t.Equals(infoNoLoad.version, ps2_savestate::kFormatVersion, "inspect(false) version");
            t.Equals(infoNoLoad.timestampUtc, 1775000000ull, "inspect(false) timestampUtc");
            t.IsTrue(infoNoLoad.fileSizeBytes > ps2_savestate::kSerializedHeaderSize, "inspect(false) fileSizeBytes");
            t.Equals(infoNoLoad.elfName, std::string("SLUS_202.67"), "inspect(false) elfName");
            t.Equals(infoNoLoad.gameId, std::string("SLUS_202.67"), "inspect(false) gameId");
            t.Equals(infoNoLoad.activeOverlay, std::string("town.prg"), "inspect(false) activeOverlay");
            t.IsTrue(infoNoLoad.thumbnail.rgba.empty(), "inspect(false) must skip thumbnail");

            // Fast metadata + thumbnail inspection (partially decompresses ONLY THMB, skipping 2 MB MEM0!)
            const auto infoWithThumb = ps2_savestate::inspectSaveStateFile(withThumbPath, true);
            t.IsTrue(infoWithThumb.exists, "inspect(true) exists");
            t.IsTrue(infoWithThumb.valid, "inspect(true) valid");
            t.Equals(infoWithThumb.elfName, std::string("SLUS_202.67"), "inspect(true) elfName");
            t.Equals(infoWithThumb.thumbnail.width, 240u, "inspect(true) thumbnail width");
            t.Equals(infoWithThumb.thumbnail.height, 120u, "inspect(true) thumbnail height");
            t.IsTrue(infoWithThumb.thumbnail.rgba == thumb.rgba, "inspect(true) thumbnail pixels must match exact input");

            // Existing full readSaveStateFile() still reads all chunks cleanly (including MEM0, THMB, UNKN).
            ps2_savestate::SaveStateContainer loadedFull{};
            t.IsTrue(ps2_savestate::readSaveStateFile(withThumbPath, loadedFull, &err),
                     "readSaveStateFile with THMB+UNKN should succeed: " + err);
            const auto *loadedMem = loadedFull.findChunk(ps2_savestate::kChunkMemory);
            const auto *loadedThumb = loadedFull.findChunk(ps2_savestate::kChunkThumb);
            const auto *loadedUnkn = loadedFull.findChunk(ps2_savestate::makeFourCC('U', 'N', 'K', 'N'));
            t.IsTrue(loadedMem != nullptr && loadedMem->data == bigMem, "MEM0 chunk must round-trip intact");
            t.IsTrue(loadedThumb != nullptr && loadedThumb->data == encodedThumb, "THMB chunk must round-trip intact");
            t.IsTrue(loadedUnkn != nullptr && loadedUnkn->data.size() == 4u, "unknown chunks must be preserved cleanly");

            // 5. Uncompressed file with incompressible THMB (exercises direct-seek uncompressed inspect path).
            ps2_savestate::SaveStateThumbnail noisyThumb{};
            noisyThumb.width = 16u;
            noisyThumb.height = 8u;
            noisyThumb.rgba.resize(16u * 8u * 4u);
            uint32_t rng = 0x12345678u;
            for (uint8_t &b : noisyThumb.rgba)
            {
                rng = rng * 1664525u + 1013904223u;
                b = static_cast<uint8_t>(rng >> 24u);
            }
            ps2_savestate::SaveStateContainer srcUncomp{};
            srcUncomp.header.setElfName("SLUS_205.62");
            srcUncomp.header.timestampUtc = 1776000000ull;
            srcUncomp.setChunk(ps2_savestate::kChunkThumb, 1u, ps2_savestate::encodeThumbnailChunk(noisyThumb));
            t.IsTrue(ps2_savestate::writeSaveStateFile(uncompThumbPath, srcUncomp, &err),
                     "writeSaveStateFile incompressible THMB should succeed");
            const auto infoUncomp = ps2_savestate::inspectSaveStateFile(uncompThumbPath, true);
            t.IsTrue(infoUncomp.exists && infoUncomp.valid, "incompressible THMB file must inspect valid");
            t.Equals(infoUncomp.thumbnail.width, 16u, "incompressible THMB width");
            t.Equals(infoUncomp.thumbnail.height, 8u, "incompressible THMB height");
            t.IsTrue(infoUncomp.thumbnail.rgba == noisyThumb.rgba, "incompressible THMB pixels must match");

            // 6. Backwards compatibility: v1 save state WITHOUT THMB chunk!
            ps2_savestate::SaveStateContainer srcLegacy{};
            srcLegacy.header.setElfName("HACK.01E");
            srcLegacy.header.timestampUtc = 1770000000ull;
            srcLegacy.setChunk(ps2_savestate::kChunkMemory, 1u, std::vector<uint8_t>(65536u, 0x3Cu));
            srcLegacy.setChunk(ps2_savestate::kChunkRuntime, 1u, std::vector<uint8_t>(1024u, 0xA5u));
            t.IsTrue(ps2_savestate::writeSaveStateFile(noThumbPath, srcLegacy, &err),
                     "writeSaveStateFile legacy v1 (no THMB) should succeed");

            const auto infoLegacy = ps2_savestate::inspectSaveStateFile(noThumbPath, true);
            t.IsTrue(infoLegacy.exists, "legacy v1 without THMB must report exists=true");
            t.IsTrue(infoLegacy.valid, "legacy v1 without THMB must report valid=true");
            t.Equals(infoLegacy.version, 1u, "legacy v1 version");
            t.Equals(infoLegacy.elfName, std::string("HACK.01E"), "legacy v1 elfName");
            t.Equals(infoLegacy.thumbnail.width, 0u, "legacy v1 thumbnail width must be 0");
            t.Equals(infoLegacy.thumbnail.height, 0u, "legacy v1 thumbnail height must be 0");
            t.IsTrue(infoLegacy.thumbnail.rgba.empty(), "legacy v1 thumbnail.rgba must be empty");

            // 7. Missing, corrupt header, and truncated file handling.
            const auto infoMissing = ps2_savestate::inspectSaveStateFile(missingPath, true);
            t.IsFalse(infoMissing.exists, "missing file must report exists=false");
            t.IsFalse(infoMissing.valid, "missing file must report valid=false");

            std::vector<uint8_t> rawBytes;
            {
                std::ifstream in(withThumbPath, std::ios::binary);
                rawBytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            {
                auto badHdr = rawBytes;
                badHdr[20] ^= 0x01u;
                std::ofstream out(badHdrPath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(badHdr.data()), static_cast<std::streamsize>(badHdr.size()));
            }
            const auto infoBadHdr = ps2_savestate::inspectSaveStateFile(badHdrPath, true);
            t.IsTrue(infoBadHdr.exists, "corrupt header file exists");
            t.IsFalse(infoBadHdr.valid, "corrupt header file must report valid=false");
            t.IsTrue(infoBadHdr.thumbnail.rgba.empty(), "corrupt header file must return empty thumbnail");

            {
                std::ofstream out(truncPath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(rawBytes.data()),
                          static_cast<std::streamsize>(rawBytes.size() - 10u));
            }
            const auto infoTrunc = ps2_savestate::inspectSaveStateFile(truncPath, true);
            t.IsTrue(infoTrunc.exists, "truncated file exists");
            t.IsFalse(infoTrunc.valid, "truncated file must report valid=false");

            for (const auto &p : {withThumbPath, noThumbPath, uncompThumbPath, badHdrPath, truncPath, missingPath})
            {
                std::filesystem::remove(p, ec);
            }
        });

        tc.Run("ps2_settings defaults vsync to enabled and round-trips vsync=false cleanly", [](TestCase &t)
        {
            const ps2_settings::RuntimeSettings def{};
            t.IsTrue(def.vsync, "RuntimeSettings::vsync must default to true to prevent screen tearing");

            const auto tmpPath = std::filesystem::temp_directory_path() / "ps2x_test_vsync_default.ini";
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);

            ps2_settings::RuntimeSettings src{};
            src.vsync = false;
            t.IsTrue(ps2_settings::saveSettingsFile(tmpPath, src), "saveSettingsFile(vsync=false) should succeed");

            ps2_settings::RuntimeSettings loaded{};
            t.IsTrue(loaded.vsync, "fresh RuntimeSettings target starts with vsync=true");
            t.IsTrue(ps2_settings::loadSettingsFile(tmpPath, loaded), "loadSettingsFile(vsync=false) should succeed");
            t.IsFalse(loaded.vsync, "vsync=false must override default true on load");

            const char *prevEnv = std::getenv("DOTHACK_VSYNC");
            const bool hadEnv = (prevEnv != nullptr);
            const std::string savedEnv = hadEnv ? prevEnv : "";
            auto setEnvLocal = [](const char *name, const char *val)
            {
#if defined(_WIN32)
                _putenv_s(name, val ? val : "");
#else
                if (val && val[0] != '\0')
                    setenv(name, val, 1);
                else
                    unsetenv(name);
#endif
            };
            setEnvLocal("DOTHACK_VSYNC", nullptr);
            t.IsTrue(ps2_settings::applySettingsFileToEnvIfUnset(tmpPath),
                     "applySettingsFileToEnvIfUnset(vsync=false) should succeed");
            const char *applied = std::getenv("DOTHACK_VSYNC");
            t.IsTrue(applied != nullptr && std::string(applied) == "0",
                     "applySettingsFileToEnvIfUnset(vsync=false) should set DOTHACK_VSYNC=0");
            setEnvLocal("DOTHACK_VSYNC", hadEnv ? savedEnv.c_str() : nullptr);

            std::filesystem::remove(tmpPath, ec);
        });
    });
}
