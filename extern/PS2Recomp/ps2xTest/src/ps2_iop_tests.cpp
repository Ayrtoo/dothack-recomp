#include "MiniTest.h"
#include "ps2x/iop/ps2_path.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"
#include "../../ps2xIOP/src/emulator/core/iop_spu2.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

void register_ps2_iop_tests()
{
    MiniTest::Case("PS2IopSubsystem", [](TestCase &tc)
    {
        tc.Run("PS2 path parsing is shared and normalizes ISO/module names", [](TestCase &t)
        {
            const ps2x::iop::ParsedPs2Path cd = ps2x::iop::parsePs2Path("CDROM0:\\MODULES\\LIBSD.IRX;1");
            t.Equals(cd.device, ps2x::iop::Ps2PathDevice::Cdrom,
                     "device names should be case-insensitive");
            t.Equals(cd.path, std::string("MODULES/LIBSD.IRX"),
                     "separators and ISO version suffixes should normalize once");
            t.Equals(ps2x::iop::ps2PathLeafKey(cd), std::string("libsd"),
                     "module lookup should use a normalized IRX leaf key");

            const ps2x::iop::ParsedPs2Path rom = ps2x::iop::parsePs2Path("rom0:ROMVER");
            t.Equals(rom.device, ps2x::iop::Ps2PathDevice::Rom0,
                     "ROM0 should remain a distinct virtual device");
            t.IsFalse(static_cast<bool>(ps2x::iop::parsePs2Path("unknown0:file.irx")),
                      "unsupported devices must not fall through to cdrom0");
        });

        tc.Run("HLE services activate only after a recognized module load", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);
            t.IsFalse(subsystem.canBindRpc(0x80000701u),
                      "LIBSD RPC must not exist before LIBSD is loaded");

            const ps2x::iop::ModuleLoadResult unknown = subsystem.loadModule("rom0:NOT_A_REAL_MODULE");
            t.IsTrue(unknown.handled, "the module manager should return a real load result");
            t.IsTrue(unknown.moduleId < 0, "unknown ROM modules must fail instead of receiving fake IDs");

            const ps2x::iop::ModuleLoadResult loaded = subsystem.loadModule("rom0:LIBSD");
            t.IsTrue(loaded.moduleId > 0, "a registered no-BIOS HLE module should load");
            t.IsTrue(subsystem.canBindRpc(0x80000701u),
                     "loading LIBSD should activate its HLE RPC endpoint");

            ps2x::iop::RpcRequest request{};
            request.sid = 0x80000701u;
            request.function = 3u;
            t.IsTrue(subsystem.handleRpc(request).handled,
                     "the activated LIBSD service should handle its RPC");
            t.Equals(host.audioCalls, 1u, "the RPC should reach the HLE audio contract");

            int32_t stopResult = -1;
            t.IsTrue(subsystem.stopModule(loaded.moduleId, &stopResult),
                     "an HLE module should have a real stoppable lifecycle");
            t.Equals(stopResult, 0, "stopping an HLE module should report success");
            t.IsFalse(subsystem.canBindRpc(0x80000701u),
                      "stopping LIBSD should deactivate its RPC endpoint");
        });

        tc.Run("unknown SID remains unhandled without a loaded IRX", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);

            ps2x::iop::RpcRequest request{};
            request.sid = 0xDEADC0DEu;
            request.function = 0x99u;
            const ps2x::iop::RpcResult result = subsystem.handleRpc(request);
            t.IsFalse(result.handled, "an unknown SID should not be claimed by the IOP subsystem");
            t.Equals(result.resultAddress, 0u, "an unknown SID should not return a guest result address");
            t.IsFalse(result.signalNowaitCompletion, "an unknown SID should not signal nowait completion");
            t.Equals(result.callbackPolicy, ps2x::iop::CallbackPolicy::RuntimeDefault,
                     "an unknown SID should preserve runtime callback handling");

        });

        tc.Run("IopSpu2 honors 16-bit signed BVOL 0x7FFF, smooth MVOL sweep, and C1 soft-knee limiter", [](TestCase &t)
        {
            ps2x::iop::detail::IopSpu2 spu;

            // Core 0: MMIX=0x0FC0 (real .hack//INFECTION value: Voices Dry+Wet 0x0F00 + AutoDMA Dry 0x00C0, External 0x0000),
            // MVOL=0x3FFF (+1.0), BVOL=0x7FFF (+1.0 16-bit signed!), ADMAS bit 0 enabled
            spu.write16(0x198u, 0x0FC0u);
            spu.write16(0x760u, 0x3FFFu);
            spu.write16(0x762u, 0x3FFFu);
            spu.write16(0x76Cu, 0x7FFFu);
            spu.write16(0x76Eu, 0x7FFFu);
            spu.write16(0x1B0u, 0x0001u);

            // Feed one 1024-byte AutoDMA block: 256 samples of +24000 L, -24000 R
            std::vector<uint8_t> iopRam(4096u, 0u);
            for (uint32_t i = 0; i < 256u; ++i)
            {
                const int16_t lVal = 24000;
                const int16_t rVal = -24000;
                std::memcpy(iopRam.data() + i * 2u, &lVal, 2u);
                std::memcpy(iopRam.data() + 0x200u + i * 2u, &rVal, 2u);
            }
            t.IsTrue(spu.dmaTransfer(0u, iopRam.data(), static_cast<uint32_t>(iopRam.size()), 0u, 0x400u, true),
                     "AutoDMA transfer should be recognized");

            std::vector<int16_t> out(256u * 2u, 0);
            spu.renderAudio(out.data(), 32u);
            t.IsTrue(out[0] > 10000 && out[1] < -10000,
                     "MMIX=0x0FC0 + BVOL=0x7FFF must play AutoDMA at full positive gain (not muted)");

            // MMIX=0x0F00 (AutoDMA Dry+Wet bits 7..4 cleared) must mute AutoDMA cleanly
            spu.write16(0x198u, 0x0F00u);
            spu.renderAudio(out.data(), 32u);
            t.Equals(out[0], static_cast<int16_t>(0), "MMIX=0x0F00 must mute AutoDMA L");
            t.Equals(out[1], static_cast<int16_t>(0), "MMIX=0x0F00 must mute AutoDMA R");
            spu.write16(0x198u, 0x0FC0u);

            // Explicit BVOL=0x0000 must silence AutoDMA cleanly
            spu.write16(0x76Cu, 0x0000u);
            spu.write16(0x76Eu, 0x0000u);
            spu.renderAudio(out.data(), 32u);
            t.Equals(out[0], static_cast<int16_t>(0), "BVOL=0x0000 must silence AutoDMA L");
            t.Equals(out[1], static_cast<int16_t>(0), "BVOL=0x0000 must silence AutoDMA R");

            // Restore BVOL=0x7FFF and verify smooth decreasing sweep fades smoothly to 0
            spu.write16(0x76Cu, 0x7FFFu);
            spu.write16(0x76Eu, 0x7FFFu);
            // Sweep mode (0x8000) | decreasing (0x2000) | shift=6, step=0 (256/32767 per sample -> ramps to 0 in ~128 samples)
            spu.write16(0x760u, static_cast<uint16_t>(0x8000u | 0x2000u | (6u << 2u)));
            spu.write16(0x762u, static_cast<uint16_t>(0x8000u | 0x2000u | (6u << 2u)));
            spu.renderAudio(out.data(), 160u);
            const int32_t startMag = std::abs(static_cast<int32_t>(out[0]));
            const int32_t midMag = std::abs(static_cast<int32_t>(out[64u * 2u]));
            const int32_t endMag = std::abs(static_cast<int32_t>(out[159u * 2u]));
            t.IsTrue(startMag > 5000 && midMag < startMag && midMag > 1000 && endMag == 0,
                     "Decreasing MVOL sweep should smoothly ramp volume down from full to 0");

            // Verify C1 soft-knee limiter is monotonically non-decreasing across the 0.85 knee (no discontinuity)
            spu.reset();
            spu.write16(0x760u, 0x3FFFu);
            spu.write16(0x762u, 0x3FFFu);
            spu.write16(0x76Cu, 0x7FFFu);
            spu.write16(0x76Eu, 0x7FFFu);
            spu.write16(0x788u, 0x3FFFu);
            spu.write16(0x78Au, 0x3FFFu);
            spu.write16(0x794u, 0x7FFFu);
            spu.write16(0x796u, 0x7FFFu);
            spu.write16(0x1B0u, 0x0001u);
            spu.write16(0x5B0u, 0x0002u);

            // Ramp summed core0+core1 AutoDMA from 0..65534 across 256 frames (crossing 0.85 knee = 55705)
            std::vector<uint8_t> rampRam(4096u, 0u);
            for (uint32_t i = 0; i < 256u; ++i)
            {
                const int16_t s = static_cast<int16_t>((i * 32767u) / 255u);
                std::memcpy(rampRam.data() + i * 2u, &s, 2u);
                std::memcpy(rampRam.data() + 0x200u + i * 2u, &s, 2u);
            }
            spu.dmaTransfer(0u, rampRam.data(), static_cast<uint32_t>(rampRam.size()), 0u, 0x400u, true);
            spu.dmaTransfer(1u, rampRam.data(), static_cast<uint32_t>(rampRam.size()), 0u, 0x400u, true);
            std::vector<int16_t> rampOut(256u * 2u, 0);
            spu.renderAudio(rampOut.data(), 256u);
            bool monotonic = true;
            for (size_t i = 1u; i < 256u; ++i)
            {
                if (rampOut[i * 2u] < rampOut[(i - 1u) * 2u])
                {
                    monotonic = false;
                    break;
                }
            }
            t.IsTrue(monotonic, "Soft-knee limiter must be strictly monotonic across the 0.85 knee with zero cliff");
            t.IsTrue(rampOut[255u * 2u] > 28000 && rampOut[255u * 2u] <= 32767,
                     "Soft-knee limiter should saturate smoothly above 0.85 without hard wrap");
        });

        tc.Run("IopSpu2 reverb registers round-trip ESA, raw EEA, all 22 offsets (B1 before B0), and all 10 coeffs", [](TestCase &t)
        {
            ps2x::iop::detail::IopSpu2 spu;

            const uint32_t coreBase[2] = {0x000u, 0x400u};
            const uint32_t coeffBase[2] = {0x774u, 0x79Cu};

            for (uint32_t c = 0; c < 2u; ++c)
            {
                const uint32_t base = coreBase[c];
                const uint32_t cBase = coeffBase[c];

                // Reset default of EEA must be 0x000F
                t.Equals(spu.read16(base + 0x33Cu), static_cast<uint16_t>(0x000Fu),
                         "EEA reset default should be 0x000F");

                // ESA HI masks & 0x0Fu (20-bit SPU2 RAM halfword address), LO preserves all 16 bits
                spu.write16(base + 0x2E0u, static_cast<uint16_t>(0xFFF0u | (0x0Au + c)));
                spu.write16(base + 0x2E2u, static_cast<uint16_t>(0x1234u + c * 0x1111u));
                t.Equals(spu.read16(base + 0x2E0u), static_cast<uint16_t>(0x0Au + c),
                         "ESA HI should mask to low 4 bits (& 0x0F)");
                t.Equals(spu.read16(base + 0x2E2u), static_cast<uint16_t>(0x1234u + c * 0x1111u),
                         "ESA LO should preserve all 16 bits");

                // EEA returns raw 16-bit value without masking upper bits
                const uint16_t rawEea = static_cast<uint16_t>(0xABC0u | (0x0Du + c));
                spu.write16(base + 0x33Cu, rawEea);
                t.Equals(spu.read16(base + 0x33Cu), rawEea,
                         "EEA read16 should return raw 16-bit register value");

                // All 22 halfword address offset pairs: 0x2E4..0x33A / 0x6E4..0x73A
                for (uint32_t i = 0; i < 22u; ++i)
                {
                    const uint32_t regHi = base + 0x2E4u + i * 4u;
                    const uint32_t regLo = regHi + 2u;
                    const uint16_t hiVal = static_cast<uint16_t>(0xFFF0u | ((c * 7u + i + 1u) & 0x0Fu));
                    const uint16_t loVal = static_cast<uint16_t>(0x1000u + c * 0x4000u + i * 0x0135u);
                    spu.write16(regHi, hiVal);
                    spu.write16(regLo, loVal);
                }

                // All 10 signed Q15 reverb coefficients (including 0x8000 == -32768)
                const uint16_t coeffVals[10] = {
                    static_cast<uint16_t>(0x7E00u - c),
                    static_cast<uint16_t>(0x5000u + c),
                    static_cast<uint16_t>(0xB400u + c),
                    static_cast<uint16_t>(0xB000u + c),
                    static_cast<uint16_t>(0x4C00u + c),
                    static_cast<uint16_t>(0xA800u + c),
                    static_cast<uint16_t>(0x6000u + c),
                    static_cast<uint16_t>(0x5400u + c),
                    static_cast<uint16_t>(0x8000u),
                    static_cast<uint16_t>(0x7FFFu - c),
                };
                for (uint32_t i = 0; i < 10u; ++i)
                    spu.write16(cBase + i * 2u, coeffVals[i]);
            }

            // Read back BOTH cores after writing both to verify zero cross-core aliasing
            for (uint32_t c = 0; c < 2u; ++c)
            {
                const uint32_t base = coreBase[c];
                const uint32_t cBase = coeffBase[c];

                t.Equals(spu.read16(base + 0x2E0u), static_cast<uint16_t>(0x0Au + c),
                         "ESA HI should remain intact across cores");
                t.Equals(spu.read16(base + 0x2E2u), static_cast<uint16_t>(0x1234u + c * 0x1111u),
                         "ESA LO should remain intact across cores");
                t.Equals(spu.read16(base + 0x33Cu), static_cast<uint16_t>(0xABC0u | (0x0Du + c)),
                         "EEA should remain intact across cores");

                for (uint32_t i = 0; i < 22u; ++i)
                {
                    const uint32_t regHi = base + 0x2E4u + i * 4u;
                    const uint32_t regLo = regHi + 2u;
                    const uint16_t expectedHi = static_cast<uint16_t>((c * 7u + i + 1u) & 0x0Fu);
                    const uint16_t expectedLo = static_cast<uint16_t>(0x1000u + c * 0x4000u + i * 0x0135u);
                    t.Equals(spu.read16(regHi), expectedHi, "reverb offset HI should mask to 4 bits and round-trip");
                    t.Equals(spu.read16(regLo), expectedLo, "reverb offset LO should round-trip exact 16 bits");
                }

                // Explicit check that IIR_SRC_B1 (0x324/326) and IIR_SRC_B0 (0x328/32A) are distinct
                t.IsTrue(spu.read16(base + 0x326u) != spu.read16(base + 0x32Au),
                         "IIR_SRC_B1 (dLDIFF) and IIR_SRC_B0 (dRDIFF) must be distinct registers");

                const uint16_t coeffVals[10] = {
                    static_cast<uint16_t>(0x7E00u - c),
                    static_cast<uint16_t>(0x5000u + c),
                    static_cast<uint16_t>(0xB400u + c),
                    static_cast<uint16_t>(0xB000u + c),
                    static_cast<uint16_t>(0x4C00u + c),
                    static_cast<uint16_t>(0xA800u + c),
                    static_cast<uint16_t>(0x6000u + c),
                    static_cast<uint16_t>(0x5400u + c),
                    static_cast<uint16_t>(0x8000u),
                    static_cast<uint16_t>(0x7FFFu - c),
                };
                for (uint32_t i = 0; i < 10u; ++i)
                    t.Equals(spu.read16(cBase + i * 2u), coeffVals[i], "reverb Q15 coeff should round-trip");
            }

            // Functional verification of IIR_SRC_B1 (0x324/326 = dLDIFF) -> mRDIFF cross-channel routing
            spu.reset();
            auto writeRev20 = [&](uint32_t regHi, uint32_t val)
            {
                spu.write16(regHi, static_cast<uint16_t>((val >> 16u) & 0x3Fu));
                spu.write16(regHi + 2u, static_cast<uint16_t>(val & 0xFFFFu));
            };
            // Upload a finite 3-block ADPCM impulse at halfword 0x1000
            std::vector<uint8_t> adpcmRam(64u, 0u);
            for (uint32_t blk = 0; blk < 2u; ++blk)
            {
                adpcmRam[blk * 16u + 0u] = 0x00u; // shift=0, filter=0
                adpcmRam[blk * 16u + 1u] = 0x00u; // continue
                for (uint32_t j = 2u; j < 16u; ++j)
                    adpcmRam[blk * 16u + j] = 0x77u; // +28672 PCM
            }
            adpcmRam[32u] = 0x00u;
            adpcmRam[33u] = 0x01u; // END, no loop
            spu.write16(0x1A8u, 0x0000u);
            spu.write16(0x1AAu, 0x1000u);
            spu.dmaTransfer(0u, adpcmRam.data(), static_cast<uint32_t>(adpcmRam.size()), 0u, 48u, true);

            // Configure L->R cross-reflection only: mLDIFF(0x2200) -> dLDIFF=IIR_SRC_B1(0x2100) -> mRDIFF(0x4200) -> mRCOMB3(0x41C0)
            writeRev20(0x2E0u, 0x0E0000u); // ESA
            spu.write16(0x33Cu, 0x000Eu);  // EEA -> 0x0EFFFF
            writeRev20(0x2ECu, 0x8000u);   // iirDestA0 (mLSAME, isolated)
            writeRev20(0x2F0u, 0x9000u);   // iirDestA1 (mRSAME, isolated)
            writeRev20(0x304u, 0x8800u);   // iirSrcA0  (dLSAME, isolated)
            writeRev20(0x308u, 0x9800u);   // iirSrcA1  (dRSAME, isolated)
            writeRev20(0x30Cu, 0x2200u);   // iirDestB0 (mLDIFF)
            writeRev20(0x310u, 0x4200u);   // iirDestB1 (mRDIFF)
            writeRev20(0x324u, 0x2100u);   // iirSrcB1  (dLDIFF, feeds mRDIFF)
            writeRev20(0x328u, 0xA000u);   // iirSrcB0  (dRDIFF, empty region)
            writeRev20(0x314u, 0xB000u);   // accSrcC0  (mLCOMB3, empty region -> L output stays 0)
            writeRev20(0x318u, 0x41C0u);   // accSrcC1  (mRCOMB3, taps mRDIFF 64 samples delayed)
            writeRev20(0x32Cu, 0x6000u);   // mixDestA0 (mLAPF1)
            writeRev20(0x334u, 0x6000u);   // mixDestB0 (mLAPF2)
            writeRev20(0x330u, 0x7000u);   // mixDestA1 (mRAPF1)
            writeRev20(0x338u, 0x7000u);   // mixDestB1 (mRAPF2)
            spu.write16(0x774u, 0x7FFFu);  // iirAlpha
            spu.write16(0x77Au, 0x7FFFu);  // accCoefC (vCOMB3)
            spu.write16(0x77Eu, 0x7FFFu);  // iirCoef (vWALL)
            spu.write16(0x784u, 0x7FFFu);  // inCoefL (L input only)
            spu.write16(0x786u, 0x0000u);  // inCoefR (0)
            spu.write16(0x760u, 0x3FFFu);  // MVOL L
            spu.write16(0x762u, 0x3FFFu);  // MVOL R
            spu.write16(0x764u, 0x7FFFu);  // EVOL L
            spu.write16(0x766u, 0x7FFFu);  // EVOL R
            spu.write16(0x188u, 0x0000u);  // VMIXL = 0
            spu.write16(0x190u, 0x0000u);  // VMIXR = 0
            spu.write16(0x18Cu, 0x0001u);  // VMIXEL = voice 0
            spu.write16(0x194u, 0x0000u);  // VMIXER = 0
            spu.write16(0x198u, 0x0200u);  // MMIX = Voice Wet L only
            spu.write16(0x19Au, 0xC080u);  // ATTR with reverb write enable (bit 7)
            spu.write16(0x000u, 0x3FFFu);  // Voice 0 volL
            spu.write16(0x002u, 0x0000u);  // Voice 0 volR
            spu.write16(0x004u, 0x1000u);  // Voice 0 pitch 1.0x
            spu.write16(0x006u, 0x000Fu);  // Voice 0 fast attack ADSR1
            spu.write16(0x008u, 0x1FC0u);  // Voice 0 ADSR2
            spu.write16(0x1C0u, 0x0000u);  // Voice 0 SSA HI
            spu.write16(0x1C2u, 0x1000u);  // Voice 0 SSA LO
            spu.write16(0x1A0u, 0x0001u);  // KeyOn voice 0

            std::vector<int16_t> diffOut(1536u * 2u, 0);
            spu.renderAudio(diffOut.data(), 1536u);
            int32_t diffPeakL = 0;
            int32_t diffPeakR = 0;
            for (size_t i = 0; i < 1536u; ++i)
            {
                const int32_t aL = std::abs(static_cast<int32_t>(diffOut[i * 2u]));
                const int32_t aR = std::abs(static_cast<int32_t>(diffOut[i * 2u + 1u]));
                if (aL > diffPeakL) diffPeakL = aL;
                if (aR > diffPeakR) diffPeakR = aR;
            }
            t.Equals(diffPeakL, 0, "Left output should stay silent when only mRCOMB3 taps mRDIFF");
            t.IsTrue(diffPeakR > 1000, "IIR_SRC_B1 (0x324/326 dLDIFF) must route Left diff reflection into Right channel");
        });

        tc.Run("IopSpu2 SD_REV_MODE_SPACE tail rings out after voice end, honors ATTR/EVOL, and round-trips saveState/loadState", [](TestCase &t)
        {
            auto writeRev20 = [](ps2x::iop::detail::IopSpu2 &spu, uint32_t regHi, uint32_t val)
            {
                spu.write16(regHi, static_cast<uint16_t>((val >> 16u) & 0x3Fu));
                spu.write16(regHi + 2u, static_cast<uint16_t>(val & 0xFFFFu));
            };

            auto configureSpaceReverbAndKeyOn = [&](ps2x::iop::detail::IopSpu2 &spu, uint16_t attr, uint16_t evol)
            {
                spu.reset();

                // Upload finite 3-block ADPCM impulse at SPU2 halfword 0x1000 (ends after 84 samples)
                std::vector<uint8_t> iopRam(64u, 0u);
                for (uint32_t blk = 0; blk < 2u; ++blk)
                {
                    iopRam[blk * 16u + 0u] = 0x00u; // shift=0, filter=0
                    iopRam[blk * 16u + 1u] = 0x00u; // continue
                    for (uint32_t j = 2u; j < 16u; ++j)
                        iopRam[blk * 16u + j] = 0x77u; // +28672 PCM
                }
                iopRam[32u] = 0x00u;
                iopRam[33u] = 0x01u; // END, no loop
                spu.write16(0x1A8u, 0x0000u);
                spu.write16(0x1AAu, 0x1000u);
                spu.dmaTransfer(0u, iopRam.data(), static_cast<uint32_t>(iopRam.size()), 0u, 48u, true);

                // Real Sony SD_REV_MODE_SPACE preset (halfword offsets = PS1 8-byte units << 2)
                writeRev20(spu, 0x2E0u, 0x0E0000u);    // ESA
                spu.write16(0x33Cu, 0x000Eu);          // EEA -> inclusive 0x0EFFFF (128 KB work area)
                writeRev20(spu, 0x2E4u, 0x033Du << 2); // fbSrcA    (dAPF1)
                writeRev20(spu, 0x2E8u, 0x0231u << 2); // fbSrcB    (dAPF2)
                writeRev20(spu, 0x2ECu, 0x1ED6u << 2); // iirDestA0 (mLSAME)
                writeRev20(spu, 0x2F0u, 0x1A31u << 2); // iirDestA1 (mRSAME)
                writeRev20(spu, 0x2F4u, 0x1D14u << 2); // accSrcA0  (mLCOMB1)
                writeRev20(spu, 0x2F8u, 0x183Bu << 2); // accSrcA1  (mRCOMB1)
                writeRev20(spu, 0x2FCu, 0x1BC2u << 2); // accSrcB0  (mLCOMB2)
                writeRev20(spu, 0x300u, 0x16B2u << 2); // accSrcB1  (mRCOMB2)
                writeRev20(spu, 0x304u, 0x1A32u << 2); // iirSrcA0  (dLSAME)
                writeRev20(spu, 0x308u, 0x15EFu << 2); // iirSrcA1  (dRSAME)
                writeRev20(spu, 0x30Cu, 0x15EEu << 2); // iirDestB0 (mLDIFF)
                writeRev20(spu, 0x310u, 0x1055u << 2); // iirDestB1 (mRDIFF)
                writeRev20(spu, 0x314u, 0x1334u << 2); // accSrcC0  (mLCOMB3)
                writeRev20(spu, 0x318u, 0x0F2Du << 2); // accSrcC1  (mRCOMB3)
                writeRev20(spu, 0x31Cu, 0x11F6u << 2); // accSrcD0  (mLCOMB4)
                writeRev20(spu, 0x320u, 0x0C5Du << 2); // accSrcD1  (mRCOMB4)
                writeRev20(spu, 0x324u, 0x1056u << 2); // iirSrcB1  (dLDIFF)
                writeRev20(spu, 0x328u, 0x0AE1u << 2); // iirSrcB0  (dRDIFF)
                writeRev20(spu, 0x32Cu, 0x0AE0u << 2); // mixDestA0 (mLAPF1)
                writeRev20(spu, 0x330u, 0x07A2u << 2); // mixDestA1 (mRAPF1)
                writeRev20(spu, 0x334u, 0x0464u << 2); // mixDestB0 (mLAPF2)
                writeRev20(spu, 0x338u, 0x0232u << 2); // mixDestB1 (mRAPF2)

                spu.write16(0x774u, 0x7E00u); // iirAlpha (vIIR)
                spu.write16(0x776u, 0x5000u); // accCoefA (vCOMB1)
                spu.write16(0x778u, 0xB400u); // accCoefB (vCOMB2)
                spu.write16(0x77Au, 0xB000u); // accCoefC (vCOMB3)
                spu.write16(0x77Cu, 0x4C00u); // accCoefD (vCOMB4)
                spu.write16(0x77Eu, 0xB000u); // iirCoef  (vWALL)
                spu.write16(0x780u, 0x6000u); // fbAlpha  (vAPF1)
                spu.write16(0x782u, 0x5400u); // fbX      (vAPF2)
                spu.write16(0x784u, 0x8000u); // inCoefL  (vLIN = -32768)
                spu.write16(0x786u, 0x8000u); // inCoefR  (vRIN = -32768)

                // Wet-only routing: VMIXL/R=0, VMIXEL/ER=1, MMIX=0x0300, MVOL=0x3FFF, EVOL=evol, ATTR=attr
                spu.write16(0x760u, 0x3FFFu);
                spu.write16(0x762u, 0x3FFFu);
                spu.write16(0x764u, evol);
                spu.write16(0x766u, evol);
                spu.write16(0x188u, 0x0000u);
                spu.write16(0x18Au, 0x0000u);
                spu.write16(0x190u, 0x0000u);
                spu.write16(0x192u, 0x0000u);
                spu.write16(0x18Cu, 0x0001u);
                spu.write16(0x18Eu, 0x0000u);
                spu.write16(0x194u, 0x0001u);
                spu.write16(0x196u, 0x0000u);
                spu.write16(0x198u, 0x0300u);
                spu.write16(0x19Au, attr);

                // Voice 0 parameters & KeyOn
                spu.write16(0x000u, 0x3FFFu);
                spu.write16(0x002u, 0x3FFFu);
                spu.write16(0x004u, 0x1000u);
                spu.write16(0x006u, 0x000Fu);
                spu.write16(0x008u, 0x1FC0u);
                spu.write16(0x1C0u, 0x0000u);
                spu.write16(0x1C2u, 0x1000u);
                spu.write16(0x1A0u, 0x0001u);
            };

            auto peakStereo = [](const std::vector<int16_t> &buf, int32_t &peakL, int32_t &peakR)
            {
                peakL = 0;
                peakR = 0;
                const size_t frames = buf.size() / 2u;
                for (size_t i = 0; i < frames; ++i)
                {
                    const int32_t aL = std::abs(static_cast<int32_t>(buf[i * 2u]));
                    const int32_t aR = std::abs(static_cast<int32_t>(buf[i * 2u + 1u]));
                    if (aL > peakL) peakL = aL;
                    if (aR > peakR) peakR = aR;
                }
            };

            // 1. Real SD_REV_MODE_SPACE impulse response with ATTR=0xC080, EVOL=0x7FFF
            ps2x::iop::detail::IopSpu2 spu;
            configureSpaceReverbAndKeyOn(spu, 0xC080u, 0x7FFFu);

            std::vector<int16_t> earlyOut(256u * 2u, 0);
            spu.renderAudio(earlyOut.data(), 256u);
            int32_t earlyPeakL = 0, earlyPeakR = 0;
            peakStereo(earlyOut, earlyPeakL, earlyPeakR);
            t.Equals(earlyPeakL, 0, "Wet-only voice must not leak into dry output before first reverb echo");
            t.Equals(earlyPeakR, 0, "Wet-only voice must not leak into dry R output before first reverb echo");
            t.IsTrue((spu.read16(0x340u) & 0x0001u) != 0u, "Finite ADPCM voice should set ENDX after finishing");
            t.Equals(spu.takeStats().activeVoices, 0u, "Voice 0 should already be inactive before reverb echoes arrive");

            std::vector<int16_t> tailOut(8192u * 2u, 0);
            spu.renderAudio(tailOut.data(), 8192u);
            int32_t tailPeakL = 0, tailPeakR = 0;
            peakStereo(tailOut, tailPeakL, tailPeakR);
            t.IsTrue(tailPeakL > 500 && tailPeakR > 500,
                     "SD_REV_MODE_SPACE delayed reverb tail must ring out strongly after voice finishes");

            // Confirm SPU2 RAM work area received non-zero writes when ATTR bit 7 == 1
            std::vector<uint8_t> workArea(0x20000u, 0xAAu);
            spu.write16(0x1A8u, 0x000Eu);
            spu.write16(0x1AAu, 0x0000u);
            spu.dmaTransfer(0u, workArea.data(), static_cast<uint32_t>(workArea.size()), 0u, 0x20000u, false);
            bool anyRamWritten = false;
            for (uint8_t b : workArea)
            {
                if (b != 0u)
                {
                    anyRamWritten = true;
                    break;
                }
            }
            t.IsTrue(anyRamWritten, "Reverb DSP must write non-zero samples to SPU2 work area when ATTR bit 7 is set");

            // 2. EVOL=0 must silence wet output cleanly; restoring EVOL resumes the ringing tail
            spu.write16(0x764u, 0x0000u);
            spu.write16(0x766u, 0x0000u);
            std::vector<int16_t> mutedOut(512u * 2u, 0);
            spu.renderAudio(mutedOut.data(), 512u);
            int32_t mutedPeakL = 0, mutedPeakR = 0;
            peakStereo(mutedOut, mutedPeakL, mutedPeakR);
            t.Equals(mutedPeakL, 0, "EVOL=0 must silence wet reverb L output");
            t.Equals(mutedPeakR, 0, "EVOL=0 must silence wet reverb R output");

            spu.write16(0x764u, 0x7FFFu);
            spu.write16(0x766u, 0x7FFFu);
            std::vector<int16_t> resumedOut(8192u * 2u, 0);
            spu.renderAudio(resumedOut.data(), 8192u);
            int32_t resumedPeakL = 0, resumedPeakR = 0;
            peakStereo(resumedOut, resumedPeakL, resumedPeakR);
            t.IsTrue(resumedPeakL > 50 && resumedPeakR > 50,
                     "Restoring EVOL=0x7FFF should resume audible reverb tail");

            // 3. ATTR bit 7 == 0 must prevent ALL SPU2 RAM writes
            configureSpaceReverbAndKeyOn(spu, 0xC000u, 0x7FFFu);
            std::vector<int16_t> noWriteOut(8192u * 2u, 0);
            spu.renderAudio(noWriteOut.data(), 8192u);
            int32_t noWritePeakL = 0, noWritePeakR = 0;
            peakStereo(noWriteOut, noWritePeakL, noWritePeakR);
            t.Equals(noWritePeakL, 0, "ATTR bit 7 = 0 with zeroed RAM must emit 0 on L");
            t.Equals(noWritePeakR, 0, "ATTR bit 7 = 0 with zeroed RAM must emit 0 on R");

            std::fill(workArea.begin(), workArea.end(), uint8_t{0xAAu});
            spu.write16(0x1A8u, 0x000Eu);
            spu.write16(0x1AAu, 0x0000u);
            spu.dmaTransfer(0u, workArea.data(), static_cast<uint32_t>(workArea.size()), 0u, 0x20000u, false);
            bool anyRamByteNonZero = false;
            for (uint8_t b : workArea)
            {
                if (b != 0u)
                {
                    anyRamByteNonZero = true;
                    break;
                }
            }
            t.IsFalse(anyRamByteNonZero, "ATTR bit 7 = 0 must strictly block all reverb writes to SPU2 RAM");

            // 4. ESA > EEA guard must safely skip RAM access and output silence
            configureSpaceReverbAndKeyOn(spu, 0xC080u, 0x7FFFu);
            writeRev20(spu, 0x2E0u, 0x0F0000u); // ESA = 0x0F0000 > EEA = 0x0EFFFF
            std::vector<int16_t> badAreaOut(512u * 2u, 0);
            spu.renderAudio(badAreaOut.data(), 512u);
            int32_t badAreaPeakL = 0, badAreaPeakR = 0;
            peakStereo(badAreaOut, badAreaPeakL, badAreaPeakR);
            t.Equals(badAreaPeakL, 0, "ESA > EEA must safely output 0 on L");
            t.Equals(badAreaPeakR, 0, "ESA > EEA must safely output 0 on R");

            // 5. saveState / loadState bit-exact round-trip mid-reverb-tail + live AutoDMA frames
            configureSpaceReverbAndKeyOn(spu, 0xC080u, 0x7FFFu);
            std::vector<int16_t> warmupOut(3800u * 2u, 0);
            spu.renderAudio(warmupOut.data(), 3800u);

            // Queue live AutoDMA frames on Core 1 and consume 64 frames so autoDmaRead/Count are mid-stream
            spu.write16(0x598u, 0x0FC0u);
            spu.write16(0x788u, 0x3FFFu);
            spu.write16(0x78Au, 0x3FFFu);
            spu.write16(0x794u, 0x7FFFu);
            spu.write16(0x796u, 0x7FFFu);
            spu.write16(0x5B0u, 0x0002u);
            std::vector<uint8_t> adRam(0x400u, 0u);
            for (uint32_t i = 0; i < 256u; ++i)
            {
                const int16_t lVal = static_cast<int16_t>(static_cast<int32_t>(i) * 40 - 5000);
                const int16_t rVal = static_cast<int16_t>(5000 - static_cast<int32_t>(i) * 40);
                std::memcpy(adRam.data() + i * 2u, &lVal, 2u);
                std::memcpy(adRam.data() + 0x200u + i * 2u, &rVal, 2u);
            }
            spu.dmaTransfer(1u, adRam.data(), static_cast<uint32_t>(adRam.size()), 0u, 0x400u, true);
            std::vector<int16_t> stepOut(64u * 2u, 0);
            spu.renderAudio(stepOut.data(), 64u);

            std::vector<uint8_t> stateBlob;
            spu.saveState(stateBlob);
            t.IsTrue(stateBlob.size() > ps2x::iop::detail::IopSpu2::RamSize,
                     "saveState blob should contain full 2 MB SPU2 RAM and core/reverb/AutoDMA state");

            ps2x::iop::detail::IopSpu2 restored;
            size_t badOffset = 0u;
            t.IsFalse(restored.loadState(stateBlob.data(), stateBlob.size() / 2u, badOffset),
                      "loadState must reject truncated state blobs");
            t.Equals(badOffset, static_cast<size_t>(0u),
                     "failed loadState must leave offset unchanged");

            size_t loadOffset = 0u;
            t.IsTrue(restored.loadState(stateBlob.data(), stateBlob.size(), loadOffset),
                     "loadState must succeed on valid serialized state");
            t.Equals(loadOffset, stateBlob.size(),
                     "loadState must consume the exact serialized byte count");

            std::vector<int16_t> origNext(4096u * 2u, 0);
            std::vector<int16_t> restoredNext(4096u * 2u, 0);
            spu.renderAudio(origNext.data(), 4096u);
            restored.renderAudio(restoredNext.data(), 4096u);

            int32_t origPeakL = 0, origPeakR = 0;
            peakStereo(origNext, origPeakL, origPeakR);
            t.IsTrue(origPeakL > 500 && origPeakR > 500,
                     "Post-snapshot audio window should contain non-trivial reverb tail + AutoDMA signal");
            t.Equals(std::memcmp(origNext.data(), restoredNext.data(), origNext.size() * sizeof(int16_t)), 0,
                     "saveState/loadState round-trip must produce bit-identical stereo PCM across reverb tail and AutoDMA");
        });

        tc.Run("IopSpu2 guards unconfigured ESA==0, mixes EVOL independently of MVOL, reports reverb telemetry, and crossfades dropOldestFrames", [](TestCase &t)
        {
            auto writeRev20 = [](ps2x::iop::detail::IopSpu2 &spu, uint32_t regHi, uint32_t val)
            {
                spu.write16(regHi, static_cast<uint16_t>((val >> 16u) & 0x0Fu));
                spu.write16(regHi + 2u, static_cast<uint16_t>(val & 0xFFFFu));
            };

            auto uploadImpulseVoice0 = [](ps2x::iop::detail::IopSpu2 &spu)
            {
                std::vector<uint8_t> iopRam(64u, 0u);
                for (uint32_t blk = 0; blk < 2u; ++blk)
                {
                    iopRam[blk * 16u + 0u] = 0x00u; // shift=0, filter=0
                    iopRam[blk * 16u + 1u] = 0x00u; // continue
                    for (uint32_t j = 2u; j < 16u; ++j)
                        iopRam[blk * 16u + j] = 0x77u; // +28672 PCM
                }
                iopRam[32u] = 0x00u;
                iopRam[33u] = 0x01u; // END, no loop
                spu.write16(0x1A8u, 0x0000u);
                spu.write16(0x1AAu, 0x1000u);
                spu.dmaTransfer(0u, iopRam.data(), static_cast<uint32_t>(iopRam.size()), 0u, 48u, true);
            };

            auto peakStereo = [](const std::vector<int16_t> &buf, int32_t &peakL, int32_t &peakR)
            {
                peakL = 0;
                peakR = 0;
                const size_t frames = buf.size() / 2u;
                for (size_t i = 0; i < frames; ++i)
                {
                    const int32_t aL = std::abs(static_cast<int32_t>(buf[i * 2u]));
                    const int32_t aR = std::abs(static_cast<int32_t>(buf[i * 2u + 1u]));
                    if (aL > peakL) peakL = aL;
                    if (aR > peakR) peakR = aR;
                }
            };

            // 1. ESA == 0 default safety: unconfigured ESA must never run reverb or overwrite SPU2 RAM
            {
                ps2x::iop::detail::IopSpu2 spu;

                // Write a sentinel pattern at SPU2 halfword 0x0000..0x07FF (4 KB)
                std::vector<uint8_t> sentinel(4096u, 0x5Au);
                spu.write16(0x1A8u, 0x0000u);
                spu.write16(0x1AAu, 0x0000u);
                spu.dmaTransfer(0u, sentinel.data(), static_cast<uint32_t>(sentinel.size()), 0u, 4096u, true);

                uploadImpulseVoice0(spu);

                // Configure reverb coeffs, EVOL=0x7FFF, ATTR bit7=1, wet-only voice — intentionally omit ESA writes
                writeRev20(spu, 0x2ECu, 0x0100u); // iirDestA0
                writeRev20(spu, 0x2F0u, 0x0200u); // iirDestA1
                writeRev20(spu, 0x2F4u, 0x00F0u); // accSrcA0
                writeRev20(spu, 0x2F8u, 0x01F0u); // accSrcA1
                spu.write16(0x774u, 0x7FFFu);     // iirAlpha
                spu.write16(0x776u, 0x7FFFu);     // accCoefA
                spu.write16(0x784u, 0x7FFFu);     // inCoefL
                spu.write16(0x786u, 0x7FFFu);     // inCoefR
                spu.write16(0x764u, 0x7FFFu);     // EVOL L
                spu.write16(0x766u, 0x7FFFu);     // EVOL R
                spu.write16(0x188u, 0x0000u);     // VMIXL = 0
                spu.write16(0x190u, 0x0000u);     // VMIXR = 0
                spu.write16(0x18Cu, 0x0001u);     // VMIXEL = voice 0
                spu.write16(0x194u, 0x0001u);     // VMIXER = voice 0
                spu.write16(0x198u, 0x0300u);     // MMIX = voice wet only
                spu.write16(0x19Au, 0xC080u);     // ATTR bit 7 write-enabled
                spu.write16(0x000u, 0x3FFFu);
                spu.write16(0x002u, 0x3FFFu);
                spu.write16(0x004u, 0x1000u);
                spu.write16(0x006u, 0x000Fu);
                spu.write16(0x008u, 0x1FC0u);
                spu.write16(0x1C0u, 0x0000u);
                spu.write16(0x1C2u, 0x1000u);
                spu.write16(0x1A0u, 0x0001u);

                std::vector<int16_t> out(2048u * 2u, 0);
                spu.renderAudio(out.data(), 2048u);
                int32_t peakL = 0, peakR = 0;
                peakStereo(out, peakL, peakR);
                t.Equals(peakL, 0, "Unconfigured ESA==0 must emit 0 wet L output");
                t.Equals(peakR, 0, "Unconfigured ESA==0 must emit 0 wet R output");

                const auto st = spu.takeStats();
                t.Equals(static_cast<uint32_t>(st.reverbActiveMask & 0x03u), 0u,
                         "Unconfigured ESA==0 must not mark Core 0/1 reverb as active");
                t.Equals(static_cast<uint32_t>(st.reverbActiveMask & 0x04u), 0x04u,
                         "Core 0 ATTR bit 7 should still be reported in reverbActiveMask bit 2");
                t.Equals(st.reverbWetPeakL, 0, "Unconfigured ESA==0 must report 0 reverbWetPeakL");
                t.Equals(st.reverbWetPeakR, 0, "Unconfigured ESA==0 must report 0 reverbWetPeakR");

                // Confirm low SPU2 RAM sentinel bytes were never clobbered by unconfigured reverb
                std::vector<uint8_t> verify(4096u, 0u);
                spu.write16(0x1A8u, 0x0000u);
                spu.write16(0x1AAu, 0x0000u);
                spu.dmaTransfer(0u, verify.data(), static_cast<uint32_t>(verify.size()), 0u, 4096u, false);
                t.Equals(std::memcmp(verify.data(), sentinel.data(), sentinel.size()), 0,
                         "Unconfigured ESA==0 must never write to SPU2 RAM");
            }

            // 2. EVOL parallel to MVOL (MVOL=0 + EVOL=0x3FFF still outputs wet tail) + ESA_HI 20-bit masking + telemetry
            {
                ps2x::iop::detail::IopSpu2 spu;
                uploadImpulseVoice0(spu);

                // Write ESA_HI with stray upper bits 5..4 set (0x003E -> must mask to 0x000E <= EEA 0x000E)
                spu.write16(0x2E0u, 0x003Eu);
                spu.write16(0x2E2u, 0x0000u);
                t.Equals(spu.read16(0x2E0u), static_cast<uint16_t>(0x000Eu),
                         "ESA_HI must mask upper bits 5..4 against 20-bit HalfwordMask");
                spu.write16(0x33Cu, 0x000Eu); // EEA -> 0x0EFFFF

                // Real Sony SD_REV_MODE_SPACE preset
                writeRev20(spu, 0x2E4u, 0x033Du << 2);
                writeRev20(spu, 0x2E8u, 0x0231u << 2);
                writeRev20(spu, 0x2ECu, 0x1ED6u << 2);
                writeRev20(spu, 0x2F0u, 0x1A31u << 2);
                writeRev20(spu, 0x2F4u, 0x1D14u << 2);
                writeRev20(spu, 0x2F8u, 0x183Bu << 2);
                writeRev20(spu, 0x2FCu, 0x1BC2u << 2);
                writeRev20(spu, 0x300u, 0x16B2u << 2);
                writeRev20(spu, 0x304u, 0x1A32u << 2);
                writeRev20(spu, 0x308u, 0x15EFu << 2);
                writeRev20(spu, 0x30Cu, 0x15EEu << 2);
                writeRev20(spu, 0x310u, 0x1055u << 2);
                writeRev20(spu, 0x314u, 0x1334u << 2);
                writeRev20(spu, 0x318u, 0x0F2Du << 2);
                writeRev20(spu, 0x31Cu, 0x11F6u << 2);
                writeRev20(spu, 0x320u, 0x0C5Du << 2);
                writeRev20(spu, 0x324u, 0x1056u << 2);
                writeRev20(spu, 0x328u, 0x0AE1u << 2);
                writeRev20(spu, 0x32Cu, 0x0AE0u << 2);
                writeRev20(spu, 0x330u, 0x07A2u << 2);
                writeRev20(spu, 0x334u, 0x0464u << 2);
                writeRev20(spu, 0x338u, 0x0232u << 2);
                spu.write16(0x774u, 0x7E00u);
                spu.write16(0x776u, 0x5000u);
                spu.write16(0x778u, 0xB400u);
                spu.write16(0x77Au, 0xB000u);
                spu.write16(0x77Cu, 0x4C00u);
                spu.write16(0x77Eu, 0xB000u);
                spu.write16(0x780u, 0x6000u);
                spu.write16(0x782u, 0x5400u);
                spu.write16(0x784u, 0x8000u);
                spu.write16(0x786u, 0x8000u);

                // MVOL=0 (mutes dry), EVOL=0x3FFF (+0.5 wet in parallel!), voice routed to both dry and wet
                spu.write16(0x760u, 0x0000u);
                spu.write16(0x762u, 0x0000u);
                spu.write16(0x764u, 0x3FFFu);
                spu.write16(0x766u, 0x3FFFu);
                spu.write16(0x188u, 0x0001u);
                spu.write16(0x190u, 0x0001u);
                spu.write16(0x18Cu, 0x0001u);
                spu.write16(0x194u, 0x0001u);
                spu.write16(0x198u, 0x0F00u);
                spu.write16(0x19Au, 0xC080u);
                spu.write16(0x000u, 0x3FFFu);
                spu.write16(0x002u, 0x3FFFu);
                spu.write16(0x004u, 0x1000u);
                spu.write16(0x006u, 0x000Fu);
                spu.write16(0x008u, 0x1FC0u);
                spu.write16(0x1C0u, 0x0000u);
                spu.write16(0x1C2u, 0x1000u);
                spu.write16(0x1A0u, 0x0001u);

                // Dry path must stay muted during the initial 256 frames (MVOL == 0)
                std::vector<int16_t> earlyOut(256u * 2u, 0);
                spu.renderAudio(earlyOut.data(), 256u);
                int32_t earlyL = 0, earlyR = 0;
                peakStereo(earlyOut, earlyL, earlyR);
                t.Equals(earlyL, 0, "MVOL=0 must mute dry L output");
                t.Equals(earlyR, 0, "MVOL=0 must mute dry R output");

                // Wet tail must ring out independently of MVOL=0 via EVOL=0x3FFF
                std::vector<int16_t> tailOut(8192u * 2u, 0);
                spu.renderAudio(tailOut.data(), 8192u);
                int32_t tailL = 0, tailR = 0;
                peakStereo(tailOut, tailL, tailR);
                t.IsTrue(tailL > 250 && tailR > 250,
                         "EVOL=0x3FFF must output wet reverb tail independently even when MVOL=0");

                // Verify reverbActiveMask + reverbWetPeakL/R telemetry and reset on takeStats()
                const auto stats = spu.takeStats();
                t.Equals(static_cast<uint32_t>(stats.reverbActiveMask), 0x05u,
                         "reverbActiveMask must set bit0 (Core 0 ran) and bit2 (Core 0 ATTR bit7)");
                t.IsTrue(stats.reverbWetPeakL > 400 && stats.reverbWetPeakR > 400,
                         "reverbWetPeakL/R must capture post-EVOL wet reverb peak");

                const auto cleared = spu.takeStats();
                t.Equals(static_cast<uint32_t>(cleared.reverbActiveMask), 0x04u,
                         "takeStats() must clear bit0/1 run flags while reflecting live ATTR bit7");
                t.Equals(cleared.reverbWetPeakL, 0, "takeStats() must clear reverbWetPeakL");
                t.Equals(cleared.reverbWetPeakR, 0, "takeStats() must clear reverbWetPeakR");
            }

            // 3. bufferedFrames() + dropOldestFrames() smooth crossfade behavior
            {
                ps2x::iop::detail::IopSpu2 spu;
                // Enable clock-driven ring production and register audio consumer
                spu.advanceCycles(ps2x::iop::detail::IopSpu2::CyclesPerSample);
                int16_t prime[2] = {0, 0};
                spu.renderAudio(prime, 1u);
                t.Equals(spu.bufferedFrames(), static_cast<size_t>(0u), "Fresh ring should have 0 buffered frames");

                spu.write16(0x198u, 0x0FC0u);
                spu.write16(0x760u, 0x3FFFu);
                spu.write16(0x762u, 0x3FFFu);
                spu.write16(0x76Cu, 0x7FFFu);
                spu.write16(0x76Eu, 0x7FFFu);
                spu.write16(0x1B0u, 0x0001u);

                // Push two AutoDMA blocks with opposite polarity: +24000/-24000 then -24000/+24000
                std::vector<uint8_t> blkA(0x400u, 0u);
                std::vector<uint8_t> blkB(0x400u, 0u);
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    const int16_t pos = 24000;
                    const int16_t neg = -24000;
                    std::memcpy(blkA.data() + i * 2u, &pos, 2u);
                    std::memcpy(blkA.data() + 0x200u + i * 2u, &neg, 2u);
                    std::memcpy(blkB.data() + i * 2u, &neg, 2u);
                    std::memcpy(blkB.data() + 0x200u + i * 2u, &pos, 2u);
                }
                spu.dmaTransfer(0u, blkA.data(), static_cast<uint32_t>(blkA.size()), 0u, 0x400u, true);
                spu.dmaTransfer(0u, blkB.data(), static_cast<uint32_t>(blkB.size()), 0u, 0x400u, true);

                spu.advanceCycles(512u * ps2x::iop::detail::IopSpu2::CyclesPerSample);
                t.Equals(spu.bufferedFrames(), static_cast<size_t>(512u),
                         "advanceCycles should enqueue exact 512 stereo frames into output ring");

                // Read 64 frames from blkA, leaving 192 frames of blkA + 256 frames of blkB
                std::vector<int16_t> pre(64u * 2u, 0);
                spu.renderAudio(pre.data(), 64u);
                t.Equals(spu.bufferedFrames(), static_cast<size_t>(448u),
                         "bufferedFrames should shrink after renderAudio consumes 64 frames");

                // Drop all 192 remaining blkA frames with a 48-sample crossfade into blkB
                const size_t dropped = spu.dropOldestFrames(192u, 48u);
                t.Equals(dropped, static_cast<size_t>(192u), "dropOldestFrames should return exact dropped frame count");
                t.Equals(spu.bufferedFrames(), static_cast<size_t>(256u),
                         "bufferedFrames should accurately reflect remaining 256 frames after drop");

                std::vector<int16_t> post(256u * 2u, 0);
                spu.renderAudio(post.data(), 256u);
                t.Equals(spu.bufferedFrames(), static_cast<size_t>(0u), "Ring should be empty after consuming remaining frames");

                // Verify smooth seam: without crossfade the step is ~24000; with 48-sample fade every step must stay small
                int32_t maxStepL = std::abs(static_cast<int32_t>(post[0]) - static_cast<int32_t>(pre[63u * 2u]));
                int32_t maxStepR = std::abs(static_cast<int32_t>(post[1]) - static_cast<int32_t>(pre[63u * 2u + 1u]));
                for (size_t i = 1u; i < 64u; ++i)
                {
                    const int32_t dL = std::abs(static_cast<int32_t>(post[i * 2u]) - static_cast<int32_t>(post[(i - 1u) * 2u]));
                    const int32_t dR = std::abs(static_cast<int32_t>(post[i * 2u + 1u]) - static_cast<int32_t>(post[(i - 1u) * 2u + 1u]));
                    if (dL > maxStepL) maxStepL = dL;
                    if (dR > maxStepR) maxStepR = dR;
                }
                t.IsTrue(maxStepL < 1000 && maxStepR < 1000,
                         "dropOldestFrames crossfade must eliminate large click discontinuity across trim seam");
                t.IsTrue(post[64u * 2u] < -10000 && post[64u * 2u + 1u] > 10000,
                         "Post-fade samples must settle cleanly onto new head waveform");
                t.Equals(spu.dropOldestFrames(32u), static_cast<size_t>(0u),
                         "dropOldestFrames on empty ring must safely return 0");
            }

            // 4. IopSubsystem forwarding contract smoke check
            {
                iop_test::Host host;
                ps2x::iop::IopSubsystem subsystem(host);
                t.Equals(subsystem.bufferedSpu2Frames(), static_cast<size_t>(0u),
                         "IopSubsystem::bufferedSpu2Frames should forward cleanly");
                t.Equals(subsystem.dropOldestSpu2Frames(16u), static_cast<size_t>(0u),
                         "IopSubsystem::dropOldestSpu2Frames should forward cleanly");
                const auto stats = subsystem.takeSpu2Stats();
                t.Equals(static_cast<uint32_t>(stats.reverbActiveMask), 0u,
                         "IopSubsystem::takeSpu2Stats should forward reverbActiveMask");
                t.Equals(stats.reverbWetPeakL, 0, "IopSubsystem::takeSpu2Stats should forward reverbWetPeakL");
                t.Equals(stats.reverbWetPeakR, 0, "IopSubsystem::takeSpu2Stats should forward reverbWetPeakR");
            }
        });

        tc.Run("IopMemory reuses freed blocks via first-fit and reports accurate max/total free memory", [](TestCase &t)
        {
            ps2x::iop::detail::IopMemory mem;
            const uint32_t heapSize = ps2x::iop::detail::IopMemory::HeapLimit - ps2x::iop::detail::IopMemory::HeapBase;
            t.Equals(mem.maxFreeMemory(), heapSize, "fresh IOP heap should have full maxFreeMemory");
            t.Equals(mem.totalFreeMemory(), heapSize, "fresh IOP heap should have full totalFreeMemory");

            // Repeatedly allocate and free 256 KB blocks (> 2 MB cumulative, exceeding 832 KB heap)
            for (int cycle = 0; cycle < 10; ++cycle)
            {
                const uint32_t p = mem.allocate(256u * 1024u, 64u);
                t.Equals(p, ps2x::iop::detail::IopMemory::HeapBase,
                         "first-fit should reuse HeapBase after freeing the previous block");
                t.IsTrue(mem.freeAllocation(p), "freeAllocation should succeed on an allocated block");
                t.Equals(mem.maxFreeMemory(), heapSize, "full heap should be free again after freeing");
                t.Equals(mem.totalFreeMemory(), heapSize, "total free memory should match heapSize after freeing");
            }

            // Fragmentation test: allocate A (256 KB) and B (256 KB), free A, check gap vs tail
            const uint32_t blockA = mem.allocate(256u * 1024u, 64u);
            const uint32_t blockB = mem.allocate(256u * 1024u, 64u);
            t.IsTrue(blockA != 0u && blockB > blockA, "A and B should both allocate cleanly");
            t.IsTrue(mem.freeAllocation(blockA), "freeing A should create a 256 KB gap at HeapBase");

            const uint32_t tailFree = heapSize - 512u * 1024u; // 320 KB
            t.Equals(mem.maxFreeMemory(), tailFree, "maxFreeMemory should return largest contiguous gap (tail 320 KB)");
            t.Equals(mem.totalFreeMemory(), heapSize - 256u * 1024u,
                     "totalFreeMemory should equal sum of leading gap + tail gap");

            // Allocating 192 KB should fit into the freed 256 KB gap at HeapBase
            const uint32_t blockC = mem.allocate(192u * 1024u, 64u);
            t.Equals(blockC, blockA, "192 KB allocation should reuse freed 256 KB leading gap");

            // Allocating 296 KB (SNDBASE BGM buffer) should fit cleanly in the 320 KB tail
            const uint32_t blockD = mem.allocate(296u * 1024u, 64u);
            t.IsTrue(blockD >= blockB + 256u * 1024u, "296 KB allocation should succeed in remaining tail");

            // Free via KSEG0-aliased pointer should also succeed
            t.IsTrue(mem.freeAllocation(blockC | 0x80000000u), "freeAllocation should accept KSEG0-aliased IOP pointers");
            t.IsTrue(mem.freeAllocation(blockB), "freeAllocation(blockB) should succeed");
            t.IsTrue(mem.freeAllocation(blockD), "freeAllocation(blockD) should succeed");
            t.Equals(mem.maxFreeMemory(), heapSize, "heap should coalesce back to full size once all blocks are freed");
            t.Equals(mem.totalFreeMemory(), heapSize, "totalFreeMemory should coalesce back to full size");

            // Overflow / oversized allocation guards
            t.Equals(mem.allocate(0xFFFFFFFFu, 16u), 0u, "oversized allocation must return 0 without overflow");
            t.Equals(mem.allocate(heapSize + 16u, 16u), 0u, "allocation larger than heap must return 0");
        });

        tc.Run("IopSpu2 hardware noise (NON) responds to ATTR noise clock bits 13..8", [](TestCase &t)
        {
            auto setupNoiseVoice = [](ps2x::iop::detail::IopSpu2 &spu, uint32_t noiseClock, bool enableNon)
            {
                spu.reset();
                // Core 0 dry voice mix at full gain
                spu.write16(0x760u, 0x3FFFu); // MVOL L
                spu.write16(0x762u, 0x3FFFu); // MVOL R
                spu.write16(0x188u, 0x0001u); // VMIXL = voice 0
                spu.write16(0x190u, 0x0001u); // VMIXR = voice 0
                spu.write16(0x198u, 0x0C00u); // MMIX = voice dry L+R
                spu.write16(0x184u, enableNon ? uint16_t{0x0001u} : uint16_t{0x0000u}); // NON LO = voice 0
                spu.write16(0x19Au, static_cast<uint16_t>((noiseClock & 0x3Fu) << 8u)); // ATTR bits 13..8

                // Voice 0 points to zeroed SPU2 RAM (flags=0 -> infinite silent ADPCM), so any signal is pure NON
                spu.write16(0x000u, 0x3FFFu); // volL
                spu.write16(0x002u, 0x3FFFu); // volR
                spu.write16(0x004u, 0x1000u); // pitch 1.0x
                spu.write16(0x006u, 0x000Fu); // instant attack, full sustain
                spu.write16(0x008u, 0x1FC0u); // infinite sustain
                spu.write16(0x1C0u, 0x0000u); // SSA HI
                spu.write16(0x1C2u, 0x1000u); // SSA LO
                spu.write16(0x1A0u, 0x0001u); // KeyOn voice 0
            };

            auto analyzeMonoL = [](const std::vector<int16_t> &buf, size_t startFrame,
                                   int32_t &peak, bool &hasPos, bool &hasNeg, uint32_t &transitions)
            {
                peak = 0;
                hasPos = false;
                hasNeg = false;
                transitions = 0u;
                const size_t frames = buf.size() / 2u;
                for (size_t i = startFrame; i < frames; ++i)
                {
                    const int32_t s = static_cast<int32_t>(buf[i * 2u]);
                    const int32_t a = std::abs(s);
                    if (a > peak) peak = a;
                    if (s > 1000) hasPos = true;
                    if (s < -1000) hasNeg = true;
                    if (i > startFrame && buf[i * 2u] != buf[(i - 1u) * 2u])
                        ++transitions;
                }
            };

            ps2x::iop::detail::IopSpu2 spu;

            // 1. Fast noise clock (clock=60: shift=15, step=4, period=4 -> LFSR shifts every sample)
            setupNoiseVoice(spu, 60u, true);
            t.Equals(spu.read16(0x184u), static_cast<uint16_t>(0x0001u), "NON register should read back written mask");
            std::vector<int16_t> fastBuf(512u * 2u, 0);
            spu.renderAudio(fastBuf.data(), 512u);

            int32_t fastPeak = 0;
            bool fastPos = false, fastNeg = false;
            uint32_t fastTransitions = 0u;
            analyzeMonoL(fastBuf, 8u, fastPeak, fastPos, fastNeg, fastTransitions);
            t.IsTrue(fastPeak > 8000, "Fast NON noise must produce strong non-zero broadband PCM");
            t.IsTrue(fastPos && fastNeg, "Fast NON noise LFSR must span both positive and negative amplitudes");
            t.IsTrue(fastTransitions > 400u, "Clock=60 noise must update nearly every sample");

            // 2. Slower noise clock (clock=48: shift=12, step=4, period=32 -> LFSR shifts every 8 samples)
            setupNoiseVoice(spu, 48u, true);
            std::vector<int16_t> slowBuf(512u * 2u, 0);
            spu.renderAudio(slowBuf.data(), 512u);

            int32_t slowPeak = 0;
            bool slowPos = false, slowNeg = false;
            uint32_t slowTransitions = 0u;
            analyzeMonoL(slowBuf, 8u, slowPeak, slowPos, slowNeg, slowTransitions);
            t.IsTrue(slowPeak > 8000, "Slower NON noise must still reach full broadband amplitude");
            t.IsTrue(slowPos && slowNeg, "Slower NON noise LFSR must span both polarities");
            t.IsTrue(slowTransitions > 20u && slowTransitions * 4u < fastTransitions,
                     "Lower ATTR noise clock bits 13..8 must proportionally reduce sample transition rate");

            // 3. Disabling NON on zeroed ADPCM returns silence
            spu.write16(0x184u, 0x0000u);
            std::vector<int16_t> offBuf(64u * 2u, 0);
            spu.renderAudio(offBuf.data(), 64u);
            int32_t offPeak = 0;
            bool offPos = false, offNeg = false;
            uint32_t offTransitions = 0u;
            analyzeMonoL(offBuf, 0u, offPeak, offPos, offNeg, offTransitions);
            t.Equals(offPeak, 0, "Clearing NON must switch voice back to silent zeroed ADPCM");
        });

        tc.Run("IopSpu2 pitch modulation (PMON) modulates voice 1 cleanly and guards voice 0 / inactive source", [](TestCase &t)
        {
            auto uploadTestSamples = [](ps2x::iop::detail::IopSpu2 &spu, uint8_t modNibbleByte)
            {
                // Halfword 0x1000: 1-block looping constant modulator (shift=0, filter=0, END|LOOP|LOOP_START)
                std::vector<uint8_t> modBlk(16u, 0u);
                modBlk[0] = 0x00u; // shift=0, filter=0
                modBlk[1] = 0x07u; // END | LOOP | LOOP_START
                for (size_t i = 2u; i < 16u; ++i)
                    modBlk[i] = modNibbleByte;
                spu.write16(0x1A8u, 0x0000u);
                spu.write16(0x1AAu, 0x1000u);
                spu.dmaTransfer(0u, modBlk.data(), static_cast<uint32_t>(modBlk.size()), 0u, 16u, true);

                // Halfword 0x2000: 10-block finite carrier (280 samples total; block 9 has END no-loop)
                std::vector<uint8_t> carrier(160u, 0u);
                for (uint32_t blk = 0u; blk < 10u; ++blk)
                {
                    carrier[blk * 16u + 0u] = 0x00u; // shift=0, filter=0
                    carrier[blk * 16u + 1u] = (blk == 9u) ? uint8_t{0x01u} : uint8_t{0x00u};
                    for (uint32_t j = 2u; j < 16u; ++j)
                        carrier[blk * 16u + j] = (blk & 1u) ? uint8_t{0x33u} : uint8_t{0xCCu};
                }
                spu.write16(0x1A8u, 0x0000u);
                spu.write16(0x1AAu, 0x2000u);
                spu.dmaTransfer(0u, carrier.data(), static_cast<uint32_t>(carrier.size()), 0u, 160u, true);
            };

            auto configureBase = [](ps2x::iop::detail::IopSpu2 &spu)
            {
                spu.write16(0x760u, 0x3FFFu); // MVOL L
                spu.write16(0x762u, 0x3FFFu); // MVOL R
                spu.write16(0x188u, 0x0003u); // VMIXL = voices 0 & 1
                spu.write16(0x190u, 0x0003u); // VMIXR = voices 0 & 1
                spu.write16(0x198u, 0x0C00u); // MMIX = voice dry L+R

                // Voice 0 (modulator): volL/R=0 proves PMON captures post-envelope, pre-volume sample!
                spu.write16(0x000u, 0x0000u);
                spu.write16(0x002u, 0x0000u);
                spu.write16(0x004u, 0x1000u);
                spu.write16(0x006u, 0x000Fu);
                spu.write16(0x008u, 0x1FC0u);
                spu.write16(0x1C0u, 0x0000u);
                spu.write16(0x1C2u, 0x1000u);

                // Voice 1 (carrier): pitch 1.0x (0x1000)
                spu.write16(0x010u, 0x3FFFu);
                spu.write16(0x012u, 0x3FFFu);
                spu.write16(0x014u, 0x1000u);
                spu.write16(0x016u, 0x000Fu);
                spu.write16(0x018u, 0x1FC0u);
                spu.write16(0x1CCu, 0x0000u);
                spu.write16(0x1CEu, 0x2000u);
            };

            auto readVoice1Nax = [](const ps2x::iop::detail::IopSpu2 &spu) -> uint32_t
            {
                const uint32_t hi = static_cast<uint32_t>(spu.read16(0x1D4u) & 0x0Fu);
                const uint32_t lo = static_cast<uint32_t>(spu.read16(0x1D6u));
                return (hi << 16u) | lo;
            };

            // 1. Safety: PMON bit 0 set on voice 0 must never crash or read out of bounds
            {
                ps2x::iop::detail::IopSpu2 spu;
                uploadTestSamples(spu, 0x77u);
                configureBase(spu);
                spu.write16(0x000u, 0x3FFFu);
                spu.write16(0x002u, 0x3FFFu);
                spu.write16(0x180u, 0x0001u); // PMON bit 0
                spu.write16(0x1A0u, 0x0001u); // KeyOn voice 0
                std::vector<int16_t> out(128u * 2u, 0);
                spu.renderAudio(out.data(), 128u);
                t.IsTrue(std::abs(static_cast<int32_t>(out[64u * 2u])) > 5000,
                         "Voice 0 with PMON bit 0 set must play safely without OOB access");
            }

            // 2. Safety & accuracy: PMON bit 1 with voice 0 INACTIVE must match unmodulated 1.0x pitch
            std::vector<int16_t> unmodOut(200u * 2u, 0);
            uint32_t unmodNax = 0u;
            {
                ps2x::iop::detail::IopSpu2 spuRef;
                uploadTestSamples(spuRef, 0x77u);
                configureBase(spuRef);
                spuRef.write16(0x180u, 0x0000u);
                spuRef.write16(0x1A0u, 0x0002u); // KeyOn voice 1 only
                spuRef.renderAudio(unmodOut.data(), 200u);
                unmodNax = readVoice1Nax(spuRef);
                t.Equals(static_cast<uint32_t>(spuRef.read16(0x340u) & 0x0002u), 0u,
                         "Unmodulated 280-sample carrier must still be playing at 200 frames");

                ps2x::iop::detail::IopSpu2 spuInactiveSrc;
                uploadTestSamples(spuInactiveSrc, 0x77u);
                configureBase(spuInactiveSrc);
                spuInactiveSrc.write16(0x180u, 0x0002u); // PMON bit 1
                spuInactiveSrc.write16(0x1A0u, 0x0002u); // Voice 0 inactive, voice 1 active
                std::vector<int16_t> inactiveSrcOut(200u * 2u, 0);
                spuInactiveSrc.renderAudio(inactiveSrcOut.data(), 200u);
                t.Equals(std::memcmp(unmodOut.data(), inactiveSrcOut.data(), unmodOut.size() * sizeof(int16_t)), 0,
                         "PMON bit 1 with inactive voice 0 must treat prevVoiceOut as 0 (1.0x pitch)");
            }

            // 3. Positive voice 0 (+28672) speeds voice 1 up to ~1.875x -> reaches ENDX before 200 frames
            {
                ps2x::iop::detail::IopSpu2 spuFast;
                uploadTestSamples(spuFast, 0x77u); // +7 << 12 = +28672
                configureBase(spuFast);
                spuFast.write16(0x180u, 0x0002u); // PMON bit 1
                spuFast.write16(0x1A0u, 0x0003u); // KeyOn voices 0 & 1
                std::vector<int16_t> fastOut(200u * 2u, 0);
                spuFast.renderAudio(fastOut.data(), 200u);
                t.IsTrue((spuFast.read16(0x340u) & 0x0002u) != 0u,
                         "Positive voice 0 modulator must accelerate voice 1 past ENDX within 200 frames");
                t.IsTrue(readVoice1Nax(spuFast) > unmodNax,
                         "Positive PMON must advance voice 1 NAX farther than unmodulated playback");
            }

            // 4. Negative voice 0 (-28672) slows voice 1 down to ~0.125x -> advances far less than unmodulated
            {
                ps2x::iop::detail::IopSpu2 spuSlow;
                uploadTestSamples(spuSlow, 0x99u); // -7 << 12 = -28672
                configureBase(spuSlow);
                spuSlow.write16(0x180u, 0x0002u); // PMON bit 1
                spuSlow.write16(0x1A0u, 0x0003u); // KeyOn voices 0 & 1
                std::vector<int16_t> slowOut(200u * 2u, 0);
                spuSlow.renderAudio(slowOut.data(), 200u);
                t.Equals(static_cast<uint32_t>(spuSlow.read16(0x340u) & 0x0002u), 0u,
                         "Negative PMON carrier must remain well before ENDX at 200 frames");
                t.IsTrue(readVoice1Nax(spuSlow) < unmodNax,
                         "Negative PMON must advance voice 1 NAX significantly slower than unmodulated playback");
            }
        });

        tc.Run("IopSpu2 save-state v3 preserves noise/PMON/NON bit-identically, loads v2 compatibly, and audits ADSR", [](TestCase &t)
        {
            ps2x::iop::detail::IopSpu2 spu;

            // Upload a looping carrier block for voice 1 at halfword 0x2000
            std::vector<uint8_t> carrierBlk(16u, 0u);
            carrierBlk[0] = 0x00u;
            carrierBlk[1] = 0x07u; // END | LOOP | LOOP_START
            for (size_t i = 2u; i < 16u; ++i)
                carrierBlk[i] = (i & 1u) ? uint8_t{0x62u} : uint8_t{0xA4u};
            spu.write16(0x1A8u, 0x0000u);
            spu.write16(0x1AAu, 0x2000u);
            spu.dmaTransfer(0u, carrierBlk.data(), static_cast<uint32_t>(carrierBlk.size()), 0u, 16u, true);

            spu.write16(0x760u, 0x3FFFu);
            spu.write16(0x762u, 0x3FFFu);
            spu.write16(0x188u, 0x0003u); // VMIXL = voices 0 & 1
            spu.write16(0x190u, 0x0003u); // VMIXR = voices 0 & 1
            spu.write16(0x198u, 0x0C00u); // MMIX = voice dry L+R
            spu.write16(0x180u, 0x0002u); // PMON = voice 1 modulated by voice 0
            spu.write16(0x184u, 0x0001u); // NON  = voice 0 noise
            spu.write16(0x19Au, static_cast<uint16_t>(50u << 8u)); // Mid-rate noise clock

            // Voice 0 (noise + PMON source) & Voice 1 (PMON carrier)
            spu.write16(0x000u, 0x2000u);
            spu.write16(0x002u, 0x2000u);
            spu.write16(0x004u, 0x1000u);
            spu.write16(0x006u, 0x000Fu);
            spu.write16(0x008u, 0x1FC0u);
            spu.write16(0x1C0u, 0x0000u);
            spu.write16(0x1C2u, 0x1000u);

            spu.write16(0x010u, 0x3FFFu);
            spu.write16(0x012u, 0x3FFFu);
            spu.write16(0x014u, 0x1000u);
            spu.write16(0x016u, 0x000Fu);
            spu.write16(0x018u, 0x1FC0u);
            spu.write16(0x1CCu, 0x0000u);
            spu.write16(0x1CEu, 0x2000u);
            spu.write16(0x1A0u, 0x0003u);

            // Warm up by an odd sample count so noiseLevel and noiseTimer are mid-stream
            std::vector<int16_t> warmup(173u * 2u, 0);
            spu.renderAudio(warmup.data(), 173u);

            std::vector<uint8_t> blobV3;
            spu.saveState(blobV3);
            uint32_t magic = 0u, version = 0u;
            std::memcpy(&magic, blobV3.data(), sizeof(magic));
            std::memcpy(&version, blobV3.data() + 4u, sizeof(version));
            t.Equals(magic, 0x53505532u, "SPU2 save-state magic must be 'SPU2'");
            t.Equals(version, 3u, "SPU2 save-state version must be 3");

            // v3 round-trip must produce bit-identical stereo PCM across NON + PMON
            ps2x::iop::detail::IopSpu2 restoredV3;
            size_t offsetV3 = 0u;
            t.IsTrue(restoredV3.loadState(blobV3.data(), blobV3.size(), offsetV3),
                     "v3 loadState must succeed");
            t.Equals(offsetV3, blobV3.size(), "v3 loadState must consume exact byte count");
            t.Equals(restoredV3.read16(0x180u), static_cast<uint16_t>(0x0002u), "v3 loadState must preserve PMON");
            t.Equals(restoredV3.read16(0x184u), static_cast<uint16_t>(0x0001u), "v3 loadState must preserve NON");

            std::vector<int16_t> origNext(512u * 2u, 0);
            std::vector<int16_t> restoredNext(512u * 2u, 0);
            spu.renderAudio(origNext.data(), 512u);
            restoredV3.renderAudio(restoredNext.data(), 512u);
            t.Equals(std::memcmp(origNext.data(), restoredNext.data(), origNext.size() * sizeof(int16_t)), 0,
                     "v3 save-state round-trip must preserve noiseLevel, noiseTimer, PMON, and NON bit-identically");

            // v2 backwards compatibility: strip the trailing 2*(int16_t+uint32_t)=12 noise bytes and set version=2
            constexpr size_t kV3NoiseTrailerBytes = 2u * (sizeof(int16_t) + sizeof(uint32_t));
            t.IsTrue(blobV3.size() > kV3NoiseTrailerBytes + 8u, "v3 blob must contain noise trailer");
            std::vector<uint8_t> blobV2(blobV3.begin(), blobV3.end() - static_cast<std::ptrdiff_t>(kV3NoiseTrailerBytes));
            const uint32_t version2 = 2u;
            std::memcpy(blobV2.data() + 4u, &version2, sizeof(version2));

            ps2x::iop::detail::IopSpu2 restoredV2;
            size_t offsetV2 = 0u;
            t.IsTrue(restoredV2.loadState(blobV2.data(), blobV2.size(), offsetV2),
                     "v2 save-state must remain fully loadable for backwards compatibility");
            t.Equals(offsetV2, blobV2.size(), "v2 loadState must consume exact v2 byte count");
            t.Equals(restoredV2.read16(0x180u), static_cast<uint16_t>(0x0002u), "v2 loadState must restore PMON");
            t.Equals(restoredV2.read16(0x184u), static_cast<uint16_t>(0x0001u), "v2 loadState must restore NON");

            std::vector<int16_t> v2Out(256u * 2u, 0);
            restoredV2.renderAudio(v2Out.data(), 256u);
            int32_t v2Peak = 0;
            for (int16_t s : v2Out)
                v2Peak = std::max(v2Peak, std::abs(static_cast<int32_t>(s)));
            t.IsTrue(v2Peak > 1000, "v2 restored SPU2 must cleanly render active voices with default noise state");

            // ADSR audit check: exponential attack knee at 0.75 and exponential release reaching exact off
            ps2x::iop::detail::IopSpu2 adsrSpu;
            adsrSpu.write16(0x000u, 0x3FFFu);
            adsrSpu.write16(0x002u, 0x3FFFu);
            adsrSpu.write16(0x004u, 0x1000u);
            // Exponential attack (0x8000), arShift=10, arStep=0, drShift=0, sustainLevel=15 (1.0)
            adsrSpu.write16(0x006u, static_cast<uint16_t>(0x8000u | (10u << 10u) | 0x000Fu));
            // Infinite sustain (0x1FC0), exponential release (0x0020), rrShift=8
            adsrSpu.write16(0x008u, static_cast<uint16_t>(0x1FC0u | 0x0020u | 8u));
            adsrSpu.write16(0x1A0u, 0x0001u); // KeyOn voice 0

            std::vector<int16_t> scratch(256u * 2u, 0);
            // Measure attack progress in first 512 frames (below 0.75) vs 512 frames starting just above 0.75
            adsrSpu.renderAudio(scratch.data(), 256u);
            const uint16_t envAt256 = adsrSpu.read16(0x00Au);
            adsrSpu.renderAudio(scratch.data(), 256u);
            const uint16_t envAt512 = adsrSpu.read16(0x00Au);
            const int32_t slopeLow = static_cast<int32_t>(envAt512) - static_cast<int32_t>(envAt256);

            // Advance until past the 0.75 knee (0x6000)
            for (int iter = 0; iter < 12 && adsrSpu.read16(0x00Au) <= 0x6000u; ++iter)
                adsrSpu.renderAudio(scratch.data(), 256u);
            const uint16_t envAboveKnee = adsrSpu.read16(0x00Au);
            adsrSpu.renderAudio(scratch.data(), 256u);
            const uint16_t envAfterKnee = adsrSpu.read16(0x00Au);
            const int32_t slopeHigh = static_cast<int32_t>(envAfterKnee) - static_cast<int32_t>(envAboveKnee);
            t.IsTrue(envAboveKnee > 0x6000u && slopeLow > 0 && slopeHigh > 0 && slopeHigh * 3 < slopeLow,
                     "Exponential attack must slow down by ~4x above the 0.75 (0x6000) knee");

            // Reach full level, KeyOff, and verify exponential release decays all the way to 0 and deactivates voice
            for (int iter = 0; iter < 20 && adsrSpu.read16(0x00Au) < 0x7FF0u; ++iter)
                adsrSpu.renderAudio(scratch.data(), 256u);
            adsrSpu.write16(0x1A4u, 0x0001u); // KeyOff voice 0
            std::vector<int16_t> relScratch(4096u * 2u, 0);
            adsrSpu.renderAudio(relScratch.data(), 4096u);
            t.Equals(adsrSpu.read16(0x00Au), static_cast<uint16_t>(0u),
                     "Exponential release must decay completely to 0 without stalling");
            t.Equals(adsrSpu.takeStats().activeVoices, 0u,
                     "Voice must deactivate cleanly when exponential release reaches 0");
        });

    });
}
