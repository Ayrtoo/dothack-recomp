#include "iop_kernel.h"

#include "iop_memory.h"
#include "../iop_emulator_const.h"

#include <algorithm>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            if (alignment <= 1u)
                return value;
            const uint32_t mask = alignment - 1u;
            return (value + mask) & ~mask;
        }
    }

    IopKernel::IopKernel(IopMemory &memory) noexcept
        : m_memory(memory)
    {
    }

    void IopKernel::reset()
    {
        m_threads.clear();
        m_semaphores.clear();
        m_eventFlags.clear();
        m_nextThreadId = 1;
        m_nextSemaphoreId = 1;
        m_nextEventFlagId = 1;
        m_currentThread = nullptr;
        m_minDelayWakeCycle = UINT64_MAX;
        m_cachedDelayWakeCycle = UINT64_MAX;
        m_delayDirty = false;
        m_hasDeadThreads = false;
    }

    IopThread *IopKernel::findThread(int id) const noexcept
    {
        for (const auto &thread : m_threads)
        {
            if (thread->id == id)
                return thread.get();
        }
        return nullptr;
    }

    bool IopKernel::dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle)
    {
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4: // CreateThread
        {
            const uint32_t descriptor = cpu.gpr[4];
            auto thread = std::make_unique<IopThread>();
            thread->id = static_cast<int>(m_nextThreadId++);
            thread->attr = m_memory.read32(descriptor + 0u);
            thread->option = m_memory.read32(descriptor + 4u);
            thread->entry = m_memory.read32(descriptor + 8u);
            thread->stackSize = std::max<uint32_t>(m_memory.read32(descriptor + 12u), 0x100u);
            thread->priority = std::clamp<uint32_t>(m_memory.read32(descriptor + 16u), 1u, 126u);
            thread->initialPriority = thread->priority;
            thread->stackBase = m_memory.allocate(thread->stackSize + kStackGuardBytes, 16u);
            if (thread->stackBase == 0u)
            {
                setV0(-400);
                return true;
            }
            const int id = thread->id;
            m_threads.emplace_back(std::move(thread));
            setV0(id);
            return true;
        }
        case 5: // DeleteThread
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = std::find_if(m_threads.begin(), m_threads.end(),
                                         [id](const std::unique_ptr<IopThread> &t) { return t->id == id; });
            if (it == m_threads.end())
            {
                setV0(-1);
                return true;
            }
            if ((*it)->state == IopThreadState::Delay)
                m_delayDirty = true;
            if ((*it)->stackBase != 0u)
                (void)m_memory.freeAllocation((*it)->stackBase);
            m_threads.erase(it);
            setV0(0);
            return true;
        }
        case 6: // StartThread
        case 7: // StartThreadArgs
        {
            IopThread *thread = findThread(static_cast<int>(cpu.gpr[4]));
            if (!thread)
            {
                setV0(-1);
                return true;
            }
            if (thread->state == IopThreadState::Delay)
                m_delayDirty = true;
            thread->cpu = {};
            thread->cpu.pc = thread->entry;
            thread->cpu.gpr[4] = cpu.gpr[5];
            thread->cpu.gpr[5] = ordinal == 7 ? cpu.gpr[6] : 0u;
            thread->cpu.gpr[28] = cpu.gpr[28];
            thread->cpu.gpr[29] = alignUp(thread->stackBase + thread->stackSize, 16u) - 16u;
            thread->cpu.gpr[31] = kThreadReturnSentinel;
            thread->state = IopThreadState::Ready;
            setV0(0);
            return true;
        }
        case 8: // ExitThread
        case 9: // ExitDeleteThread
            if (m_currentThread != nullptr)
            {
                m_currentThread->state = ordinal == 9 ? IopThreadState::Dead : IopThreadState::Dormant;
                if (ordinal == 9)
                    m_hasDeadThreads = true;
                cpu.stopped = true;
                cpu.yielded = true;
            }
            setV0(0);
            return true;
        case 10:
        case 11: // TerminateThread
        {
            IopThread *thread = findThread(static_cast<int>(cpu.gpr[4]));
            if (!thread)
            {
                setV0(-1);
                return true;
            }
            if (thread->state == IopThreadState::Delay)
                m_delayDirty = true;
            thread->state = IopThreadState::Dormant;
            setV0(0);
            return true;
        }
        case 12:
        case 13:
            setV0(0);
            return true;
        case 14:
        case 15:
        {
            int id = static_cast<int>(cpu.gpr[4]);
            if (id == 0 && m_currentThread != nullptr)
                id = m_currentThread->id;
            IopThread *thread = findThread(id);
            if (!thread)
            {
                setV0(-1);
                return true;
            }
            thread->priority = std::clamp<uint32_t>(cpu.gpr[5], 1u, 126u);
            setV0(0);
            return true;
        }
        case 16:
        case 17:
            setV0(0);
            cpu.yielded = true;
            return true;
        case 18:
        case 19:
        {
            IopThread *thread = findThread(static_cast<int>(cpu.gpr[4]));
            if (!thread)
            {
                setV0(-1);
                return true;
            }
            if (thread->state == IopThreadState::Delay)
                m_delayDirty = true;
            if (thread->state == IopThreadState::Sleep ||
                thread->state == IopThreadState::Delay ||
                thread->state == IopThreadState::Semaphore ||
                thread->state == IopThreadState::EventFlag)
            {
                thread->state = IopThreadState::Ready;
            }
            setV0(0);
            return true;
        }
        case 20:
            setV0(m_currentThread != nullptr ? m_currentThread->id : 0);
            return true;
        case 21:
            setV0(0x1000);
            return true;
        case 22:
        case 23:
            setV0(referThreadStatus(static_cast<int>(cpu.gpr[4]), cpu.gpr[5]) ? 0 : -1);
            return true;
        case 24: // SleepThread
            if (m_currentThread != nullptr)
            {
                if (m_currentThread->wakeupCount > 0)
                    --m_currentThread->wakeupCount;
                else
                    sleepCurrent(cpu);
            }
            setV0(0);
            return true;
        case 25:
        case 26:
        {
            IopThread *thread = findThread(static_cast<int>(cpu.gpr[4]));
            if (!thread)
            {
                setV0(-1);
                return true;
            }
            if (thread->state == IopThreadState::Sleep)
                thread->state = IopThreadState::Ready;
            else
                ++thread->wakeupCount;
            setV0(0);
            return true;
        }
        case 27:
        case 28:
        {
            IopThread *thread = findThread(static_cast<int>(cpu.gpr[4]));
            if (!thread)
            {
                setV0(-1);
                return true;
            }
            const int old = thread->wakeupCount;
            thread->wakeupCount = 0;
            setV0(old);
            return true;
        }
        case 29:
        case 30: // SuspendThread / iSuspendThread
        {
            IopThread *thread = findThread(static_cast<int>(cpu.gpr[4]));
            if (!thread)
            {
                setV0(-1);
                return true;
            }
            if (thread->state == IopThreadState::Delay)
                m_delayDirty = true;
            thread->state = IopThreadState::Suspended;
            if (m_currentThread == thread)
                cpu.yielded = true;
            setV0(0);
            return true;
        }
        case 31:
        case 32: // ResumeThread / iResumeThread
        {
            IopThread *thread = findThread(static_cast<int>(cpu.gpr[4]));
            if (!thread)
            {
                setV0(-1);
                return true;
            }
            if (thread->state == IopThreadState::Suspended)
                thread->state = IopThreadState::Ready;
            setV0(0);
            return true;
        }
        case 33: // DelayThread
            if (m_currentThread != nullptr)
            {
                const uint64_t delayCycles = (static_cast<uint64_t>(cpu.gpr[4]) * kIopClockHz + 999'999ull) / 1'000'000ull;
                delayCurrentUntil(currentCycle + std::max<uint64_t>(delayCycles, 1u), cpu);
            }
            setV0(0);
            return true;
        case 34: // GetSystemTime
            m_memory.write32(cpu.gpr[4], static_cast<uint32_t>(currentCycle));
            m_memory.write32(cpu.gpr[4] + 4u, static_cast<uint32_t>(currentCycle >> 32u));
            setV0(0);
            return true;
        case 35:
        case 36:
        case 37:
        case 38:
            setV0(0);
            return true;
        case 39: // USec2SysClock
        {
            const uint64_t cycles = (static_cast<uint64_t>(cpu.gpr[4]) * kIopClockHz) / 1'000'000ull;
            m_memory.write32(cpu.gpr[5], static_cast<uint32_t>(cycles));
            m_memory.write32(cpu.gpr[5] + 4u, static_cast<uint32_t>(cycles >> 32u));
            setV0(0);
            return true;
        }
        case 40:
        {
            const uint64_t cycles = static_cast<uint64_t>(m_memory.read32(cpu.gpr[4])) | (static_cast<uint64_t>(m_memory.read32(cpu.gpr[4] + 4u)) << 32u);
            const uint64_t usec = (cycles * 1'000'000ull) / kIopClockHz;
            if (cpu.gpr[5] != 0u)
                m_memory.write32(cpu.gpr[5], static_cast<uint32_t>(usec / 1'000'000ull));
            if (cpu.gpr[6] != 0u)
                m_memory.write32(cpu.gpr[6], static_cast<uint32_t>(usec % 1'000'000ull));
            setV0(0);
            return true;
        }
        case 41:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    bool IopKernel::referThreadStatus(int id, uint32_t outputAddress)
    {
        if (id == 0 && m_currentThread != nullptr)
            id = m_currentThread->id;
        IopThread *threadPtr = findThread(id);
        if (!threadPtr || outputAddress == 0u)
            return false;

        const IopThread &thread = *threadPtr;
        uint32_t status = 0x10u;
        switch (thread.state)
        {
        case IopThreadState::Running:
            status = 0x01u;
            break;
        case IopThreadState::Ready:
            status = 0x02u;
            break;
        case IopThreadState::Sleep:
        case IopThreadState::Delay:
        case IopThreadState::Semaphore:
        case IopThreadState::EventFlag:
            status = 0x04u;
            break;
        case IopThreadState::Suspended:
            status = 0x08u;
            break;
        default:
            status = 0x10u;
            break;
        }

        m_memory.write32(outputAddress + 0u, thread.attr);
        m_memory.write32(outputAddress + 4u, thread.option);
        m_memory.write32(outputAddress + 8u, status);
        m_memory.write32(outputAddress + 12u, thread.entry);
        m_memory.write32(outputAddress + 16u, thread.stackBase);
        m_memory.write32(outputAddress + 20u, thread.stackSize);
        m_memory.write32(outputAddress + 24u, thread.cpu.gpr[28]);
        m_memory.write32(outputAddress + 28u, thread.initialPriority);
        m_memory.write32(outputAddress + 32u, thread.priority);
        m_memory.write32(outputAddress + 36u, thread.state == IopThreadState::Sleep ? 1u : thread.state == IopThreadState::Delay   ? 2u
                                                                                       : thread.state == IopThreadState::Semaphore ? 3u
                                                                                       : thread.state == IopThreadState::EventFlag ? 4u
                                                                                                                                   : 0u);
        m_memory.write32(outputAddress + 40u, static_cast<uint32_t>(thread.waitId));
        m_memory.write32(outputAddress + 44u, static_cast<uint32_t>(thread.wakeupCount));
        return true;
    }

    bool IopKernel::dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4:
        {
            const uint32_t descriptor = cpu.gpr[4];
            Semaphore semaphore;
            semaphore.id = static_cast<int>(m_nextSemaphoreId++);
            semaphore.attr = m_memory.read32(descriptor + 0u);
            semaphore.option = m_memory.read32(descriptor + 4u);
            semaphore.current = static_cast<int>(m_memory.read32(descriptor + 8u));
            semaphore.maximum = std::max(1, static_cast<int>(m_memory.read32(descriptor + 12u)));
            m_semaphores.emplace(semaphore.id, semaphore);
            setV0(semaphore.id);
            return true;
        }
        case 5:
            setV0(m_semaphores.erase(static_cast<int>(cpu.gpr[4])) != 0u ? 0 : -1);
            return true;
        case 6:
        case 7:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.current < it->second.maximum)
                ++it->second.current;
            wakeOneSemaphore(id);
            setV0(0);
            return true;
        }
        case 8:
        case 9:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(-1);
                return true;
            }
            if (it->second.current > 0)
            {
                --it->second.current;
                setV0(0);
            }
            else if (ordinal == 9)
                setV0(-419);
            else if (m_currentThread != nullptr)
            {
                m_currentThread->state = IopThreadState::Semaphore;
                m_currentThread->waitId = id;
                cpu.yielded = true;
                setV0(0);
            }
            return true;
        }
        case 11:
        case 12:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const auto it = m_semaphores.find(id);
            if (it == m_semaphores.end())
            {
                setV0(-1);
                return true;
            }
            const uint32_t outputAddress = cpu.gpr[5];
            if (outputAddress != 0u)
            {
                m_memory.write32(outputAddress + 0u, it->second.attr);
                m_memory.write32(outputAddress + 4u, it->second.option);
                m_memory.write32(outputAddress + 8u, 0u);
                m_memory.write32(outputAddress + 12u, static_cast<uint32_t>(it->second.maximum));
                m_memory.write32(outputAddress + 16u, static_cast<uint32_t>(it->second.current));
                uint32_t waiters = 0u;
                for (const auto &threadPtr : m_threads)
                {
                    if (threadPtr->state == IopThreadState::Semaphore && threadPtr->waitId == id)
                        ++waiters;
                }
                m_memory.write32(outputAddress + 20u, waiters);
            }
            setV0(0);
            return true;
        }
        default:
            return false;
        }
    }

    void IopKernel::wakeOneSemaphore(int id)
    {
        IopThread *best = nullptr;
        for (const auto &threadPtr : m_threads)
        {
            IopThread &thread = *threadPtr;
            if (thread.state != IopThreadState::Semaphore || thread.waitId != id)
                continue;
            if (best == nullptr || thread.priority < best->priority)
                best = &thread;
        }

        const auto semaphore = m_semaphores.find(id);
        if (best != nullptr && semaphore != m_semaphores.end() && semaphore->second.current > 0)
        {
            --semaphore->second.current;
            best->state = IopThreadState::Ready;
            best->waitId = 0;
        }
    }

    bool IopKernel::eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode)
    {
        if (bits == 0u)
            return false;
        return (mode & 1u) != 0u ? (event.bits & bits) != 0u : (event.bits & bits) == bits;
    }

    void IopKernel::wakeEventWaiters(EventFlag &event)
    {
        for (const auto &threadPtr : m_threads)
        {
            IopThread &thread = *threadPtr;
            if (thread.state != IopThreadState::EventFlag || thread.waitId != event.id)
                continue;
            if (!eventSatisfied(event, thread.waitBits, thread.waitMode))
                continue;

            if (thread.waitResultAddress != 0u)
                m_memory.write32(thread.waitResultAddress, event.bits);
            thread.cpu.gpr[2] = 0u;
            if ((thread.waitMode & 0x10u) != 0u)
                event.bits = 0u;
            thread.state = IopThreadState::Ready;
            thread.waitId = 0;
            thread.waitBits = 0;
            thread.waitMode = 0;
            thread.waitResultAddress = 0;
            if (event.bits == 0u)
                break;
        }
    }

    int IopKernel::createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits)
    {
        EventFlag event;
        event.id = static_cast<int>(m_nextEventFlagId++);
        event.attr = attr;
        event.option = option;
        event.bits = bits;
        const int id = event.id;
        m_eventFlags.emplace(id, event);
        return id;
    }

    bool IopKernel::setInternalEventFlag(int id, uint32_t bits)
    {
        const auto event = m_eventFlags.find(id);
        if (event == m_eventFlags.end())
            return false;
        event->second.bits |= bits;
        wakeEventWaiters(event->second);
        return true;
    }

    bool IopKernel::dispatchEventImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](int32_t value)
        {
            cpu.gpr[2] = static_cast<uint32_t>(value);
        };

        switch (ordinal)
        {
        case 4:
        {
            const uint32_t descriptor = cpu.gpr[4];
            setV0(createInternalEventFlag(m_memory.read32(descriptor + 0u),
                                          m_memory.read32(descriptor + 4u),
                                          m_memory.read32(descriptor + 8u)));
            return true;
        }
        case 5:
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            if (m_eventFlags.erase(id) == 0u)
            {
                setV0(-1);
                return true;
            }
            for (const auto &threadPtr : m_threads)
            {
                IopThread &thread = *threadPtr;
                if (thread.state == IopThreadState::EventFlag && thread.waitId == id)
                {
                    thread.state = IopThreadState::Ready;
                    thread.waitId = 0;
                    thread.cpu.gpr[2] = static_cast<uint32_t>(-1);
                }
            }
            setV0(0);
            return true;
        }
        case 6:
        case 7:
        {
            if (!setInternalEventFlag(static_cast<int>(cpu.gpr[4]), cpu.gpr[5]))
            {
                setV0(-1);
                return true;
            }
            setV0(0);
            return true;
        }
        case 8:
        case 9:
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            // IOP ClearEventFlag applies a mask: callers pass ~bitsToClear.
            event->second.bits &= cpu.gpr[5];
            setV0(0);
            return true;
        }
        case 10: // WaitEventFlag
        case 11: // PollEventFlag
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            const uint32_t bits = cpu.gpr[5];
            const uint32_t mode = cpu.gpr[6];
            if (eventSatisfied(event->second, bits, mode))
            {
                if (cpu.gpr[7] != 0u)
                    m_memory.write32(cpu.gpr[7], event->second.bits);
                if ((mode & 0x10u) != 0u)
                    event->second.bits = 0u;
                setV0(0);
            }
            else if (ordinal == 11)
                setV0(-418);
            else if (m_currentThread != nullptr)
            {
                m_currentThread->state = IopThreadState::EventFlag;
                m_currentThread->waitId = event->second.id;
                m_currentThread->waitBits = bits;
                m_currentThread->waitMode = mode;
                m_currentThread->waitResultAddress = cpu.gpr[7];
                setV0(0);
                cpu.yielded = true;
            }
            else
                setV0(-418);
            return true;
        }
        case 13:
        case 14:
        {
            const auto event = m_eventFlags.find(static_cast<int>(cpu.gpr[4]));
            if (event == m_eventFlags.end())
            {
                setV0(-1);
                return true;
            }
            if (cpu.gpr[5] != 0u)
            {
                uint32_t waiters = 0u;
                for (const auto &threadPtr : m_threads)
                {
                    if (threadPtr->state == IopThreadState::EventFlag && threadPtr->waitId == event->second.id)
                        ++waiters;
                }
                m_memory.write32(cpu.gpr[5] + 0u, event->second.attr);
                m_memory.write32(cpu.gpr[5] + 4u, event->second.option);
                m_memory.write32(cpu.gpr[5] + 8u, event->second.bits);
                m_memory.write32(cpu.gpr[5] + 12u, event->second.bits);
                m_memory.write32(cpu.gpr[5] + 16u, waiters);
            }
            setV0(0);
            return true;
        }
        default:
            return false;
        }
    }

    void IopKernel::sleepCurrent(IopCpuState &cpu)
    {
        if (m_currentThread == nullptr)
            return;
        m_currentThread->state = IopThreadState::Sleep;
        cpu.yielded = true;
    }

    void IopKernel::delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu)
    {
        if (m_currentThread == nullptr)
            return;
        m_currentThread->wakeCycle = wakeCycle;
        m_currentThread->state = IopThreadState::Delay;
        cpu.yielded = true;
        if (wakeCycle < m_minDelayWakeCycle)
            m_minDelayWakeCycle = wakeCycle;
        if (wakeCycle < m_cachedDelayWakeCycle)
            m_cachedDelayWakeCycle = wakeCycle;
    }

    IopThread *IopKernel::beginNextReady(uint64_t currentCycle)
    {
        if (currentCycle >= m_minDelayWakeCycle)
        {
            uint64_t nextMin = UINT64_MAX;
            for (const auto &threadPtr : m_threads)
            {
                IopThread &thread = *threadPtr;
                if (thread.state == IopThreadState::Delay)
                {
                    if (thread.wakeCycle <= currentCycle)
                        thread.state = IopThreadState::Ready;
                    else if (thread.wakeCycle < nextMin)
                        nextMin = thread.wakeCycle;
                }
            }
            m_minDelayWakeCycle = nextMin;
            m_cachedDelayWakeCycle = nextMin;
            m_delayDirty = false;
        }

        IopThread *next = nullptr;
        for (const auto &threadPtr : m_threads)
        {
            IopThread &thread = *threadPtr;
            if (thread.state != IopThreadState::Ready)
                continue;
            if (next == nullptr || thread.priority < next->priority ||
                (thread.priority == next->priority && thread.id < next->id))
                next = &thread;
        }
        if (next == nullptr)
            return nullptr;

        m_currentThread = next;
        next->state = IopThreadState::Running;
        next->cpu.stopped = false;
        next->cpu.yielded = false;
        return next;
    }

    uint64_t IopKernel::nextWakeCycle(uint64_t fallback) const
    {
        if (m_delayDirty)
        {
            uint64_t nextWake = UINT64_MAX;
            for (const auto &threadPtr : m_threads)
            {
                if (threadPtr->state == IopThreadState::Delay)
                    nextWake = std::min(nextWake, threadPtr->wakeCycle);
            }
            m_cachedDelayWakeCycle = nextWake;
            m_delayDirty = false;
        }
        return std::min(fallback, m_cachedDelayWakeCycle);
    }

    void IopKernel::endTimeslice(IopThread &thread, uint32_t returnSentinel)
    {
        if (thread.cpu.pc == returnSentinel || thread.cpu.stopped)
            thread.state = IopThreadState::Dormant;
        else if (thread.state == IopThreadState::Running)
            thread.state = IopThreadState::Ready;
        m_currentThread = nullptr;
        cleanupDeadThreads();
    }

    void IopKernel::cleanupDeadThreads()
    {
        if (!m_hasDeadThreads)
            return;
        m_hasDeadThreads = false;
        for (auto thread = m_threads.begin(); thread != m_threads.end();)
        {
            if ((*thread)->state != IopThreadState::Dead)
            {
                ++thread;
                continue;
            }
            if ((*thread)->state == IopThreadState::Delay)
                m_delayDirty = true;
            if ((*thread)->stackBase != 0u)
                (void)m_memory.freeAllocation((*thread)->stackBase);
            thread = m_threads.erase(thread);
        }
    }

    void IopKernel::terminateThreadsInRange(uint32_t base, uint32_t size)
    {
        for (const auto &threadPtr : m_threads)
        {
            IopThread &thread = *threadPtr;
            const uint32_t pc = IopMemory::physicalAddress(thread.cpu.pc);
            if (pc >= base && pc < base + size)
            {
                if (thread.state == IopThreadState::Delay)
                    m_delayDirty = true;
                thread.state = IopThreadState::Dead;
                m_hasDeadThreads = true;
            }
        }
    }

    void IopKernel::saveState(std::vector<uint8_t> &out) const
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

        constexpr uint32_t kVersion = 1u;
        appendPod(kVersion);
        appendPod(m_nextThreadId);
        appendPod(m_nextSemaphoreId);
        appendPod(m_nextEventFlagId);
        const int32_t currentId = m_currentThread ? static_cast<int32_t>(m_currentThread->id) : 0;
        appendPod(currentId);
        appendPod(m_minDelayWakeCycle);
        appendBool(m_hasDeadThreads);

        const uint32_t threadCount = static_cast<uint32_t>(m_threads.size());
        appendPod(threadCount);
        for (const auto &threadPtr : m_threads)
        {
            const IopThread &t = *threadPtr;
            const int32_t tid = static_cast<int32_t>(t.id);
            const uint8_t st = static_cast<uint8_t>(t.state);
            appendPod(tid);
            appendPod(st);

            appendPod(t.cpu.gpr);
            appendPod(t.cpu.hi);
            appendPod(t.cpu.lo);
            appendPod(t.cpu.pc);
            appendPod(t.cpu.cop0);
            appendPod(t.cpu.pendingLoadReg);
            appendPod(t.cpu.pendingLoadValue);
            appendBool(t.cpu.pendingLoad);
            appendBool(t.cpu.branchPending);
            appendPod(t.cpu.branchTarget);
            appendBool(t.cpu.stopped);
            appendBool(t.cpu.yielded);
            appendBool(t.cpu.exception);

            appendPod(t.entry);
            appendPod(t.stackBase);
            appendPod(t.stackSize);
            appendPod(t.priority);
            appendPod(t.initialPriority);
            appendPod(t.option);
            appendPod(t.attr);
            appendPod(t.wakeCycle);
            const int32_t waitId = static_cast<int32_t>(t.waitId);
            appendPod(waitId);
            appendPod(t.waitBits);
            appendPod(t.waitMode);
            appendPod(t.waitResultAddress);
            const int32_t wakeupCount = static_cast<int32_t>(t.wakeupCount);
            appendPod(wakeupCount);
        }

        const uint32_t semaCount = static_cast<uint32_t>(m_semaphores.size());
        appendPod(semaCount);
        for (const auto &[key, s] : m_semaphores)
        {
            const int32_t k = static_cast<int32_t>(key);
            const int32_t id = static_cast<int32_t>(s.id);
            const int32_t cur = static_cast<int32_t>(s.current);
            const int32_t maxV = static_cast<int32_t>(s.maximum);
            appendPod(k);
            appendPod(id);
            appendPod(s.attr);
            appendPod(s.option);
            appendPod(cur);
            appendPod(maxV);
        }

        const uint32_t evCount = static_cast<uint32_t>(m_eventFlags.size());
        appendPod(evCount);
        for (const auto &[key, e] : m_eventFlags)
        {
            const int32_t k = static_cast<int32_t>(key);
            const int32_t id = static_cast<int32_t>(e.id);
            appendPod(k);
            appendPod(id);
            appendPod(e.bits);
            appendPod(e.attr);
            appendPod(e.option);
        }
    }

    bool IopKernel::loadState(const uint8_t *data, size_t size, size_t &offset)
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

        uint32_t version = 0u;
        uint32_t nextThreadId = 1u;
        uint32_t nextSemaphoreId = 1u;
        uint32_t nextEventFlagId = 1u;
        int32_t currentId = 0;
        uint64_t minDelayWakeCycle = UINT64_MAX;
        bool hasDeadThreads = false;
        if (!readPod(version) || version != 1u ||
            !readPod(nextThreadId) || !readPod(nextSemaphoreId) || !readPod(nextEventFlagId) ||
            !readPod(currentId) || !readPod(minDelayWakeCycle) || !readBool(hasDeadThreads))
            return false;

        uint32_t threadCount = 0u;
        if (!readPod(threadCount) || threadCount > 4096u)
            return false;

        std::vector<std::unique_ptr<IopThread>> threads;
        threads.reserve(threadCount);
        IopThread *currentThreadPtr = nullptr;
        uint64_t recomputedMinDelay = UINT64_MAX;
        for (uint32_t i = 0u; i < threadCount; ++i)
        {
            auto t = std::make_unique<IopThread>();
            int32_t tid = 0;
            uint8_t st = 0u;
            int32_t waitId = 0;
            int32_t wakeupCount = 0;
            if (!readPod(tid) || !readPod(st) || st > static_cast<uint8_t>(IopThreadState::Dead))
                return false;
            t->id = static_cast<int>(tid);
            t->state = static_cast<IopThreadState>(st);

            if (!readPod(t->cpu.gpr) || !readPod(t->cpu.hi) || !readPod(t->cpu.lo) ||
                !readPod(t->cpu.pc) || !readPod(t->cpu.cop0) ||
                !readPod(t->cpu.pendingLoadReg) || !readPod(t->cpu.pendingLoadValue) ||
                !readBool(t->cpu.pendingLoad) || !readBool(t->cpu.branchPending) ||
                !readPod(t->cpu.branchTarget) || !readBool(t->cpu.stopped) ||
                !readBool(t->cpu.yielded) || !readBool(t->cpu.exception) ||
                !readPod(t->entry) || !readPod(t->stackBase) || !readPod(t->stackSize) ||
                !readPod(t->priority) || !readPod(t->initialPriority) ||
                !readPod(t->option) || !readPod(t->attr) || !readPod(t->wakeCycle) ||
                !readPod(waitId) || !readPod(t->waitBits) || !readPod(t->waitMode) ||
                !readPod(t->waitResultAddress) || !readPod(wakeupCount))
                return false;

            t->waitId = static_cast<int>(waitId);
            t->wakeupCount = static_cast<int>(wakeupCount);
            if (t->state == IopThreadState::Delay && t->wakeCycle < recomputedMinDelay)
                recomputedMinDelay = t->wakeCycle;
            if (currentId != 0 && t->id == static_cast<int>(currentId))
                currentThreadPtr = t.get();
            threads.push_back(std::move(t));
        }

        if (currentId != 0 && currentThreadPtr == nullptr)
            return false;

        uint32_t semaCount = 0u;
        if (!readPod(semaCount) || semaCount > 4096u)
            return false;
        std::map<int, Semaphore> semaphores;
        for (uint32_t i = 0u; i < semaCount; ++i)
        {
            int32_t k = 0;
            int32_t id = 0;
            int32_t cur = 0;
            int32_t maxV = 0;
            Semaphore s{};
            if (!readPod(k) || !readPod(id) || !readPod(s.attr) || !readPod(s.option) ||
                !readPod(cur) || !readPod(maxV))
                return false;
            s.id = static_cast<int>(id);
            s.current = static_cast<int>(cur);
            s.maximum = static_cast<int>(maxV);
            semaphores.emplace(static_cast<int>(k), s);
        }

        uint32_t evCount = 0u;
        if (!readPod(evCount) || evCount > 4096u)
            return false;
        std::map<int, EventFlag> eventFlags;
        for (uint32_t i = 0u; i < evCount; ++i)
        {
            int32_t k = 0;
            int32_t id = 0;
            EventFlag e{};
            if (!readPod(k) || !readPod(id) || !readPod(e.bits) || !readPod(e.attr) || !readPod(e.option))
                return false;
            e.id = static_cast<int>(id);
            eventFlags.emplace(static_cast<int>(k), e);
        }

        m_threads = std::move(threads);
        m_semaphores = std::move(semaphores);
        m_eventFlags = std::move(eventFlags);
        m_nextThreadId = nextThreadId;
        m_nextSemaphoreId = nextSemaphoreId;
        m_nextEventFlagId = nextEventFlagId;
        m_currentThread = currentThreadPtr;
        m_minDelayWakeCycle = std::min(minDelayWakeCycle, recomputedMinDelay);
        m_cachedDelayWakeCycle = recomputedMinDelay;
        m_delayDirty = true;
        m_hasDeadThreads = hasDeadThreads;
        offset = cursor;
        return true;
    }
}
