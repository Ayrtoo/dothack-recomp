#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>
#include "iop_spu2.h"

namespace ps2x::iop::detail
{
    class IopMemory
    {
    public:
        static constexpr uint32_t RamSize = 2u * 1024u * 1024u;
        static constexpr uint32_t ScratchBase = 0x1F800000u;
        static constexpr uint32_t ScratchSize = 0x400u;
        static constexpr uint32_t HardwareBase = 0x1F801000u;
        static constexpr uint32_t HardwareEnd = 0x1F900000u;
        static constexpr uint32_t HardwareFlatBase = 0x1F801000u;
        static constexpr uint32_t HardwareFlatSize = 0x3000u;
        static constexpr uint32_t Spu2Base = 0x1F900000u;
        static constexpr uint32_t Spu2End = 0x1FA00000u;
        static constexpr uint32_t SifBase = 0x1D000000u;
        static constexpr uint32_t SifEnd = 0x1D001000u;
        static constexpr uint32_t HeapBase = 0x00120000u;
        static constexpr uint32_t HeapLimit = 0x001F0000u;
        static constexpr uint32_t CodeLineShift = 8u;
        static constexpr uint32_t CodeLineWords = (RamSize >> CodeLineShift) / 64u;

        struct Allocation
        {
            uint32_t address = 0;
            uint32_t size = 0;
        };

        struct DmaStart
        {
            int irq = 0;
            uint64_t delayCycles = 0;
        };

        IopMemory();

        void reset();

        [[nodiscard]] uint8_t read8(uint32_t address) const
        {
            const uint32_t phys = physicalAddress(address);
            if (phys < RamSize)
                return m_ram[phys];
            return read8Slow(address, phys);
        }

        [[nodiscard]] uint16_t read16(uint32_t address) const
        {
            const uint32_t phys = physicalAddress(address);
            if (phys + 1u < RamSize)
            {
                uint16_t value;
                std::memcpy(&value, m_ram.data() + phys, sizeof(value));
                return value;
            }
            return read16Slow(address, phys);
        }

        [[nodiscard]] uint32_t read32(uint32_t address) const
        {
            const uint32_t phys = physicalAddress(address);
            if ((phys & 3u) == 0u && phys + 3u < RamSize)
            {
                uint32_t value;
                std::memcpy(&value, m_ram.data() + phys, sizeof(value));
                return value;
            }
            return read32Slow(address, phys);
        }

        void write8(uint32_t address, uint8_t value)
        {
            const uint32_t phys = physicalAddress(address);
            if (phys < RamSize)
            {
                m_ram[phys] = value;
                m_owned[phys] = 1u;
                onRamWriteLine(phys);
                return;
            }
            write8Slow(address, phys, value);
        }

        void write16(uint32_t address, uint16_t value)
        {
            const uint32_t phys = physicalAddress(address);
            if (phys + 1u < RamSize)
            {
                std::memcpy(m_ram.data() + phys, &value, sizeof(value));
                constexpr uint16_t kOwned2 = 0x0101u;
                std::memcpy(m_owned.data() + phys, &kOwned2, sizeof(kOwned2));
                onRamWriteRange(phys, 2u);
                return;
            }
            write16Slow(address, phys, value);
        }

        void write32(uint32_t address, uint32_t value)
        {
            const uint32_t phys = physicalAddress(address);
            if ((phys & 3u) == 0u && phys + 3u < RamSize)
            {
                std::memcpy(m_ram.data() + phys, &value, sizeof(value));
                constexpr uint32_t kOwned4 = 0x01010101u;
                std::memcpy(m_owned.data() + phys, &kOwned4, sizeof(kOwned4));
                onRamWriteLine(phys);
                return;
            }
            write32Slow(address, phys, value);
        }

        [[nodiscard]] bool readRam(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeRam(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroRam(uint32_t address, size_t size);
        [[nodiscard]] bool ownsRamRange(uint32_t address, size_t size) const;
        [[nodiscard]] bool isHardwareAddress(uint32_t address) const;
        [[nodiscard]] std::string readString(uint32_t address, size_t limit = 1024u) const;

        [[nodiscard]] uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt);
        [[nodiscard]] bool freeAllocation(uint32_t address);
        [[nodiscard]] uint32_t maxFreeMemory() const;
        [[nodiscard]] uint32_t totalFreeMemory() const;
        [[nodiscard]] std::optional<Allocation> allocationContaining(uint32_t address) const;

        [[nodiscard]] uint32_t interruptStatus() const noexcept { return m_interruptStatus; }
        [[nodiscard]] uint32_t interruptMask() const noexcept { return m_interruptMask; }
        [[nodiscard]] uint32_t interruptControl() const noexcept { return m_interruptControl; }
        void setInterruptStatus(uint32_t value) noexcept { m_interruptStatus = value; }
        void setInterruptMask(uint32_t value) noexcept { m_interruptMask = value; }
        void setInterruptControl(uint32_t value) noexcept { m_interruptControl = value & 1u; }

        [[nodiscard]] bool hasPendingDmaStart() const noexcept { return m_hasDmaStart; }
        [[nodiscard]] std::optional<DmaStart> takeDmaStart() noexcept
        {
            if (!m_hasDmaStart)
                return std::nullopt;
            m_hasDmaStart = false;
            return m_dmaStart;
        }
        [[nodiscard]] std::span<const uint8_t> ram() const noexcept { return m_ram; }
        [[nodiscard]] uint8_t *ramData() noexcept { return m_ram.data(); }
        [[nodiscard]] const uint8_t *ramData() const noexcept { return m_ram.data(); }
        [[nodiscard]] uint8_t *ownedData() noexcept { return m_owned.data(); }
        [[nodiscard]] uint64_t codeGen() const noexcept { return m_codeGen; }
        [[nodiscard]] uint64_t *codeLineMaskData() noexcept { return m_codeLineMask.data(); }
        void markCodeRange(uint32_t physStart, uint32_t physEnd) noexcept;
        void invalidateCodeGen() noexcept;
        [[nodiscard]] IopSpu2 &spu2() noexcept { return m_spu2; }
        [[nodiscard]] const IopSpu2 &spu2() const noexcept { return m_spu2; }

        void saveState(std::vector<uint8_t> &out) const;
        [[nodiscard]] bool loadState(const uint8_t *data, size_t size, size_t &offset);

        [[nodiscard]] static uint32_t physicalAddress(uint32_t address) noexcept
        {
            return address & 0x1FFFFFFFu;
        }

    private:
        [[nodiscard]] uint8_t read8Slow(uint32_t address, uint32_t phys) const;
        [[nodiscard]] uint16_t read16Slow(uint32_t address, uint32_t phys) const;
        [[nodiscard]] uint32_t read32Slow(uint32_t address, uint32_t phys) const;
        void write8Slow(uint32_t address, uint32_t phys, uint8_t value);
        void write16Slow(uint32_t address, uint32_t phys, uint16_t value);
        void write32Slow(uint32_t address, uint32_t phys, uint32_t value);
        [[nodiscard]] uint32_t readHardware32(uint32_t address) const;
        void writeHardware32(uint32_t address, uint32_t value);
        [[nodiscard]] uint32_t readHwRegRaw(uint32_t address) const;
        void writeHwRegRaw(uint32_t address, uint32_t value);
        void markOwned(uint32_t address, size_t size);
        void onRamWriteLine(uint32_t phys) noexcept
        {
            const uint32_t bit = phys >> CodeLineShift;
            if ((m_codeLineMask[bit >> 6u] & (1ull << (bit & 63u))) != 0u)
                invalidateCodeGen();
        }
        void onRamWriteRange(uint32_t phys, size_t size) noexcept;

        std::vector<uint8_t> m_ram;
        std::vector<uint8_t> m_owned;
        std::vector<uint8_t> m_scratch;
        std::array<uint64_t, CodeLineWords> m_codeLineMask{};
        std::array<uint32_t, HardwareFlatSize / 4u> m_hwFlat{};
        std::array<uint32_t, (SifEnd - SifBase) / 4u> m_sifFlat{};
        std::unordered_map<uint32_t, uint32_t> m_hardwareFallback;
        std::vector<Allocation> m_allocations;
        uint64_t m_codeGen = 1u;
        uint32_t m_heapCursor = HeapBase;
        uint32_t m_interruptStatus = 0;
        uint32_t m_interruptMask = 0;
        uint32_t m_interruptControl = 1;
        DmaStart m_dmaStart{};
        bool m_hasDmaStart = false;
        IopSpu2 m_spu2;
    };
}
