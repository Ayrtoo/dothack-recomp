#include "iop_emulator.h"
#include "imports/iop_cdvd.h"
#include "core/iop_cpu.h"
#include "core/iop_jit.h"
#include "imports/iop_heaplib.h"
#include "imports/iop_imports.h"
#include "imports/iop_intrman.h"
#include "imports/iop_ioman.h"
#include "core/iop_kernel.h"
#include "imports/iop_loadcore.h"
#include "core/iop_memory.h"
#include "services/iop_module_loader.h"
#include "services/iop_rpc.h"
#include "imports/iop_stdio.h"
#include "imports/iop_sysclib.h"
#include "imports/iop_sysmem.h"
#include "imports/iop_timrman.h"
#include "imports/iop_vblank.h"
#include "iop_emulator_const.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <utility>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x2000u;
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr uint64_t kCdvdCompletionCycles = 128u;

        uint32_t physicalAddress(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        int32_t sign16(uint32_t value)
        {
            return static_cast<int16_t>(value & 0xFFFFu);
        }
    }

    class IopEmulator::Impl final : public IopGuestExecutor
    {
    public:
        using CpuState = IopCpuState;

        struct Module
        {
            int id = 0;
            std::string path;
            std::string name;
            uint32_t base = 0;
            uint32_t size = 0;
            uint32_t entry = 0;
            uint32_t gp = 0;
            bool resident = false;
        };

        struct GuestCallback
        {
            uint32_t function = 0;
            uint32_t gp = 0;
        };

        struct ScheduledGuestCallback
        {
            uint32_t function = 0u;
            uint32_t gp = 0u;
            uint32_t argument = 0u;
        };

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              timrman(),
              ioman(host, memory),
              cpuCore(memory),
              jit(memory),
              imports(memory),
              loadcore(memory, imports)
        {
            reset();
        }

        void reset()
        {
            memory.reset();
            kernel.reset();
            modules.clear();
            imports.reset();
            jit.reset();
            rpc.reset();
            cdvd.reset();
            intrman.reset();
            timrman.reset();
            ioman.reset();
            pendingDmaInterrupts.clear();
            nextDmaInterruptCycle = UINT64_MAX;
            pendingGuestCallbacks.clear();
            nextGuestCallbackCycle = UINT64_MAX;
            nextModuleId = 1;
            moduleCursor = kModuleLoadBase;
            totalCycles = 0;
            totalInstructions = 0;
            eeCycleCarry = 0;
            pendingRpcIopCycles = 0;
            lastSpu2SyncCycle = 0;
            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            callDepth = 0u;
            cachedIdle = false;
            cachedIdleUntil = 0u;
            secrMcCommandHandler = {};
            secrMcDevIdHandler = {};
            checkKelfPathCallback = {};
        }

        uint8_t read8(uint32_t address) const
        {
            return memory.read8(address);
        }

        uint16_t read16(uint32_t address) const
        {
            return memory.read16(address);
        }

        uint32_t read32(uint32_t address) const
        {
            return memory.read32(address);
        }

        void write8(uint32_t address, uint8_t value)
        {
            cachedIdle = false;
            memory.write8(address, value);
            if (memory.hasPendingDmaStart())
                schedulePendingDma();
        }

        void write16(uint32_t address, uint16_t value)
        {
            cachedIdle = false;
            memory.write16(address, value);
            if (memory.hasPendingDmaStart())
                schedulePendingDma();
        }

        void write32(uint32_t address, uint32_t value)
        {
            cachedIdle = false;
            memory.write32(address, value);
            if (memory.hasPendingDmaStart())
                schedulePendingDma();
        }

        void schedulePendingDma()
        {
            if (const auto dma = memory.takeDmaStart())
            {
                const uint64_t cycle = totalCycles + dma->delayCycles;
                bool found = false;
                for (auto &entry : pendingDmaInterrupts)
                {
                    if (entry.first == dma->irq)
                    {
                        entry.second = cycle;
                        found = true;
                        break;
                    }
                }
                if (!found)
                    pendingDmaInterrupts.emplace_back(dma->irq, cycle);
                updateNextDmaInterruptCycle();
            }
        }

        bool readRam(uint32_t address, void *destination, size_t size) const
        {
            return memory.readRam(address, destination, size);
        }

        bool writeRam(uint32_t address, const void *source, size_t size)
        {
            return memory.writeRam(address, source, size);
        }

        bool zeroRam(uint32_t address, size_t size)
        {
            return memory.zeroRam(address, size);
        }

        bool isHardwareAddress(uint32_t phys) const
        {
            return memory.isHardwareAddress(phys);
        }

        uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt)
        {
            return memory.allocate(size, alignment, fixed);
        }

        bool freeAllocation(uint32_t address)
        {
            return memory.freeAllocation(address);
        }

        void log(LogLevel level, std::string_view text)
        {
            host.log(level, text);
        }

        bool checkInterrupt(CpuState &cpu)
        {
            const uint32_t status = cpu.cop0[12];
            if ((status & 1u) == 0u)
                return false;
            if ((status & 0x2u) != 0u)
                return false;
            const bool pending = memory.interruptControl() != 0u && (memory.interruptStatus() & memory.interruptMask()) != 0u;
            if (!pending)
                return false;
            cpu.cop0[13] |= 0x400u;
            cpuCore.raiseException(cpu, 0u, cpu.pc, false);
            return true;
        }

        enum class ImportDisposition
        {
            Handled,
            JumpToGuest,
            Missing,
        };

        ImportDisposition dispatchImport(const IopFastImport &call, CpuState &cpu)
        {
            const uint32_t a0 = cpu.gpr[4];
            auto setV0 = [&](uint32_t value)
            {
                cpu.gpr[2] = value;
            };

            switch (call.lib)
            {
            case IopImportLib::Sysmem:
                if (sysmem.dispatchImport(call.ordinal, cpu))
                    return ImportDisposition::Handled;
                break;
            case IopImportLib::Cdvdman:
                if (cdvd.dispatchImport(call.ordinal, cpu))
                {
                    if (const auto callback = cdvd.takeCompletionCallback())
                    {
                        const uint64_t due = totalCycles + kCdvdCompletionCycles;
                        pendingGuestCallbacks.emplace(
                            due,
                            ScheduledGuestCallback{
                                callback->address,
                                callback->gp,
                                callback->reason,
                            });
                        nextGuestCallbackCycle = std::min(nextGuestCallbackCycle, due);
                    }
                    return ImportDisposition::Handled;
                }
                break;
            case IopImportLib::Loadcore:
                if (loadcore.dispatchImport(call.ordinal, cpu))
                    return ImportDisposition::Handled;
                break;
            case IopImportLib::Thbase:
                return kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            case IopImportLib::Thsemap:
                return kernel.dispatchSemaphoreImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            case IopImportLib::Thevent:
                if (!kernel.dispatchEventImport(call.ordinal, cpu))
                    return ImportDisposition::Missing;
                if (call.ordinal == 10u && static_cast<int32_t>(cpu.gpr[2]) == -418 &&
                    (!pendingDmaInterrupts.empty() || !pendingGuestCallbacks.empty()))
                {
                    for (int guard = 0; guard < 16 && static_cast<int32_t>(cpu.gpr[2]) == -418; ++guard)
                    {
                        const uint64_t nextCycle = std::min(nextDmaInterruptCycle, nextGuestCallbackCycle);
                        if (nextCycle == UINT64_MAX)
                            break;
                        if (nextCycle > totalCycles)
                            totalCycles = nextCycle;
                        servicePendingDmaInterrupts();
                        servicePendingGuestCallbacks();
                        (void)kernel.dispatchEventImport(call.ordinal, cpu);
                    }
                }
                return ImportDisposition::Handled;
            case IopImportLib::Sifcmd:
                return rpc.dispatchSifCmdImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            case IopImportLib::Intrman:
                if (intrman.dispatchImport(call.ordinal, cpu, *this))
                    return ImportDisposition::Handled;
                break;
            case IopImportLib::Secrman:
                switch (call.ordinal)
                {
                case 4: // SecrSetMcCommandHandler
                    secrMcCommandHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 5: // SecrSetMcDevIDHandler
                    secrMcDevIdHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                default:
                    break;
                }
                break;
            case IopImportLib::Modload:
                if (call.ordinal == 13u)
                {
                    checkKelfPathCallback = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                }
                break;
            case IopImportLib::Ioman:
                if (ioman.dispatchImport(call.ordinal, cpu, *this))
                    return ImportDisposition::Handled;
                break;
            case IopImportLib::Sifman:
                return rpc.dispatchSifManImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            case IopImportLib::Vblank:
                if (vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                    return ImportDisposition::Handled;
                break;
            case IopImportLib::Timrman:
                if (timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                    return ImportDisposition::Handled;
                break;
            case IopImportLib::Dmacman:
                setV0(0);
                return ImportDisposition::Handled;
            case IopImportLib::Stdio:
                if (stdio.dispatchImport(call.ordinal, cpu))
                    return ImportDisposition::Handled;
                break;
            case IopImportLib::Sysclib:
                return sysclib.dispatchImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            case IopImportLib::Heaplib:
                if (heaplib.dispatchImport(call.ordinal, cpu))
                    return ImportDisposition::Handled;
                break;
            default:
                break;
            }

            const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
            if (target != 0u)
            {
                cpu.pc = target;
                cpu.branchPending = false;
                return ImportDisposition::JumpToGuest;
            }

            std::ostringstream out;
            out << "[IOP] unhandled import " << call.library << ':' << call.ordinal
                << " version=0x" << std::hex << call.version << " pc=0x" << cpu.pc;
            log(LogLevel::Warning, out.str());
            setV0(0);
            return ImportDisposition::Missing;
        }

        bool step(CpuState &cpu)
        {
            if (cpu.stopped)
                return false;
            if (cpu.pc == kThreadReturnSentinel || cpu.pc == kCallReturnSentinel)
            {
                cpu.stopped = true;
                return false;
            }
            const uint32_t physPc = physicalAddress(cpu.pc);
            if (physPc >= kRamSize)
            {
                std::ostringstream out;
                out << "[IOP] execution outside RAM pc=0x" << std::hex << cpu.pc;
                log(LogLevel::Error, out.str());
                cpu.stopped = true;
                return false;
            }
            if (checkInterrupt(cpu))
                return true;

            if ((physPc & 3u) == 0u && physPc + 7u < kRamSize)
            {
                const uint32_t word0 = memory.read32(physPc);
                if (word0 == 0x03E00008u)
                {
                    const uint32_t word1 = memory.read32(physPc + 4u);
                    if ((word1 & 0xFFFF0000u) == 0x24000000u)
                    {
                        IopFastImport fastImport;
                        if (imports.decodeFast(cpu.pc, word1, fastImport))
                        {
                            const ImportDisposition disposition = dispatchImport(fastImport, cpu);
                            ++totalInstructions;
                            ++totalCycles;
                            if (disposition == ImportDisposition::JumpToGuest)
                                return true;
                            cpu.pc = cpu.gpr[31];
                            cpu.branchPending = false;
                            return !cpu.stopped;
                        }
                    }
                }
            }

            const bool running = cpuCore.executeInstruction(cpu);
            if (memory.hasPendingDmaStart())
                schedulePendingDma();
            ++totalInstructions;
            ++totalCycles;
            return running;
        }

        uint32_t runCpu(CpuState &cpu, uint32_t instructionBudget)
        {
            cachedIdle = false;
            CpuState *previous = activeCpu;
            activeCpu = &cpu;
            const uint64_t start = totalInstructions;
            while (!cpu.stopped && !cpu.yielded)
            {
                const uint64_t done = totalInstructions - start;
                if (done >= instructionBudget)
                    break;

                if (memory.interruptControl() != 0u)
                {
                    if (!servicingDmaInterrupts && totalCycles >= nextDmaInterruptCycle)
                    {
                        servicePendingDmaInterrupts();
                        if (cpu.stopped || cpu.yielded)
                            break;
                    }
                    if (!servicingGuestCallbacks && totalCycles >= nextGuestCallbackCycle)
                    {
                        servicePendingGuestCallbacks();
                        if (cpu.stopped || cpu.yielded)
                            break;
                    }
                }

                if (jit.isEnabled() && !cpu.pendingLoad && !cpu.branchPending &&
                    cpu.pc != kThreadReturnSentinel && cpu.pc != kCallReturnSentinel)
                {
                    const uint32_t physPc = physicalAddress(cpu.pc);
                    if (physPc < kRamSize && (physPc & 3u) == 0u)
                    {
                        if (checkInterrupt(cpu))
                            continue;

                        uint64_t jitBudget64 = instructionBudget - done;
                        if (memory.interruptControl() != 0u)
                        {
                            if (!servicingDmaInterrupts && nextDmaInterruptCycle > totalCycles)
                                jitBudget64 = std::min<uint64_t>(jitBudget64, nextDmaInterruptCycle - totalCycles);
                            if (!servicingGuestCallbacks && nextGuestCallbackCycle > totalCycles)
                                jitBudget64 = std::min<uint64_t>(jitBudget64, nextGuestCallbackCycle - totalCycles);
                        }
                        const uint32_t jitBudget = static_cast<uint32_t>(std::min<uint64_t>(jitBudget64, UINT32_MAX));
                        if (jitBudget > 0u)
                        {
                            IopJit::ExitReason reason = IopJit::ExitReason::SlowInstruction;
                            const uint32_t ran = jit.run(cpu, jitBudget, reason);
                            totalInstructions += ran;
                            totalCycles += ran;
                            if (reason == IopJit::ExitReason::BudgetExhausted)
                                continue;
                            if (reason == IopJit::ExitReason::CacheMiss && jit.compileAt(cpu.pc))
                                continue;
                        }
                    }
                }

                if (!step(cpu))
                    break;
            }
            activeCpu = previous;
            return static_cast<uint32_t>(totalInstructions - start);
        }

        uint32_t callFunction(uint32_t address,
                              uint32_t a0,
                              uint32_t a1,
                              uint32_t a2,
                              uint32_t a3,
                              uint32_t gp,
                              uint32_t budget = kMaxCallInstructions)
        {
            cachedIdle = false;
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            if (depth < kCallStackCapacity)
            {
                const uint32_t stackTop = kCallStackLimit - depth * kCallStackSize;
                cpu.gpr[29] = stackTop - 32u;
            }
            else if (activeCpu && activeCpu->gpr[29] > kCallStackBase + kStackGuardBytes)
            {
                // Extremely deep re-entrancy borrows unused space below the
                // suspended caller's live frame. Stack growth remains away
                // from the caller, so its saved registers stay intact.
                cpu.gpr[29] = (activeCpu->gpr[29] - kStackGuardBytes) & ~15u;
            }
            else
            {
                cpu.gpr[29] = kCallStackBase - 32u;
            }
            cpu.gpr[31] = kCallReturnSentinel;
            runCpu(cpu, budget);
            return cpu.gpr[2];
        }

        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp) override
        {
            return callFunction(address, a0, a1, a2, a3, gp);
        }

        uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                uint32_t a0,
                                                uint32_t a1,
                                                uint32_t a2,
                                                uint32_t a3,
                                                uint32_t gp,
                                                uint32_t instructionBudget) override
        {
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget);
        }

        void updateNextDmaInterruptCycle() noexcept
        {
            uint64_t next = UINT64_MAX;
            for (const auto &entry : pendingDmaInterrupts)
                next = std::min(next, entry.second);
            nextDmaInterruptCycle = next;
        }

        void servicePendingDmaInterrupts()
        {
            if (servicingDmaInterrupts || totalCycles < nextDmaInterruptCycle)
                return;

            servicingDmaInterrupts = true;
            struct Guard
            {
                bool &flag;
                ~Guard() { flag = false; }
            } guard{servicingDmaInterrupts};

            int stackCompleted[16];
            size_t completedCount = 0u;
            std::vector<int> overflowCompleted;
            for (size_t i = 0u; i < pendingDmaInterrupts.size();)
            {
                if (pendingDmaInterrupts[i].second > totalCycles)
                {
                    ++i;
                    continue;
                }
                const int irq = pendingDmaInterrupts[i].first;
                pendingDmaInterrupts[i] = pendingDmaInterrupts.back();
                pendingDmaInterrupts.pop_back();
                if (completedCount < 16u)
                    stackCompleted[completedCount++] = irq;
                else
                    overflowCompleted.push_back(irq);
            }
            updateNextDmaInterruptCycle();

            for (size_t i = 0u; i < completedCount; ++i)
                (void)intrman.dispatchInterrupt(stackCompleted[i], *this);
            for (const int irq : overflowCompleted)
                (void)intrman.dispatchInterrupt(irq, *this);
        }

        void servicePendingGuestCallbacks()
        {
            if (servicingGuestCallbacks || totalCycles < nextGuestCallbackCycle)
                return;

            std::vector<ScheduledGuestCallback> callbacks;
            for (auto it = pendingGuestCallbacks.begin(); it != pendingGuestCallbacks.end();)
            {
                if (it->first > totalCycles)
                    break;
                callbacks.push_back(it->second);
                it = pendingGuestCallbacks.erase(it);
            }
            nextGuestCallbackCycle = pendingGuestCallbacks.empty() ? UINT64_MAX : pendingGuestCallbacks.begin()->first;
            if (callbacks.empty())
                return;

            servicingGuestCallbacks = true;
            struct Guard
            {
                bool &flag;
                ~Guard() { flag = false; }
            } guard{servicingGuestCallbacks};

            for (const ScheduledGuestCallback &callback : callbacks)
            {
                if (callback.function != 0u)
                {
                    (void)callFunction(callback.function,
                                       callback.argument,
                                       0u,
                                       0u,
                                       0u,
                                       callback.gp,
                                       100000u);
                }
            }
        }

        void flushSpu2() noexcept
        {
            if (totalCycles > lastSpu2SyncCycle)
            {
                const uint64_t delta = totalCycles - lastSpu2SyncCycle;
                if (delta >= 768ull)
                {
                    lastSpu2SyncCycle = totalCycles;
                    memory.spu2().advanceCycles(delta);
                }
            }
        }

        void drainReadyBeforeRpc() noexcept
        {
            try
            {
                uint64_t executed = 0u;
                constexpr uint64_t kMaxDrainCycles = 250'000ull;
                while (executed < kMaxDrainCycles)
                {
                    uint64_t nextTmr = UINT64_MAX;
                    if (memory.interruptControl() != 0u)
                    {
                        if (totalCycles >= nextDmaInterruptCycle)
                            servicePendingDmaInterrupts();
                        if (totalCycles >= nextGuestCallbackCycle)
                            servicePendingGuestCallbacks();
                        nextTmr = timrman.nextEventCycle(UINT64_MAX);
                        if (totalCycles >= nextTmr)
                        {
                            timrman.serviceDue(totalCycles, *this);
                            nextTmr = timrman.nextEventCycle(UINT64_MAX);
                        }
                    }
                    IopThread *next = kernel.beginNextReady(totalCycles);
                    if (!next)
                        break;
                    uint64_t sliceLimit = std::min<uint64_t>(kMaxDrainCycles - executed, 4096ull);
                    if (memory.interruptControl() != 0u)
                    {
                        if (nextTmr > totalCycles && nextTmr - totalCycles < sliceLimit)
                            sliceLimit = nextTmr - totalCycles;
                        const uint64_t nextThr = kernel.nextWakeCycle(UINT64_MAX);
                        if (nextThr > totalCycles && nextThr - totalCycles < sliceLimit)
                            sliceLimit = nextThr - totalCycles;
                    }
                    else
                    {
                        sliceLimit = std::min<uint64_t>(sliceLimit, kDefaultSlice);
                    }
                    const uint64_t before = totalCycles;
                    (void)runCpu(next->cpu, static_cast<uint32_t>(std::max<uint64_t>(sliceLimit, 1ull)));
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (totalCycles == before)
                        ++totalCycles;
                    executed += (totalCycles - before);
                }
                pendingRpcIopCycles += executed;
                flushSpu2();
            }
            catch (...)
            {
            }
        }

        void runCycles(uint64_t cycles) noexcept
        {
            try
            {
                const uint64_t target = totalCycles + cycles;
                if (cachedIdle && target < cachedIdleUntil)
                {
                    totalCycles = target;
                    flushSpu2();
                    return;
                }
                cachedIdle = false;
                while (totalCycles < target)
                {
                    uint64_t nextTmr = UINT64_MAX;
                    if (memory.interruptControl() != 0u)
                    {
                        if (totalCycles >= nextDmaInterruptCycle)
                            servicePendingDmaInterrupts();
                        if (totalCycles >= nextGuestCallbackCycle)
                            servicePendingGuestCallbacks();
                        nextTmr = timrman.nextEventCycle(UINT64_MAX);
                        if (totalCycles >= nextTmr)
                        {
                            timrman.serviceDue(totalCycles, *this);
                            nextTmr = timrman.nextEventCycle(UINT64_MAX);
                        }
                    }
                    IopThread *next = kernel.beginNextReady(totalCycles);
                    if (!next)
                    {
                        uint64_t nextWake = kernel.nextWakeCycle(UINT64_MAX);
                        if (memory.interruptControl() != 0u)
                        {
                            nextWake = std::min(nextWake, nextDmaInterruptCycle);
                            nextWake = std::min(nextWake, nextGuestCallbackCycle);
                            nextWake = std::min(nextWake, nextTmr);
                        }
                        if (nextWake > target)
                        {
                            totalCycles = target;
                            cachedIdle = true;
                            cachedIdleUntil = nextWake;
                            break;
                        }
                        totalCycles = std::max(totalCycles + 1u, nextWake);
                        continue;
                    }
                    uint64_t sliceLimit = target - totalCycles;
                    if (memory.interruptControl() != 0u)
                    {
                        if (nextTmr > totalCycles && nextTmr - totalCycles < sliceLimit)
                            sliceLimit = nextTmr - totalCycles;
                        const uint64_t nextThr = kernel.nextWakeCycle(UINT64_MAX);
                        if (nextThr > totalCycles && nextThr - totalCycles < sliceLimit)
                            sliceLimit = nextThr - totalCycles;
                        sliceLimit = std::min<uint64_t>(sliceLimit, 4096ull);
                    }
                    else
                    {
                        sliceLimit = std::min<uint64_t>(sliceLimit, kDefaultSlice);
                    }
                    const uint64_t before = totalCycles;
                    (void)runCpu(next->cpu, static_cast<uint32_t>(std::max<uint64_t>(sliceLimit, 1ull)));
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (totalCycles == before)
                        ++totalCycles;
                }
                flushSpu2();
            }
            catch (...)
            {
                // Runtime scheduling must never throw through EeScheduler::accountCycles().
            }
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            cachedIdle = false;
            ModuleLoadResult result{true, -1, -1};
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory, moduleCursor);
            moduleCursor = loaded.nextModuleCursor;
            if (!loaded)
            {
                if (loaded.error == IopImageLoadError::InvalidElf)
                    log(LogLevel::Error, "[IOP] rejected invalid/non-MIPS IRX ELF");
                else if (loaded.error == IopImageLoadError::ArenaExhausted)
                    log(LogLevel::Error, "[IOP] module arena exhausted");
                return result;
            }
            if (!loaded.relocationsComplete)
                log(LogLevel::Warning, "[IOP] one or more IRX relocations were unsupported");

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;

            uint32_t args = 0u;
            if (arguments && argumentSize)
            {
                args = allocate(argumentSize + 1u, 16u);
                if (args)
                {
                    writeRam(args, arguments, argumentSize);
                    write8(args + argumentSize, 0u);
                }
            }
            const uint32_t startResult = callFunction(module.entry, argumentSize, args, 0u, 0u, module.gp);
            if (args)
                freeAllocation(args);
            module.resident = startResult == 0u || startResult == 2u;
            result.moduleId = module.id;
            result.startResult = static_cast<int32_t>(startResult);
            modules[module.id] = std::move(module);

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base
                << " start=" << std::dec << result.startResult;
            log(LogLevel::Info, out.str());
            return result;
        }

        ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readWholeHostFile(host, path, image))
            {
                log(LogLevel::Warning, std::string("[IOP] failed to open IRX '") + std::string(path) + "'");
                return {true, -1, -1};
            }
            return loadImage(std::string(path), image, arguments, argumentSize);
        }

        ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readElfFromGuest(host, guestAddress, image))
                return {true, -1, -1};
            std::ostringstream tag;
            tag << "buffer@0x" << std::hex << guestAddress;
            return loadImage(tag.str(), image, arguments, argumentSize);
        }

        bool stopModule(int32_t moduleId, int32_t *result)
        {
            cachedIdle = false;
            auto it = modules.find(moduleId);
            if (it == modules.end())
                return false;
            // A removable IRX normally exposes a stop entry through module metadata. We do not guess it; terminate owned execution and release the image cleanly.
            kernel.terminateThreadsInRange(it->second.base, it->second.size);
            rpc.removeServersInRange(it->second.base, it->second.size);
            imports.eraseRange(it->second.base, it->second.size);
            modules.erase(it);
            kernel.cleanupDeadThreads();
            if (result)
                *result = 0;
            return true;
        }

        void saveState(std::vector<uint8_t> &out) const
        {
            auto appendPod = [&](const auto &v)
            {
                const auto *p = reinterpret_cast<const uint8_t *>(&v);
                out.insert(out.end(), p, p + sizeof(v));
            };
            auto appendBool = [&](bool b)
            {
                const uint8_t v = b ? 1u : 0u;
                appendPod(v);
            };
            auto appendString = [&](const std::string &s)
            {
                const uint32_t len = static_cast<uint32_t>(s.size());
                appendPod(len);
                if (len != 0u)
                    out.insert(out.end(), reinterpret_cast<const uint8_t *>(s.data()),
                               reinterpret_cast<const uint8_t *>(s.data()) + len);
            };

            constexpr uint32_t kVersion = 1u;
            appendPod(kVersion);

            const uint32_t modCount = static_cast<uint32_t>(modules.size());
            appendPod(modCount);
            for (const auto &[id, m] : modules)
            {
                const int32_t k = static_cast<int32_t>(id);
                const int32_t mid = static_cast<int32_t>(m.id);
                appendPod(k);
                appendPod(mid);
                appendString(m.path);
                appendString(m.name);
                appendPod(m.base);
                appendPod(m.size);
                appendPod(m.entry);
                appendPod(m.gp);
                appendBool(m.resident);
            }

            const uint32_t dmaCount = static_cast<uint32_t>(pendingDmaInterrupts.size());
            appendPod(dmaCount);
            for (const auto &[irq, cyc] : pendingDmaInterrupts)
            {
                const int32_t k = static_cast<int32_t>(irq);
                appendPod(k);
                appendPod(cyc);
            }

            const uint32_t cbCount = static_cast<uint32_t>(pendingGuestCallbacks.size());
            appendPod(cbCount);
            for (const auto &[cyc, cb] : pendingGuestCallbacks)
            {
                appendPod(cyc);
                appendPod(cb.function);
                appendPod(cb.gp);
                appendPod(cb.argument);
            }

            appendPod(nextModuleId);
            appendPod(moduleCursor);
            appendPod(totalCycles);
            appendPod(totalInstructions);
            appendPod(eeCycleCarry);
            appendPod(pendingRpcIopCycles);
            appendPod(lastSpu2SyncCycle);

            appendPod(secrMcCommandHandler.function);
            appendPod(secrMcCommandHandler.gp);
            appendPod(secrMcDevIdHandler.function);
            appendPod(secrMcDevIdHandler.gp);
            appendPod(checkKelfPathCallback.function);
            appendPod(checkKelfPathCallback.gp);

            memory.saveState(out);
            kernel.saveState(out);
            rpc.saveState(out);
            imports.saveState(out);
            intrman.saveState(out);
            timrman.saveState(out);
            cdvd.saveState(out);
            ioman.saveState(out);
        }

        bool loadState(const uint8_t *data, size_t size, size_t &offset)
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
            auto readBool = [&](bool &b) -> bool
            {
                uint8_t v = 0u;
                if (!readPod(v))
                    return false;
                b = (v != 0u);
                return true;
            };
            auto readString = [&](std::string &s) -> bool
            {
                uint32_t len = 0u;
                if (!readPod(len) || len > 4096u || len > size - cursor)
                    return false;
                s.assign(reinterpret_cast<const char *>(data + cursor), len);
                cursor += len;
                return true;
            };

            uint32_t version = 0u;
            uint32_t modCount = 0u;
            if (!readPod(version) || version != 1u || !readPod(modCount) || modCount > 4096u)
                return false;

            std::map<int, Module> newModules;
            for (uint32_t i = 0u; i < modCount; ++i)
            {
                int32_t k = 0;
                int32_t mid = 0;
                Module m{};
                if (!readPod(k) || !readPod(mid) || !readString(m.path) || !readString(m.name) ||
                    !readPod(m.base) || !readPod(m.size) || !readPod(m.entry) || !readPod(m.gp) ||
                    !readBool(m.resident))
                    return false;
                m.id = static_cast<int>(mid);
                newModules.emplace(static_cast<int>(k), std::move(m));
            }

            uint32_t dmaCount = 0u;
            if (!readPod(dmaCount) || dmaCount > 4096u)
                return false;
            std::vector<std::pair<int, uint64_t>> newPendingDma;
            newPendingDma.reserve(dmaCount);
            for (uint32_t i = 0u; i < dmaCount; ++i)
            {
                int32_t irq = 0;
                uint64_t cyc = 0u;
                if (!readPod(irq) || !readPod(cyc))
                    return false;
                newPendingDma.emplace_back(static_cast<int>(irq), cyc);
            }

            uint32_t cbCount = 0u;
            if (!readPod(cbCount) || cbCount > 4096u)
                return false;
            std::multimap<uint64_t, ScheduledGuestCallback> newPendingCb;
            for (uint32_t i = 0u; i < cbCount; ++i)
            {
                uint64_t cyc = 0u;
                ScheduledGuestCallback cb{};
                if (!readPod(cyc) || !readPod(cb.function) || !readPod(cb.gp) || !readPod(cb.argument))
                    return false;
                newPendingCb.emplace(cyc, cb);
            }

            uint32_t newNextModuleId = 1u;
            uint32_t newModuleCursor = kModuleLoadBase;
            uint64_t newTotalCycles = 0u;
            uint64_t newTotalInstructions = 0u;
            uint64_t newEeCycleCarry = 0u;
            uint64_t newPendingRpcIopCycles = 0u;
            uint64_t newLastSpu2SyncCycle = 0u;
            GuestCallback newSecrCmd{};
            GuestCallback newSecrDev{};
            GuestCallback newKelfCb{};
            if (!readPod(newNextModuleId) || !readPod(newModuleCursor) ||
                !readPod(newTotalCycles) || !readPod(newTotalInstructions) ||
                !readPod(newEeCycleCarry) || !readPod(newPendingRpcIopCycles) ||
                !readPod(newLastSpu2SyncCycle) ||
                !readPod(newSecrCmd.function) || !readPod(newSecrCmd.gp) ||
                !readPod(newSecrDev.function) || !readPod(newSecrDev.gp) ||
                !readPod(newKelfCb.function) || !readPod(newKelfCb.gp))
                return false;

            if (!memory.loadState(data, size, cursor))
                return false;
            if (!kernel.loadState(data, size, cursor))
                return false;
            if (!rpc.loadState(data, size, cursor))
                return false;
            if (!imports.loadState(data, size, cursor))
                return false;
            if (!intrman.loadState(data, size, cursor))
                return false;
            if (!timrman.loadState(data, size, cursor))
                return false;
            if (!cdvd.loadState(data, size, cursor))
                return false;
            if (!ioman.loadState(data, size, cursor))
                return false;

            modules = std::move(newModules);
            pendingDmaInterrupts = std::move(newPendingDma);
            nextDmaInterruptCycle = UINT64_MAX;
            for (const auto &entry : pendingDmaInterrupts)
                nextDmaInterruptCycle = std::min(nextDmaInterruptCycle, entry.second);

            pendingGuestCallbacks = std::move(newPendingCb);
            nextGuestCallbackCycle = pendingGuestCallbacks.empty() ? UINT64_MAX : pendingGuestCallbacks.begin()->first;

            nextModuleId = newNextModuleId;
            moduleCursor = newModuleCursor;
            totalCycles = newTotalCycles;
            totalInstructions = newTotalInstructions;
            eeCycleCarry = newEeCycleCarry;
            pendingRpcIopCycles = newPendingRpcIopCycles;
            lastSpu2SyncCycle = newLastSpu2SyncCycle;
            secrMcCommandHandler = newSecrCmd;
            secrMcDevIdHandler = newSecrDev;
            checkKelfPathCallback = newKelfCb;

            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            callDepth = 0u;
            cachedIdle = false;
            cachedIdleUntil = 0u;

            // CRITICAL: completely invalidate x64 JIT block cache & instruction cache after loading IOP memory!
            jit.reset();

            offset = cursor;
            return true;
        }

        IopHost &host;
        IopMemory memory;
        IopSysmem sysmem;
        IopKernel kernel;
        IopCdvd cdvd;
        IopVblank vblank;
        IopRpcBridge rpc;
        IopSysclib sysclib;
        IopStdio stdio;
        IopHeaplib heaplib;
        IopIntrman intrman;
        IopTimrman timrman;
        IopIoman ioman;
        IopCpuCore cpuCore;
        IopJit jit;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        std::vector<std::pair<int, uint64_t>> pendingDmaInterrupts;
        uint64_t nextDmaInterruptCycle = UINT64_MAX;
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        uint64_t nextGuestCallbackCycle = UINT64_MAX;
        uint32_t nextModuleId = 1;
        uint32_t moduleCursor = kModuleLoadBase;
        uint64_t totalCycles = 0;
        uint64_t totalInstructions = 0;
        uint64_t eeCycleCarry = 0;
        uint64_t pendingRpcIopCycles = 0;
        uint64_t lastSpu2SyncCycle = 0;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        uint32_t callDepth = 0u;
        bool cachedIdle = false;
        uint64_t cachedIdleUntil = 0u;
        GuestCallback secrMcCommandHandler;
        GuestCallback secrMcDevIdHandler;
        GuestCallback checkKelfPathCallback;
    };

    IopEmulator::IopEmulator(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopEmulator::~IopEmulator() = default;

    void IopEmulator::reset()
    {
        m_impl->reset();
    }

    ModuleLoadResult IopEmulator::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModule(path, arguments, argumentSize);
    }

    ModuleLoadResult IopEmulator::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopEmulator::stopModule(int32_t moduleId, int32_t *result)
    {
        return m_impl->stopModule(moduleId, result);
    }

    void IopEmulator::runEeCycles(uint64_t eeCycles) noexcept
    {
        const uint64_t total = m_impl->eeCycleCarry + eeCycles;
        uint64_t iopCycles = total >> 3;
        m_impl->eeCycleCarry = total & 7u;
        if (m_impl->pendingRpcIopCycles != 0u && iopCycles != 0u)
        {
            const uint64_t absorb = std::min(iopCycles, m_impl->pendingRpcIopCycles);
            iopCycles -= absorb;
            m_impl->pendingRpcIopCycles -= absorb;
        }
        if (iopCycles)
        {
            if (m_impl->cachedIdle && (m_impl->totalCycles + iopCycles) < m_impl->cachedIdleUntil)
            {
                m_impl->totalCycles += iopCycles;
                m_impl->flushSpu2();
                return;
            }
            m_impl->runCycles(iopCycles);
        }
    }

    RpcResult IopEmulator::handleRpc(const RpcRequest &request)
    {
        m_impl->cachedIdle = false;
        m_impl->drainReadyBeforeRpc();
        return m_impl->rpc.handleRpc(request, *m_impl);
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->cachedIdle = false;
        m_impl->rpc.onSifTransfer(transfer);
    }

    uint32_t IopEmulator::allocateMemory(uint32_t size, uint32_t alignment)
    {
        return m_impl->memory.allocate(size, alignment);
    }

    bool IopEmulator::freeMemory(uint32_t address)
    {
        return m_impl->memory.freeAllocation(address);
    }

    bool IopEmulator::readMemory(uint32_t address, void *destination, size_t size) const
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.readRam(address, destination, size);
    }

    bool IopEmulator::writeMemory(uint32_t address, const void *source, size_t size)
    {
        if (!isMemoryRange(address, size))
            return false;
        m_impl->cachedIdle = false;
        return m_impl->memory.writeRam(address, source, size);
    }

    bool IopEmulator::zeroMemory(uint32_t address, size_t size)
    {
        if (!isMemoryRange(address, size))
            return false;
        m_impl->cachedIdle = false;
        return m_impl->memory.zeroRam(address, size);
    }

    bool IopEmulator::isMemoryRange(uint32_t address, size_t size) const
    {
        const bool physicalSegment = address < IopMemory::RamSize;
        const bool cachedSegment = address >= 0x80000000u && address < 0x80200000u;
        const bool uncachedSegment = address >= 0xA0000000u && address < 0xA0200000u;
        if (!physicalSegment && !cachedSegment && !uncachedSegment)
            return false;
        const uint32_t physical = IopMemory::physicalAddress(address);
        return physical <= IopMemory::RamSize && size <= IopMemory::RamSize - physical;
    }

    uint64_t IopEmulator::cycles() const noexcept
    {
        return m_impl->totalCycles;
    }

    uint64_t IopEmulator::instructions() const noexcept
    {
        return m_impl->totalInstructions;
    }

    uint32_t IopEmulator::loadedModuleCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->modules.size());
    }

    uint32_t IopEmulator::threadCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->kernel.threadCount());
    }

    uint32_t IopEmulator::rpcServerCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->rpc.serverCount());
    }

    size_t IopEmulator::renderSpu2Audio(int16_t *stereoOut, size_t frameCount)
    {
        return m_impl->memory.spu2().renderAudio(stereoOut, frameCount);
    }

    size_t IopEmulator::bufferedSpu2Frames() const noexcept
    {
        return m_impl->memory.spu2().bufferedFrames();
    }

    size_t IopEmulator::dropOldestSpu2Frames(size_t count, size_t fadeSamples) noexcept
    {
        return m_impl->memory.spu2().dropOldestFrames(count, fadeSamples);
    }

    void IopEmulator::takeSpu2Stats(uint32_t &activeVoices, uint64_t &keyOnCount, uint64_t &dmaWriteBytes, uint64_t &autoDmaBytes,
                                    int32_t &peakL, int32_t &peakR,
                                    uint8_t &reverbActiveMask, int32_t &reverbWetPeakL, int32_t &reverbWetPeakR)
    {
        const auto s = m_impl->memory.spu2().takeStats();
        activeVoices = s.activeVoices;
        keyOnCount = s.keyOnCount;
        dmaWriteBytes = s.dmaWriteBytes;
        autoDmaBytes = s.autoDmaBytes;
        peakL = s.peakL;
        peakR = s.peakR;
        reverbActiveMask = s.reverbActiveMask;
        reverbWetPeakL = s.reverbWetPeakL;
        reverbWetPeakR = s.reverbWetPeakR;
    }

    void IopEmulator::saveState(std::vector<uint8_t> &out) const
    {
        m_impl->saveState(out);
    }

    bool IopEmulator::loadState(const uint8_t *data, size_t size, size_t &offset)
    {
        return m_impl->loadState(data, size, offset);
    }
}
