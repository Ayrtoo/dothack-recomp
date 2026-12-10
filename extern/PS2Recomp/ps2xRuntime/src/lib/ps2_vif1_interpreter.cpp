// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__)
#include <emmintrin.h>
#endif

std::atomic<uint64_t> g_profVif1Us{0};
std::atomic<uint64_t> g_profVif1Calls{0};

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    inline bool isEnvFlagEnabled(const char *name) noexcept
    {
        const char *v = std::getenv(name);
        return v && v[0] != '\0' && v[0] != '0';
    }

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage || flg == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                    markVU0CodeModified();
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    static const bool s_profVif1 = isEnvFlagEnabled("DOTHACK_PROFILE");
    const auto vifT0 = s_profVif1 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

static uint32_t vif1CmdLogCount = 0;

static const bool s_verboseVifCmd = isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");
if (s_verboseVifCmd && vif1CmdLogCount < 80u)
{
    std::fprintf(
        stderr,
        "[vif1:cmd] pos=0x%04x raw=0x%08x opcode=0x%02x num=%u imm=0x%04x\n",
        pos - 4u,
        cmd,
        opcode,
        num,
        imm
    );

    ++vif1CmdLogCount;
}

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            // Values visible to the VU program for this MSCAL.
            // DobieStation semantics: ITOP = ITOPS; TOP = current TOPS;
            // then TOPS/DBF are prepared for the next buffer.
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscalCallback)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (m_vu1Code && destAddr < PS2_VU1_CODE_SIZE && mpgBytes > 0)
            {
                uint32_t copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU1_CODE_SIZE)
                    copyBytes = PS2_VU1_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    if (std::memcmp(m_vu1Code + destAddr, data + pos, copyBytes) != 0)
                    {
                        std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);
                        markVU1CodeModified();
                    }
                }
            }
            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (qwCount > availableQw)
                qwCount = availableQw;

            if (qwCount > 0)
            {
                const bool directHl = (opcode == VIF_DIRECTHL);
                uint32_t chunkPos = pos;
                uint32_t remainingQw = qwCount;

                // A pending PATH2 image continuation from an earlier DIRECT/DIRECTHL is
                // satisfied out of the FRONT of this packet's own payload, before any of
                // it is reinterpreted as a fresh GIF tag. This keeps any vifcodes between
                // the two DIRECTs (NOP padding, etc.) from being misread as image data.
                if (m_vif1PendingPath2ImageQwc != 0u)
                {
                    const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, remainingQw);
                    flushPendingPath2ImageChunk(data + chunkPos, chunkQw);
                    chunkPos += chunkQw * 16u;
                    remainingQw -= chunkQw;
                }

                if (remainingQw > 0u)
                {
                    submitGifPacket(GifPathId::Path2, data + chunkPos, remainingQw * 16, true, directHl);

                    const uint32_t pendingImageQw = pendingGifImageQwc(data + chunkPos, remainingQw * 16u);
                    if (pendingImageQw != 0u)
                    {
                        m_vif1PendingPath2ImageQwc = pendingImageQw;
                        m_vif1PendingPath2DirectHl = directHl;
                    }
                }
            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                if (!maskEnable && (vif1_regs.mode & 3u) == 0u && cl == wl && vl <= 2u &&
                    (vuAddr + writeVectorCount) <= (PS2_VU1_DATA_SIZE / 16u))
                {
                    uint8_t *dstBase = m_vu1Data + vuAddr * 16u;
                    if (vl == 0u)
                    {
                        if (components == 4)
                        {
                            std::memcpy(dstBase, srcBase, writeVectorCount * 16u);
                        }
                        else if (components == 3)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                uint32_t v[4];
                                std::memcpy(v, srcBase + i * 12u, 12u);
                                v[3] = 0u;
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                        else if (components == 2)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                uint32_t v[4];
                                std::memcpy(v, srcBase + i * 8u, 8u);
                                v[2] = 0u;
                                v[3] = 0u;
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                        else
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                uint32_t scalar = 0u;
                                std::memcpy(&scalar, srcBase + i * 4u, 4u);
                                const uint32_t v[4] = {scalar, scalar, scalar, scalar};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 4)
                        {
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__)
                            const __m128i zero = _mm_setzero_si128();
                            if (zeroExtend)
                            {
                                for (uint32_t i = 0; i < writeVectorCount; ++i)
                                {
                                    const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dstBase + i * 16u), _mm_unpacklo_epi16(v, zero));
                                }
                            }
                            else
                            {
                                for (uint32_t i = 0; i < writeVectorCount; ++i)
                                {
                                    const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(srcBase + i * 8u));
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dstBase + i * 16u),
                                                     _mm_srai_epi32(_mm_unpacklo_epi16(zero, v), 16));
                                }
                            }
#else
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                uint16_t raw[4];
                                std::memcpy(raw, srcBase + i * 8u, 8u);
                                const uint32_t v[4] = {
                                    zeroExtend ? static_cast<uint32_t>(raw[0]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[0]))),
                                    zeroExtend ? static_cast<uint32_t>(raw[1]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[1]))),
                                    zeroExtend ? static_cast<uint32_t>(raw[2]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[2]))),
                                    zeroExtend ? static_cast<uint32_t>(raw[3]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[3])))};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
#endif
                        }
                        else if (components == 3)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                uint16_t raw[3];
                                std::memcpy(raw, srcBase + i * 6u, 6u);
                                const uint32_t v[4] = {
                                    zeroExtend ? static_cast<uint32_t>(raw[0]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[0]))),
                                    zeroExtend ? static_cast<uint32_t>(raw[1]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[1]))),
                                    zeroExtend ? static_cast<uint32_t>(raw[2]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[2]))),
                                    0u};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                        else if (components == 2)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                uint16_t raw[2];
                                std::memcpy(raw, srcBase + i * 4u, 4u);
                                const uint32_t v[4] = {
                                    zeroExtend ? static_cast<uint32_t>(raw[0]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[0]))),
                                    zeroExtend ? static_cast<uint32_t>(raw[1]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw[1]))),
                                    0u,
                                    0u};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                        else
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                uint16_t raw = 0u;
                                std::memcpy(&raw, srcBase + i * 2u, 2u);
                                const uint32_t scalar = zeroExtend
                                    ? static_cast<uint32_t>(raw)
                                    : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                                const uint32_t v[4] = {scalar, scalar, scalar, scalar};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                    }
                    else // vl == 2u
                    {
                        if (components == 4)
                        {
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__)
                            const __m128i zero = _mm_setzero_si128();
                            if (zeroExtend)
                            {
                                for (uint32_t i = 0; i < writeVectorCount; ++i)
                                {
                                    uint32_t raw4 = 0u;
                                    std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                    const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dstBase + i * 16u),
                                                     _mm_unpacklo_epi16(_mm_unpacklo_epi8(v, zero), zero));
                                }
                            }
                            else
                            {
                                for (uint32_t i = 0; i < writeVectorCount; ++i)
                                {
                                    uint32_t raw4 = 0u;
                                    std::memcpy(&raw4, srcBase + i * 4u, 4u);
                                    const __m128i v = _mm_cvtsi32_si128(static_cast<int>(raw4));
                                    const __m128i v8 = _mm_unpacklo_epi8(v, v);
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dstBase + i * 16u),
                                                     _mm_srai_epi32(_mm_unpacklo_epi16(v8, v8), 24));
                                }
                            }
#else
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint8_t *s = srcBase + i * 4u;
                                const uint32_t v[4] = {
                                    zeroExtend ? static_cast<uint32_t>(s[0]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[0]))),
                                    zeroExtend ? static_cast<uint32_t>(s[1]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[1]))),
                                    zeroExtend ? static_cast<uint32_t>(s[2]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[2]))),
                                    zeroExtend ? static_cast<uint32_t>(s[3]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[3])))};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
#endif
                        }
                        else if (components == 3)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint8_t *s = srcBase + i * 3u;
                                const uint32_t v[4] = {
                                    zeroExtend ? static_cast<uint32_t>(s[0]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[0]))),
                                    zeroExtend ? static_cast<uint32_t>(s[1]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[1]))),
                                    zeroExtend ? static_cast<uint32_t>(s[2]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[2]))),
                                    0u};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                        else if (components == 2)
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint8_t *s = srcBase + i * 2u;
                                const uint32_t v[4] = {
                                    zeroExtend ? static_cast<uint32_t>(s[0]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[0]))),
                                    zeroExtend ? static_cast<uint32_t>(s[1]) : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(s[1]))),
                                    0u,
                                    0u};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                        else
                        {
                            for (uint32_t i = 0; i < writeVectorCount; ++i)
                            {
                                const uint8_t raw = srcBase[i];
                                const uint32_t scalar = zeroExtend
                                    ? static_cast<uint32_t>(raw)
                                    : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                                const uint32_t v[4] = {scalar, scalar, scalar, scalar};
                                std::memcpy(dstBase + i * 16u, v, 16u);
                            }
                        }
                    }
                }
                else if (((vl <= 2u) || (vl == 3u && vn == 3u)) && (vif1_regs.mode & 3u) != 2u && PS2_VU1_DATA_SIZE == 16384u)
                {
                    const uint32_t fmtCode = (static_cast<uint32_t>(vl) << 2u) | static_cast<uint32_t>(vn);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const bool canAdd = !(vl == 3u && vn == 3u);
                    const uint32_t rawMask = vif1_regs.mask;
                    const uint32_t *const rowRegs = vif1_regs.row;
                    const uint32_t *const colRegs = vif1_regs.col;
                    uint8_t *const vuData = m_vu1Data;

                    auto decodeVec = []<uint32_t Fmt, bool ZeroExt>(const uint8_t *s) noexcept -> __m128i
                    {
                        if constexpr (Fmt == 0u) // S-32
                        {
                            uint32_t v;
                            std::memcpy(&v, s, 4u);
                            return _mm_set1_epi32(static_cast<int>(v));
                        }
                        else if constexpr (Fmt == 1u) // V2-32
                        {
                            return _mm_loadl_epi64(reinterpret_cast<const __m128i *>(s));
                        }
                        else if constexpr (Fmt == 2u) // V3-32
                        {
                            uint64_t lo;
                            uint32_t hi;
                            std::memcpy(&lo, s, 8u);
                            std::memcpy(&hi, s + 8u, 4u);
                            return _mm_set_epi32(0, static_cast<int>(hi), static_cast<int>(lo >> 32u), static_cast<int>(lo));
                        }
                        else if constexpr (Fmt == 3u) // V4-32
                        {
                            return _mm_loadu_si128(reinterpret_cast<const __m128i *>(s));
                        }
                        else if constexpr (Fmt == 4u) // S-16
                        {
                            uint16_t r;
                            std::memcpy(&r, s, 2u);
                            const int32_t v = ZeroExt ? static_cast<int32_t>(r) : static_cast<int32_t>(static_cast<int16_t>(r));
                            return _mm_set1_epi32(v);
                        }
                        else if constexpr (Fmt == 5u) // V2-16
                        {
                            uint32_t r;
                            std::memcpy(&r, s, 4u);
                            const __m128i v = _mm_cvtsi32_si128(static_cast<int>(r));
                            if constexpr (ZeroExt)
                                return _mm_unpacklo_epi16(v, _mm_setzero_si128());
                            else
                                return _mm_srai_epi32(_mm_unpacklo_epi16(v, v), 16);
                        }
                        else if constexpr (Fmt == 6u) // V3-16
                        {
                            uint32_t lo;
                            uint16_t hi;
                            std::memcpy(&lo, s, 4u);
                            std::memcpy(&hi, s + 4u, 2u);
                            const __m128i v = _mm_set_epi32(0, 0, static_cast<int>(hi), static_cast<int>(lo));
                            if constexpr (ZeroExt)
                                return _mm_unpacklo_epi16(v, _mm_setzero_si128());
                            else
                                return _mm_srai_epi32(_mm_unpacklo_epi16(v, v), 16);
                        }
                        else if constexpr (Fmt == 7u) // V4-16
                        {
                            const __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(s));
                            if constexpr (ZeroExt)
                                return _mm_unpacklo_epi16(v, _mm_setzero_si128());
                            else
                                return _mm_srai_epi32(_mm_unpacklo_epi16(v, v), 16);
                        }
                        else if constexpr (Fmt == 8u) // S-8
                        {
                            const int32_t v = ZeroExt ? static_cast<int32_t>(s[0]) : static_cast<int32_t>(static_cast<int8_t>(s[0]));
                            return _mm_set1_epi32(v);
                        }
                        else if constexpr (Fmt == 9u) // V2-8
                        {
                            uint16_t r;
                            std::memcpy(&r, s, 2u);
                            const __m128i v = _mm_cvtsi32_si128(static_cast<int>(r));
                            if constexpr (ZeroExt)
                            {
                                const __m128i z = _mm_setzero_si128();
                                return _mm_unpacklo_epi16(_mm_unpacklo_epi8(v, z), z);
                            }
                            else
                            {
                                const __m128i u16 = _mm_unpacklo_epi8(v, v);
                                return _mm_srai_epi32(_mm_unpacklo_epi16(u16, u16), 24);
                            }
                        }
                        else if constexpr (Fmt == 10u) // V3-8
                        {
                            uint16_t lo;
                            std::memcpy(&lo, s, 2u);
                            const uint32_t r = static_cast<uint32_t>(lo) | (static_cast<uint32_t>(s[2]) << 16u);
                            const __m128i v = _mm_cvtsi32_si128(static_cast<int>(r));
                            if constexpr (ZeroExt)
                            {
                                const __m128i z = _mm_setzero_si128();
                                return _mm_unpacklo_epi16(_mm_unpacklo_epi8(v, z), z);
                            }
                            else
                            {
                                const __m128i u16 = _mm_unpacklo_epi8(v, v);
                                return _mm_srai_epi32(_mm_unpacklo_epi16(u16, u16), 24);
                            }
                        }
                        else if constexpr (Fmt == 11u) // V4-8
                        {
                            uint32_t r;
                            std::memcpy(&r, s, 4u);
                            const __m128i v = _mm_cvtsi32_si128(static_cast<int>(r));
                            if constexpr (ZeroExt)
                            {
                                const __m128i z = _mm_setzero_si128();
                                return _mm_unpacklo_epi16(_mm_unpacklo_epi8(v, z), z);
                            }
                            else
                            {
                                const __m128i u16 = _mm_unpacklo_epi8(v, v);
                                return _mm_srai_epi32(_mm_unpacklo_epi16(u16, u16), 24);
                            }
                        }
                        else // Fmt == 15u: V4-5
                        {
                            uint16_t p;
                            std::memcpy(&p, s, 2u);
                            return _mm_set_epi32(
                                static_cast<int>(((p >> 15u) & 0x01u) << 7u),
                                static_cast<int>(((p >> 10u) & 0x1Fu) << 3u),
                                static_cast<int>(((p >> 5u) & 0x1Fu) << 3u),
                                static_cast<int>((p & 0x1Fu) << 3u));
                        }
                    };

                    static constexpr uint32_t kFormatBytes[16] = {
                        4u, 8u, 12u, 16u,
                        2u, 4u, 6u, 8u,
                        1u, 2u, 3u, 4u,
                        0u, 0u, 0u, 2u
                    };

                    auto runSpecialized = [&]<uint32_t Fmt, bool ZeroExt>()
                    {
                        constexpr uint32_t kStride = kFormatBytes[Fmt];
                        const uint8_t *src = srcBase;

                        auto makePlan = [&](uint32_t mc, bool decoded, __m128i &dataMaskOut, __m128i &addConstOut, __m128i &keepMaskOut, bool &anyKeepOut, bool &directOut)
                        {
                            alignas(16) uint32_t dm[4]{};
                            alignas(16) uint32_t ac[4]{};
                            alignas(16) uint32_t km[4]{};
                            anyKeepOut = false;
                            directOut = true;
                            for (uint32_t f = 0u; f < 4u; ++f)
                            {
                                uint32_t spec = maskEnable ? ((rawMask >> (((mc * 4u) + f) * 2u)) & 0x3u) : 0u;
                                if (!decoded && spec == 0u)
                                    spec = 1u;
                                if (spec == 0u)
                                {
                                    dm[f] = 0xFFFFFFFFu;
                                    const uint32_t addVal = (canAdd && mode == 1u) ? rowRegs[f] : 0u;
                                    ac[f] = addVal;
                                    if (addVal != 0u) directOut = false;
                                }
                                else if (spec == 1u)
                                {
                                    directOut = false;
                                    ac[f] = rowRegs[f];
                                }
                                else if (spec == 2u)
                                {
                                    directOut = false;
                                    ac[f] = colRegs[mc];
                                }
                                else
                                {
                                    directOut = false;
                                    km[f] = 0xFFFFFFFFu;
                                    anyKeepOut = true;
                                }
                            }
                            dataMaskOut = _mm_load_si128(reinterpret_cast<const __m128i *>(dm));
                            addConstOut = _mm_load_si128(reinterpret_cast<const __m128i *>(ac));
                            keepMaskOut = _mm_load_si128(reinterpret_cast<const __m128i *>(km));
                        };

                        if (wl == 1u)
                        {
                            __m128i dataMask, addConst, keepMask;
                            bool anyKeep = false;
                            bool direct = false;
                            makePlan(0u, true, dataMask, addConst, keepMask, anyKeep, direct);

                            uint32_t dstOff = vuAddr * 16u;
                            const uint32_t dstStep = (cl & 0x3FFu) * 16u;
                            const uint32_t count = writeVectorCount;
                            if (direct)
                            {
                                for (uint32_t i = 0u; i < count; ++i)
                                {
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(vuData + dstOff),
                                                     decodeVec.template operator()<Fmt, ZeroExt>(src));
                                    src += kStride;
                                    dstOff = (dstOff + dstStep) & 0x3FF0u;
                                }
                            }
                            else if (!anyKeep)
                            {
                                for (uint32_t i = 0u; i < count; ++i)
                                {
                                    const __m128i dec = decodeVec.template operator()<Fmt, ZeroExt>(src);
                                    const __m128i out = _mm_add_epi32(_mm_and_si128(dec, dataMask), addConst);
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(vuData + dstOff), out);
                                    src += kStride;
                                    dstOff = (dstOff + dstStep) & 0x3FF0u;
                                }
                            }
                            else
                            {
                                for (uint32_t i = 0u; i < count; ++i)
                                {
                                    __m128i *const dstPtr = reinterpret_cast<__m128i *>(vuData + dstOff);
                                    const __m128i dec = decodeVec.template operator()<Fmt, ZeroExt>(src);
                                    const __m128i cur = _mm_loadu_si128(dstPtr);
                                    const __m128i computed = _mm_add_epi32(_mm_and_si128(dec, dataMask), addConst);
                                    const __m128i out = _mm_or_si128(computed, _mm_and_si128(cur, keepMask));
                                    _mm_storeu_si128(dstPtr, out);
                                    src += kStride;
                                    dstOff = (dstOff + dstStep) & 0x3FF0u;
                                }
                            }
                            return;
                        }

                        struct CyclePlan
                        {
                            __m128i dataMask;
                            __m128i addConst;
                            __m128i keepMask;
                            bool anyKeep;
                        };
                        CyclePlan srcPlans[4]{};
                        for (uint32_t mc = 0u; mc < 4u; ++mc)
                        {
                            bool dummyDirect = false;
                            makePlan(mc, true, srcPlans[mc].dataMask, srcPlans[mc].addConst,
                                     srcPlans[mc].keepMask, srcPlans[mc].anyKeep, dummyDirect);
                        }

                        if (cl >= wl)
                        {
                            uint32_t blockVec = vuAddr;
                            uint32_t cyclePos = 0u;
                            for (uint32_t i = 0u; i < writeVectorCount; ++i)
                            {
                                const uint32_t mc = (cyclePos < 3u) ? cyclePos : 3u;
                                const CyclePlan &p = srcPlans[mc];
                                const uint32_t dstOff = ((blockVec + cyclePos) & 0x3FFu) * 16u;
                                __m128i *const dstPtr = reinterpret_cast<__m128i *>(vuData + dstOff);
                                const __m128i dec = decodeVec.template operator()<Fmt, ZeroExt>(src);
                                src += kStride;
                                __m128i out = _mm_add_epi32(_mm_and_si128(dec, p.dataMask), p.addConst);
                                if (p.anyKeep)
                                {
                                    const __m128i cur = _mm_loadu_si128(dstPtr);
                                    out = _mm_or_si128(out, _mm_and_si128(cur, p.keepMask));
                                }
                                _mm_storeu_si128(dstPtr, out);
                                if (++cyclePos == wl)
                                {
                                    cyclePos = 0u;
                                    blockVec = (blockVec + cl) & 0x3FFu;
                                }
                            }
                        }
                        else
                        {
                            CyclePlan fillPlans[4]{};
                            for (uint32_t mc = 0u; mc < 4u; ++mc)
                            {
                                bool dummyDirect = false;
                                makePlan(mc, false, fillPlans[mc].dataMask, fillPlans[mc].addConst,
                                         fillPlans[mc].keepMask, fillPlans[mc].anyKeep, dummyDirect);
                            }
                            uint32_t dstVec = vuAddr;
                            uint32_t cyclePos = 0u;
                            uint32_t srcIdx = 0u;
                            for (uint32_t i = 0u; i < writeVectorCount; ++i)
                            {
                                const uint32_t mc = (cyclePos < 3u) ? cyclePos : 3u;
                                const uint32_t dstOff = (dstVec & 0x3FFu) * 16u;
                                __m128i *const dstPtr = reinterpret_cast<__m128i *>(vuData + dstOff);
                                if (cyclePos < cl && srcIdx < sourceVectorCount)
                                {
                                    const CyclePlan &p = srcPlans[mc];
                                    const __m128i dec = decodeVec.template operator()<Fmt, ZeroExt>(src);
                                    src += kStride;
                                    ++srcIdx;
                                    __m128i out = _mm_add_epi32(_mm_and_si128(dec, p.dataMask), p.addConst);
                                    if (p.anyKeep)
                                    {
                                        const __m128i cur = _mm_loadu_si128(dstPtr);
                                        out = _mm_or_si128(out, _mm_and_si128(cur, p.keepMask));
                                    }
                                    _mm_storeu_si128(dstPtr, out);
                                }
                                else
                                {
                                    const CyclePlan &p = fillPlans[mc];
                                    __m128i out = p.addConst;
                                    if (p.anyKeep)
                                    {
                                        const __m128i cur = _mm_loadu_si128(dstPtr);
                                        out = _mm_or_si128(out, _mm_and_si128(cur, p.keepMask));
                                    }
                                    _mm_storeu_si128(dstPtr, out);
                                }
                                dstVec = (dstVec + 1u) & 0x3FFu;
                                if (++cyclePos == wl)
                                    cyclePos = 0u;
                            }
                        }
                    };

                    const uint32_t dispatchKey = (fmtCode << 1u) | (zeroExtend ? 1u : 0u);
                    switch (dispatchKey)
                    {
                    case (0u << 1u) | 0u:
                    case (0u << 1u) | 1u:  runSpecialized.template operator()<0u, false>(); break;
                    case (1u << 1u) | 0u:
                    case (1u << 1u) | 1u:  runSpecialized.template operator()<1u, false>(); break;
                    case (2u << 1u) | 0u:
                    case (2u << 1u) | 1u:  runSpecialized.template operator()<2u, false>(); break;
                    case (3u << 1u) | 0u:
                    case (3u << 1u) | 1u:  runSpecialized.template operator()<3u, false>(); break;
                    case (4u << 1u) | 0u:  runSpecialized.template operator()<4u, false>(); break;
                    case (4u << 1u) | 1u:  runSpecialized.template operator()<4u, true>();  break;
                    case (5u << 1u) | 0u:  runSpecialized.template operator()<5u, false>(); break;
                    case (5u << 1u) | 1u:  runSpecialized.template operator()<5u, true>();  break;
                    case (6u << 1u) | 0u:  runSpecialized.template operator()<6u, false>(); break;
                    case (6u << 1u) | 1u:  runSpecialized.template operator()<6u, true>();  break;
                    case (7u << 1u) | 0u:  runSpecialized.template operator()<7u, false>(); break;
                    case (7u << 1u) | 1u:  runSpecialized.template operator()<7u, true>();  break;
                    case (8u << 1u) | 0u:  runSpecialized.template operator()<8u, false>(); break;
                    case (8u << 1u) | 1u:  runSpecialized.template operator()<8u, true>();  break;
                    case (9u << 1u) | 0u:  runSpecialized.template operator()<9u, false>(); break;
                    case (9u << 1u) | 1u:  runSpecialized.template operator()<9u, true>();  break;
                    case (10u << 1u) | 0u: runSpecialized.template operator()<10u, false>(); break;
                    case (10u << 1u) | 1u: runSpecialized.template operator()<10u, true>();  break;
                    case (11u << 1u) | 0u: runSpecialized.template operator()<11u, false>(); break;
                    case (11u << 1u) | 1u: runSpecialized.template operator()<11u, true>();  break;
                    case (15u << 1u) | 0u:
                    case (15u << 1u) | 1u: runSpecialized.template operator()<15u, false>(); break;
                    default: break;
                    }
                }
                else
                {
                    for (uint32_t writeIndex = 0, srcIndex = 0u; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    // PS2 VIF UNPACK V2/V3 unused lanes are 0 (not stale VU1 memory)
                    // so STMOD=1/2 adds ROW to 0 instead of accumulating stale VU1 data.
                    uint32_t decompressed[4] = {0u, 0u, 0u, 0u};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: packed color-like format in a single 16-bit value.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = (packed & 0x1Fu) << 3;
                        decompressed[1] = ((packed >> 5) & 0x1Fu) << 3;
                        decompressed[2] = ((packed >> 10) & 0x1Fu) << 3;
                        decompressed[3] = ((packed >> 15) & 0x01u) << 7;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }

    if (s_profVif1) [[unlikely]]
    {
        const auto t1 = std::chrono::steady_clock::now();
        g_profVif1Us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - vifT0).count()), std::memory_order_relaxed);
        g_profVif1Calls.fetch_add(1u, std::memory_order_relaxed);
    }
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
void PS2Memory::flushPendingPath2ImageChunk(const uint8_t *data, uint32_t chunkQw)
{
    const size_t pktBytes = 16u + static_cast<size_t>(chunkQw) * 16u;
    if (m_directImagePacket.size() < pktBytes)
        m_directImagePacket.resize(pktBytes);
    const uint64_t imageTag =
        static_cast<uint64_t>(chunkQw & 0x7FFFu) |
        ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
        (static_cast<uint64_t>(kGifFmtImage) << 58);
    const uint64_t zeroHi = 0ull;
    std::memcpy(m_directImagePacket.data(), &imageTag, sizeof(imageTag));
    std::memcpy(m_directImagePacket.data() + 8u, &zeroHi, sizeof(zeroHi));
    std::memcpy(m_directImagePacket.data() + 16u, data, static_cast<size_t>(chunkQw) * 16u);
    submitGifPacket(GifPathId::Path2,
                    m_directImagePacket.data(),
                    static_cast<uint32_t>(pktBytes),
                    true,
                    m_vif1PendingPath2DirectHl);

    m_vif1PendingPath2ImageQwc -= chunkQw;
    if (m_vif1PendingPath2ImageQwc == 0u)
    {
        m_vif1PendingPath2DirectHl = false;
    }
}
