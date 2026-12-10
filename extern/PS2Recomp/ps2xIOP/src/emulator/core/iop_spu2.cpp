#include "iop_spu2.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr int32_t kAdpcmFilter0[5] = {0, 60, 115, 98, 122};
        constexpr int32_t kAdpcmFilter1[5] = {0, 0, -52, -55, -60};

        // Sony PS1/PS2 SPU2 39-tap symmetric half-band FIR coefficients for 48kHz <-> 24kHz reverb.
        constexpr int32_t kFirOuter[10] = {-1, 2, -10, 35, -103, 266, -616, 1332, -2960, 10246};
        constexpr int32_t kFirCenter = 16384;

        constexpr uint32_t kSpu2StateMagic = 0x53505532u; // 'SPU2'
        constexpr uint32_t kSpu2StateVersion = 3u;

        // Approximate per-sample envelope step from PS2 ADSR shift/step parameters.
        // PS2 hardware updates every 2^(max(0, shift - 11)) samples by (7 - step) << max(0, 11 - shift).
        // Normalized to [0.0, 1.0] where 1.0 == 32767.0f.
        inline float adsrRatePerSample(uint32_t shift, uint32_t step, bool decreasing) noexcept
        {
            const uint32_t effStep = decreasing ? (8u - step) : (7u - step);
            if (shift <= 11u)
            {
                const float delta = static_cast<float>(effStep << (11u - shift));
                return delta / 32767.0f;
            }
            const uint32_t periodShift = std::min<uint32_t>(shift - 11u, 20u);
            const float delta = static_cast<float>(effStep) / static_cast<float>(1u << periodShift);
            return delta / 32767.0f;
        }

        // Minimum per-sample step for hardware exponential decrease.
        // PS1/PS2 hardware computes (negativeStep * envLevel) >> 15 with signed arithmetic shift,
        // so the delta is always <= -1 LSB per envelope tick and never stalls above zero.
        inline float adsrMinExpDecPerSample(uint32_t shift) noexcept
        {
            if (shift <= 11u)
                return 1.0f / 32767.0f;
            const uint32_t periodShift = std::min<uint32_t>(shift - 11u, 20u);
            return 1.0f / (32767.0f * static_cast<float>(1u << periodShift));
        }

        inline int16_t clampS16(int64_t v) noexcept
        {
            if (v < -32768)
                return -32768;
            if (v > 32767)
                return 32767;
            return static_cast<int16_t>(v);
        }

        inline int16_t floatToS16(float x) noexcept
        {
            if (x <= -32768.0f)
                return -32768;
            if (x >= 32767.0f)
                return 32767;
            return static_cast<int16_t>(x >= 0.0f ? (x + 0.5f) : (x - 0.5f));
        }

        inline void appendBytes(std::vector<uint8_t> &out, const void *src, size_t count)
        {
            if (count == 0u)
                return;
            const auto *bytes = static_cast<const uint8_t *>(src);
            out.insert(out.end(), bytes, bytes + count);
        }

        template <typename T>
        inline void appendPod(std::vector<uint8_t> &out, const T &value)
        {
            appendBytes(out, &value, sizeof(T));
        }

        inline bool readBytes(const uint8_t *data, size_t size, size_t &offset, void *dst, size_t count) noexcept
        {
            if (count > size - offset)
                return false;
            if (count > 0u)
                std::memcpy(dst, data + offset, count);
            offset += count;
            return true;
        }

        template <typename T>
        inline bool readPod(const uint8_t *data, size_t size, size_t &offset, T &value) noexcept
        {
            return readBytes(data, size, offset, &value, sizeof(T));
        }

        // Normalized 256-phase 4-point PS2-style Gaussian interpolation table.
        // Eliminates ADPCM 28-sample block-boundary discontinuities and linear-resampling aliasing
        // while preserving exact 1.0 DC gain across all fractional phases.
        struct GaussTable
        {
            std::array<std::array<float, 4>, 256> weights{};

            GaussTable() noexcept
            {
                constexpr double kInvTwoSigmaSq = 1.0 / (2.0 * 0.65 * 0.65);
                for (size_t i = 0; i < 256u; ++i)
                {
                    const double f = static_cast<double>(i) / 256.0;
                    const double d0 = -1.0 - f;
                    const double d1 = -f;
                    const double d2 = 1.0 - f;
                    const double d3 = 2.0 - f;
                    const double w0 = std::exp(-(d0 * d0) * kInvTwoSigmaSq);
                    const double w1 = std::exp(-(d1 * d1) * kInvTwoSigmaSq);
                    const double w2 = std::exp(-(d2 * d2) * kInvTwoSigmaSq);
                    const double w3 = std::exp(-(d3 * d3) * kInvTwoSigmaSq);
                    const double invSum = 1.0 / (w0 + w1 + w2 + w3);
                    weights[i] = {
                        static_cast<float>(w0 * invSum),
                        static_cast<float>(w1 * invSum),
                        static_cast<float>(w2 * invSum),
                        static_cast<float>(w3 * invSum),
                    };
                }
            }
        };

        inline const GaussTable &spu2GaussTable() noexcept
        {
            static const GaussTable s_table;
            return s_table;
        }
    }

    void IopSpu2::VolumeReg::write(uint16_t value) noexcept
    {
        raw = value;
        if ((value & 0x8000u) == 0u)
        {
            // Direct 15-bit signed volume: bits 14..0 sign-extended from bit 14.
            const int16_t signedVal = static_cast<int16_t>(value << 1u);
            cur = static_cast<float>(signedVal) / 32768.0f;
        }
        // In sweep mode (bit 15 == 1), smoothly ramp from existing `cur` in step().
    }

    void IopSpu2::VolumeReg::step() noexcept
    {
        if ((raw & 0x8000u) == 0u)
            return;
        const bool exponential = (raw & 0x4000u) != 0u;
        const bool decreasing = (raw & 0x2000u) != 0u;
        const bool negativePhase = (raw & 0x1000u) != 0u;
        const uint32_t shift = (raw >> 2u) & 0x1Fu;
        const uint32_t stepBits = raw & 0x03u;
        float rate = adsrRatePerSample(shift, stepBits, decreasing);
        const float mag = std::fabs(cur);
        if (decreasing)
        {
            if (exponential)
                rate *= std::max(mag, 0.02f);
            const float nextMag = std::max(0.0f, mag - rate);
            cur = negativePhase ? -nextMag : nextMag;
        }
        else
        {
            if (exponential && mag > 0.75f)
                rate *= 0.25f;
            const float nextMag = std::min(1.0f, mag + rate);
            cur = negativePhase ? -nextMag : nextMag;
        }
    }

    uint16_t IopSpu2::VolumeReg::currentReg16() const noexcept
    {
        const int32_t scaled = static_cast<int32_t>(std::lround(std::clamp(cur, -1.0f, 1.0f) * 32767.0f));
        return static_cast<uint16_t>(static_cast<int16_t>(std::clamp(scaled, -32768, 32767)));
    }

    IopSpu2::IopSpu2()
        : m_ram(RamSize, 0u),
          m_outRing(OutRingFrames * 2u, 0)
    {
        for (Core &c : m_cores)
            c.autoDmaRing.resize(Core::kAutoDmaFrames * 2u, 0);
        if (const char *dumpEnv = std::getenv("DOTHACK_AUDIO_DUMP_WAV"); dumpEnv && dumpEnv[0] != '\0')
        {
            std::string base(dumpEnv);
            if (base.size() >= 4u)
            {
                const std::string ext = base.substr(base.size() - 4u);
                if (ext == ".wav" || ext == ".WAV" || ext == ".Wav")
                    base.resize(base.size() - 4u);
            }
            if (!base.empty())
            {
                m_wavDumpBase = std::move(base);
                m_wavDumpEnabled = true;
            }
        }
        reset();
    }

    IopSpu2::~IopSpu2()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        closeWavDumpUnlocked();
    }

    void IopSpu2::writeWavHeader(std::FILE *file, uint32_t dataBytes) noexcept
    {
        if (!file)
            return;
        auto putLe16 = [](uint8_t *p, uint16_t v) noexcept
        {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
        };
        auto putLe32 = [](uint8_t *p, uint32_t v) noexcept
        {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
            p[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
            p[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
        };

        uint8_t hdr[44]{};
        std::memcpy(hdr + 0, "RIFF", 4u);
        putLe32(hdr + 4, 36u + dataBytes);
        std::memcpy(hdr + 8, "WAVE", 4u);
        std::memcpy(hdr + 12, "fmt ", 4u);
        putLe32(hdr + 16, 16u);
        putLe16(hdr + 20, 1u);                // PCM
        putLe16(hdr + 22, 2u);                // Stereo
        putLe32(hdr + 24, SampleRate);        // 48000 Hz
        putLe32(hdr + 28, SampleRate * 4u);   // Byte rate
        putLe16(hdr + 32, 4u);                // Block align
        putLe16(hdr + 34, 16u);               // Bits per sample
        std::memcpy(hdr + 36, "data", 4u);
        putLe32(hdr + 40, dataBytes);
        (void)std::fwrite(hdr, 1u, sizeof(hdr), file);
    }

    void IopSpu2::syncWavHeader(WavDumpStream &s) noexcept
    {
        if (!s.file || s.dataBytes == s.lastHeaderBytes)
            return;
        if (std::fseek(s.file, 0, SEEK_SET) == 0)
        {
            writeWavHeader(s.file, s.dataBytes);
            (void)std::fseek(s.file, 0, SEEK_END);
            std::fflush(s.file);
            s.lastHeaderBytes = s.dataBytes;
        }
    }

    void IopSpu2::openWavDumpUnlocked() noexcept
    {
        if (!m_wavDumpEnabled || m_wavDumpMix.file || m_wavDumpWet.file)
            return;
        auto openOne = [](const std::string &path) noexcept -> std::FILE *
        {
            std::FILE *f = nullptr;
#if defined(_MSC_VER)
            if (fopen_s(&f, path.c_str(), "wb") != 0)
                f = nullptr;
#else
            f = std::fopen(path.c_str(), "wb");
#endif
            return f;
        };
        m_wavDumpMix.file = openOne(m_wavDumpBase + ".wav");
        m_wavDumpMix.dataBytes = 0u;
        m_wavDumpMix.lastHeaderBytes = 0u;
        m_wavDumpWet.file = openOne(m_wavDumpBase + "_wet.wav");
        m_wavDumpWet.dataBytes = 0u;
        m_wavDumpWet.lastHeaderBytes = 0u;
        if (m_wavDumpMix.file)
            writeWavHeader(m_wavDumpMix.file, 0u);
        if (m_wavDumpWet.file)
            writeWavHeader(m_wavDumpWet.file, 0u);
        if (!m_wavDumpMix.file && !m_wavDumpWet.file)
            m_wavDumpEnabled = false;
    }

    void IopSpu2::closeWavDumpUnlocked() noexcept
    {
        auto closeOne = [](WavDumpStream &s) noexcept
        {
            if (!s.file)
                return;
            if (std::fseek(s.file, 0, SEEK_SET) == 0)
                writeWavHeader(s.file, s.dataBytes);
            std::fflush(s.file);
            std::fclose(s.file);
            s.file = nullptr;
            s.dataBytes = 0u;
            s.lastHeaderBytes = 0u;
        };
        closeOne(m_wavDumpMix);
        closeOne(m_wavDumpWet);
    }

    void IopSpu2::reset()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        closeWavDumpUnlocked();
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        m_rawRegs.fill(0u);
        for (Core &c : m_cores)
        {
            for (Voice &v : c.voices)
                v = Voice{};
            c.pmon = 0;
            c.non = 0;
            c.vmixL = 0xFFFFFFu;
            c.vmixEL = 0;
            c.vmixR = 0xFFFFFFu;
            c.vmixER = 0;
            c.mmix = 0x0FFFu;
            c.attr = 0;
            c.statx = 0x0000u;
            c.endx = 0xFFFFFFu;
            c.tsa = 0;
            c.admas = 0;
            c.mvolL.write(0x3FFFu);
            c.mvolR.write(0x3FFFu);
            c.evolL = 0;
            c.evolR = 0;
            c.avolL = 0x7FFFu;
            c.avolR = 0x7FFFu;
            c.bvolL = 0x7FFFu;
            c.bvolR = 0x7FFFu;
            c.noiseLevel = 1;
            c.noiseTimer = 0u;
            c.rev = ReverbState{};
            c.autoDmaRead = 0;
            c.autoDmaWrite = 0;
            c.autoDmaCount = 0;
        }
        std::fill(m_outRing.begin(), m_outRing.end(), int16_t{0});
        m_outRead = 0;
        m_outWrite = 0;
        m_outCount = 0;
        m_cycleCarry = 0;
        m_clockDriven = false;
        m_anyActiveHint.store(false, std::memory_order_relaxed);
        m_keyOnCount = 0;
        m_dmaWriteBytes = 0;
        m_autoDmaBytes = 0;
        m_peakL = 0;
        m_peakR = 0;
        m_reverbActiveMask = 0u;
        m_reverbWetPeakL = 0;
        m_reverbWetPeakR = 0;
        m_lastOutL = 0;
        m_lastOutR = 0;
    }

    float IopSpu2::decodeVolume16(uint16_t raw) noexcept
    {
        if ((raw & 0x8000u) == 0u)
        {
            // Direct 15-bit signed volume: bits 14..0 sign-extended from bit 14.
            int16_t signedVal = static_cast<int16_t>(raw << 1u);
            return static_cast<float>(signedVal) / 32768.0f;
        }
        // Fallback static decode for sweep mode when envelope state isn't available.
        const bool decreasing = (raw & 0x2000u) != 0u;
        const bool negativePhase = (raw & 0x1000u) != 0u;
        const float mag = decreasing ? 0.0f : 1.0f;
        return negativePhase ? -mag : mag;
    }

    float IopSpu2::decodeSignedVolume16(uint16_t raw) noexcept
    {
        // 16-bit signed volume used by SPU2 AVOL/BVOL/EVOL (0x7FFF = +1.0, 0x0000 = 0.0, 0x8000 = -1.0).
        return static_cast<float>(static_cast<int16_t>(raw)) / 32768.0f;
    }

    uint32_t *IopSpu2::reverbOffsetRegPtr(ReverbState &rev, uint32_t pairIndex) noexcept
    {
        switch (pairIndex)
        {
        case 0u: return &rev.fbSrcA;
        case 1u: return &rev.fbSrcB;
        case 2u: return &rev.iirDestA0;
        case 3u: return &rev.iirDestA1;
        case 4u: return &rev.accSrcA0;
        case 5u: return &rev.accSrcA1;
        case 6u: return &rev.accSrcB0;
        case 7u: return &rev.accSrcB1;
        case 8u: return &rev.iirSrcA0;
        case 9u: return &rev.iirSrcA1;
        case 10u: return &rev.iirDestB0;
        case 11u: return &rev.iirDestB1;
        case 12u: return &rev.accSrcC0;
        case 13u: return &rev.accSrcC1;
        case 14u: return &rev.accSrcD0;
        case 15u: return &rev.accSrcD1;
        case 16u: return &rev.iirSrcB1; // dLDIFF (B1 comes before B0 in SPU2 MMIO)
        case 17u: return &rev.iirSrcB0; // dRDIFF
        case 18u: return &rev.mixDestA0;
        case 19u: return &rev.mixDestA1;
        case 20u: return &rev.mixDestB0;
        case 21u: return &rev.mixDestB1;
        default: return nullptr;
        }
    }

    const uint32_t *IopSpu2::reverbOffsetRegPtr(const ReverbState &rev, uint32_t pairIndex) noexcept
    {
        return reverbOffsetRegPtr(const_cast<ReverbState &>(rev), pairIndex);
    }

    int16_t *IopSpu2::reverbCoeffRegPtr(ReverbState &rev, uint32_t coeffIndex) noexcept
    {
        switch (coeffIndex)
        {
        case 0u: return &rev.iirAlpha;
        case 1u: return &rev.accCoefA;
        case 2u: return &rev.accCoefB;
        case 3u: return &rev.accCoefC;
        case 4u: return &rev.accCoefD;
        case 5u: return &rev.iirCoef;
        case 6u: return &rev.fbAlpha;
        case 7u: return &rev.fbX;
        case 8u: return &rev.inCoefL;
        case 9u: return &rev.inCoefR;
        default: return nullptr;
        }
    }

    const int16_t *IopSpu2::reverbCoeffRegPtr(const ReverbState &rev, uint32_t coeffIndex) noexcept
    {
        return reverbCoeffRegPtr(const_cast<ReverbState &>(rev), coeffIndex);
    }

    uint16_t IopSpu2::read16(uint32_t physAddr) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const uint32_t reg = physAddr & 0x7FFu;
        static const bool s_traceR = (std::getenv("DOTHACK_SPU2_TRACE") != nullptr);
        static int s_traceRCnt = 0;
        if (s_traceR && s_traceRCnt < 200) { ++s_traceRCnt; std::fprintf(stderr, "[spu2:R] reg=0x%03X\n", reg); }

        // Global / master volume & reverb coefficient registers (0x760..0x7FF)
        if (reg >= 0x760u)
        {
            if (reg >= 0x774u && reg <= 0x786u && (reg & 1u) == 0u)
            {
                const int16_t *coeff = reverbCoeffRegPtr(m_cores[0].rev, (reg - 0x774u) >> 1u);
                if (coeff)
                    return static_cast<uint16_t>(*coeff);
            }
            if (reg >= 0x79Cu && reg <= 0x7AEu && (reg & 1u) == 0u)
            {
                const int16_t *coeff = reverbCoeffRegPtr(m_cores[1].rev, (reg - 0x79Cu) >> 1u);
                if (coeff)
                    return static_cast<uint16_t>(*coeff);
            }
            switch (reg)
            {
            case 0x760u: return m_cores[0].mvolL.raw;
            case 0x762u: return m_cores[0].mvolR.raw;
            case 0x764u: return m_cores[0].evolL;
            case 0x766u: return m_cores[0].evolR;
            case 0x768u: return m_cores[0].avolL;
            case 0x76Au: return m_cores[0].avolR;
            case 0x76Cu: return m_cores[0].bvolL;
            case 0x76Eu: return m_cores[0].bvolR;
            case 0x770u: return m_cores[0].mvolL.currentReg16();
            case 0x772u: return m_cores[0].mvolR.currentReg16();
            case 0x788u: return m_cores[1].mvolL.raw;
            case 0x78Au: return m_cores[1].mvolR.raw;
            case 0x78Cu: return m_cores[1].evolL;
            case 0x78Eu: return m_cores[1].evolR;
            case 0x790u: return m_cores[1].avolL;
            case 0x792u: return m_cores[1].avolR;
            case 0x794u: return m_cores[1].bvolL;
            case 0x796u: return m_cores[1].bvolR;
            case 0x798u: return m_cores[1].mvolL.currentReg16();
            case 0x79Au: return m_cores[1].mvolR.currentReg16();
            default: return m_rawRegs[reg >> 1u];
            }
        }

        const uint32_t coreIdx = (reg >= 0x400u) ? 1u : 0u;
        const uint32_t off = reg & 0x3FFu;
        const Core &core = m_cores[coreIdx];

        // Voice parameter registers: 0x000..0x17E (24 voices * 0x10)
        if (off < 0x180u)
        {
            const uint32_t v = off >> 4u;
            const Voice &voice = core.voices[v];
            switch (off & 0xEu)
            {
            case 0x0u: return voice.volL.raw;
            case 0x2u: return voice.volR.raw;
            case 0x4u: return voice.pitch;
            case 0x6u: return voice.adsr1;
            case 0x8u: return voice.adsr2;
            case 0xAu: return static_cast<uint16_t>(std::clamp(static_cast<int>(voice.envLevel * 32767.0f), 0, 0x7FFF));
            case 0xCu: return voice.volL.currentReg16();
            case 0xEu: return voice.volR.currentReg16();
            default: return 0u;
            }
        }

        // Voice address registers: 0x1C0..0x2DE (24 voices * 0x0C)
        if (off >= 0x1C0u && off < 0x1C0u + 24u * 0x0Cu)
        {
            const uint32_t rel = off - 0x1C0u;
            const uint32_t v = rel / 0x0Cu;
            const uint32_t f = rel % 0x0Cu;
            const Voice &voice = core.voices[v];
            switch (f)
            {
            case 0x0u: return static_cast<uint16_t>((voice.ssa >> 16u) & 0x0Fu);
            case 0x2u: return static_cast<uint16_t>(voice.ssa & 0xFFFFu);
            case 0x4u: return static_cast<uint16_t>((voice.lsax >> 16u) & 0x0Fu);
            case 0x6u: return static_cast<uint16_t>(voice.lsax & 0xFFFFu);
            case 0x8u: return static_cast<uint16_t>((voice.nax >> 16u) & 0x0Fu);
            case 0xAu: return static_cast<uint16_t>(voice.nax & 0xFFFFu);
            default: return 0u;
            }
        }

        // Reverb work area & halfword address offset registers: 0x2E0..0x33C
        if (off == 0x2E0u)
            return static_cast<uint16_t>((core.rev.esa >> 16u) & 0x0Fu);
        if (off == 0x2E2u)
            return static_cast<uint16_t>(core.rev.esa & 0xFFFFu);
        if (off == 0x33Cu)
            return core.rev.eeaReg;
        if (off >= 0x2E4u && off <= 0x33Au && (off & 1u) == 0u)
        {
            const uint32_t rel = off - 0x2E4u;
            const uint32_t *ptr = reverbOffsetRegPtr(core.rev, rel >> 2u);
            if (ptr)
            {
                const bool isLo = (rel & 2u) != 0u;
                return isLo ? static_cast<uint16_t>(*ptr & 0xFFFFu)
                            : static_cast<uint16_t>((*ptr >> 16u) & 0x0Fu);
            }
        }

        switch (off)
        {
        case 0x180u: return static_cast<uint16_t>(core.pmon & 0xFFFFu);
        case 0x182u: return static_cast<uint16_t>((core.pmon >> 16u) & 0xFFu);
        case 0x184u: return static_cast<uint16_t>(core.non & 0xFFFFu);
        case 0x186u: return static_cast<uint16_t>((core.non >> 16u) & 0xFFu);
        case 0x188u: return static_cast<uint16_t>(core.vmixL & 0xFFFFu);
        case 0x18Au: return static_cast<uint16_t>((core.vmixL >> 16u) & 0xFFu);
        case 0x18Cu: return static_cast<uint16_t>(core.vmixEL & 0xFFFFu);
        case 0x18Eu: return static_cast<uint16_t>((core.vmixEL >> 16u) & 0xFFu);
        case 0x190u: return static_cast<uint16_t>(core.vmixR & 0xFFFFu);
        case 0x192u: return static_cast<uint16_t>((core.vmixR >> 16u) & 0xFFu);
        case 0x194u: return static_cast<uint16_t>(core.vmixER & 0xFFFFu);
        case 0x196u: return static_cast<uint16_t>((core.vmixER >> 16u) & 0xFFu);
        case 0x198u: return core.mmix;
        case 0x19Au: return core.attr;
        case 0x1A8u: return static_cast<uint16_t>((core.tsa >> 16u) & 0x0Fu);
        case 0x1AAu: return static_cast<uint16_t>(core.tsa & 0xFFFFu);
        case 0x1B0u: return core.admas;
        case 0x340u: return static_cast<uint16_t>(core.endx & 0xFFFFu);
        case 0x342u: return static_cast<uint16_t>((core.endx >> 16u) & 0xFFu);
        case 0x344u: return static_cast<uint16_t>((core.attr & 0x3Fu) | (core.statx & 0xFF80u));
        default: return m_rawRegs[reg >> 1u];
        }
    }

    void IopSpu2::write16(uint32_t physAddr, uint16_t value)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const uint32_t reg = physAddr & 0x7FFu;
        static const bool s_trace = (std::getenv("DOTHACK_SPU2_TRACE") != nullptr);
        static int s_traceW = 0;
        if (s_trace && s_traceW < 200) { ++s_traceW; std::fprintf(stderr, "[spu2:W] reg=0x%03X val=0x%04X\n", reg, value); }
        m_rawRegs[reg >> 1u] = value;

        if (reg >= 0x760u)
        {
            if (reg >= 0x774u && reg <= 0x786u && (reg & 1u) == 0u)
            {
                int16_t *coeff = reverbCoeffRegPtr(m_cores[0].rev, (reg - 0x774u) >> 1u);
                if (coeff)
                {
                    *coeff = static_cast<int16_t>(value);
                    return;
                }
            }
            if (reg >= 0x79Cu && reg <= 0x7AEu && (reg & 1u) == 0u)
            {
                int16_t *coeff = reverbCoeffRegPtr(m_cores[1].rev, (reg - 0x79Cu) >> 1u);
                if (coeff)
                {
                    *coeff = static_cast<int16_t>(value);
                    return;
                }
            }
            switch (reg)
            {
            case 0x760u: m_cores[0].mvolL.write(value); return;
            case 0x762u: m_cores[0].mvolR.write(value); return;
            case 0x764u: m_cores[0].evolL = value; return;
            case 0x766u: m_cores[0].evolR = value; return;
            case 0x768u: m_cores[0].avolL = value; return;
            case 0x76Au: m_cores[0].avolR = value; return;
            case 0x76Cu: m_cores[0].bvolL = value; return;
            case 0x76Eu: m_cores[0].bvolR = value; return;
            case 0x788u: m_cores[1].mvolL.write(value); return;
            case 0x78Au: m_cores[1].mvolR.write(value); return;
            case 0x78Cu: m_cores[1].evolL = value; return;
            case 0x78Eu: m_cores[1].evolR = value; return;
            case 0x790u: m_cores[1].avolL = value; return;
            case 0x792u: m_cores[1].avolR = value; return;
            case 0x794u: m_cores[1].bvolL = value; return;
            case 0x796u: m_cores[1].bvolR = value; return;
            default: return;
            }
        }

        const uint32_t coreIdx = (reg >= 0x400u) ? 1u : 0u;
        const uint32_t off = reg & 0x3FFu;
        Core &core = m_cores[coreIdx];

        if (off < 0x180u)
        {
            const uint32_t v = off >> 4u;
            Voice &voice = core.voices[v];
            switch (off & 0xEu)
            {
            case 0x0u: voice.volL.write(value); break;
            case 0x2u: voice.volR.write(value); break;
            case 0x4u: voice.pitch = value; break;
            case 0x6u: voice.adsr1 = value; break;
            case 0x8u: voice.adsr2 = value; break;
            default: break;
            }
            return;
        }

        if (off >= 0x1C0u && off < 0x1C0u + 24u * 0x0Cu)
        {
            const uint32_t rel = off - 0x1C0u;
            const uint32_t v = rel / 0x0Cu;
            const uint32_t f = rel % 0x0Cu;
            Voice &voice = core.voices[v];
            switch (f)
            {
            case 0x0u: voice.ssa = (voice.ssa & 0x0000FFFFu) | (static_cast<uint32_t>(value & 0x0Fu) << 16u); break;
            case 0x2u: voice.ssa = (voice.ssa & 0x000F0000u) | static_cast<uint32_t>(value & 0xFFF8u); break;
            case 0x4u: voice.lsax = (voice.lsax & 0x0000FFFFu) | (static_cast<uint32_t>(value & 0x0Fu) << 16u); voice.lsaxCustom = true; break;
            case 0x6u: voice.lsax = (voice.lsax & 0x000F0000u) | static_cast<uint32_t>(value & 0xFFF8u); voice.lsaxCustom = true; break;
            case 0x8u: voice.nax = (voice.nax & 0x0000FFFFu) | (static_cast<uint32_t>(value & 0x0Fu) << 16u); break;
            case 0xAu: voice.nax = (voice.nax & 0x000F0000u) | static_cast<uint32_t>(value & 0xFFF8u); break;
            default: break;
            }
            return;
        }

        // Reverb work area & halfword address offset registers: 0x2E0..0x33C
        if (off == 0x2E0u)
        {
            core.rev.esa = (core.rev.esa & 0x0000FFFFu) | (static_cast<uint32_t>(value & 0x0Fu) << 16u);
            core.rev.esaConfigured = true;
            core.rev.reverbX = 0u;
            return;
        }
        if (off == 0x2E2u)
        {
            core.rev.esa = (core.rev.esa & 0x000F0000u) | static_cast<uint32_t>(value);
            core.rev.esaConfigured = true;
            core.rev.reverbX = 0u;
            return;
        }
        if (off == 0x33Cu)
        {
            core.rev.eeaReg = value;
            core.rev.reverbX = 0u;
            return;
        }
        if (off >= 0x2E4u && off <= 0x33Au && (off & 1u) == 0u)
        {
            const uint32_t rel = off - 0x2E4u;
            uint32_t *ptr = reverbOffsetRegPtr(core.rev, rel >> 2u);
            if (ptr)
            {
                const bool isLo = (rel & 2u) != 0u;
                if (isLo)
                    *ptr = (*ptr & 0x000F0000u) | static_cast<uint32_t>(value);
                else
                    *ptr = (*ptr & 0x0000FFFFu) | (static_cast<uint32_t>(value & 0x0Fu) << 16u);
                return;
            }
        }

        switch (off)
        {
        case 0x180u: core.pmon = (core.pmon & 0xFF0000u) | value; break;
        case 0x182u: core.pmon = (core.pmon & 0x00FFFFu) | (static_cast<uint32_t>(value & 0xFFu) << 16u); break;
        case 0x184u: core.non = (core.non & 0xFF0000u) | value; break;
        case 0x186u: core.non = (core.non & 0x00FFFFu) | (static_cast<uint32_t>(value & 0xFFu) << 16u); break;
        case 0x188u: core.vmixL = (core.vmixL & 0xFF0000u) | value; break;
        case 0x18Au: core.vmixL = (core.vmixL & 0x00FFFFu) | (static_cast<uint32_t>(value & 0xFFu) << 16u); break;
        case 0x18Cu: core.vmixEL = (core.vmixEL & 0xFF0000u) | value; break;
        case 0x18Eu: core.vmixEL = (core.vmixEL & 0x00FFFFu) | (static_cast<uint32_t>(value & 0xFFu) << 16u); break;
        case 0x190u: core.vmixR = (core.vmixR & 0xFF0000u) | value; break;
        case 0x192u: core.vmixR = (core.vmixR & 0x00FFFFu) | (static_cast<uint32_t>(value & 0xFFu) << 16u); break;
        case 0x194u: core.vmixER = (core.vmixER & 0xFF0000u) | value; break;
        case 0x196u: core.vmixER = (core.vmixER & 0x00FFFFu) | (static_cast<uint32_t>(value & 0xFFu) << 16u); break;
        case 0x198u: core.mmix = value; break;
        case 0x19Au: core.attr = value; if (((value >> 4u) & 3u) == 0u) core.statx &= ~0x0080u; else core.statx |= 0x0080u; break;
        case 0x1A0u: keyOn(core, value); break;
        case 0x1A2u: keyOn(core, static_cast<uint32_t>(value & 0xFFu) << 16u); break;
        case 0x1A4u: keyOff(core, value); break;
        case 0x1A6u: keyOff(core, static_cast<uint32_t>(value & 0xFFu) << 16u); break;
        case 0x1A8u: core.tsa = (core.tsa & 0x0000FFFFu) | (static_cast<uint32_t>(value & 0x0Fu) << 16u); break;
        case 0x1AAu: core.tsa = (core.tsa & 0x000F0000u) | value; break;
        case 0x1ACu:
        {
            const uint32_t byteAddr = (core.tsa << 1u) & (RamSize - 2u);
            m_ram[byteAddr] = static_cast<uint8_t>(value & 0xFFu);
            m_ram[byteAddr + 1u] = static_cast<uint8_t>(value >> 8u);
            core.tsa = (core.tsa + 1u) & HalfwordMask;
            m_dmaWriteBytes += 2u;
            break;
        }
        case 0x1B0u:
            core.admas = value;
            if ((value & (1u << coreIdx)) == 0u)
            {
                core.autoDmaRead = 0;
                core.autoDmaWrite = 0;
                core.autoDmaCount = 0;
            }
            break;
        default:
            break;
        }
    }

    void IopSpu2::keyOn(Core &core, uint32_t mask)
    {
        if (mask != 0u)
            m_anyActiveHint.store(true, std::memory_order_release);
        for (uint32_t i = 0; i < 24u; ++i)
        {
            if ((mask & (1u << i)) == 0u)
                continue;
            Voice &v = core.voices[i];
            v.active = true;
            v.nax = v.ssa & HalfwordMask;
            if (!v.lsaxCustom)
                v.lsax = v.nax;
            v.lsaxCustom = false;
            v.phaseFrac = 0;
            v.sampleIdx = 28; // Trigger immediate decode of first block
            v.prev1 = 0;
            v.prev2 = 0;
            v.blockFlags = 0;
            v.prevSamples.fill(0);
            v.pcmBlock.fill(0);
            v.envPhase = EnvPhase::Attack;
            v.envLevel = 0.0f;
            core.endx &= ~(1u << i);
            ++m_keyOnCount;
        }
    }

    void IopSpu2::keyOff(Core &core, uint32_t mask)
    {
        for (uint32_t i = 0; i < 24u; ++i)
        {
            if ((mask & (1u << i)) == 0u)
                continue;
            Voice &v = core.voices[i];
            if (v.active && v.envPhase != EnvPhase::Off)
                v.envPhase = EnvPhase::Release;
        }
    }

    void IopSpu2::decodeAdpcmBlock(Voice &voice)
    {
        voice.prevSamples[0] = voice.pcmBlock[25];
        voice.prevSamples[1] = voice.pcmBlock[26];
        voice.prevSamples[2] = voice.pcmBlock[27];

        const uint32_t byteAddr = (voice.nax << 1u) & (RamSize - 16u);
        const uint8_t *blk = m_ram.data() + byteAddr;

        const uint8_t shiftRaw = blk[0] & 0x0Fu;
        const uint32_t shift = (shiftRaw > 12u) ? 9u : shiftRaw;
        const uint32_t filter = std::min<uint32_t>((blk[0] >> 4u) & 0x07u, 4u);
        const uint8_t flags = blk[1];
        voice.blockFlags = flags;

        if ((flags & 0x04u) != 0u)
            voice.lsax = voice.nax;

        const int32_t f0 = kAdpcmFilter0[filter];
        const int32_t f1 = kAdpcmFilter1[filter];
        int32_t s1 = voice.prev1;
        int32_t s2 = voice.prev2;

        for (uint32_t i = 0; i < 14u; ++i)
        {
            const uint8_t b = blk[2u + i];
            const int32_t n0 = static_cast<int16_t>(static_cast<uint16_t>(b & 0x0Fu) << 12u) >> shift;
            const int32_t n1 = static_cast<int16_t>(static_cast<uint16_t>(b & 0xF0u) << 8u) >> shift;

            const int32_t p0 = clampS16(n0 + ((s1 * f0 + s2 * f1 + 32) >> 6));
            s2 = s1;
            s1 = p0;
            voice.pcmBlock[i * 2u] = static_cast<int16_t>(p0);

            const int32_t p1 = clampS16(n1 + ((s1 * f0 + s2 * f1 + 32) >> 6));
            s2 = s1;
            s1 = p1;
            voice.pcmBlock[i * 2u + 1u] = static_cast<int16_t>(p1);
        }

        voice.prev1 = s1;
        voice.prev2 = s2;
        voice.nax = (voice.nax + 8u) & HalfwordMask; // 16 bytes = 8 halfwords
        voice.sampleIdx = 0;
    }

    void IopSpu2::stepEnvelope(Voice &voice) noexcept
    {
        const uint32_t adsr1 = voice.adsr1;
        const uint32_t adsr2 = voice.adsr2;
        switch (voice.envPhase)
        {
        case EnvPhase::Attack:
        {
            const uint32_t arShift = (adsr1 >> 10u) & 0x1Fu;
            const uint32_t arStep = (adsr1 >> 8u) & 0x03u;
            const bool expAttack = (adsr1 & 0x8000u) != 0u;
            float rate = adsrRatePerSample(arShift, arStep, false);
            if (expAttack && voice.envLevel > 0.75f)
                rate *= 0.25f;
            voice.envLevel += rate;
            if (voice.envLevel >= 1.0f)
            {
                voice.envLevel = 1.0f;
                voice.envPhase = EnvPhase::Decay;
            }
            break;
        }
        case EnvPhase::Decay:
        {
            const uint32_t drShift = (adsr1 >> 4u) & 0x0Fu;
            const float sustainLevel = static_cast<float>((adsr1 & 0x0Fu) + 1u) / 16.0f;
            const float baseRate = adsrRatePerSample(drShift, 0u, true);
            const float rate = std::max(baseRate * voice.envLevel, adsrMinExpDecPerSample(drShift));
            voice.envLevel -= rate;
            if (voice.envLevel <= sustainLevel)
            {
                voice.envLevel = sustainLevel;
                voice.envPhase = EnvPhase::Sustain;
            }
            break;
        }
        case EnvPhase::Sustain:
        {
            const bool susExp = (adsr2 & 0x8000u) != 0u;
            const bool susDec = (adsr2 & 0x4000u) != 0u;
            const uint32_t srShift = (adsr2 >> 8u) & 0x1Fu;
            const uint32_t srStep = (adsr2 >> 6u) & 0x03u;
            if (srShift == 0x1Fu)
                break; // Infinite sustain
            float rate = adsrRatePerSample(srShift, srStep, susDec);
            if (susDec)
            {
                if (susExp)
                    rate = std::max(rate * voice.envLevel, adsrMinExpDecPerSample(srShift));
                voice.envLevel = std::max(0.0f, voice.envLevel - rate);
            }
            else
            {
                if (susExp && voice.envLevel > 0.75f)
                    rate *= 0.25f;
                voice.envLevel = std::min(1.0f, voice.envLevel + rate);
            }
            break;
        }
        case EnvPhase::Release:
        {
            const bool relExp = (adsr2 & 0x0020u) != 0u;
            const uint32_t rrShift = adsr2 & 0x1Fu;
            float rate = adsrRatePerSample(rrShift, 0u, true);
            if (relExp)
                rate = std::max(rate * voice.envLevel, adsrMinExpDecPerSample(rrShift));
            voice.envLevel -= rate;
            if (voice.envLevel <= (0.5f / 32767.0f))
            {
                voice.envLevel = 0.0f;
                voice.envPhase = EnvPhase::Off;
                voice.active = false;
            }
            break;
        }
        case EnvPhase::Off:
        default:
            voice.envLevel = 0.0f;
            voice.active = false;
            break;
        }
    }

    void IopSpu2::stepNoise(Core &core) noexcept
    {
        // PS1/PS2 SPU2 hardware noise clock from ATTR bits 13..8:
        //   noiseShift = noiseClock >> 2 (0..15 -> period = 0x20000 >> noiseShift = 131072..4)
        //   noiseStep  = (noiseClock & 3) + 4 (4..7)
        const uint32_t noiseClock = (core.attr >> 8u) & 0x3Fu;
        const uint32_t noiseShift = noiseClock >> 2u;
        const uint32_t noiseStep = (noiseClock & 0x03u) + 4u;
        const uint32_t noisePeriod = 0x20000u >> noiseShift;

        core.noiseTimer += noiseStep;
        if (core.noiseTimer >= noisePeriod)
        {
            core.noiseTimer -= noisePeriod;
            if (core.noiseTimer >= noisePeriod)
                core.noiseTimer %= noisePeriod;

            const uint16_t cur = static_cast<uint16_t>(core.noiseLevel);
            const uint16_t bit = static_cast<uint16_t>(((cur >> 15u) ^ (cur >> 12u) ^ (cur >> 11u) ^ (cur >> 10u) ^ 1u) & 1u);
            core.noiseLevel = static_cast<int16_t>(static_cast<uint16_t>((cur << 1u) | bit));
        }
    }

    void IopSpu2::pushAutoDmaBlock(Core &core, const uint8_t *src, uint32_t sizeBytes)
    {
        // PS2 SPU2 AutoDMA feeds 0x400-byte (1024-byte) chunks: 0x200 bytes Left (256 s16), 0x200 bytes Right (256 s16).
        uint32_t offset = 0u;
        while (offset + 0x400u <= sizeBytes)
        {
            const uint8_t *leftBytes = src + offset;
            const uint8_t *rightBytes = src + offset + 0x200u;
            for (uint32_t i = 0; i < 256u; ++i)
            {
                int16_t l = 0, r = 0;
                std::memcpy(&l, leftBytes + i * 2u, 2u);
                std::memcpy(&r, rightBytes + i * 2u, 2u);
                if (core.autoDmaCount >= Core::kAutoDmaFrames)
                {
                    core.autoDmaRead = (core.autoDmaRead + 1u) % Core::kAutoDmaFrames;
                    --core.autoDmaCount;
                }
                core.autoDmaRing[core.autoDmaWrite * 2u] = l;
                core.autoDmaRing[core.autoDmaWrite * 2u + 1u] = r;
                core.autoDmaWrite = (core.autoDmaWrite + 1u) % Core::kAutoDmaFrames;
                ++core.autoDmaCount;
            }
            offset += 0x400u;
        }
        if (core.autoDmaCount > 0u)
            m_anyActiveHint.store(true, std::memory_order_release);
        m_autoDmaBytes += sizeBytes;
    }

    bool IopSpu2::dmaTransfer(uint32_t coreIndex, uint8_t *iopRam, uint32_t iopRamSize,
                              uint32_t iopAddr, uint32_t sizeBytes, bool directionToSpu2)
    {
        if (!iopRam || sizeBytes == 0u || coreIndex >= 2u)
            return false;

        std::lock_guard<std::mutex> lock(m_mutex);
        Core &core = m_cores[coreIndex];
        core.statx |= 0x0080u; // DMA completed/ready

        const uint32_t iopPhys = iopAddr & 0x001FFFFFu;
        if (iopPhys >= iopRamSize)
            return false;
        const uint32_t clampedSize = std::min<uint32_t>(sizeBytes, iopRamSize - iopPhys);

        const bool isAutoDma = directionToSpu2 && ((core.admas & (1u << coreIndex)) != 0u);
        if (isAutoDma)
        {
            pushAutoDmaBlock(core, iopRam + iopPhys, clampedSize);
            return true;
        }

        uint32_t spuByte = (core.tsa << 1u) & RamMask;
        uint32_t remaining = clampedSize;
        uint32_t srcOff = iopPhys;
        while (remaining > 0u)
        {
            const uint32_t chunk = std::min<uint32_t>(remaining, RamSize - spuByte);
            if (directionToSpu2)
                std::memcpy(m_ram.data() + spuByte, iopRam + srcOff, chunk);
            else
                std::memcpy(iopRam + srcOff, m_ram.data() + spuByte, chunk);
            spuByte = (spuByte + chunk) & RamMask;
            srcOff += chunk;
            remaining -= chunk;
        }

        core.tsa = (core.tsa + (clampedSize >> 1u)) & HalfwordMask;
        if (directionToSpu2)
            m_dmaWriteBytes += clampedSize;
        return false;
    }

    void IopSpu2::pushRingFrame(int16_t outL, int16_t outR) noexcept
    {
        if (m_outCount >= OutRingFrames)
        {
            m_outRead = (m_outRead + 1u) % OutRingFrames;
            --m_outCount;
        }
        m_outRing[m_outWrite * 2u] = outL;
        m_outRing[m_outWrite * 2u + 1u] = outR;
        m_outWrite = (m_outWrite + 1u) % OutRingFrames;
        ++m_outCount;
    }

    void IopSpu2::processReverbSample(Core &core, int16_t wetInL, int16_t wetInR, int16_t &outL, int16_t &outR) noexcept
    {
        ReverbState &rev = core.rev;

        // Record latest 48 kHz wet input sample into 64-entry power-of-2 FIR ring buffer.
        rev.inHistPos = static_cast<uint8_t>((rev.inHistPos + 1u) & 63u);
        rev.inHistL[rev.inHistPos] = wetInL;
        rev.inHistR[rev.inHistPos] = wetInR;

        if (rev.revPhase == 0u)
        {
            // 39-tap symmetric half-band FIR downsample (48 kHz -> 24 kHz)
            const uint32_t pos = static_cast<uint32_t>(rev.inHistPos);
            int32_t sumL = static_cast<int32_t>(rev.inHistL[(pos + 64u - 19u) & 63u]) * kFirCenter;
            int32_t sumR = static_cast<int32_t>(rev.inHistR[(pos + 64u - 19u) & 63u]) * kFirCenter;
            for (uint32_t i = 0; i < 10u; ++i)
            {
                const uint32_t idxA = (pos + 64u - (i * 2u)) & 63u;
                const uint32_t idxB = (pos + 64u - (38u - i * 2u)) & 63u;
                const int32_t coef = kFirOuter[i];
                sumL += coef * (static_cast<int32_t>(rev.inHistL[idxA]) + static_cast<int32_t>(rev.inHistL[idxB]));
                sumR += coef * (static_cast<int32_t>(rev.inHistR[idxA]) + static_cast<int32_t>(rev.inHistR[idxB]));
            }
            const int16_t downL = clampS16(sumL >> 15);
            const int16_t downR = clampS16(sumR >> 15);

            int16_t rev24L = 0;
            int16_t rev24R = 0;

            const uint32_t esa = rev.esa & HalfwordMask;
            const uint32_t eea = ((static_cast<uint32_t>(rev.eeaReg & 0xFu) << 16u) | 0xFFFFu);
            if (rev.esaConfigured && esa <= eea)
            {
                const uint32_t bufLen = eea - esa + 1u;
                if (rev.reverbX >= bufLen)
                    rev.reverbX %= bufLen;

                const bool writeEnabled = (core.attr & 0x0080u) != 0u;
                const int64_t len64 = static_cast<int64_t>(bufLen);
                const int64_t cursor64 = static_cast<int64_t>(rev.reverbX);

                auto revbAddr = [&](int64_t off) noexcept -> uint32_t
                {
                    int64_t rel = cursor64 + off;
                    if (rel >= 0 && rel < len64)
                        return esa + static_cast<uint32_t>(rel);
                    if (rel >= len64 && rel < len64 * 2)
                        return esa + static_cast<uint32_t>(rel - len64);
                    if (rel < 0 && rel >= -len64)
                        return esa + static_cast<uint32_t>(rel + len64);
                    rel %= len64;
                    if (rel < 0)
                        rel += len64;
                    return esa + static_cast<uint32_t>(rel);
                };

                auto revbRead = [&](int64_t off) noexcept -> int16_t
                {
                    const uint32_t hwAddr = revbAddr(off);
                    const uint32_t byteAddr = (hwAddr & HalfwordMask) << 1u;
                    const uint16_t raw = static_cast<uint16_t>(m_ram[byteAddr]) |
                                         static_cast<uint16_t>(static_cast<uint16_t>(m_ram[byteAddr + 1u]) << 8u);
                    return static_cast<int16_t>(raw);
                };

                auto revbWrite = [&](int64_t off, int16_t val) noexcept
                {
                    if (!writeEnabled)
                        return;
                    const uint32_t hwAddr = revbAddr(off);
                    const uint32_t byteAddr = (hwAddr & HalfwordMask) << 1u;
                    const uint16_t raw = static_cast<uint16_t>(val);
                    m_ram[byteAddr] = static_cast<uint8_t>(raw & 0xFFu);
                    m_ram[byteAddr + 1u] = static_cast<uint8_t>(raw >> 8u);
                };

                // 1. Input scaling (Q15 signed, using int64_t to prevent -32768 * -32768 overflow)
                const int64_t inL = (static_cast<int64_t>(downL) * static_cast<int64_t>(rev.inCoefL)) >> 15;
                const int64_t inR = (static_cast<int64_t>(downR) * static_cast<int64_t>(rev.inCoefR)) >> 15;

                // 2. Same-side and cross-side IIR reflections
                const int64_t iirAlpha = static_cast<int64_t>(rev.iirAlpha);
                const int64_t oneMinusAlpha = 32768LL - iirAlpha;
                const int64_t iirCoef = static_cast<int64_t>(rev.iirCoef);

                const int64_t iirInA0 = clampS16(((static_cast<int64_t>(revbRead(rev.iirSrcA0)) * iirCoef) >> 15) + inL);
                const int64_t iirInA1 = clampS16(((static_cast<int64_t>(revbRead(rev.iirSrcA1)) * iirCoef) >> 15) + inR);
                const int64_t iirInB0 = clampS16(((static_cast<int64_t>(revbRead(rev.iirSrcB0)) * iirCoef) >> 15) + inL);
                const int64_t iirInB1 = clampS16(((static_cast<int64_t>(revbRead(rev.iirSrcB1)) * iirCoef) >> 15) + inR);

                const int64_t iirPrevA0 = static_cast<int64_t>(revbRead(static_cast<int64_t>(rev.iirDestA0) - 1LL));
                const int64_t iirPrevA1 = static_cast<int64_t>(revbRead(static_cast<int64_t>(rev.iirDestA1) - 1LL));
                const int64_t iirPrevB0 = static_cast<int64_t>(revbRead(static_cast<int64_t>(rev.iirDestB0) - 1LL));
                const int64_t iirPrevB1 = static_cast<int64_t>(revbRead(static_cast<int64_t>(rev.iirDestB1) - 1LL));

                const int16_t iirA0 = clampS16(((iirInA0 * iirAlpha) >> 15) + ((iirPrevA0 * oneMinusAlpha) >> 15));
                const int16_t iirA1 = clampS16(((iirInA1 * iirAlpha) >> 15) + ((iirPrevA1 * oneMinusAlpha) >> 15));
                const int16_t iirB0 = clampS16(((iirInB0 * iirAlpha) >> 15) + ((iirPrevB0 * oneMinusAlpha) >> 15));
                const int16_t iirB1 = clampS16(((iirInB1 * iirAlpha) >> 15) + ((iirPrevB1 * oneMinusAlpha) >> 15));

                revbWrite(rev.iirDestA0, iirA0);
                revbWrite(rev.iirDestA1, iirA1);
                revbWrite(rev.iirDestB0, iirB0);
                revbWrite(rev.iirDestB1, iirB1);

                // 3. Early echo 4-tap comb accumulator (16-bit saturating ALU)
                const int64_t acc0 = clampS16(
                    ((static_cast<int64_t>(revbRead(rev.accSrcA0)) * static_cast<int64_t>(rev.accCoefA)) >> 15) +
                    ((static_cast<int64_t>(revbRead(rev.accSrcB0)) * static_cast<int64_t>(rev.accCoefB)) >> 15) +
                    ((static_cast<int64_t>(revbRead(rev.accSrcC0)) * static_cast<int64_t>(rev.accCoefC)) >> 15) +
                    ((static_cast<int64_t>(revbRead(rev.accSrcD0)) * static_cast<int64_t>(rev.accCoefD)) >> 15));
                const int64_t acc1 = clampS16(
                    ((static_cast<int64_t>(revbRead(rev.accSrcA1)) * static_cast<int64_t>(rev.accCoefA)) >> 15) +
                    ((static_cast<int64_t>(revbRead(rev.accSrcB1)) * static_cast<int64_t>(rev.accCoefB)) >> 15) +
                    ((static_cast<int64_t>(revbRead(rev.accSrcC1)) * static_cast<int64_t>(rev.accCoefC)) >> 15) +
                    ((static_cast<int64_t>(revbRead(rev.accSrcD1)) * static_cast<int64_t>(rev.accCoefD)) >> 15));

                // 4. Late reverb All-Pass Filters 1 & 2 (Left then Right so zero-offset ECHO/DELAY modes never swap L/R)
                const int64_t fbAlpha = static_cast<int64_t>(rev.fbAlpha);
                const int64_t fbX = static_cast<int64_t>(rev.fbX);

                const int64_t fbA0 = static_cast<int64_t>(revbRead(static_cast<int64_t>(rev.mixDestA0) - static_cast<int64_t>(rev.fbSrcA)));
                const int16_t mda0 = clampS16(acc0 - ((fbA0 * fbAlpha) >> 15));
                revbWrite(rev.mixDestA0, mda0);
                const int64_t apf1Out0 = clampS16(((static_cast<int64_t>(mda0) * fbAlpha) >> 15) + fbA0);

                const int64_t fbB0 = static_cast<int64_t>(revbRead(static_cast<int64_t>(rev.mixDestB0) - static_cast<int64_t>(rev.fbSrcB)));
                const int16_t mdb0 = clampS16(apf1Out0 - ((fbB0 * fbX) >> 15));
                revbWrite(rev.mixDestB0, mdb0);
                rev24L = clampS16(((static_cast<int64_t>(mdb0) * fbX) >> 15) + fbB0);

                const int64_t fbA1 = static_cast<int64_t>(revbRead(static_cast<int64_t>(rev.mixDestA1) - static_cast<int64_t>(rev.fbSrcA)));
                const int16_t mda1 = clampS16(acc1 - ((fbA1 * fbAlpha) >> 15));
                revbWrite(rev.mixDestA1, mda1);
                const int64_t apf1Out1 = clampS16(((static_cast<int64_t>(mda1) * fbAlpha) >> 15) + fbA1);

                const int64_t fbB1 = static_cast<int64_t>(revbRead(static_cast<int64_t>(rev.mixDestB1) - static_cast<int64_t>(rev.fbSrcB)));
                const int16_t mdb1 = clampS16(apf1Out1 - ((fbB1 * fbX) >> 15));
                revbWrite(rev.mixDestB1, mdb1);
                rev24R = clampS16(((static_cast<int64_t>(mdb1) * fbX) >> 15) + fbB1);

                // Advance circular buffer cursor at 24 kHz
                ++rev.reverbX;
                if (rev.reverbX >= bufLen)
                    rev.reverbX = 0u;
            }

            // Record latest 24 kHz output sample into 32-entry upsampler ring buffer
            rev.outHistPos = static_cast<uint8_t>((rev.outHistPos + 1u) & 31u);
            rev.outHistL[rev.outHistPos] = rev24L;
            rev.outHistR[rev.outHistPos] = rev24R;

            // Even upsample phase: emit center tap outHist(9) where outHist(0)=oldest(N-19), outHist(19)=newest(N)
            const uint32_t centerIdx = (static_cast<uint32_t>(rev.outHistPos) + 32u - 10u) & 31u;
            outL = rev.outHistL[centerIdx];
            outR = rev.outHistR[centerIdx];
            rev.revPhase = 1u;
        }
        else
        {
            // Odd upsample phase: symmetric 20-tap outer FIR interpolation
            const uint32_t base = static_cast<uint32_t>(rev.outHistPos) + 32u - 19u;
            int32_t sumL = 0;
            int32_t sumR = 0;
            for (uint32_t i = 0; i < 10u; ++i)
            {
                const uint32_t idxA = (base + i) & 31u;
                const uint32_t idxB = (base + (19u - i)) & 31u;
                const int32_t coef = kFirOuter[i];
                sumL += coef * (static_cast<int32_t>(rev.outHistL[idxA]) + static_cast<int32_t>(rev.outHistL[idxB]));
                sumR += coef * (static_cast<int32_t>(rev.outHistR[idxA]) + static_cast<int32_t>(rev.outHistR[idxB]));
            }
            outL = clampS16(sumL >> 14);
            outR = clampS16(sumR >> 14);
            rev.revPhase = 0u;
        }
    }

    bool IopSpu2::renderFramesUnlocked(int16_t *stereoOut, size_t frameCount)
    {
        const bool emitDirect = (stereoOut != nullptr);
        const bool emitRing = (!emitDirect && m_hasAudioConsumer.load(std::memory_order_acquire));
        const bool needMix = emitDirect || emitRing || m_wavDumpEnabled;

        uint32_t activeMask[2] = {0u, 0u};
        for (uint32_t c = 0; c < 2u; ++c)
            for (uint32_t v = 0; v < 24u; ++v)
                if (m_cores[c].voices[v].active)
                    activeMask[c] |= (1u << v);

        const bool anyWork = (activeMask[0] != 0u || activeMask[1] != 0u ||
                              m_cores[0].autoDmaCount != 0u || m_cores[1].autoDmaCount != 0u ||
                              m_cores[0].rev.reverbTailFrames != 0u || m_cores[1].rev.reverbTailFrames != 0u);
        if (!anyWork)
        {
            for (Core &c : m_cores)
            {
                if ((c.mvolL.raw & 0x8000u) != 0u)
                    for (size_t f = 0; f < frameCount; ++f)
                        c.mvolL.step();
                if ((c.mvolR.raw & 0x8000u) != 0u)
                    for (size_t f = 0; f < frameCount; ++f)
                        c.mvolR.step();
            }
            m_anyActiveHint.store(false, std::memory_order_release);
            if (emitDirect)
                std::memset(stereoOut, 0, frameCount * 2u * sizeof(int16_t));
            return false;
        }

        int32_t peakL = m_peakL;
        int32_t peakR = m_peakR;
        uint8_t revActiveMask = m_reverbActiveMask;
        int32_t revWetPeakL = m_reverbWetPeakL;
        int32_t revWetPeakR = m_reverbWetPeakR;

        const bool dumpWav = needMix && m_wavDumpEnabled;
        if (dumpWav && !m_wavDumpMix.file && !m_wavDumpWet.file)
            openWavDumpUnlocked();
        const bool dumpActive = dumpWav && (m_wavDumpMix.file != nullptr || m_wavDumpWet.file != nullptr);
        constexpr size_t kDumpChunkFrames = 256u;
        int16_t dumpMixBuf[kDumpChunkFrames * 2u];
        int16_t dumpWetBuf[kDumpChunkFrames * 2u];
        size_t dumpCount = 0u;
        auto flushDump = [&]() noexcept
        {
            if (dumpCount == 0u)
                return;
            constexpr uint32_t kHeaderSyncIntervalBytes = SampleRate * 2u; // ~0.5 s stereo 16-bit PCM
            const uint32_t bytes = static_cast<uint32_t>(dumpCount * 2u * sizeof(int16_t));
            if (m_wavDumpMix.file && m_wavDumpMix.dataBytes <= 0xFFFFFF00u - bytes)
            {
                (void)std::fwrite(dumpMixBuf, 1u, bytes, m_wavDumpMix.file);
                m_wavDumpMix.dataBytes += bytes;
                if (m_wavDumpMix.lastHeaderBytes == 0u ||
                    (m_wavDumpMix.dataBytes - m_wavDumpMix.lastHeaderBytes) >= kHeaderSyncIntervalBytes)
                {
                    syncWavHeader(m_wavDumpMix);
                }
            }
            if (m_wavDumpWet.file && m_wavDumpWet.dataBytes <= 0xFFFFFF00u - bytes)
            {
                (void)std::fwrite(dumpWetBuf, 1u, bytes, m_wavDumpWet.file);
                m_wavDumpWet.dataBytes += bytes;
                if (m_wavDumpWet.lastHeaderBytes == 0u ||
                    (m_wavDumpWet.dataBytes - m_wavDumpWet.lastHeaderBytes) >= kHeaderSyncIntervalBytes)
                {
                    syncWavHeader(m_wavDumpWet);
                }
            }
            dumpCount = 0u;
        };

        for (size_t f = 0; f < frameCount; ++f)
        {
            if (activeMask[0] == 0u && activeMask[1] == 0u &&
                m_cores[0].autoDmaCount == 0u && m_cores[1].autoDmaCount == 0u &&
                m_cores[0].rev.reverbTailFrames == 0u && m_cores[1].rev.reverbTailFrames == 0u)
            {
                if (emitDirect)
                    std::memset(stereoOut + f * 2u, 0, (frameCount - f) * 2u * sizeof(int16_t));
                break;
            }

            float mixL = 0.0f;
            float mixR = 0.0f;
            float frameWetL = 0.0f;
            float frameWetR = 0.0f;
            float core0OutL = 0.0f;
            float core0OutR = 0.0f;

            for (uint32_t c = 0; c < 2u; ++c)
            {
                Core &core = m_cores[c];
                float coreL = 0.0f;
                float coreR = 0.0f;
                float wetL = 0.0f;
                float wetR = 0.0f;

                const uint32_t voiceDryMaskL = ((core.mmix & 0x0800u) != 0u) ? core.vmixL : 0u;
                const uint32_t voiceDryMaskR = ((core.mmix & 0x0400u) != 0u) ? core.vmixR : 0u;
                const uint32_t voiceWetMaskL = ((core.mmix & 0x0200u) != 0u) ? core.vmixEL : 0u;
                const uint32_t voiceWetMaskR = ((core.mmix & 0x0100u) != 0u) ? core.vmixER : 0u;
                const GaussTable &gauss = spu2GaussTable();
                if (core.non != 0u)
                    stepNoise(core);

                uint32_t mask = activeMask[c];
                int16_t prevVoiceOut = 0;
                uint32_t prevVoiceIdx = 0xFFFFFFFFu;

                while (mask != 0u)
                {
                    const unsigned long v = static_cast<unsigned long>(
#if defined(_MSC_VER)
                        [&]() { unsigned long idx = 0; _BitScanForward(&idx, mask); return idx; }()
#else
                        __builtin_ctz(mask)
#endif
                    );
                    mask &= (mask - 1u);
                    const uint32_t vIdx = static_cast<uint32_t>(v);
                    const uint32_t bit = 1u << vIdx;
                    Voice &voice = core.voices[vIdx];
                    if (!voice.active)
                    {
                        activeMask[c] &= ~bit;
                        continue;
                    }

                    // Bitscan visits active voices in ascending order 0..23.
                    // Capture voice (v - 1)'s post-envelope, pre-volume output before advancing voice v
                    // (0 if v == 0 or voice v - 1 was inactive).
                    const int16_t modSourceOut = (vIdx >= 1u && prevVoiceIdx == (vIdx - 1u)) ? prevVoiceOut : int16_t{0};

                    if (voice.sampleIdx >= 28u)
                        decodeAdpcmBlock(voice);

                    const bool nextUsesPmon = (vIdx + 1u < 24u) &&
                                              ((core.pmon & (1u << (vIdx + 1u))) != 0u) &&
                                              ((activeMask[c] & (1u << (vIdx + 1u))) != 0u);
                    const bool needVoiceSample = needMix || nextUsesPmon;

                    float sample = 0.0f;
                    if (needVoiceSample)
                    {
                        float rawSample = 0.0f;
                        if ((core.non & bit) != 0u)
                        {
                            rawSample = static_cast<float>(core.noiseLevel);
                        }
                        else
                        {
                            const auto getHistSample = [&](int32_t idx) noexcept -> float
                            {
                                if (idx >= 0)
                                    return static_cast<float>(voice.pcmBlock[static_cast<size_t>(idx)]);
                                return static_cast<float>(voice.prevSamples[static_cast<size_t>(idx + 3)]);
                            };
                            const int32_t curIdx = static_cast<int32_t>(voice.sampleIdx);
                            const float s0 = getHistSample(curIdx - 3);
                            const float s1 = getHistSample(curIdx - 2);
                            const float s2 = getHistSample(curIdx - 1);
                            const float s3 = getHistSample(curIdx);
                            const auto &gw = gauss.weights[(voice.phaseFrac >> 4u) & 0xFFu];
                            rawSample = gw[0] * s0 + gw[1] * s1 + gw[2] * s2 + gw[3] * s3;
                        }
                        sample = rawSample * voice.envLevel;

                        if (needMix)
                        {
                            const float vL = sample * voice.volL.cur;
                            const float vR = sample * voice.volR.cur;
                            if ((voiceDryMaskL & bit) != 0u)
                                coreL += vL;
                            if ((voiceDryMaskR & bit) != 0u)
                                coreR += vR;
                            if ((voiceWetMaskL & bit) != 0u)
                                wetL += vL;
                            if ((voiceWetMaskR & bit) != 0u)
                                wetR += vR;
                        }
                    }

                    prevVoiceOut = floatToS16(sample);
                    prevVoiceIdx = vIdx;

                    voice.volL.step();
                    voice.volR.step();
                    stepEnvelope(voice);

                    uint32_t step = std::min<uint32_t>(voice.pitch, 0x3FFFu);
                    if (vIdx >= 1u && (core.pmon & bit) != 0u)
                    {
                        const int32_t factor = static_cast<int32_t>(modSourceOut) + 0x8000;
                        const uint32_t effPitch = static_cast<uint32_t>((static_cast<int64_t>(voice.pitch) * factor) >> 15);
                        step = std::min<uint32_t>(effPitch, 0x3FFFu);
                    }
                    voice.phaseFrac += step;
                    const uint32_t advance = voice.phaseFrac >> 12u;
                    voice.phaseFrac &= 0xFFFu;
                    voice.sampleIdx += advance;

                    if (voice.sampleIdx >= 28u)
                    {
                        const uint8_t flags = voice.blockFlags;
                        if ((flags & 0x01u) != 0u)
                        {
                            core.endx |= bit;
                            if ((flags & 0x02u) != 0u)
                            {
                                voice.nax = voice.lsax & HalfwordMask;
                                voice.sampleIdx = 28u;
                            }
                            else
                            {
                                voice.active = false;
                                voice.envPhase = EnvPhase::Off;
                                voice.envLevel = 0.0f;
                            }
                        }
                        else
                        {
                            while (voice.sampleIdx >= 28u)
                            {
                                voice.sampleIdx -= 28u;
                                decodeAdpcmBlock(voice);
                                if ((voice.blockFlags & 0x01u) != 0u)
                                {
                                    core.endx |= bit;
                                    if ((voice.blockFlags & 0x02u) != 0u)
                                    {
                                        voice.nax = voice.lsax & HalfwordMask;
                                    }
                                    else
                                    {
                                        voice.active = false;
                                        voice.envPhase = EnvPhase::Off;
                                        voice.envLevel = 0.0f;
                                        break;
                                    }
                                }
                            }
                        }
                    }

                    if (!voice.active)
                        activeMask[c] &= ~bit;
                }

                // Mix AutoDMA stereo PCM stream (BGM/voices) if queued on this core.
                // SPU2 MMIX bits 7..4 control Sound Data Input (AutoDMA/MEMIN):
                //   0x0080 = Dry L (MINL), 0x0040 = Dry R (MINR),
                //   0x0020 = Wet L (MINEL), 0x0010 = Wet R (MINER).
                if (core.autoDmaCount > 0u)
                {
                    if (needMix)
                    {
                        const float adL = static_cast<float>(core.autoDmaRing[core.autoDmaRead * 2u]) * decodeSignedVolume16(core.bvolL);
                        const float adR = static_cast<float>(core.autoDmaRing[core.autoDmaRead * 2u + 1u]) * decodeSignedVolume16(core.bvolR);
                        if ((core.mmix & 0x0080u) != 0u)
                            coreL += adL;
                        if ((core.mmix & 0x0040u) != 0u)
                            coreR += adR;
                        if ((core.mmix & 0x0020u) != 0u)
                            wetL += adL;
                        if ((core.mmix & 0x0010u) != 0u)
                            wetR += adR;
                    }
                    core.autoDmaRead = (core.autoDmaRead + 1u) % Core::kAutoDmaFrames;
                    --core.autoDmaCount;
                }

                // Hardware 24 kHz Reverb DSP (39-tap half-band FIR + IIR/Comb/APF)
                const uint32_t esa = core.rev.esa & HalfwordMask;
                const uint32_t eea = ((static_cast<uint32_t>(core.rev.eeaReg & 0xFu) << 16u) | 0xFFFFu);
                const bool revValid = (core.rev.esaConfigured && esa <= eea);
                const bool revEvolActive = (core.evolL != 0u || core.evolR != 0u);
                if (needMix)
                {
                    // Core 0 -> Core 1 external reverb send (SINEL/SINER = MMIX bits 1..0, scaled by Core 1 AVOL).
                    // Core 0 dry/wet is already summed directly into mixL/mixR, so we only route into Core 1's reverb bus.
                    if (c == 1u)
                    {
                        if ((core.mmix & 0x0002u) != 0u && core.avolL != 0u)
                            wetL += core0OutL * decodeSignedVolume16(core.avolL);
                        if ((core.mmix & 0x0001u) != 0u && core.avolR != 0u)
                            wetR += core0OutR * decodeSignedVolume16(core.avolR);
                    }

                    const int16_t wetInL = floatToS16(wetL);
                    const int16_t wetInR = floatToS16(wetR);
                    const bool hasWetIn = (wetInL != 0 || wetInR != 0);
                    int16_t revOut48L = 0;
                    int16_t revOut48R = 0;
                    float revWetL = 0.0f;
                    float revWetR = 0.0f;

                    const bool runReverb = revValid &&
                        (hasWetIn || core.rev.reverbTailFrames > 0u ||
                         ((activeMask[c] != 0u || core.autoDmaCount != 0u) && (revEvolActive || (core.attr & 0x0080u) != 0u)));
                    if (runReverb)
                    {
                        processReverbSample(core, wetInL, wetInR, revOut48L, revOut48R);
                        revWetL = static_cast<float>(revOut48L) * decodeSignedVolume16(core.evolL);
                        revWetR = static_cast<float>(revOut48R) * decodeSignedVolume16(core.evolR);
                        revActiveMask |= static_cast<uint8_t>(1u << c);
                    }
                    if ((core.attr & 0x0080u) != 0u)
                        revActiveMask |= static_cast<uint8_t>(4u << c);

                    const int32_t absRevL = revOut48L < 0 ? -static_cast<int32_t>(revOut48L) : static_cast<int32_t>(revOut48L);
                    const int32_t absRevR = revOut48R < 0 ? -static_cast<int32_t>(revOut48R) : static_cast<int32_t>(revOut48R);
                    if (revValid && revEvolActive && (hasWetIn || absRevL > 8 || absRevR > 8))
                        core.rev.reverbTailFrames = 48000u * 3u;
                    else if (core.rev.reverbTailFrames > 0u)
                        --core.rev.reverbTailFrames;

                    // Hardware parallel mixing: MVOL scales the DRY bus; EVOL scales the WET reverb bus independently.
                    const float dryL = coreL * core.mvolL.cur;
                    const float dryR = coreR * core.mvolR.cur;
                    const float coreOutL = dryL + revWetL;
                    const float coreOutR = dryR + revWetR;
                    if (c == 0u)
                    {
                        core0OutL = coreOutL;
                        core0OutR = coreOutR;
                    }
                    mixL += coreOutL;
                    mixR += coreOutR;
                    frameWetL += revWetL;
                    frameWetR += revWetR;
                }
                else if (core.rev.reverbTailFrames > 0u)
                {
                    --core.rev.reverbTailFrames;
                }
                core.mvolL.step();
                core.mvolR.step();
            }

            if (needMix)
            {
                // C1-continuous soft-knee limiter (linear up to 0.85, smooth tanh knee to 1.0)
                // avoids any hard clipping or step discontinuity during intense battle SFX+BGM bursts.
                auto softLimit = [](float x) noexcept -> int16_t
                {
                    constexpr float kKnee = 0.85f;
                    constexpr float kHead = 1.0f - kKnee;
                    const float scaled = x * (0.5f / 32768.0f);
                    const float mag = std::fabs(scaled);
                    float limited = scaled;
                    if (mag > kKnee)
                    {
                        const float shaped = kKnee + kHead * std::tanh((mag - kKnee) / kHead);
                        limited = (scaled < 0.0f) ? -shaped : shaped;
                    }
                    return clampS16(static_cast<int32_t>(std::lround(limited * 32767.0f)));
                };
                const int16_t outL = softLimit(mixL);
                const int16_t outR = softLimit(mixR);
                if (emitDirect)
                {
                    stereoOut[f * 2u] = outL;
                    stereoOut[f * 2u + 1u] = outR;
                }
                else if (emitRing)
                {
                    pushRingFrame(outL, outR);
                }

                const int32_t absL = outL < 0 ? -static_cast<int32_t>(outL) : static_cast<int32_t>(outL);
                const int32_t absR = outR < 0 ? -static_cast<int32_t>(outR) : static_cast<int32_t>(outR);
                if (absL > peakL) peakL = absL;
                if (absR > peakR) peakR = absR;

                const int16_t wetOutL = floatToS16(frameWetL);
                const int16_t wetOutR = floatToS16(frameWetR);
                const int32_t absWetL = wetOutL < 0 ? -static_cast<int32_t>(wetOutL) : static_cast<int32_t>(wetOutL);
                const int32_t absWetR = wetOutR < 0 ? -static_cast<int32_t>(wetOutR) : static_cast<int32_t>(wetOutR);
                if (absWetL > revWetPeakL) revWetPeakL = absWetL;
                if (absWetR > revWetPeakR) revWetPeakR = absWetR;

                if (dumpActive)
                {
                    dumpMixBuf[dumpCount * 2u] = outL;
                    dumpMixBuf[dumpCount * 2u + 1u] = outR;
                    dumpWetBuf[dumpCount * 2u] = wetOutL;
                    dumpWetBuf[dumpCount * 2u + 1u] = wetOutR;
                    if (++dumpCount == kDumpChunkFrames)
                        flushDump();
                }
            }
        }

        if (dumpActive)
            flushDump();

        if (needMix)
        {
            m_peakL = peakL;
            m_peakR = peakR;
            m_reverbActiveMask = revActiveMask;
            m_reverbWetPeakL = revWetPeakL;
            m_reverbWetPeakR = revWetPeakR;
        }
        m_anyActiveHint.store(activeMask[0] != 0u || activeMask[1] != 0u ||
                              m_cores[0].autoDmaCount != 0u || m_cores[1].autoDmaCount != 0u ||
                              m_cores[0].rev.reverbTailFrames != 0u || m_cores[1].rev.reverbTailFrames != 0u,
                              std::memory_order_release);
        return true;
    }

    void IopSpu2::advanceCycles(uint64_t iopCycles)
    {
        if (iopCycles == 0u)
            return;
        m_cycleCarry += iopCycles;
        const uint64_t frames = m_cycleCarry / CyclesPerSample;
        if (frames == 0u)
            return;
        m_cycleCarry %= CyclesPerSample;

        if (m_clockDriven && !m_anyActiveHint.load(std::memory_order_acquire))
            return;

        std::lock_guard<std::mutex> lock(m_mutex);
        m_clockDriven = true;
        if (m_anyActiveHint.load(std::memory_order_relaxed))
            (void)renderFramesUnlocked(nullptr, static_cast<size_t>(frames));
    }

    size_t IopSpu2::renderAudio(int16_t *stereoOut, size_t frameCount)
    {
        if (!stereoOut || frameCount == 0u)
            return 0u;

        m_hasAudioConsumer.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_clockDriven)
        {
            (void)renderFramesUnlocked(stereoOut, frameCount);
            return frameCount;
        }

        const size_t take = std::min(frameCount, m_outCount);
        if (take > 0u)
        {
            const size_t first = std::min(take, OutRingFrames - m_outRead);
            std::memcpy(stereoOut, m_outRing.data() + m_outRead * 2u, first * 2u * sizeof(int16_t));
            const size_t remain = take - first;
            if (remain > 0u)
                std::memcpy(stereoOut + first * 2u, m_outRing.data(), remain * 2u * sizeof(int16_t));
            m_outRead = (m_outRead + take) % OutRingFrames;
            m_outCount -= take;
            m_lastOutL = stereoOut[(take - 1u) * 2u];
            m_lastOutR = stereoOut[(take - 1u) * 2u + 1u];
        }
        if (take < frameCount)
        {
            // Gently decay on ring underrun to avoid hard step discontinuities (clicks/pops).
            int32_t l = m_lastOutL;
            int32_t r = m_lastOutR;
            for (size_t i = take; i < frameCount; ++i)
            {
                l = (l * 253) >> 8;
                r = (r * 253) >> 8;
                stereoOut[i * 2u] = static_cast<int16_t>(l);
                stereoOut[i * 2u + 1u] = static_cast<int16_t>(r);
            }
            m_lastOutL = static_cast<int16_t>(l);
            m_lastOutR = static_cast<int16_t>(r);
        }
        return frameCount;
    }

    size_t IopSpu2::bufferedFrames() const noexcept
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_outCount;
    }

    size_t IopSpu2::dropOldestFrames(size_t count, size_t fadeSamples) noexcept
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const size_t drop = std::min(count, m_outCount);
        if (drop == 0u)
            return 0u;

        const size_t oldRead = m_outRead;
        const size_t newRead = (m_outRead + drop) % OutRingFrames;
        const size_t remaining = m_outCount - drop;

        if (fadeSamples > 0u && remaining > 0u)
        {
            const size_t fadeLen = std::min(fadeSamples, remaining);
            const float invDenom = 1.0f / static_cast<float>(fadeLen + 1u);
            for (size_t i = 0u; i < fadeLen; ++i)
            {
                const size_t oldOff = std::min(i, drop - 1u);
                const size_t oldIdx = (oldRead + oldOff) % OutRingFrames;
                const size_t newIdx = (newRead + i) % OutRingFrames;
                const float wNew = static_cast<float>(i + 1u) * invDenom;
                const float wOld = 1.0f - wNew;
                const float blendedL = static_cast<float>(m_outRing[oldIdx * 2u]) * wOld +
                                       static_cast<float>(m_outRing[newIdx * 2u]) * wNew;
                const float blendedR = static_cast<float>(m_outRing[oldIdx * 2u + 1u]) * wOld +
                                       static_cast<float>(m_outRing[newIdx * 2u + 1u]) * wNew;
                m_outRing[newIdx * 2u] = floatToS16(blendedL);
                m_outRing[newIdx * 2u + 1u] = floatToS16(blendedR);
            }
        }

        m_outRead = newRead;
        m_outCount = remaining;
        return drop;
    }

    IopSpu2::Stats IopSpu2::takeStats()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        Stats s{};
        for (const Core &c : m_cores)
            for (const Voice &v : c.voices)
                if (v.active)
                    ++s.activeVoices;
        s.keyOnCount = m_keyOnCount;
        s.dmaWriteBytes = m_dmaWriteBytes;
        s.autoDmaBytes = m_autoDmaBytes;
        s.peakL = m_peakL;
        s.peakR = m_peakR;
        uint8_t revMask = m_reverbActiveMask;
        if ((m_cores[0].attr & 0x0080u) != 0u)
            revMask |= 0x04u;
        if ((m_cores[1].attr & 0x0080u) != 0u)
            revMask |= 0x08u;
        s.reverbActiveMask = revMask;
        s.reverbWetPeakL = m_reverbWetPeakL;
        s.reverbWetPeakR = m_reverbWetPeakR;
        m_peakL = 0;
        m_peakR = 0;
        m_reverbActiveMask = 0u;
        m_reverbWetPeakL = 0;
        m_reverbWetPeakR = 0;
        return s;
    }

    void IopSpu2::saveState(std::vector<uint8_t> &out) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        size_t extraAutoDmaBytes = 0u;
        for (const Core &c : m_cores)
            extraAutoDmaBytes += c.autoDmaCount * 2u * sizeof(int16_t);
        out.reserve(out.size() + RamSize + 16384u + extraAutoDmaBytes);

        appendPod(out, kSpu2StateMagic);
        appendPod(out, kSpu2StateVersion);
        const uint32_t ramSize = static_cast<uint32_t>(m_ram.size());
        appendPod(out, ramSize);
        appendBytes(out, m_ram.data(), m_ram.size());
        appendBytes(out, m_rawRegs.data(), m_rawRegs.size() * sizeof(uint16_t));

        for (const Core &c : m_cores)
        {
            for (const Voice &v : c.voices)
            {
                appendPod(out, v.volL.raw);
                appendPod(out, v.volL.cur);
                appendPod(out, v.volR.raw);
                appendPod(out, v.volR.cur);
                appendPod(out, v.pitch);
                appendPod(out, v.adsr1);
                appendPod(out, v.adsr2);
                appendPod(out, v.ssa);
                appendPod(out, v.lsax);
                appendPod(out, v.nax);
                appendPod(out, static_cast<uint8_t>(v.lsaxCustom ? 1u : 0u));
                appendPod(out, static_cast<uint8_t>(v.active ? 1u : 0u));
                appendPod(out, static_cast<uint8_t>(v.envPhase));
                appendPod(out, v.envLevel);
                appendPod(out, v.phaseFrac);
                appendPod(out, v.sampleIdx);
                appendPod(out, v.prev1);
                appendPod(out, v.prev2);
                appendPod(out, v.blockFlags);
                appendBytes(out, v.prevSamples.data(), v.prevSamples.size() * sizeof(int16_t));
                appendBytes(out, v.pcmBlock.data(), v.pcmBlock.size() * sizeof(int16_t));
            }

            appendPod(out, c.pmon);
            appendPod(out, c.non);
            appendPod(out, c.vmixL);
            appendPod(out, c.vmixEL);
            appendPod(out, c.vmixR);
            appendPod(out, c.vmixER);
            appendPod(out, c.mmix);
            appendPod(out, c.attr);
            appendPod(out, c.statx);
            appendPod(out, c.endx);
            appendPod(out, c.tsa);
            appendPod(out, c.admas);
            appendPod(out, c.mvolL.raw);
            appendPod(out, c.mvolL.cur);
            appendPod(out, c.mvolR.raw);
            appendPod(out, c.mvolR.cur);
            appendPod(out, c.evolL);
            appendPod(out, c.evolR);
            appendPod(out, c.avolL);
            appendPod(out, c.avolR);
            appendPod(out, c.bvolL);
            appendPod(out, c.bvolR);

            appendPod(out, c.rev.esa);
            appendPod(out, c.rev.eeaReg);
            appendPod(out, static_cast<uint8_t>(c.rev.esaConfigured ? 1u : 0u));
            for (uint32_t i = 0; i < 22u; ++i)
                appendPod(out, *reverbOffsetRegPtr(c.rev, i));
            for (uint32_t i = 0; i < 10u; ++i)
                appendPod(out, *reverbCoeffRegPtr(c.rev, i));
            appendBytes(out, c.rev.inHistL.data(), c.rev.inHistL.size() * sizeof(int16_t));
            appendBytes(out, c.rev.inHistR.data(), c.rev.inHistR.size() * sizeof(int16_t));
            appendBytes(out, c.rev.outHistL.data(), c.rev.outHistL.size() * sizeof(int16_t));
            appendBytes(out, c.rev.outHistR.data(), c.rev.outHistR.size() * sizeof(int16_t));
            appendPod(out, c.rev.inHistPos);
            appendPod(out, c.rev.outHistPos);
            appendPod(out, c.rev.revPhase);
            appendPod(out, c.rev.reverbX);
            appendPod(out, c.rev.reverbTailFrames);

            const uint32_t liveFrames = static_cast<uint32_t>(std::min<size_t>(c.autoDmaCount, Core::kAutoDmaFrames));
            appendPod(out, liveFrames);
            if (liveFrames > 0u)
            {
                const size_t first = std::min<size_t>(liveFrames, Core::kAutoDmaFrames - c.autoDmaRead);
                appendBytes(out, c.autoDmaRing.data() + c.autoDmaRead * 2u, first * 2u * sizeof(int16_t));
                const size_t remain = static_cast<size_t>(liveFrames) - first;
                if (remain > 0u)
                    appendBytes(out, c.autoDmaRing.data(), remain * 2u * sizeof(int16_t));
            }
        }

        appendPod(out, m_cycleCarry);
        appendPod(out, static_cast<uint8_t>(m_clockDriven ? 1u : 0u));
        appendPod(out, m_lastOutL);
        appendPod(out, m_lastOutR);
        appendPod(out, m_keyOnCount);
        appendPod(out, m_dmaWriteBytes);
        appendPod(out, m_autoDmaBytes);

        // v3: per-core hardware noise generator state
        for (const Core &c : m_cores)
        {
            appendPod(out, c.noiseLevel);
            appendPod(out, c.noiseTimer);
        }
    }

    bool IopSpu2::loadState(const uint8_t *data, size_t size, size_t &offset)
    {
        if (!data || offset > size)
            return false;

        std::lock_guard<std::mutex> lock(m_mutex);
        size_t cur = offset;

        uint32_t magic = 0u;
        uint32_t version = 0u;
        uint32_t ramSize = 0u;
        if (!readPod(data, size, cur, magic) ||
            !readPod(data, size, cur, version) ||
            !readPod(data, size, cur, ramSize))
        {
            return false;
        }
        if (magic != kSpu2StateMagic || version == 0u || version > kSpu2StateVersion || ramSize != RamSize)
            return false;

        std::vector<uint8_t> tmpRam(RamSize, 0u);
        std::array<uint16_t, 0x400> tmpRawRegs{};
        if (!readBytes(data, size, cur, tmpRam.data(), tmpRam.size()) ||
            !readBytes(data, size, cur, tmpRawRegs.data(), tmpRawRegs.size() * sizeof(uint16_t)))
        {
            return false;
        }

        std::array<Core, 2> tmpCores{};
        for (Core &c : tmpCores)
        {
            c.autoDmaRing.resize(Core::kAutoDmaFrames * 2u, 0);
            for (Voice &v : c.voices)
            {
                uint8_t lsaxCustomRaw = 0u;
                uint8_t activeRaw = 0u;
                uint8_t envPhaseRaw = 0u;
                if (!readPod(data, size, cur, v.volL.raw) ||
                    !readPod(data, size, cur, v.volL.cur) ||
                    !readPod(data, size, cur, v.volR.raw) ||
                    !readPod(data, size, cur, v.volR.cur) ||
                    !readPod(data, size, cur, v.pitch) ||
                    !readPod(data, size, cur, v.adsr1) ||
                    !readPod(data, size, cur, v.adsr2) ||
                    !readPod(data, size, cur, v.ssa) ||
                    !readPod(data, size, cur, v.lsax) ||
                    !readPod(data, size, cur, v.nax) ||
                    !readPod(data, size, cur, lsaxCustomRaw) ||
                    !readPod(data, size, cur, activeRaw) ||
                    !readPod(data, size, cur, envPhaseRaw) ||
                    !readPod(data, size, cur, v.envLevel) ||
                    !readPod(data, size, cur, v.phaseFrac) ||
                    !readPod(data, size, cur, v.sampleIdx) ||
                    !readPod(data, size, cur, v.prev1) ||
                    !readPod(data, size, cur, v.prev2) ||
                    !readPod(data, size, cur, v.blockFlags) ||
                    !readBytes(data, size, cur, v.prevSamples.data(), v.prevSamples.size() * sizeof(int16_t)) ||
                    !readBytes(data, size, cur, v.pcmBlock.data(), v.pcmBlock.size() * sizeof(int16_t)))
                {
                    return false;
                }
                if (envPhaseRaw > static_cast<uint8_t>(EnvPhase::Release) || v.sampleIdx > 28u)
                    return false;
                v.ssa &= HalfwordMask;
                v.lsax &= HalfwordMask;
                v.nax &= HalfwordMask;
                v.lsaxCustom = (lsaxCustomRaw != 0u);
                v.active = (activeRaw != 0u);
                v.envPhase = static_cast<EnvPhase>(envPhaseRaw);
            }

            if (!readPod(data, size, cur, c.pmon) ||
                !readPod(data, size, cur, c.non) ||
                !readPod(data, size, cur, c.vmixL) ||
                !readPod(data, size, cur, c.vmixEL) ||
                !readPod(data, size, cur, c.vmixR) ||
                !readPod(data, size, cur, c.vmixER) ||
                !readPod(data, size, cur, c.mmix) ||
                !readPod(data, size, cur, c.attr) ||
                !readPod(data, size, cur, c.statx) ||
                !readPod(data, size, cur, c.endx) ||
                !readPod(data, size, cur, c.tsa) ||
                !readPod(data, size, cur, c.admas) ||
                !readPod(data, size, cur, c.mvolL.raw) ||
                !readPod(data, size, cur, c.mvolL.cur) ||
                !readPod(data, size, cur, c.mvolR.raw) ||
                !readPod(data, size, cur, c.mvolR.cur) ||
                !readPod(data, size, cur, c.evolL) ||
                !readPod(data, size, cur, c.evolR) ||
                !readPod(data, size, cur, c.avolL) ||
                !readPod(data, size, cur, c.avolR) ||
                !readPod(data, size, cur, c.bvolL) ||
                !readPod(data, size, cur, c.bvolR))
            {
                return false;
            }
            c.tsa &= HalfwordMask;

            if (!readPod(data, size, cur, c.rev.esa) ||
                !readPod(data, size, cur, c.rev.eeaReg))
            {
                return false;
            }
            c.rev.esa &= HalfwordMask;
            if (version >= 2u)
            {
                uint8_t esaConfiguredRaw = 0u;
                if (!readPod(data, size, cur, esaConfiguredRaw))
                    return false;
                c.rev.esaConfigured = (esaConfiguredRaw != 0u);
            }
            else
            {
                c.rev.esaConfigured = (c.rev.esa != 0u || (c.attr & 0x0080u) != 0u || c.evolL != 0u || c.evolR != 0u);
            }
            for (uint32_t i = 0; i < 22u; ++i)
            {
                uint32_t *ptr = reverbOffsetRegPtr(c.rev, i);
                if (!readPod(data, size, cur, *ptr))
                    return false;
                *ptr &= HalfwordMask;
            }
            for (uint32_t i = 0; i < 10u; ++i)
            {
                if (!readPod(data, size, cur, *reverbCoeffRegPtr(c.rev, i)))
                    return false;
            }
            if (!readBytes(data, size, cur, c.rev.inHistL.data(), c.rev.inHistL.size() * sizeof(int16_t)) ||
                !readBytes(data, size, cur, c.rev.inHistR.data(), c.rev.inHistR.size() * sizeof(int16_t)) ||
                !readBytes(data, size, cur, c.rev.outHistL.data(), c.rev.outHistL.size() * sizeof(int16_t)) ||
                !readBytes(data, size, cur, c.rev.outHistR.data(), c.rev.outHistR.size() * sizeof(int16_t)) ||
                !readPod(data, size, cur, c.rev.inHistPos) ||
                !readPod(data, size, cur, c.rev.outHistPos) ||
                !readPod(data, size, cur, c.rev.revPhase) ||
                !readPod(data, size, cur, c.rev.reverbX) ||
                !readPod(data, size, cur, c.rev.reverbTailFrames))
            {
                return false;
            }
            c.rev.inHistPos &= 63u;
            c.rev.outHistPos &= 31u;
            c.rev.revPhase &= 1u;

            uint32_t liveFrames = 0u;
            if (!readPod(data, size, cur, liveFrames) || liveFrames > Core::kAutoDmaFrames)
                return false;
            if (liveFrames > 0u)
            {
                if (!readBytes(data, size, cur, c.autoDmaRing.data(), static_cast<size_t>(liveFrames) * 2u * sizeof(int16_t)))
                    return false;
            }
            c.autoDmaRead = 0u;
            c.autoDmaWrite = static_cast<size_t>(liveFrames) % Core::kAutoDmaFrames;
            c.autoDmaCount = static_cast<size_t>(liveFrames);
        }

        uint64_t tmpCycleCarry = 0u;
        uint8_t tmpClockDriven = 0u;
        int16_t tmpLastOutL = 0;
        int16_t tmpLastOutR = 0;
        uint64_t tmpKeyOnCount = 0u;
        uint64_t tmpDmaWriteBytes = 0u;
        uint64_t tmpAutoDmaBytes = 0u;
        if (!readPod(data, size, cur, tmpCycleCarry) ||
            !readPod(data, size, cur, tmpClockDriven) ||
            !readPod(data, size, cur, tmpLastOutL) ||
            !readPod(data, size, cur, tmpLastOutR) ||
            !readPod(data, size, cur, tmpKeyOnCount) ||
            !readPod(data, size, cur, tmpDmaWriteBytes) ||
            !readPod(data, size, cur, tmpAutoDmaBytes))
        {
            return false;
        }

        if (version >= 3u)
        {
            for (Core &c : tmpCores)
            {
                if (!readPod(data, size, cur, c.noiseLevel) ||
                    !readPod(data, size, cur, c.noiseTimer))
                {
                    return false;
                }
            }
        }
        else
        {
            for (Core &c : tmpCores)
            {
                c.noiseLevel = 1;
                c.noiseTimer = 0u;
            }
        }

        m_ram = std::move(tmpRam);
        m_rawRegs = tmpRawRegs;
        m_cores = std::move(tmpCores);
        m_cycleCarry = tmpCycleCarry;
        m_clockDriven = (tmpClockDriven != 0u);
        m_lastOutL = tmpLastOutL;
        m_lastOutR = tmpLastOutR;
        m_keyOnCount = tmpKeyOnCount;
        m_dmaWriteBytes = tmpDmaWriteBytes;
        m_autoDmaBytes = tmpAutoDmaBytes;
        m_peakL = 0;
        m_peakR = 0;
        m_reverbActiveMask = 0u;
        m_reverbWetPeakL = 0;
        m_reverbWetPeakR = 0;

        // Flush output ring buffer completely on load
        std::fill(m_outRing.begin(), m_outRing.end(), int16_t{0});
        m_outRead = 0u;
        m_outWrite = 0u;
        m_outCount = 0u;

        bool anyActive = false;
        for (const Core &c : m_cores)
        {
            if (c.autoDmaCount != 0u || c.rev.reverbTailFrames != 0u)
            {
                anyActive = true;
                break;
            }
            for (const Voice &v : c.voices)
            {
                if (v.active)
                {
                    anyActive = true;
                    break;
                }
            }
            if (anyActive)
                break;
        }
        m_anyActiveHint.store(anyActive, std::memory_order_release);

        offset = cur;
        return true;
    }
}
