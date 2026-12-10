#include "iop_memory.h"

#include <algorithm>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kDmaSpu0Chcr = 0x1F8010C8u;
        constexpr uint32_t kDmaSpu1Chcr = 0x1F801508u;
        constexpr uint32_t kDmaStart = 1u << 24u;
        constexpr int kDmaSpu0Irq = 0x24;
        constexpr int kDmaSpu1Irq = 0x28;

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }
    }

    IopMemory::IopMemory()
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize)
    {
        reset();
    }

    void IopMemory::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_codeLineMask.fill(0u);
        m_hwFlat.fill(0u);
        m_sifFlat.fill(0u);
        m_hardwareFallback.clear();
        m_allocations.clear();
        ++m_codeGen;
        m_heapCursor = HeapBase;
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_dmaStart = {};
        m_hasDmaStart = false;
        m_spu2.reset();
    }

    void IopMemory::invalidateCodeGen() noexcept
    {
        std::memset(m_codeLineMask.data(), 0, m_codeLineMask.size() * sizeof(uint64_t));
        ++m_codeGen;
    }

    void IopMemory::markCodeRange(uint32_t physStart, uint32_t physEnd) noexcept
    {
        if (physStart >= RamSize || physEnd <= physStart)
            return;
        const uint32_t clampedEnd = std::min<uint32_t>(physEnd, RamSize);
        const uint32_t firstLine = physStart >> CodeLineShift;
        const uint32_t lastLine = (clampedEnd - 1u) >> CodeLineShift;
        for (uint32_t line = firstLine; line <= lastLine; ++line)
        {
            m_codeLineMask[line >> 6u] |= (1ull << (line & 63u));
        }
    }

    void IopMemory::onRamWriteRange(uint32_t phys, size_t size) noexcept
    {
        if (size == 0u || phys >= RamSize)
            return;
        const uint32_t clampedSize = static_cast<uint32_t>(std::min<size_t>(size, RamSize - phys));
        const uint32_t firstLine = phys >> CodeLineShift;
        const uint32_t lastLine = (phys + clampedSize - 1u) >> CodeLineShift;
        for (uint32_t line = firstLine; line <= lastLine; ++line)
        {
            if ((m_codeLineMask[line >> 6u] & (1ull << (line & 63u))) != 0u)
            {
                invalidateCodeGen();
                return;
            }
        }
    }

    uint8_t IopMemory::read8Slow(uint32_t, uint32_t phys) const
    {
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        if (phys >= Spu2Base && phys < Spu2End)
        {
            const uint16_t v = m_spu2.read16(phys & ~1u);
            return static_cast<uint8_t>((phys & 1u) ? (v >> 8u) : (v & 0xFFu));
        }
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    uint16_t IopMemory::read16Slow(uint32_t address, uint32_t phys) const
    {
        if (phys >= Spu2Base && phys < Spu2End)
            return m_spu2.read16(phys & ~1u);
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32Slow(uint32_t address, uint32_t phys) const
    {
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= Spu2Base && phys < Spu2End)
            return static_cast<uint32_t>(m_spu2.read16(phys)) | (static_cast<uint32_t>(m_spu2.read16(phys + 2u)) << 16u);
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
            return readHardware32(phys);

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8Slow(uint32_t, uint32_t phys, uint8_t value)
    {
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        if (phys >= Spu2Base && phys < Spu2End)
        {
            const uint32_t aligned16 = phys & ~1u;
            uint16_t cur = m_spu2.read16(aligned16);
            cur = (phys & 1u) ? static_cast<uint16_t>((cur & 0x00FFu) | (static_cast<uint16_t>(value) << 8u))
                              : static_cast<uint16_t>((cur & 0xFF00u) | value);
            m_spu2.write16(aligned16, cur);
            return;
        }
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16Slow(uint32_t address, uint32_t phys, uint16_t value)
    {
        if (phys >= Spu2Base && phys < Spu2End)
        {
            m_spu2.write16(phys & ~1u, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
    }

    void IopMemory::write32Slow(uint32_t address, uint32_t phys, uint32_t value)
    {
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= Spu2Base && phys < Spu2End)
        {
            m_spu2.write16(phys, static_cast<uint16_t>(value & 0xFFFFu));
            m_spu2.write16(phys + 2u, static_cast<uint16_t>(value >> 16u));
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
            onRamWriteRange(phys, size);
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
            onRamWriteRange(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::memset(m_owned.data() + address, 1, size);
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHwRegRaw(uint32_t address) const
    {
        if (address >= HardwareFlatBase && address < HardwareFlatBase + HardwareFlatSize && (address & 3u) == 0u)
            return m_hwFlat[(address - HardwareFlatBase) >> 2u];
        if (address >= SifBase && address < SifEnd && (address & 3u) == 0u)
            return m_sifFlat[(address - SifBase) >> 2u];
        const auto value = m_hardwareFallback.find(address);
        return value != m_hardwareFallback.end() ? value->second : 0u;
    }

    void IopMemory::writeHwRegRaw(uint32_t address, uint32_t value)
    {
        if (address >= HardwareFlatBase && address < HardwareFlatBase + HardwareFlatSize && (address & 3u) == 0u)
        {
            m_hwFlat[(address - HardwareFlatBase) >> 2u] = value;
            return;
        }
        if (address >= SifBase && address < SifEnd && (address & 3u) == 0u)
        {
            m_sifFlat[(address - SifBase) >> 2u] = value;
            return;
        }
        m_hardwareFallback[address] = value;
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        switch (address)
        {
        case 0x1F801070u:
            return m_interruptStatus;
        case 0x1F801074u:
            return m_interruptMask;
        case 0x1F801078u:
            return m_interruptControl;
        default:
            return readHwRegRaw(address);
        }
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        switch (address)
        {
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        default:
            break;
        }

        writeHwRegRaw(address, value);
        if ((address != kDmaSpu0Chcr && address != kDmaSpu1Chcr) || (value & kDmaStart) == 0u)
            return;

        const bool secondCore = address == kDmaSpu1Chcr;
        writeHwRegRaw(address, value & ~kDmaStart);

        const uint32_t statusAddress = 0x1F900344u + (secondCore ? 0x400u : 0u);
        const uint32_t alignedStatus = statusAddress & ~3u;
        const uint32_t shift = (statusAddress & 2u) * 8u;
        uint32_t status = readHwRegRaw(alignedStatus);
        status |= 0x80u << shift;
        writeHwRegRaw(alignedStatus, status);

        const uint32_t blockControlAddress = address - sizeof(uint32_t);
        const uint32_t blockControl = readHwRegRaw(blockControlAddress);
        const uint32_t wordsPerBlock = std::max<uint32_t>(blockControl & 0xFFFFu, 1u);
        const uint32_t blockCount = std::max<uint32_t>(blockControl >> 16u, 1u);
        const uint64_t transferWords = static_cast<uint64_t>(wordsPerBlock) * blockCount;
        const uint32_t madrAddress = address - 2u * sizeof(uint32_t);
        const uint32_t madr = readHwRegRaw(madrAddress);
        const bool dirToSpu2 = (value & 1u) != 0u;
        const uint32_t transferBytes = static_cast<uint32_t>(std::min<uint64_t>(transferWords * 4u, RamSize));
        const bool isAutoDma = m_spu2.dmaTransfer(secondCore ? 1u : 0u, m_ram.data(), RamSize, madr, transferBytes, dirToSpu2);
        // SPU2 AutoDMA consumes stereo 48kHz 16-bit PCM (4 bytes/frame) at 768 IOP cycles/frame (36.864MHz / 48kHz).
        const uint64_t delayCycles = isAutoDma
            ? std::max<uint64_t>(static_cast<uint64_t>(transferBytes / 4u) * 768ull, 768ull)
            : std::max<uint64_t>(transferWords * 2u, 64u);
        m_dmaStart = DmaStart{
            secondCore ? kDmaSpu1Irq : kDmaSpu0Irq,
            delayCycles,
        };
        m_hasDmaStart = true;
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        if (size > HeapLimit - HeapBase)
            return 0u;
        size = alignUp(std::max(size, 1u), 16u);
        if (size == 0u || size > HeapLimit - HeapBase)
            return 0u;
        alignment = std::max<uint32_t>(alignment, 4u);
        if ((alignment & (alignment - 1u)) != 0u)
        {
            uint32_t pow2 = 4u;
            while (pow2 < alignment && pow2 < (1u << 30u))
                pow2 <<= 1u;
            alignment = pow2;
        }
        if (alignment > HeapLimit)
            return 0u;

        if (fixed)
        {
            const uint32_t address = *fixed;
            if (address < HeapBase || address > HeapLimit || size > HeapLimit - address)
                return 0u;
            for (const auto &block : m_allocations)
            {
                if (block.address >= address + size)
                    break;
                if (address < block.address + block.size)
                    return 0u;
            }
            const auto insertPos = std::lower_bound(
                m_allocations.begin(), m_allocations.end(), address,
                [](const Allocation &block, uint32_t addr)
                { return block.address < addr; });
            m_allocations.insert(insertPos, {address, size});
            markOwned(address, size);
            m_heapCursor = m_allocations.back().address + m_allocations.back().size;
            return address;
        }

        uint32_t candidate = alignUp(HeapBase, alignment);
        for (const auto &block : m_allocations)
        {
            if (candidate < HeapBase || candidate > HeapLimit || size > HeapLimit - candidate)
                return 0u;
            if (candidate + size <= block.address)
                break;
            if (candidate < block.address + block.size)
                candidate = alignUp(block.address + block.size, alignment);
        }
        if (candidate < HeapBase || candidate > HeapLimit || size > HeapLimit - candidate)
            return 0u;

        const auto insertPos = std::lower_bound(
            m_allocations.begin(), m_allocations.end(), candidate,
            [](const Allocation &block, uint32_t addr)
            { return block.address < addr; });
        m_allocations.insert(insertPos, {candidate, size});
        markOwned(candidate, size);
        m_heapCursor = m_allocations.back().address + m_allocations.back().size;
        return candidate;
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const uint32_t phys = physicalAddress(address);
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == phys; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        m_heapCursor = m_allocations.empty()
                           ? HeapBase
                           : (m_allocations.back().address + m_allocations.back().size);
        return true;
    }

    uint32_t IopMemory::maxFreeMemory() const
    {
        uint32_t cursor = HeapBase;
        uint32_t maxGap = 0u;
        for (const auto &block : m_allocations)
        {
            if (block.address > cursor)
                maxGap = std::max(maxGap, block.address - cursor);
            cursor = std::max(cursor, block.address + block.size);
        }
        if (HeapLimit > cursor)
            maxGap = std::max(maxGap, HeapLimit - cursor);
        return maxGap;
    }

    uint32_t IopMemory::totalFreeMemory() const
    {
        uint32_t cursor = HeapBase;
        uint32_t total = 0u;
        for (const auto &block : m_allocations)
        {
            if (block.address > cursor)
                total += block.address - cursor;
            cursor = std::max(cursor, block.address + block.size);
        }
        if (HeapLimit > cursor)
            total += HeapLimit - cursor;
        return total;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }

    void IopMemory::saveState(std::vector<uint8_t> &out) const
    {
        auto appendPod = [&](const auto &v)
        {
            const auto *p = reinterpret_cast<const uint8_t *>(&v);
            out.insert(out.end(), p, p + sizeof(v));
        };
        auto appendBytes = [&](const void *src, size_t len)
        {
            const auto *p = static_cast<const uint8_t *>(src);
            out.insert(out.end(), p, p + len);
        };

        constexpr uint32_t kVersion = 1u;
        appendPod(kVersion);
        appendPod(m_heapCursor);
        appendPod(m_interruptStatus);
        appendPod(m_interruptMask);
        appendPod(m_interruptControl);
        const uint8_t hasDmaStart = m_hasDmaStart ? 1u : 0u;
        appendPod(hasDmaStart);
        const int32_t dmaIrq = static_cast<int32_t>(m_dmaStart.irq);
        appendPod(dmaIrq);
        appendPod(m_dmaStart.delayCycles);

        appendBytes(m_hwFlat.data(), m_hwFlat.size() * sizeof(uint32_t));
        appendBytes(m_sifFlat.data(), m_sifFlat.size() * sizeof(uint32_t));

        const uint32_t fallbackCount = static_cast<uint32_t>(m_hardwareFallback.size());
        appendPod(fallbackCount);
        for (const auto &[addr, val] : m_hardwareFallback)
        {
            appendPod(addr);
            appendPod(val);
        }

        const uint32_t allocCount = static_cast<uint32_t>(m_allocations.size());
        appendPod(allocCount);
        for (const auto &alloc : m_allocations)
        {
            appendPod(alloc.address);
            appendPod(alloc.size);
        }

        std::vector<uint8_t> spu2Data;
        m_spu2.saveState(spu2Data);
        const uint32_t spu2Len = static_cast<uint32_t>(spu2Data.size());
        appendPod(spu2Len);
        if (spu2Len != 0u)
            appendBytes(spu2Data.data(), spu2Data.size());

        appendBytes(m_ram.data(), RamSize);
        appendBytes(m_owned.data(), RamSize);
        appendBytes(m_scratch.data(), ScratchSize);
    }

    bool IopMemory::loadState(const uint8_t *data, size_t size, size_t &offset)
    {
        if (!data || offset > size)
            return false;

        size_t cursor = offset;
        auto readPod = [&](auto &v) -> bool
        {
            if (sizeof(v) > size - cursor)
                return false;
            std::memcpy(&v, data + cursor, sizeof(v));
            cursor += sizeof(v);
            return true;
        };
        auto readBytes = [&](void *dst, size_t len) -> bool
        {
            if (len > size - cursor)
                return false;
            if (len != 0u)
                std::memcpy(dst, data + cursor, len);
            cursor += len;
            return true;
        };

        uint32_t version = 0u;
        if (!readPod(version) || version != 1u)
            return false;

        uint32_t heapCursor = HeapBase;
        uint32_t interruptStatus = 0u;
        uint32_t interruptMask = 0u;
        uint32_t interruptControl = 1u;
        uint8_t hasDmaStart = 0u;
        int32_t dmaIrq = 0;
        uint64_t dmaDelayCycles = 0u;
        if (!readPod(heapCursor) || !readPod(interruptStatus) || !readPod(interruptMask) ||
            !readPod(interruptControl) || !readPod(hasDmaStart) || !readPod(dmaIrq) || !readPod(dmaDelayCycles))
            return false;

        std::array<uint32_t, HardwareFlatSize / 4u> hwFlat{};
        std::array<uint32_t, (SifEnd - SifBase) / 4u> sifFlat{};
        if (!readBytes(hwFlat.data(), hwFlat.size() * sizeof(uint32_t)) ||
            !readBytes(sifFlat.data(), sifFlat.size() * sizeof(uint32_t)))
            return false;

        uint32_t fallbackCount = 0u;
        if (!readPod(fallbackCount) || fallbackCount > 65536u)
            return false;
        std::unordered_map<uint32_t, uint32_t> fallback;
        fallback.reserve(fallbackCount);
        for (uint32_t i = 0u; i < fallbackCount; ++i)
        {
            uint32_t addr = 0u;
            uint32_t val = 0u;
            if (!readPod(addr) || !readPod(val))
                return false;
            fallback[addr] = val;
        }

        uint32_t allocCount = 0u;
        if (!readPod(allocCount) || allocCount > 65536u)
            return false;
        std::vector<Allocation> allocations;
        allocations.reserve(allocCount);
        for (uint32_t i = 0u; i < allocCount; ++i)
        {
            Allocation alloc{};
            if (!readPod(alloc.address) || !readPod(alloc.size))
                return false;
            allocations.push_back(alloc);
        }

        uint32_t spu2Len = 0u;
        if (!readPod(spu2Len) || spu2Len > size - cursor)
            return false;
        const size_t spu2Start = cursor;
        cursor += spu2Len;

        constexpr size_t kBulkBytes = static_cast<size_t>(RamSize) + static_cast<size_t>(RamSize) + static_cast<size_t>(ScratchSize);
        if (kBulkBytes > size - cursor)
            return false;

        size_t spu2Offset = 0u;
        if (!m_spu2.loadState(data + spu2Start, spu2Len, spu2Offset) || spu2Offset != spu2Len)
            return false;

        if (m_ram.size() != RamSize)
            m_ram.resize(RamSize);
        if (m_owned.size() != RamSize)
            m_owned.resize(RamSize);
        if (m_scratch.size() != ScratchSize)
            m_scratch.resize(ScratchSize);

        if (!readBytes(m_ram.data(), RamSize) ||
            !readBytes(m_owned.data(), RamSize) ||
            !readBytes(m_scratch.data(), ScratchSize))
            return false;

        m_hwFlat = hwFlat;
        m_sifFlat = sifFlat;
        m_hardwareFallback = std::move(fallback);
        m_allocations = std::move(allocations);
        m_heapCursor = heapCursor;
        m_interruptStatus = interruptStatus;
        m_interruptMask = interruptMask;
        m_interruptControl = interruptControl & 1u;
        m_hasDmaStart = (hasDmaStart != 0u);
        m_dmaStart.irq = static_cast<int>(dmaIrq);
        m_dmaStart.delayCycles = dmaDelayCycles;
        invalidateCodeGen();

        offset = cursor;
        return true;
    }
}
