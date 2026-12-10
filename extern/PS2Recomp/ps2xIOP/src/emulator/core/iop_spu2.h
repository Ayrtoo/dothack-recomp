#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace ps2x::iop::detail
{
    class IopSpu2
    {
    public:
        static constexpr uint32_t RamSize = 2u * 1024u * 1024u;
        static constexpr uint32_t RamMask = RamSize - 1u;
        static constexpr uint32_t HalfwordMask = (RamSize / 2u) - 1u;
        static constexpr uint32_t SampleRate = 48000u;
        static constexpr uint32_t CyclesPerSample = 768u; // 36,864,000 Hz / 48,000 Hz
        static constexpr size_t OutRingFrames = 32768u;

        struct Stats
        {
            uint32_t activeVoices = 0;
            uint64_t keyOnCount = 0;
            uint64_t dmaWriteBytes = 0;
            uint64_t autoDmaBytes = 0;
            int32_t peakL = 0;
            int32_t peakR = 0;
            uint8_t reverbActiveMask = 0u;  // bit0/1 = Core 0/1 reverb ran; bit2/3 = Core 0/1 ATTR bit7 write-enabled
            int32_t reverbWetPeakL = 0;     // max |wetL| post-EVOL since last takeStats()
            int32_t reverbWetPeakR = 0;     // max |wetR| post-EVOL since last takeStats()
        };

        IopSpu2();
        ~IopSpu2();

        void reset();

        [[nodiscard]] uint16_t read16(uint32_t physAddr) const;
        void write16(uint32_t physAddr, uint16_t value);

        // DMA transfer between IOP RAM and SPU2 RAM / AutoDMA FIFO.
        // directionToSpu2 == true: IOP -> SPU2; false: SPU2 -> IOP.
        bool dmaTransfer(uint32_t coreIndex, uint8_t *iopRam, uint32_t iopRamSize,
                         uint32_t iopAddr, uint32_t sizeBytes, bool directionToSpu2);

        // Advance SPU2 hardware state deterministically in lockstep with IOP clock cycles.
        void advanceCycles(uint64_t iopCycles);

        // Render `frameCount` interleaved stereo 48kHz signed 16-bit PCM frames into `stereoOut`.
        size_t renderAudio(int16_t *stereoOut, size_t frameCount);

        [[nodiscard]] size_t bufferedFrames() const noexcept;
        size_t dropOldestFrames(size_t count, size_t fadeSamples = 48u) noexcept;

        [[nodiscard]] Stats takeStats();

        void saveState(std::vector<uint8_t> &out) const;
        bool loadState(const uint8_t *data, size_t size, size_t &offset);

    private:
        enum class EnvPhase : uint8_t
        {
            Off = 0,
            Attack,
            Decay,
            Sustain,
            Release
        };

        struct VolumeReg
        {
            uint16_t raw = 0;
            float cur = 0.0f; // Current volume in [-1.0, +1.0] (tracks hardware sweep envelopes)

            void write(uint16_t value) noexcept;
            void step() noexcept;
            [[nodiscard]] uint16_t currentReg16() const noexcept;
        };

        struct Voice
        {
            VolumeReg volL{};
            VolumeReg volR{};
            uint16_t pitch = 0;
            uint16_t adsr1 = 0;
            uint16_t adsr2 = 0;

            uint32_t ssa = 0;  // Start address (halfwords)
            uint32_t lsax = 0; // Loop address (halfwords)
            uint32_t nax = 0;  // Current address (halfwords)
            bool lsaxCustom = false;

            bool active = false;
            EnvPhase envPhase = EnvPhase::Off;
            float envLevel = 0.0f; // 0.0 .. 1.0

            uint32_t phaseFrac = 0; // 12-bit fractional phase (0x1000 = 1 sample)
            uint32_t sampleIdx = 28;
            int32_t prev1 = 0;
            int32_t prev2 = 0;
            uint8_t blockFlags = 0;
            std::array<int16_t, 3> prevSamples{};
            std::array<int16_t, 28> pcmBlock{};
        };

        struct ReverbState
        {
            uint32_t esa = 0u;
            uint16_t eeaReg = 0x000Fu;
            bool esaConfigured = false;

            // 22 reverb halfword address offset registers (0x2E4..0x33A / 0x6E4..0x73A)
            uint32_t fbSrcA = 0u;    // dAPF1
            uint32_t fbSrcB = 0u;    // dAPF2
            uint32_t iirDestA0 = 0u; // mLSAME
            uint32_t iirDestA1 = 0u; // mRSAME
            uint32_t accSrcA0 = 0u;  // mLCOMB1
            uint32_t accSrcA1 = 0u;  // mRCOMB1
            uint32_t accSrcB0 = 0u;  // mLCOMB2
            uint32_t accSrcB1 = 0u;  // mRCOMB2
            uint32_t iirSrcA0 = 0u;  // dLSAME
            uint32_t iirSrcA1 = 0u;  // dRSAME
            uint32_t iirDestB0 = 0u; // mLDIFF
            uint32_t iirDestB1 = 0u; // mRDIFF
            uint32_t accSrcC0 = 0u;  // mLCOMB3
            uint32_t accSrcC1 = 0u;  // mRCOMB3
            uint32_t accSrcD0 = 0u;  // mLCOMB4
            uint32_t accSrcD1 = 0u;  // mRCOMB4
            uint32_t iirSrcB1 = 0u;  // dLDIFF (B1 precedes B0 in MMIO map)
            uint32_t iirSrcB0 = 0u;  // dRDIFF
            uint32_t mixDestA0 = 0u; // mLAPF1
            uint32_t mixDestA1 = 0u; // mRAPF1
            uint32_t mixDestB0 = 0u; // mLAPF2
            uint32_t mixDestB1 = 0u; // mRAPF2

            // 10 signed Q15 reverb coefficient registers (0x774..0x786 / 0x79C..0x7AE)
            int16_t iirAlpha = 0; // vIIR
            int16_t accCoefA = 0; // vCOMB1
            int16_t accCoefB = 0; // vCOMB2
            int16_t accCoefC = 0; // vCOMB3
            int16_t accCoefD = 0; // vCOMB4
            int16_t iirCoef = 0;  // vWALL
            int16_t fbAlpha = 0;  // vAPF1
            int16_t fbX = 0;      // vAPF2
            int16_t inCoefL = 0;  // vLIN
            int16_t inCoefR = 0;  // vRIN

            // 39-tap symmetric half-band FIR histories and 24 kHz DSP runtime state
            std::array<int16_t, 64> inHistL{};
            std::array<int16_t, 64> inHistR{};
            std::array<int16_t, 32> outHistL{};
            std::array<int16_t, 32> outHistR{};
            uint8_t inHistPos = 0u;
            uint8_t outHistPos = 0u;
            uint8_t revPhase = 0u;
            uint32_t reverbX = 0u;
            uint32_t reverbTailFrames = 0u;
        };

        struct Core
        {
            std::array<Voice, 24> voices{};
            uint32_t pmon = 0;
            uint32_t non = 0;
            uint32_t vmixL = 0xFFFFFFu;
            uint32_t vmixEL = 0;
            uint32_t vmixR = 0xFFFFFFu;
            uint32_t vmixER = 0;
            uint16_t mmix = 0x0FFFu;
            uint16_t attr = 0;
            uint16_t statx = 0x0080u;
            uint32_t endx = 0xFFFFFFu;
            uint32_t tsa = 0; // Transfer start address (halfwords)
            uint16_t admas = 0;

            VolumeReg mvolL{};
            VolumeReg mvolR{};
            uint16_t evolL = 0;
            uint16_t evolR = 0;
            uint16_t avolL = 0x7FFFu;
            uint16_t avolR = 0x7FFFu;
            uint16_t bvolL = 0x7FFFu;
            uint16_t bvolR = 0x7FFFu;

            // Hardware noise generator state (16-bit XNOR LFSR + ATTR[13:8] clock divider)
            int16_t noiseLevel = 1;
            uint32_t noiseTimer = 0u;

            ReverbState rev{};

            // AutoDMA interleaved stereo 48kHz ring buffer (capacity in stereo frames)
            static constexpr size_t kAutoDmaFrames = 65536u;
            std::vector<int16_t> autoDmaRing;
            size_t autoDmaRead = 0;
            size_t autoDmaWrite = 0;
            size_t autoDmaCount = 0;
        };

        static float decodeVolume16(uint16_t raw) noexcept;
        static float decodeSignedVolume16(uint16_t raw) noexcept;
        static uint32_t *reverbOffsetRegPtr(ReverbState &rev, uint32_t pairIndex) noexcept;
        static const uint32_t *reverbOffsetRegPtr(const ReverbState &rev, uint32_t pairIndex) noexcept;
        static int16_t *reverbCoeffRegPtr(ReverbState &rev, uint32_t coeffIndex) noexcept;
        static const int16_t *reverbCoeffRegPtr(const ReverbState &rev, uint32_t coeffIndex) noexcept;
        void keyOn(Core &core, uint32_t mask);
        void keyOff(Core &core, uint32_t mask);
        void decodeAdpcmBlock(Voice &voice);
        static void stepEnvelope(Voice &voice) noexcept;
        static void stepNoise(Core &core) noexcept;
        void pushAutoDmaBlock(Core &core, const uint8_t *src, uint32_t sizeBytes);
        void processReverbSample(Core &core, int16_t wetInL, int16_t wetInR, int16_t &outL, int16_t &outR) noexcept;
        bool renderFramesUnlocked(int16_t *stereoOut, size_t frameCount);
        void pushRingFrame(int16_t outL, int16_t outR) noexcept;

        struct WavDumpStream
        {
            std::FILE *file = nullptr;
            uint32_t dataBytes = 0u;
            uint32_t lastHeaderBytes = 0u;
        };
        static void writeWavHeader(std::FILE *file, uint32_t dataBytes) noexcept;
        static void syncWavHeader(WavDumpStream &s) noexcept;
        void openWavDumpUnlocked() noexcept;
        void closeWavDumpUnlocked() noexcept;

        mutable std::mutex m_mutex;
        std::vector<uint8_t> m_ram;
        std::array<Core, 2> m_cores{};
        std::array<uint16_t, 0x400> m_rawRegs{}; // Fallback mirror for misc regs (reverb/SPDIF)

        std::vector<int16_t> m_outRing;
        size_t m_outRead = 0;
        size_t m_outWrite = 0;
        size_t m_outCount = 0;
        uint64_t m_cycleCarry = 0;
        bool m_clockDriven = false;
        std::atomic<bool> m_anyActiveHint{false};
        std::atomic<bool> m_hasAudioConsumer{false};

        uint64_t m_keyOnCount = 0;
        uint64_t m_dmaWriteBytes = 0;
        uint64_t m_autoDmaBytes = 0;
        int32_t m_peakL = 0;
        int32_t m_peakR = 0;
        uint8_t m_reverbActiveMask = 0u;
        int32_t m_reverbWetPeakL = 0;
        int32_t m_reverbWetPeakR = 0;
        int16_t m_lastOutL = 0;
        int16_t m_lastOutR = 0;

        bool m_wavDumpEnabled = false;
        std::string m_wavDumpBase;
        WavDumpStream m_wavDumpMix{};
        WavDumpStream m_wavDumpWet{};
    };
}
