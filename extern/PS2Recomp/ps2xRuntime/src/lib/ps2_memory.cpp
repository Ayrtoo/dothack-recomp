#include "runtime/ps2_memory.h"
#include "runtime/ps2_address.h"
#include "runtime/ps2_save_state.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include <atomic>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <chrono>
#include <cstdlib>
std::atomic<uint64_t> g_profDmaUs{0};
#include <string>
#include <vector>
#include <cstdio>
#include <memory>
#include <mutex>

namespace
{
    struct MemHotState
    {
        const PS2Memory *mem = nullptr;
        bool gifFqcDirty = false;
        uint8_t activeTimerMask = 0u;
    };
    std::mutex g_memHotMutex;
    std::vector<std::unique_ptr<MemHotState>> g_memHots;
    thread_local const PS2Memory *t_lastHotMem = nullptr;
    thread_local MemHotState *t_lastHotState = nullptr;

    MemHotState *getMemHot(const PS2Memory *mem) noexcept
    {
        if (t_lastHotMem == mem && t_lastHotState)
            return t_lastHotState;
        std::lock_guard<std::mutex> lock(g_memHotMutex);
        for (const auto &ptr : g_memHots)
        {
            if (ptr->mem == mem)
            {
                t_lastHotMem = mem;
                t_lastHotState = ptr.get();
                return t_lastHotState;
            }
        }
        auto ptr = std::make_unique<MemHotState>();
        ptr->mem = mem;
        MemHotState *raw = ptr.get();
        g_memHots.push_back(std::move(ptr));
        t_lastHotMem = mem;
        t_lastHotState = raw;
        return raw;
    }

    thread_local const PS2Memory *t_schedSyncMem = nullptr;
    thread_local void *t_schedSyncCtx = nullptr;
    thread_local void (*t_schedSyncFn)(void *, bool forceNextOnly) = nullptr;

    inline bool isEnvFlagEnabled(const char *name) noexcept
    {
        const char *v = std::getenv(name);
        return v && v[0] != '\0' && v[0] != '0';
    }
}

void ps2SetThreadSchedulerSync(const PS2Memory *mem, void *ctx, void (*syncFn)(void *, bool forceNextOnly)) noexcept
{
    t_schedSyncMem = mem;
    t_schedSyncCtx = ctx;
    t_schedSyncFn = syncFn;
}

namespace
{
#if defined(_MSC_VER)
    [[noreturn]] __declspec(noinline) void throwBoundsError(const char *op, uint32_t address)
    {
        throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
    }

    [[noreturn]] __declspec(noinline) void throwAlignError(const char *msg, uint32_t address)
    {
        throw std::runtime_error(std::string(msg) + std::to_string(address));
    }

    [[noreturn]] __declspec(noinline) void throwTlbMiss(uint32_t address)
    {
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(address));
    }
#else
    [[noreturn]] void throwBoundsError(const char *op, uint32_t address)
    {
        throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
    }

    [[noreturn]] void throwAlignError(const char *msg, uint32_t address)
    {
        throw std::runtime_error(std::string(msg) + std::to_string(address));
    }

    [[noreturn]] void throwTlbMiss(uint32_t address)
    {
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(address));
    }
#endif

    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize)) [[unlikely]]
        {
            throwBoundsError(op, address);
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFFFu);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
    clearIoRegs();
}

PS2Memory::~PS2Memory()
{
    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
        m_hasCompletedDmacCauses.store(false, std::memory_order_release);
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM
        m_rdram = new uint8_t[ramSize];
        std::memset(m_rdram, 0, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        clearIoRegs();
        m_chainBufPool.clear();

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
    MemHotState *hot = getMemHot(this);
    hot->gifFqcDirty = false;
    hot->activeTimerMask = 0u;
}

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }

    MemHotState *hot = getMemHot(this);
    if (!hot->gifFqcDirty && hot->activeTimerMask == 0u)
    {
        return 0u;
    }

    if (hot->gifFqcDirty)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        if (hasIoReg(kGifStat))
            setIoReg(kGifStat, getIoRegZero(kGifStat) & ~kGifFqcMask);
        hot->gifFqcDirty = false;
    }

    uint32_t interruptMask = 0u;
    for (uint32_t tMask = hot->activeTimerMask; tMask != 0u; tMask &= (tMask - 1u))
    {
        size_t index = 0u;
        uint32_t tmpM = tMask;
        while ((tmpM & 1u) == 0u) { tmpM >>= 1u; ++index; }
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        uint64_t ticks = 0u;
        if (eeCycles < kEeClockHz)
        {
            const uint64_t scaled = eeCycles * clockHz + timer.clockRemainder;
            if (scaled < kEeClockHz)
            {
                timer.clockRemainder = scaled;
                continue;
            }
            ticks = scaled / kEeClockHz;
            timer.clockRemainder = scaled % kEeClockHz;
        }
        else
        {
            const uint64_t wholeSeconds = eeCycles / kEeClockHz;
            const uint64_t remainingCycles = eeCycles % kEeClockHz;
            const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
            ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
            timer.clockRemainder = scaled % kEeClockHz;
        }
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    if (getMemHot(this)->activeTimerMask == 0u)
    {
        return std::numeric_limits<uint64_t>::max();
    }
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

static inline bool tryTranslateNonTlbAddress(uint32_t virtualAddress, uint32_t &physOut) noexcept
{
    if (ps2IsScratchpadAddress(virtualAddress))
    {
        physOut = ps2ScratchpadOffset(virtualAddress);
        return true;
    }

    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        physOut = virtualAddress & PS2_RAM_MASK;
        return true;
    }

    if (virtualAddress < 0x80000000u)
    {
        physOut = virtualAddress;
        return true;
    }

    if (Ps2IsKseg01Address(virtualAddress))
    {
        physOut = Ps2DirectMappedPhysicalAddress(virtualAddress);
        return true;
    }

    return false;
}

bool PS2Memory::tryTranslateAddress(uint32_t virtualAddress, uint32_t &physOut) const noexcept
{
    if (tryTranslateNonTlbAddress(virtualAddress, physOut))
    {
        return true;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    physOut = physBase | (virtualAddress & pageOffsetMask);
                    return true;
                }
            }
        }
        return false;
    }

    physOut = virtualAddress;
    return true;
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    uint32_t phys = 0u;
    if (tryTranslateNonTlbAddress(virtualAddress, phys)) [[likely]]
    {
        return phys;
    }
    if (tryTranslateAddress(virtualAddress, phys))
    {
        return phys;
    }
    throwTlbMiss(virtualAddress);
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

bool PS2Memory::tryRead8(uint32_t address, uint8_t &out) noexcept
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (scratch)
    {
        out = m_scratchpad[physAddr];
        return true;
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        out = m_rdram[physAddr];
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        out = vuMem[vuOffset];
        return true;
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3u;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3u) * 8u;
        out = static_cast<uint8_t>((value >> shift) & 0xFFu);
        return true;
    }

    out = 0u;
    return true;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    uint8_t out = 0u;
    if (!tryRead8(address, out)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
    return out;
}

bool PS2Memory::tryRead16(uint32_t address, uint16_t &out) noexcept
{
    if (address & 1u) [[unlikely]]
    {
        return false;
    }

    if (isScratchpad(address))
    {
        std::memcpy(&out, m_scratchpad + ps2ScratchpadOffset(address), sizeof(out));
        return true;
    }

    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (physAddr < PS2_RAM_SIZE)
    {
        std::memcpy(&out, m_rdram + physAddr, sizeof(out));
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        std::memcpy(&out, vuMem + vuOffset, sizeof(out));
        return true;
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3u;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2u) * 8u;
        out = static_cast<uint16_t>((value >> shift) & 0xFFFFu);
        return true;
    }

    out = 0u;
    return true;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    if (address & 1u) [[unlikely]]
    {
        throwAlignError("Unaligned 16-bit read at address: 0x", address);
    }
    uint16_t out = 0u;
    if (!tryRead16(address, out)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
    return out;
}

bool PS2Memory::tryRead32(uint32_t address, uint32_t &out) noexcept
{
    if (address & 3u) [[unlikely]]
    {
        return false;
    }

    if (isScratchpad(address))
    {
        std::memcpy(&out, m_scratchpad + ps2ScratchpadOffset(address), sizeof(out));
        return true;
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            out = static_cast<uint32_t>(val >> (off * 8u));
            return true;
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
        {
            out = 0u;
            return true;
        }
        uint64_t val = *reg;
        out = static_cast<uint32_t>(val >> (off * 8u));
        return true;
    }

    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (physAddr < PS2_RAM_SIZE)
    {
        std::memcpy(&out, m_rdram + physAddr, sizeof(out));
        return true;
    }
    if (isIoRegister(physAddr))
    {
        out = readIORegister(physAddr);
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        std::memcpy(&out, vuMem + vuOffset, sizeof(out));
        return true;
    }

    out = 0u;
    return true;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (address & 3u) [[unlikely]]
    {
        throwAlignError("Unaligned 32-bit read at address: 0x", address);
    }
    uint32_t out = 0u;
    if (!tryRead32(address, out)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
    return out;
}

bool PS2Memory::tryRead64(uint32_t address, uint64_t &out) noexcept
{
    if (address & 7u) [[unlikely]]
    {
        return false;
    }

    if (isScratchpad(address))
    {
        std::memcpy(&out, m_scratchpad + ps2ScratchpadOffset(address), sizeof(out));
        return true;
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            out = gs_regs.csr.load();
            return true;
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        out = reg ? *reg : 0ull;
        return true;
    }

    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (physAddr < PS2_RAM_SIZE)
    {
        std::memcpy(&out, m_rdram + physAddr, sizeof(out));
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        std::memcpy(&out, vuMem + vuOffset, sizeof(out));
        return true;
    }

    if (isIoRegister(address))
    {
        uint32_t lo = getIoRegZero(address);
        uint32_t hi = getIoRegZero(address + 4u);
        out = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
        return true;
    }
    uint32_t lo = 0u;
    uint32_t hi = 0u;
    if (!tryRead32(address, lo) || !tryRead32(address + 4u, hi))
    {
        return false;
    }
    out = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    return true;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (address & 7u) [[unlikely]]
    {
        throwAlignError("Unaligned 64-bit read at address: 0x", address);
    }
    uint64_t out = 0ull;
    if (!tryRead64(address, out)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
    return out;
}

bool PS2Memory::tryRead128(uint32_t address, __m128i &out) noexcept
{
    if (address & 15u) [[unlikely]]
    {
        return false;
    }

    if (isScratchpad(address))
    {
        out = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&m_scratchpad[ps2ScratchpadOffset(address)]));
        return true;
    }

    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (physAddr < PS2_RAM_SIZE)
    {
        out = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&m_rdram[physAddr]));
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        out = _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
        return true;
    }

    out = _mm_setzero_si128();
    return true;
}

__m128i PS2Memory::read128(uint32_t address)
{
    if (address & 15u) [[unlikely]]
    {
        throwAlignError("Unaligned 128-bit read at address: 0x", address);
    }
    __m128i out = _mm_setzero_si128();
    if (!tryRead128(address, out)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
    return out;
}

bool PS2Memory::tryWrite8(uint32_t address, uint8_t value) noexcept
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
        return true;
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
        return true;
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3u;
        uint32_t shift = (physAddr & 3u) * 8u;
        uint32_t mask = ~(0xFFu << shift);
        uint32_t newValue = (getIoRegZero(regAddr) & mask) | (static_cast<uint32_t>(value) << shift);
        writeIORegister(regAddr, newValue);
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        vuMem[vuOffset] = value;
        if (vuMem == m_vu0Code)
            markVU0CodeModified();
        else if (vuMem == m_vu1Code)
            markVU1CodeModified();
        return true;
    }
    return true;
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    if (!tryWrite8(address, value)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
}

bool PS2Memory::tryWrite16(uint32_t address, uint16_t value) noexcept
{
    if (address & 1u) [[unlikely]]
    {
        return false;
    }

    if (isScratchpad(address))
    {
        std::memcpy(m_scratchpad + ps2ScratchpadOffset(address), &value, sizeof(value));
        return true;
    }

    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (physAddr < PS2_RAM_SIZE)
    {
        std::memcpy(m_rdram + physAddr, &value, sizeof(value));
        return true;
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3u;
        uint32_t shift = (physAddr & 2u) * 8u;
        uint32_t mask = ~(0xFFFFu << shift);
        uint32_t newValue = (getIoRegZero(regAddr) & mask) | (static_cast<uint32_t>(value) << shift);
        writeIORegister(regAddr, newValue);
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        std::memcpy(vuMem + vuOffset, &value, sizeof(value));
        if (vuMem == m_vu0Code)
            markVU0CodeModified();
        else if (vuMem == m_vu1Code)
            markVU1CodeModified();
        return true;
    }
    return true;
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    if (address & 1u) [[unlikely]]
    {
        throwAlignError("Unaligned 16-bit write at address: 0x", address);
    }
    if (!tryWrite16(address, value)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
}

bool PS2Memory::tryWrite32(uint32_t address, uint32_t value) noexcept
{
    if (address & 3u) [[unlikely]]
    {
        return false;
    }

    if (isScratchpad(address))
    {
        std::memcpy(m_scratchpad + ps2ScratchpadOffset(address), &value, sizeof(value));
        return true;
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8u);
            uint64_t newVal = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            *reg = newVal;
        }
        return true;
    }

    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (physAddr < PS2_RAM_SIZE)
    {
        if (!m_codeRegions.empty()) [[unlikely]]
            markModified(address, 4u);
        std::memcpy(m_rdram + physAddr, &value, sizeof(value));
        return true;
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        std::memcpy(vuMem + vuOffset, &value, sizeof(value));
        if (vuMem == m_vu0Code)
            markVU0CodeModified();
        else if (vuMem == m_vu1Code)
            markVU1CodeModified();
        return true;
    }
    return true;
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (address & 3u) [[unlikely]]
    {
        throwAlignError("Unaligned 32-bit write at address: 0x", address);
    }
    if (!tryWrite32(address, value)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
}

bool PS2Memory::tryWrite64(uint32_t address, uint64_t value) noexcept
{
    if (address & 7u) [[unlikely]]
    {
        return false;
    }

    if (isScratchpad(address))
    {
        std::memcpy(m_scratchpad + ps2ScratchpadOffset(address), &value, sizeof(value));
        return true;
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
        }
        return true;
    }

    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (physAddr < PS2_RAM_SIZE)
    {
        if (!m_codeRegions.empty()) [[unlikely]]
            markModified(address, 8u);
        std::memcpy(m_rdram + physAddr, &value, sizeof(value));
        return true;
    }
    if (isIoRegister(physAddr))
    {
        tryWrite32(address, static_cast<uint32_t>(value));
        tryWrite32(address + 4u, static_cast<uint32_t>(value >> 32));
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        std::memcpy(vuMem + vuOffset, &value, sizeof(value));
        if (vuMem == m_vu0Code)
            markVU0CodeModified();
        else if (vuMem == m_vu1Code)
            markVU1CodeModified();
        return true;
    }
    return true;
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (address & 7u) [[unlikely]]
    {
        throwAlignError("Unaligned 64-bit write at address: 0x", address);
    }
    if (!tryWrite64(address, value)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
}

bool PS2Memory::tryWrite128(uint32_t address, __m128i value) noexcept
{
    if (address & 15u) [[unlikely]]
    {
        return false;
    }

    const bool scratch = isScratchpad(address);
    if (scratch)
    {
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[ps2ScratchpadOffset(address)]), value);
        return true;
    }

    uint32_t physAddr = 0u;
    if (!tryTranslateNonTlbAddress(address, physAddr) && !tryTranslateAddress(address, physAddr)) [[unlikely]]
    {
        return false;
    }

    if (physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return true;
    }
    if (physAddr == 0x10005000u) // VIF1_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return true;
    }

    if (physAddr < PS2_RAM_SIZE)
    {
        if (!m_codeRegions.empty()) [[unlikely]]
            markModified(address, 16u);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
        return true;
    }
    if (isIoRegister(physAddr))
    {
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);
        tryWrite64(address, lo);
        tryWrite64(address + 8u, hi);
        return true;
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
        if (vuMem == m_vu0Code)
            markVU0CodeModified();
        else if (vuMem == m_vu1Code)
            markVU1CodeModified();
        return true;
    }
    return true;
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (address & 15u) [[unlikely]]
    {
        throwAlignError("Unaligned 128-bit write at address: 0x", address);
    }
    if (!tryWrite128(address, value)) [[unlikely]]
    {
        throwTlbMiss(address);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    // INTC_STAT (0x1000F000) is a write-one-to-clear status register.
    // Software acknowledges an asserted interrupt by writing a 1 to its bit.
    if (address == 0x1000F000u)
    {
        static unsigned long long dothackBoot78IntcAckTrace = 0ull;

        const uint32_t before = getIoRegZero(address);

        const uint32_t after = before & ~value;

        setIoReg(address, after);

        static const bool s_verboseIntcW1c = isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");
        if (s_verboseIntcW1c && dothackBoot78IntcAckTrace < 32ull)
        {
            ++dothackBoot78IntcAckTrace;

            std::fprintf(
                stderr,
                "[dothack:intc-w1c] n=%llu write=0x%08x before=0x%08x after=0x%08x\n",
                dothackBoot78IntcAckTrace,
                value,
                before,
                after);
            std::fflush(stderr);
        }

        return true;
    }

    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        if (t_schedSyncMem == this && t_schedSyncFn)
            t_schedSyncFn(t_schedSyncCtx, false);
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            MemHotState *hot = getMemHot(this);
            if ((timer.mode & kEeTimerModeCue) != 0u)
                hot->activeTimerMask |= static_cast<uint8_t>(1u << timerIndex);
            else
                hot->activeTimerMask &= static_cast<uint8_t>(~(1u << timerIndex));
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        if (t_schedSyncMem == this && t_schedSyncFn)
            t_schedSyncFn(t_schedSyncCtx, true);
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        setIoReg(address, value);
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        if (address == 0x10002010)
        {
            setIoReg(address, value & ~(1u << 31));
            if (value & (1u << 30))
            {
                setIoReg(0x10002000, 0);
                setIoReg(0x10002020, 0);
                setIoReg(0x10002030, 0);
            }
        }
        else
        {
            setIoReg(address, value);
        }
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = getIoRegZero(address);
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        setIoReg(address, next);
        return true;
    }

    setIoReg(address, value);

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            startChannelDmaFromChcr(address, value);
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
void PS2Memory::startChannelDmaFromChcr(uint32_t address, uint32_t value)
{
    const bool dmacHasCtrl = hasIoReg(0x1000E000u);
    const uint32_t dctrlVal = dmacHasCtrl ? getIoRegZero(0x1000E000u) : 0u;
    const bool dmacEnabled = !dmacHasCtrl || ((dctrlVal & 0x1u) != 0u);

            static const bool s_verboseVifHead = isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");
            if (s_verboseVifHead && address == 0x10009000u)
            {
                static uint32_t vif1StartCount = 0;
                ++vif1StartCount;

                const uint32_t tadr = getIoRegZero(0x10009030u);

                // Log the first few starts, then periodically so we can see
                // whether the game's VIF1 chain changes later during boot.
                const bool shouldLog =
                    vif1StartCount <= 10u ||
                    (vif1StartCount % 120u) == 0u;

                if (shouldLog)
                {
                    const uint32_t dctrl = dmacHasCtrl ? dctrlVal : 0xFFFFFFFFu;

                    RUNTIME_LOG(
                        "[vif1:dma-start]"
                        << " n=" << std::dec << vif1StartCount
                        << " chcr=0x" << std::hex << value
                        << " dctrl=0x" << dctrl
                        << " madr=0x" << getIoRegZero(0x10009010u)
                        << " qwc=0x" << getIoRegZero(0x10009020u)
                        << " tadr=0x" << tadr
                        << " enabled=" << std::dec << (dmacEnabled ? 1 : 0)
                        << std::endl);

                    uint32_t phys = 0u;
                    const bool scratch = isScratchpad(tadr);
                    if (tryTranslateAddress(tadr, phys))
                    {
                        const uint8_t *base = scratch ? m_scratchpad : m_rdram;
                        const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        if (base != nullptr &&
                            phys < limit &&
                            64u <= (limit - phys))
                        {
                            std::fprintf(
                                stderr,
                                "[vif1:head] n=%u tadr=0x%08x",
                                vif1StartCount,
                                tadr);

                            for (uint32_t i = 0; i < 64u; ++i)
                            {
                                std::fprintf(
                                    stderr,
                                    " %02x",
                                    static_cast<unsigned>(base[phys + i]));
                            }

                            std::fprintf(stderr, "\n");
                        }
                        else
                        {
                            std::fprintf(
                                stderr,
                                "[vif1:head] n=%u invalid tadr=0x%08x phys=0x%08x\n",
                                vif1StartCount,
                                tadr,
                                phys);
                        }
                    }
                    else
                    {
                        std::fprintf(
                            stderr,
                            "[vif1:head] n=%u translate failed tadr=0x%08x\n",
                            vif1StartCount,
                            tadr);
                    }
                }
            }

            if (!dmacEnabled)
            {
                return;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = getIoRegZero(channelBase + 0x10);
            const uint32_t qwc = getIoRegZero(channelBase + 0x20);
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(pt);
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = getIoRegZero(channelBase + 0x30);
                    uint32_t asr0 = getIoRegZero(channelBase + 0x40);
                    uint32_t asr1 = getIoRegZero(channelBase + 0x50);
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    const bool vifChannel = (channelBase == 0x10009000u || channelBase == 0x10008000u);
                    struct VifChainStaging
                    {
                        std::unique_ptr<uint8_t[]> data;
                        size_t size = 0;
                        size_t cap = 0;
                        bool inUse = false;

#if defined(_MSC_VER)
                        __declspec(noinline)
#elif defined(__GNUC__)
                        __attribute__((noinline))
#endif
                        void grow(size_t needed)
                        {
                            size_t newCap = cap ? cap : 65536u;
                            while (newCap < needed)
                                newCap *= 2u;
                            auto next = std::make_unique<uint8_t[]>(newCap);
                            if (size > 0u)
                                std::memcpy(next.get(), data.get(), size);
                            data = std::move(next);
                            cap = newCap;
                        }

                        inline void append(const uint8_t *src, size_t len)
                        {
                            const size_t needed = size + len;
                            if (needed > cap)
                                grow(needed);
                            std::memcpy(data.get() + size, src, len);
                            size = needed;
                        }
                    };
                    struct StagingInUseGuard
                    {
                        bool &flag;
                        bool armed;
                        explicit StagingInUseGuard(bool &f, bool a) noexcept : flag(f), armed(a)
                        {
                            if (armed)
                                flag = true;
                        }
                        ~StagingInUseGuard()
                        {
                            if (armed)
                                flag = false;
                        }
                    };
                    static thread_local VifChainStaging s_vifStaging;
                    const bool canUseVifStaging =
                        vifChannel && !s_verboseVifHead && !s_vifStaging.inUse &&
                        m_pendingGifTransfers.empty() && m_pendingVif0Transfers.empty() &&
                        (channelBase == 0x10008000u || m_pendingVif1Transfers.empty());
                    StagingInUseGuard vifStagingGuard(s_vifStaging.inUse, canUseVifStaging);
                    if (canUseVifStaging)
                        s_vifStaging.size = 0u;

                    const int kMaxChainTags = 65536;
                    std::vector<uint8_t> chainBuf;
                    bool hasChainBuf = false;
                    auto ensureChainBuf = [&]() -> std::vector<uint8_t> &
                    {
                        if (!hasChainBuf)
                        {
                            chainBuf = acquireChainBuf();
                            hasChainBuf = true;
                        }
                        return chainBuf;
                    };
                    const uint8_t *directDmaPtr = nullptr;
                    uint32_t directDmaSize = 0u;

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        if (!tryTranslateAddress(srcAddr, src))
                        {
                            return;
                        }
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        if (canUseVifStaging)
                        {
                            while (bytes > 0)
                            {
                                if (src >= maxSz2)
                                    src = 0;
                                uint32_t chunk = bytes;
                                if (src + chunk > maxSz2)
                                    chunk = maxSz2 - src;
                                if (chunk == 0)
                                    break;
                                s_vifStaging.append(base2 + src, chunk);
                                bytes -= chunk;
                                src += chunk;
                            }
                            return;
                        }

                        std::vector<uint8_t> &buf = ensureChainBuf();
                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            buf.insert(buf.end(), base2 + src, base2 + src + chunk);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    int tagsProcessed = 0;
                    bool chainTagCapHit = false;
                    uint32_t lastMadr = madr;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;
                    const uint32_t startTagAddr = tagAddr;
                    const uint32_t startChcr = chcr;
                    const char *breakReason = "unknown";
                    const bool recordTrace = false;

                    while (true)
                    {
                        if (tagsProcessed >= kMaxChainTags)
                        {
                            chainTagCapHit = true;
                            breakReason = "cap";
                            break;
                        }
                        const uint32_t currentTagAddr = tagAddr;
                        const bool tagInSPR = isScratchpad(tagAddr);
                        uint32_t physTag = 0;
                        if (!tryTranslateAddress(tagAddr, physTag))
                        {
                            breakReason = "translateCatch";
                            break;
                        }
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (physTag + 16 > tagMax)
                        {
                            breakReason = "bounds";
                            break;
                        }

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        const bool sprBit = ((tag >> 63) & 0x1ull) != 0ull;
                        uint32_t addr = static_cast<uint32_t>((tag >> 32) & 0x7FFFFFFF);
                        if (sprBit)
                            addr = 0x70000000u | (addr & 0x3FFFu);
                        const uint32_t aspBefore = asp;
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        if (channelBase == 0x10009000u)
{
    static uint32_t vif1TagLogCount = 0;

    if (vif1TagLogCount < 12u)
    {
        uint64_t tagHigh = 0;
        std::memcpy(&tagHigh, tp + 8, sizeof(tagHigh));

        RUNTIME_LOG(
            "[vif1:tag]"
            << " at=0x" << std::hex << currentTagAddr
            << " low=0x" << tag
            << " high=0x" << tagHigh
            << " id=" << std::dec << id
            << " qwc=" << tagQwc
            << " addr=0x" << std::hex << addr
            << std::dec
            << std::endl);

        ++vif1TagLogCount;
    }
}

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }
                        lastMadr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;

                        if (!hasChainBuf && (!canUseVifStaging || s_vifStaging.size == 0u) && tagsProcessed == 1 && endChain && !s_verboseVifHead)
                        {
                            if (!vifChannel && hasPayload)
                            {
                                enqueueTransfer(dataAddr, tagQwc);
                                if (std::strcmp(breakReason, "unknown") == 0)
                                    breakReason = (id == 0) ? "refe" : (id == 6) ? "retAsp0" : (id == 7) ? "end" : "otherEnd";
                                break;
                            }
                            if (vifChannel && id == 7u &&
                                m_pendingGifTransfers.empty() && m_pendingVif0Transfers.empty() &&
                                (channelBase == 0x10008000u || m_pendingVif1Transfers.empty()))
                            {
                                const uint64_t endTotal64 = 8ull + static_cast<uint64_t>(tagQwc) * 16ull;
                                if (physTag + 8ull + endTotal64 <= tagMax && endTotal64 <= 0xFFFFFFFFull)
                                {
                                    directDmaPtr = tagBase + physTag + 8u;
                                    directDmaSize = static_cast<uint32_t>(endTotal64);
                                    if (std::strcmp(breakReason, "unknown") == 0)
                                        breakReason = "end";
                                    break;
                                }
                            }
                        }

                        if (vifChannel)
                        {
                            // A VIF chain tag's upper quadword holds two embedded vifcodes (for
                            // example STCYCL+UNPACK, or a DIRECT header). Hardware transfers it
                            // for every tag id when CHCR.TTE is set, regardless of where the
                            // tag's own payload lives, so append it unconditionally. physTag and
                            // tagBase were translated and the +16 bound validated at the top of
                            // the loop, so no re-translation is needed here.
                            if (canUseVifStaging)
                            {
                                s_vifStaging.append(tagBase + physTag + 8u, 8u);
                            }
                            else
                            {
                                std::vector<uint8_t> &buf = ensureChainBuf();
                                buf.insert(buf.end(),
                                           tagBase + physTag + 8u, tagBase + physTag + 16u);
                            }
                        }

                        if (hasPayload)
                            appendData(dataAddr, tagQwc);
                        if (irq && tieEnabled)
                        {
                            endChain = true;
                            breakReason = "irqTie";
                        }
                        if (endChain)
                        {
                            if (std::strcmp(breakReason, "unknown") == 0)
                                breakReason = (id == 0) ? "refe" : (id == 6) ? "retAsp0" : (id == 7) ? "end" : "otherEnd";
                            break;
                        }
                    }

                    if (chainTagCapHit)
                    {
                        static bool s_vifChainTagCapWarned = false;
                        if (!s_vifChainTagCapWarned)
                        {
                            s_vifChainTagCapWarned = true;
                            std::cerr << "PS2Memory: DMA chain walker hit the " << kMaxChainTags
                                      << "-tag cap; truncating the chain to guard against a "
                                         "self-referential NEXT tag hanging the walker."
                                      << std::endl;
                        }
                    }

                    setIoReg(channelBase + 0x10, lastMadr);
                    setIoReg(channelBase + 0x20, 0u);
                    setIoReg(channelBase + 0x30, tagAddr);
                    setIoReg(channelBase + 0x40, asr0);
                    setIoReg(channelBase + 0x50, asr1);
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    setIoReg(channelBase + 0x00, chcr);

                    if (s_verboseVifHead && channelBase == 0x10009000u)
                    {
                        static uint32_t vif1ChainLogCount = 0;
                        if (vif1ChainLogCount < 4u)
                        {
                            RUNTIME_LOG(
                                "[vif1:chain]"
                                << " bytes=" << chainBuf.size()
                                << " tags=" << tagsProcessed
                                << std::endl);

                            ++vif1ChainLogCount;
                        }

                        static uint32_t vif1ChainHashCount = 0;
                        ++vif1ChainHashCount;

                        const bool shouldLog =
                            vif1ChainHashCount <= 10u ||
                            (vif1ChainHashCount % 120u) == 0u;

                        if (shouldLog)
                        {
                            uint64_t hash = 14695981039346656037ull;
                            for (uint8_t byte : chainBuf)
                            {
                                hash ^= static_cast<uint64_t>(byte);
                                hash *= 1099511628211ull;
                            }

                            RUNTIME_LOG(
                                "[vif1:chain-hash]"
                                << " n=" << std::dec << vif1ChainHashCount
                                << " bytes=" << chainBuf.size()
                                << " tags=" << tagsProcessed
                                << " fnv1a=0x" << std::hex << hash
                                << std::dec
                                << std::endl);
                        }
                    }

                    const uint8_t *immPtr = directDmaPtr;
                    uint32_t immSize = directDmaSize;
                    if (immPtr == nullptr && canUseVifStaging && s_vifStaging.size > 0u && s_vifStaging.size <= 0xFFFFFFFFull)
                    {
                        immPtr = s_vifStaging.data.get();
                        immSize = static_cast<uint32_t>(s_vifStaging.size);
                    }
                    if (immPtr != nullptr)
                    {
                        if (channelBase == 0x10009000u)
                            processVIF1Data(immPtr, immSize);
                        else
                            processVIF0Data(immPtr, immSize);
                        if (m_gifArbiter)
                            m_gifArbiter->drain();
                        const uint32_t chanBit = (channelBase == 0x10009000u) ? 1u : 0u;
                        static constexpr uint32_t D_STAT = 0x1000E010u;
                        uint32_t dstat = getIoRegZero(D_STAT) | (1u << chanBit);
                        if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)
                            dstat |= (1u << 31);
                        else
                            dstat &= ~(1u << 31);
                        setIoReg(D_STAT, dstat);
                        queueCompletedDmacCause(chanBit);
                        setIoReg(channelBase + 0x00, chcr & ~0x100u);
                        setIoReg(channelBase + 0x20, 0u);
                        if (!m_pendingGifTransfers.empty() || !m_pendingVif1Transfers.empty() || !m_pendingVif0Transfers.empty())
                            processPendingTransfers();
                        return;
                    }
                    else if (hasChainBuf && !chainBuf.empty())
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            m_pendingVif1Transfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    else if (hasChainBuf)
                    {
                        releaseChainBuf(chainBuf);
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    if (mode != 0u)
        return false;

    const uint32_t qwc = getIoRegZero(channelBase + 0x20u) & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = getIoRegZero(channelBase + 0x10u) & 0x7FFFFFF0u;
    const uint32_t originalSadr = getIoRegZero(channelBase + 0x80u) & 0x3FF0u;

    uint32_t mainOffset = 0u;
    if (!tryTranslateAddress(originalMadr, mainOffset))
    {
        return false;
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    const bool fromScratchpad = channelBase == kSprFromChannel;
    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    setIoReg(channelBase + 0x10u, (originalMadr + byteCount) & 0x7FFFFFF0u);
    setIoReg(channelBase + 0x20u, 0u);
    setIoReg(channelBase + 0x80u, (originalSadr + byteCount) & 0x3FF0u);
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    setIoReg(channelBase, getIoRegZero(channelBase) & ~0x100u);

    uint32_t dstat = getIoRegZero(kDStat);
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    setIoReg(kDStat, dstat);
    queueCompletedDmacCause(cause);
}

void PS2Memory::processPendingTransfers()
{
    static const bool s_profDma = isEnvFlagEnabled("DOTHACK_PROFILE");
    const auto dmaT0 = s_profDma ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct DmaProfGuard
    {
        bool enabled;
        std::chrono::steady_clock::time_point t0;
        ~DmaProfGuard()
        {
            if (enabled)
            {
                const auto t1 = std::chrono::steady_clock::now();
                g_profDmaUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
            }
        }
    } dmaProfGuard{s_profDma, dmaT0};
    const bool hadGif = !m_pendingGifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        const uint32_t gifStat = (getIoRegZero(kGifStat) & ~kGifFqcMask) | (observedGifQwc << 24u);
        setIoReg(kGifStat, gifStat);
        getMemHot(this)->gifFqcDirty = true;
        if (t_schedSyncMem == this && t_schedSyncFn)
            t_schedSyncFn(t_schedSyncCtx, true);
    }

    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
            releaseChainBuf(p.chainData);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            if (!tryTranslateAddress(p.srcAddr, srcPhys))
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingGifTransfers.clear();

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
            releaseChainBuf(p.chainData);
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            if (!tryTranslateAddress(p.srcAddr, srcPhys))
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif0Transfers.clear();

    const bool hadVif1 = !m_pendingVif1Transfers.empty();
    for (auto &p : m_pendingVif1Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
            releaseChainBuf(p.chainData);
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            if (!tryTranslateAddress(p.srcAddr, srcPhys))
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif1Transfers.clear();

    if (m_gifArbiter)
        m_gifArbiter->drain();

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = getIoRegZero(D_STAT);
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        setIoReg(D_STAT, dstat);
    };

    if (hadGif)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        setIoReg(GIF_CHANNEL + 0x00, getIoRegZero(GIF_CHANNEL + 0x00) & ~0x100u);
        setIoReg(GIF_CHANNEL + 0x20, 0);
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        setIoReg(VIF0_CHANNEL + 0x00, getIoRegZero(VIF0_CHANNEL + 0x00) & ~0x100u);
        setIoReg(VIF0_CHANNEL + 0x20, 0);
    }
    if (hadVif1)
    {
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
        setIoReg(VIF1_CHANNEL + 0x00, getIoRegZero(VIF1_CHANNEL + 0x00) & ~0x100u);
        setIoReg(VIF1_CHANNEL + 0x20, 0);
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
    m_hasCompletedDmacCauses.store(true, std::memory_order_release);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    if (!m_hasCompletedDmacCauses.load(std::memory_order_acquire)) [[likely]]
        return {};
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    m_hasCompletedDmacCauses.store(false, std::memory_order_release);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (drainImmediately && m_gifPacketCallback && (!m_gifArbiter || m_gifArbiter->empty()))
    {
        m_gifPacketCallback(data, sizeBytes);
        return;
    }

    if (m_gifArbiter)
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    if (hasIoReg(D_CTRL) && ((getIoRegZero(D_CTRL) & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        const bool scratch = isScratchpad(guestAddr);
        uint32_t phys = 0u;
        if (!tryTranslateAddress(guestAddr, phys))
            return false;
        const uint8_t *base = scratch ? m_scratchpad : m_rdram;
        const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
        if (!base || phys > limit || bytes > limit - phys)
            return false;
        out = base + phys;
        return true;
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    setIoReg(GIF_CHANNEL + 0x30u, finalTadr);
    setIoReg(GIF_CHANNEL + 0x40u, 0u);
    setIoReg(GIF_CHANNEL + 0x50u, 0u);
    setIoReg(GIF_CHANNEL + 0x00u, ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u);
    setIoReg(GIF_CHANNEL + 0x20u, 0u);

    uint32_t dstat = getIoRegZero(D_STAT);
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    setIoReg(D_STAT, dstat);
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    if (hasIoReg(D_CTRL) && ((getIoRegZero(D_CTRL) & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        const bool scratch = isScratchpad(guestAddr);
        uint32_t phys = 0u;
        if (!tryTranslateAddress(guestAddr, phys))
            return false;
        const uint8_t *base = scratch ? m_scratchpad : m_rdram;
        const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
        if (!base || phys > limit || bytes > limit - phys)
            return false;
        out = base + phys;
        return true;
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    setIoReg(GIF_CHANNEL + 0x30u, tadr);
    setIoReg(GIF_CHANNEL + 0x40u, 0u);
    setIoReg(GIF_CHANNEL + 0x50u, 0u);
    setIoReg(GIF_CHANNEL + 0x00u, ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u);
    setIoReg(GIF_CHANNEL + 0x20u, 0u);

    uint32_t dstat = getIoRegZero(D_STAT);
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    setIoReg(D_STAT, dstat);
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

void PS2Memory::raiseIntcStat(uint32_t cause)
{
    if (cause >= 32u)
    {
        return;
    }

    static unsigned long long dothackBoot78IntcRaiseTrace = 0ull;

    constexpr uint32_t INTC_STAT = 0x1000F000u;

    const uint32_t before = getIoRegZero(INTC_STAT);

    const uint32_t after = before | (1u << cause);

    setIoReg(INTC_STAT, after);

    static const bool s_verboseIntc = isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");
    if (s_verboseIntc && dothackBoot78IntcRaiseTrace < 32ull)
    {
        ++dothackBoot78IntcRaiseTrace;

        std::fprintf(
            stderr,
            "[dothack:intc-raise] n=%llu cause=%u before=0x%08x after=0x%08x\n",
            dothackBoot78IntcRaiseTrace,
            cause,
            before,
            after);
        std::fflush(stderr);
    }
}


uint32_t PS2Memory::readIORegister(uint32_t address)
{
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        if (t_schedSyncMem == this && t_schedSyncFn)
            t_schedSyncFn(t_schedSyncCtx, false);
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        uint32_t val = 0;
        switch (address)
        {
        case 0x10002000:
            val = getIoRegZero(address);
            break;
        case 0x10002010:
            val = getIoRegZero(address) & ~(1u << 31);
            break;
        case 0x10002020:
        case 0x10002030:
            val = getIoRegZero(address);
            break;
        default:
            val = 0;
            break;
        }
        return val;
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = getIoRegZero(address);
        const uint32_t mode = getIoRegZero(0x10003010u);
        const uint32_t ctrl = getIoRegZero(0x10003000u);

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            if ((address & 0xFF) == 0x00)
            {
                uint32_t channelStatus = getIoRegZero(address) & ~0x100u;
                setIoReg(address, channelStatus);
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    return getIoRegZero(address);
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}

void PS2Memory::saveState(std::vector<uint8_t> &out) const
{
    ps2_savestate::BinaryWriter w(out);

    constexpr uint32_t kVersion = 1u;
    w.writePod(kVersion);

    w.writeBool(m_seenGifCopy);
    w.writeBool(m_path3Masked);
    w.writePod(m_vif1PendingPath2ImageQwc);
    w.writeBool(m_vif1PendingPath2DirectHl);

    const MemHotState *hot = getMemHot(this);
    w.writeBool(hot ? hot->gifFqcDirty : false);

    w.writePod(m_dmaStartCount.load(std::memory_order_relaxed));
    w.writePod(m_gifCopyCount.load(std::memory_order_relaxed));
    w.writePod(m_gsWriteCount.load(std::memory_order_relaxed));
    w.writePod(m_vifWriteCount.load(std::memory_order_relaxed));

    for (const EeTimer &t : m_eeTimers)
    {
        w.writePod(t.count);
        w.writePod(t.mode);
        w.writePod(t.compare);
        w.writePod(t.hold);
        w.writePod(t.clockRemainder);
    }

    w.writePod(gs_regs.pmode);
    w.writePod(gs_regs.smode1);
    w.writePod(gs_regs.smode2);
    w.writePod(gs_regs.srfsh);
    w.writePod(gs_regs.synch1);
    w.writePod(gs_regs.synch2);
    w.writePod(gs_regs.syncv);
    w.writePod(gs_regs.dispfb1);
    w.writePod(gs_regs.display1);
    w.writePod(gs_regs.dispfb2);
    w.writePod(gs_regs.display2);
    w.writePod(gs_regs.extbuf);
    w.writePod(gs_regs.extdata);
    w.writePod(gs_regs.extwrite);
    w.writePod(gs_regs.bgcolor);
    w.writePod(gs_regs.csr.load(std::memory_order_relaxed));
    w.writePod(gs_regs.vsyncTick.load(std::memory_order_relaxed));
    w.writePod(gs_regs.imr);
    w.writePod(gs_regs.busdir);
    w.writePod(gs_regs.siglblid);

    w.writePod(vif0_regs);
    w.writePod(vif1_regs);
    w.writeBytes(dma_regs, sizeof(dma_regs));

    w.writePodVector(m_ioRegFlat);
    w.writePodVector(m_ioRegPresentBits);
    w.writeMap(m_ioRegisters, [&](const uint32_t &k, const uint32_t &v) {
        w.writePod(k);
        w.writePod(v);
    });

    w.writeSequence(m_tlbEntries, [&](const TLBEntry &e) {
        w.writePod(e.vpn);
        w.writePod(e.pfn);
        w.writePod(e.mask);
        w.writeBool(e.valid);
    });

    w.writeSequence(m_path3MaskedFifo, [&](const std::vector<uint8_t> &pkt) {
        w.writePodVector(pkt);
    });

    auto writePendingList = [&](const std::vector<PendingTransfer> &list) {
        w.writeSequence(list, [&](const PendingTransfer &pt) {
            w.writeBool(pt.fromScratchpad);
            w.writePod(pt.srcAddr);
            w.writePod(pt.qwc);
            w.writePodVector(pt.chainData);
        });
    };
    writePendingList(m_pendingGifTransfers);
    writePendingList(m_pendingVif0Transfers);
    writePendingList(m_pendingVif1Transfers);

    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        w.writePodVector(m_completedDmacCauses);
        w.writeBool(m_hasCompletedDmacCauses.load(std::memory_order_acquire));
    }

    w.writeSequence(m_codeRegions, [&](const CodeRegion &region) {
        w.writePod(region.start);
        w.writePod(region.end);
        const uint32_t bitCount = static_cast<uint32_t>(region.modified.size());
        w.writePod(bitCount);
        const size_t byteCount = (static_cast<size_t>(bitCount) + 7u) / 8u;
        std::vector<uint8_t> packed(byteCount, 0u);
        for (uint32_t i = 0u; i < bitCount; ++i)
        {
            if (region.modified[i])
                packed[i >> 3u] |= static_cast<uint8_t>(1u << (i & 7u));
        }
        if (byteCount != 0u)
            w.writeBytes(packed.data(), byteCount);
    });

    // Bulk memory buffers LAST so loadState validates all metadata and exact byte counts
    // before touching live RDRAM / VRAM / Scratchpad / VU memory.
    constexpr uint32_t kIopRamSize = 2u * 1024u * 1024u;
    const uint32_t iopRamBytes = iop_ram ? kIopRamSize : 0u;
    w.writePod(iopRamBytes);

    w.writeBytes(m_rdram, PS2_RAM_SIZE);
    w.writeBytes(m_scratchpad, PS2_SCRATCHPAD_SIZE);
    w.writeBytes(m_gsVRAM, PS2_GS_VRAM_SIZE);
    w.writeBytes(m_vu0Code, PS2_VU0_CODE_SIZE);
    w.writeBytes(m_vu0Data, PS2_VU0_DATA_SIZE);
    w.writeBytes(m_vu1Code, PS2_VU1_CODE_SIZE);
    w.writeBytes(m_vu1Data, PS2_VU1_DATA_SIZE);
    if (iopRamBytes != 0u)
        w.writeBytes(iop_ram, iopRamBytes);
}

bool PS2Memory::loadState(const uint8_t *data, size_t size, size_t &offset)
{
    if (!m_rdram || !m_scratchpad || !m_gsVRAM || !m_vu0Code || !m_vu0Data || !m_vu1Code || !m_vu1Data)
        return false;

    ps2_savestate::BinaryReader r(data, size, offset);

    uint32_t version = 0u;
    if (!r.readPod(version) || version != 1u)
        return false;

    bool seenGifCopy = false;
    bool path3Masked = false;
    uint32_t vif1PendingPath2ImageQwc = 0u;
    bool vif1PendingPath2DirectHl = false;
    bool gifFqcDirty = false;
    uint64_t dmaStartCount = 0u;
    uint64_t gifCopyCount = 0u;
    uint64_t gsWriteCount = 0u;
    uint64_t vifWriteCount = 0u;
    if (!r.readBool(seenGifCopy) || !r.readBool(path3Masked) ||
        !r.readPod(vif1PendingPath2ImageQwc) || !r.readBool(vif1PendingPath2DirectHl) ||
        !r.readBool(gifFqcDirty) ||
        !r.readPod(dmaStartCount) || !r.readPod(gifCopyCount) ||
        !r.readPod(gsWriteCount) || !r.readPod(vifWriteCount))
        return false;

    std::array<EeTimer, 4> eeTimers{};
    for (EeTimer &t : eeTimers)
    {
        if (!r.readPod(t.count) || !r.readPod(t.mode) || !r.readPod(t.compare) ||
            !r.readPod(t.hold) || !r.readPod(t.clockRemainder))
            return false;
    }

    uint64_t gsVals[20]{};
    for (uint64_t &v : gsVals)
    {
        if (!r.readPod(v))
            return false;
    }

    VIFRegisters newVif0{};
    VIFRegisters newVif1{};
    DMARegisters newDma[10]{};
    if (!r.readPod(newVif0) || !r.readPod(newVif1) || !r.readBytes(newDma, sizeof(newDma)))
        return false;

    std::vector<uint32_t> ioRegFlat;
    std::vector<uint64_t> ioRegPresentBits;
    std::unordered_map<uint32_t, uint32_t> ioRegisters;
    if (!r.readPodVector(ioRegFlat, kIoRegWordCount) ||
        !r.readPodVector(ioRegPresentBits, kIoRegWordCount / 64u) ||
        !r.readMap(ioRegisters, [&](uint32_t &k, uint32_t &v) {
            return r.readPod(k) && r.readPod(v);
        }, 65536u))
        return false;

    if (!ioRegFlat.empty() && (ioRegFlat.size() != kIoRegWordCount || ioRegPresentBits.size() != kIoRegWordCount / 64u))
        return false;

    std::vector<TLBEntry> tlbEntries;
    if (!r.readSequence(tlbEntries, [&](TLBEntry &e) {
            return r.readPod(e.vpn) && r.readPod(e.pfn) && r.readPod(e.mask) && r.readBool(e.valid);
        }, 256u))
        return false;

    std::vector<std::vector<uint8_t>> path3MaskedFifo;
    if (!r.readSequence(path3MaskedFifo, [&](std::vector<uint8_t> &pkt) {
            return r.readPodVector(pkt, 16u * 1024u * 1024u);
        }, 4096u))
        return false;

    auto readPendingList = [&](std::vector<PendingTransfer> &list) -> bool {
        return r.readSequence(list, [&](PendingTransfer &pt) {
            return r.readBool(pt.fromScratchpad) && r.readPod(pt.srcAddr) &&
                   r.readPod(pt.qwc) && r.readPodVector(pt.chainData, 32u * 1024u * 1024u);
        }, 4096u);
    };

    std::vector<PendingTransfer> pendingGif;
    std::vector<PendingTransfer> pendingVif0;
    std::vector<PendingTransfer> pendingVif1;
    if (!readPendingList(pendingGif) || !readPendingList(pendingVif0) || !readPendingList(pendingVif1))
        return false;

    std::vector<uint32_t> completedDmacCauses;
    bool hasCompletedDmac = false;
    if (!r.readPodVector(completedDmacCauses, 4096u) || !r.readBool(hasCompletedDmac))
        return false;

    std::vector<CodeRegion> codeRegions;
    if (!r.readSequence(codeRegions, [&](CodeRegion &region) {
            uint32_t bitCount = 0u;
            if (!r.readPod(region.start) || !r.readPod(region.end) || !r.readPod(bitCount))
                return false;
            if (bitCount > (PS2_RAM_SIZE / 4u))
                return false;
            const size_t byteCount = (static_cast<size_t>(bitCount) + 7u) / 8u;
            std::vector<uint8_t> packed(byteCount);
            if (byteCount != 0u && !r.readBytes(packed.data(), byteCount))
                return false;
            region.modified.assign(bitCount, false);
            for (uint32_t i = 0u; i < bitCount; ++i)
                region.modified[i] = ((packed[i >> 3u] & static_cast<uint8_t>(1u << (i & 7u))) != 0u);
            return true;
        }, 4096u))
        return false;

    constexpr uint32_t kIopRamSize = 2u * 1024u * 1024u;
    uint32_t iopRamBytes = 0u;
    if (!r.readPod(iopRamBytes))
        return false;
    if (iopRamBytes != 0u && (iopRamBytes != kIopRamSize || !iop_ram))
        return false;

    const size_t requiredBulk = static_cast<size_t>(PS2_RAM_SIZE) +
                                static_cast<size_t>(PS2_SCRATCHPAD_SIZE) +
                                static_cast<size_t>(PS2_GS_VRAM_SIZE) +
                                static_cast<size_t>(PS2_VU0_CODE_SIZE) +
                                static_cast<size_t>(PS2_VU0_DATA_SIZE) +
                                static_cast<size_t>(PS2_VU1_CODE_SIZE) +
                                static_cast<size_t>(PS2_VU1_DATA_SIZE) +
                                static_cast<size_t>(iopRamBytes);
    if (r.remaining() < requiredBulk)
        return false;

    // All metadata & sizes validated: commit atomically into existing buffers.
    if (!r.readBytes(m_rdram, PS2_RAM_SIZE) ||
        !r.readBytes(m_scratchpad, PS2_SCRATCHPAD_SIZE) ||
        !r.readBytes(m_gsVRAM, PS2_GS_VRAM_SIZE) ||
        !r.readBytes(m_vu0Code, PS2_VU0_CODE_SIZE) ||
        !r.readBytes(m_vu0Data, PS2_VU0_DATA_SIZE) ||
        !r.readBytes(m_vu1Code, PS2_VU1_CODE_SIZE) ||
        !r.readBytes(m_vu1Data, PS2_VU1_DATA_SIZE))
        return false;
    if (iopRamBytes != 0u)
    {
        if (!r.readBytes(iop_ram, iopRamBytes))
            return false;
    }

    m_seenGifCopy = seenGifCopy;
    m_path3Masked = path3Masked;
    m_vif1PendingPath2ImageQwc = vif1PendingPath2ImageQwc;
    m_vif1PendingPath2DirectHl = vif1PendingPath2DirectHl;
    m_dmaStartCount.store(dmaStartCount, std::memory_order_relaxed);
    m_gifCopyCount.store(gifCopyCount, std::memory_order_relaxed);
    m_gsWriteCount.store(gsWriteCount, std::memory_order_relaxed);
    m_vifWriteCount.store(vifWriteCount, std::memory_order_relaxed);

    m_eeTimers = eeTimers;

    gs_regs.pmode = gsVals[0];
    gs_regs.smode1 = gsVals[1];
    gs_regs.smode2 = gsVals[2];
    gs_regs.srfsh = gsVals[3];
    gs_regs.synch1 = gsVals[4];
    gs_regs.synch2 = gsVals[5];
    gs_regs.syncv = gsVals[6];
    gs_regs.dispfb1 = gsVals[7];
    gs_regs.display1 = gsVals[8];
    gs_regs.dispfb2 = gsVals[9];
    gs_regs.display2 = gsVals[10];
    gs_regs.extbuf = gsVals[11];
    gs_regs.extdata = gsVals[12];
    gs_regs.extwrite = gsVals[13];
    gs_regs.bgcolor = gsVals[14];
    gs_regs.csr.store(gsVals[15], std::memory_order_relaxed);
    gs_regs.vsyncTick.store(gsVals[16], std::memory_order_relaxed);
    gs_regs.imr = gsVals[17];
    gs_regs.busdir = gsVals[18];
    gs_regs.siglblid = gsVals[19];

    vif0_regs = newVif0;
    vif1_regs = newVif1;
    std::memcpy(dma_regs, newDma, sizeof(dma_regs));

    if (ioRegFlat.empty())
    {
        m_ioRegFlat.assign(kIoRegWordCount, 0u);
        m_ioRegPresentBits.assign(kIoRegWordCount / 64u, 0ull);
    }
    else
    {
        m_ioRegFlat = std::move(ioRegFlat);
        m_ioRegPresentBits = std::move(ioRegPresentBits);
    }
    m_ioRegisters = std::move(ioRegisters);
    m_tlbEntries = std::move(tlbEntries);
    m_path3MaskedFifo = std::move(path3MaskedFifo);
    m_pendingGifTransfers = std::move(pendingGif);
    m_pendingVif0Transfers = std::move(pendingVif0);
    m_pendingVif1Transfers = std::move(pendingVif1);
    m_codeRegions = std::move(codeRegions);
    m_directImagePacket.clear();

    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses = std::move(completedDmacCauses);
        const bool nonEmpty = !m_completedDmacCauses.empty() || hasCompletedDmac;
        m_hasCompletedDmacCauses.store(nonEmpty && !m_completedDmacCauses.empty(), std::memory_order_release);
    }

    // CRITICAL: recompute activeTimerMask from m_eeTimers[0..3] and restore gifFqcDirty!
    if (MemHotState *hot = getMemHot(this))
    {
        uint8_t activeTimerMask = 0u;
        for (size_t i = 0u; i < m_eeTimers.size(); ++i)
        {
            if ((m_eeTimers[i].mode & kEeTimerModeCue) != 0u)
                activeTimerMask |= static_cast<uint8_t>(1u << i);
        }
        hot->activeTimerMask = activeTimerMask;
        hot->gifFqcDirty = gifFqcDirty;
    }

    // CRITICAL: bump VU0/VU1 code generation counters so decoded/JIT caches invalidate!
    m_vu0CodeGeneration.fetch_add(1u, std::memory_order_relaxed);
    m_vu1CodeGeneration.fetch_add(1u, std::memory_order_relaxed);

    offset = r.offset();
    return true;
}
