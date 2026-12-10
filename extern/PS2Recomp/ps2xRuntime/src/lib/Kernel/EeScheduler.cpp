#include "runtime/ee_scheduler.h"
#include "runtime/ps2_save_state.h"

#include "ps2_log.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <iostream>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>

std::atomic<uint64_t> g_profEeGuestUs{0};



extern void ps2SetThreadSchedulerSync(const PS2Memory *mem, void *ctx, void (*syncFn)(void *, bool forceNextOnly)) noexcept;

namespace
{
    struct SchedulerBatchState
    {
        const EeScheduler *sched = nullptr;
        uint64_t pendingSubCycles = 0u;
        uint64_t batchLimit = 8192u;
        bool forceNextFlush = false;
    };
    std::mutex g_schedBatchMutex;
    std::vector<std::unique_ptr<SchedulerBatchState>> g_schedBatches;
    thread_local const EeScheduler *t_lastBatchSched = nullptr;
    thread_local SchedulerBatchState *t_lastBatchState = nullptr;

    SchedulerBatchState *getSchedulerBatch(const EeScheduler *sched) noexcept
    {
        if (t_lastBatchSched == sched && t_lastBatchState)
            return t_lastBatchState;
        std::lock_guard<std::mutex> lock(g_schedBatchMutex);
        for (const auto &ptr : g_schedBatches)
        {
            if (ptr->sched == sched)
            {
                t_lastBatchSched = sched;
                t_lastBatchState = ptr.get();
                return t_lastBatchState;
            }
        }
        auto ptr = std::make_unique<SchedulerBatchState>();
        ptr->sched = sched;
        SchedulerBatchState *raw = ptr.get();
        g_schedBatches.push_back(std::move(ptr));
        t_lastBatchSched = sched;
        t_lastBatchState = raw;
        return raw;
    }

    void schedTimerSyncCallback(void *ctx, bool forceNextOnly) noexcept
    {
        static_cast<EeScheduler *>(ctx)->onTimerSync(forceNextOnly);
    }

    inline bool isEnvFlagEnabled(const char *name) noexcept
    {
        const char *v = std::getenv(name);
        return v && v[0] != '\0' && v[0] != '0';
    }
}

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_ERROR = -1;
    constexpr int KE_ILLEGAL_PRIORITY = -403;
    constexpr int KE_ILLEGAL_THID = -406;
    constexpr int KE_UNKNOWN_THID = -407;
    constexpr int KE_UNKNOWN_SEMID = -408;
    constexpr int KE_UNKNOWN_EVFID = -409;
    constexpr int KE_DORMANT = -413;
    constexpr int KE_NOT_DORMANT = -414;
    constexpr int KE_NOT_SUSPEND = -415;
    constexpr int KE_NOT_WAIT = -416;
    constexpr int KE_RELEASE_WAIT = -418;
    constexpr int KE_SEMA_ZERO = -419;
    constexpr int KE_SEMA_OVF = -420;
    constexpr int KE_EVF_COND = -421;
    constexpr int KE_WAIT_DELETE = -425;

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;

    uint64_t parseConfiguredVsyncHz() noexcept
    {
        if (const char *envHz = std::getenv("DOTHACK_VSYNC_HZ"); envHz && envHz[0] != '\0')
        {
            char *end = nullptr;
            errno = 0;
            const long hz = std::strtol(envHz, &end, 10);
            if (errno == 0 && end != envHz && *end == '\0' && hz > 0)
            {
                return static_cast<uint64_t>(std::clamp(hz, 30L, 120L));
            }
        }
        return 60u;
    }

    bool parseConfiguredTurboMode() noexcept
    {
        const char *turbo = std::getenv("DOTHACK_TURBO");
        const char *fastHeadless = std::getenv("DOTHACK_FAST_HEADLESS");
        return (turbo != nullptr && turbo[0] == '1') ||
               (fastHeadless != nullptr && fastHeadless[0] == '1');
    }

    constexpr auto kVBlankDuration = std::chrono::microseconds(500);
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    std::chrono::nanoseconds scaleHostDuration(std::chrono::nanoseconds d, float mult) noexcept
    {
        if (mult == 1.0f || !(mult > 0.0f) || d.count() <= 0)
            return d;
        const double scaled = static_cast<double>(d.count()) / static_cast<double>(mult);
        const int64_t ns = static_cast<int64_t>(scaled);
        return std::chrono::nanoseconds(ns > 0 ? ns : 1);
    }
    constexpr uint64_t kVBlankDurationCycles = microsecondsToEeCycles(500u);
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime)
{
    m_vsyncHz = parseConfiguredVsyncHz();
    m_vblankPeriodCycles = (kEeClockHz + m_vsyncHz / 2ull) / m_vsyncHz;
    m_turboMode = parseConfiguredTurboMode();
}

EeScheduler::~EeScheduler()
{
    requestStop();
}

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    m_readyQueues = {};
    m_threads.clear();
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    m_nextInvocationThreadId = -1;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_eeCycle = 0u;
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    const bool stopAlreadyRequested = m_runtime.isStopRequested();
    m_stopRequested.store(stopAlreadyRequested, std::memory_order_release);
    m_exited.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_externalEventPending.store(false, std::memory_order_release);
    m_safePointWakeRequested.store(false, std::memory_order_release);
    m_vblankRebaseNeeded.store(false, std::memory_order_release);
    m_debugPublishCountdown = 0u;
    m_vsyncHz = parseConfiguredVsyncHz();
    m_vblankPeriodCycles = (kEeClockHz + m_vsyncHz / 2ull) / m_vsyncHz;
    m_turboMode = parseConfiguredTurboMode();
    m_dothackRotateCycleCount = 0u;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick.store(0u, std::memory_order_release);
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();
    m_runtime.takeEeFastAccum();
    m_runtime.setEeFastPending(stopAlreadyRequested || m_runtime.isStopRequested());
    {
        SchedulerBatchState *b = getSchedulerBatch(this);
        b->pendingSubCycles = 0u;
        b->batchLimit = 8192u;
        b->forceNextFlush = false;
    }

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threads.emplace(main.id, std::move(main));
    m_readyQueues[0].push_back(kMainThreadId);
    m_vblankOrigin = std::chrono::steady_clock::now();
    m_vblankGridTick = 1u;
    scheduleEvent(m_eeCycle + m_vblankPeriodCycles,
                  vblankHostDeadlineForGridTick(m_vblankGridTick),
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshot(true);
    if (m_runtime.isStopRequested())
    {
        m_stopRequested.store(true, std::memory_order_release);
        m_runtime.setEeFastPending(true);
    }
}

void EeScheduler::run()
{
    assertExecutor();
    m_running.store(true, std::memory_order_release);
    struct SyncGuard
    {
        explicit SyncGuard(const PS2Memory *m, void *ctx) noexcept { ps2SetThreadSchedulerSync(m, ctx, schedTimerSyncCallback); }
        ~SyncGuard() noexcept { ps2SetThreadSchedulerSync(nullptr, nullptr, nullptr); }
    } syncGuard(&m_runtime.memory(), this);

    while (!m_stopRequested.load(std::memory_order_acquire) && !m_runtime.isStopRequested())
    {
        processPendingEvents();
        if (m_stopRequested.load(std::memory_order_acquire) || m_runtime.isStopRequested())
        {
            break;
        }

        if (m_vblankRebaseNeeded.exchange(false, std::memory_order_acq_rel))
        {
            std::lock_guard lock(m_eventMutex);
            rebaseVBlankOriginLocked();
        }

        if (m_hostPaused.load(std::memory_order_acquire))
        {
            accountCycles(0u);
            while (m_hostPaused.load(std::memory_order_acquire) &&
                   !m_stopRequested.load(std::memory_order_acquire) &&
                   !m_runtime.isStopRequested())
            {
                if (m_safePointWakeRequested.exchange(false, std::memory_order_acq_rel))
                {
                    SafePointCallback cb;
                    {
                        std::lock_guard spLock(m_safePointMutex);
                        cb = m_safePointCallback;
                    }
                    if (cb)
                    {
                        cb();
                    }
                    if (!m_hostPaused.load(std::memory_order_acquire) ||
                        m_stopRequested.load(std::memory_order_acquire) ||
                        m_runtime.isStopRequested())
                    {
                        break;
                    }
                }
                std::unique_lock lock(m_eventMutex);
                m_eventCv.wait(lock, [this]()
                               { return !m_hostPaused.load(std::memory_order_acquire) ||
                                        m_safePointWakeRequested.load(std::memory_order_acquire) ||
                                        m_stopRequested.load(std::memory_order_acquire) ||
                                        m_runtime.isStopRequested(); });
            }
            {
                std::lock_guard lock(m_eventMutex);
                m_vblankRebaseNeeded.store(false, std::memory_order_release);
                rebaseVBlankOriginLocked();
            }
            if (m_stopRequested.load(std::memory_order_acquire) || m_runtime.isStopRequested())
            {
                break;
            }
        }

        if (m_safePointWakeRequested.exchange(false, std::memory_order_acq_rel))
        {
            accountCycles(0u);
            SafePointCallback cb;
            {
                std::lock_guard spLock(m_safePointMutex);
                cb = m_safePointCallback;
            }
            if (cb)
            {
                cb();
            }
            if (m_stopRequested.load(std::memory_order_acquire) || m_runtime.isStopRequested())
            {
                break;
            }
        }

        if (m_currentThreadId == 0)
        {
            GuestThread *next = selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                copyMainContextToRuntime();
                publishIdleDebugContext();
                publishSnapshot(true);
                waitForEvent();
                continue;
            }
            if (next)
            {
                makeRunning(*next);
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                GuestInvocation invocation = std::move(m_pendingInvocations.front());
                m_pendingInvocations.pop_front();
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                if (getRegU32(&invocation.context, 29) == 0u)
                {
                    SET_GPR_U32(&invocation.context, 29, invocationStackTop());
                }
                owner->invocations.push_back(std::move(invocation));
            }
        }

        GuestThread *running = currentThread();
        assert(running != nullptr);
        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            try
            {
                completion(running->activeContext());
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        if (running->resumeAction.hasAction())
        {
            const EeCompletionAction action = running->resumeAction;
            running->resumeAction = {};
            try
            {
                if (action.kind == EeCompletionActionKind::SetPc)
                {
                    running->activeContext().pc = action.arg0;
                }
                else if (action.kind == EeCompletionActionKind::CdStReadContinue)
                {
                    if (static_cast<int32_t>(getRegU32(&running->activeContext(), 2)) >= 0)
                    {
                        ps2_stubs::resumeCdStReadFromAction(m_rdram,
                                                            &running->activeContext(),
                                                            &m_runtime,
                                                            action.arg0,
                                                            action.arg1,
                                                            action.arg2,
                                                            action.arg3);
                    }
                }
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &context = running->activeContext();
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        publishDebugContext(context);

        if (context.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                    }
                }
                if (running->invocations.empty() && m_currentThreadId == running->id)
                {
                    if (running->suspendCount != 0)
                    {
                        running->status = EeThreadStatus::Suspended;
                        m_currentThreadId = 0;
                        m_rescheduleRequested = false;
                        m_timeSliceExpired = false;
                        publishSnapshot();
                    }
                    else if (m_rescheduleRequested)
                    {
                        enqueueReady(*running, !m_timeSliceExpired);
                        m_currentThreadId = 0;
                        m_rescheduleRequested = false;
                        m_timeSliceExpired = false;
                    }
                }
                continue;
            }
            makeDormant(*running);
            m_currentThreadId = 0;
            copyMainContextToRuntime();
            publishIdleDebugContext();
            publishSnapshot(true);
            continue;
        }

        if (!m_pendingInvocations.empty() && running->invocations.empty())
        {
            GuestInvocation invocation = std::move(m_pendingInvocations.front());
            m_pendingInvocations.pop_front();
            if (getRegU32(&invocation.context, 29) == 0u)
            {
                SET_GPR_U32(&invocation.context, 29, invocationStackTop());
            }
            running->invocations.push_back(std::move(invocation));
            continue;
        }

        if (!m_runtime.hasFunction(context.pc))
        {
            if (!running->invocations.empty())
            {
                context.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &context,
                                                context.pc,
                                                context.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }
        PS2Runtime::RecompiledFunction function = m_runtime.lookupFunction(context.pc);

        if (checkpointDue(kGuestDispatchCycles))
        {
            continue;
        }

        try
        {
            m_insideInterrupt =
                !running->invocations.empty() &&
                (running->invocations.back().kind == GuestInvocationKind::Interrupt ||
                 running->invocations.back().kind == GuestInvocationKind::GsCallback ||
                 running->invocations.back().kind == GuestInvocationKind::Alarm);
            static const bool s_profEe = isEnvFlagEnabled("DOTHACK_PROFILE");
            const auto eeT0 = s_profEe ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            struct EeProfGuard
            {
                bool enabled;
                std::chrono::steady_clock::time_point t0;
                ~EeProfGuard()
                {
                    if (enabled)
                    {
                        const auto t1 = std::chrono::steady_clock::now();
                        g_profEeGuestUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
                    }
                }
            } eeProfGuard{s_profEe, eeT0};

            m_guestExecuting.store(true, std::memory_order_release);
            function(m_rdram, &context, &m_runtime);
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (const EeDispatcherTransfer &)
        {


            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (...)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw;
        }

        processPendingEvents();
        if (m_rescheduleRequested && m_currentThreadId != 0)
        {
            GuestThread *preempted = currentThread();
            assert(preempted != nullptr);
            const bool activeInterrupt =
                !preempted->invocations.empty() &&
                (preempted->invocations.back().kind == GuestInvocationKind::Interrupt ||
                 preempted->invocations.back().kind == GuestInvocationKind::GsCallback ||
                 preempted->invocations.back().kind == GuestInvocationKind::Alarm);
            if (!activeInterrupt)
            {
                if (preempted->suspendCount != 0)
                {
                    preempted->status = EeThreadStatus::Suspended;
                }
                else
                {
                    enqueueReady(*preempted, !m_timeSliceExpired);
                }
                m_currentThreadId = 0;
                m_rescheduleRequested = false;
                m_timeSliceExpired = false;
            }
        }
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    {
        std::lock_guard notifyLock(m_vsyncNotifyMutex);
        m_exited.store(true, std::memory_order_release);
    }
    m_vsyncNotifyCv.notify_all();
    copyMainContextToRuntime();
    publishSnapshot(true);
}

void EeScheduler::requestStop()
{
    {
        std::lock_guard lock(m_eventMutex);
        m_stopRequested.store(true, std::memory_order_release);
        m_externalEventPending.store(true, std::memory_order_release);
        m_checkpointPending.store(true, std::memory_order_release);
        m_runtime.setEeFastPending(true);
    }
    m_eventCv.notify_all();
    {
        std::lock_guard notifyLock(m_vsyncNotifyMutex);
    }
    m_vsyncNotifyCv.notify_all();
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        m_externalEventPending.store(true, std::memory_order_release);
        m_checkpointPending.store(true, std::memory_order_release);
        m_runtime.setEeFastPending(true);
    }
    m_eventCv.notify_one();
}

bool EeScheduler::checkpointDue(uint32_t cycles) noexcept
{
    SchedulerBatchState *b = getSchedulerBatch(this);
    const uint64_t step = std::max<uint64_t>(1u, cycles);
    const uint64_t fastAccum = static_cast<uint64_t>(m_runtime.takeEeFastAccum());
    const uint64_t delta = fastAccum + step;
    m_eeCycle += delta;
    b->pendingSubCycles += delta;

    if (b->pendingSubCycles >= b->batchLimit || b->forceNextFlush)
    {
        accountCycles(0u);
    }

    if (m_checkpointPending.load(std::memory_order_acquire) ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        if (b->pendingSubCycles != 0u)
            accountCycles(0u);
        m_runtime.setEeFastPending(true);
        m_runtime.clearEeFastBudget();
        return true;
    }

    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
    {
        if (b->pendingSubCycles != 0u)
            accountCycles(0u);
        m_checkpointPending.store(true, std::memory_order_release);
        m_runtime.setEeFastPending(true);
        m_runtime.clearEeFastBudget();
        return true;
    }

    if (m_eeCycle >= m_sliceEndCycle)
    {
        const GuestThread *running = currentThread();
        if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
        {
            if (b->pendingSubCycles != 0u)
                accountCycles(0u);
            m_rescheduleRequested = true;
            m_timeSliceExpired = true;
            m_runtime.clearEeFastBudget();
            return true;
        }

        renewTimeSlice();
    }

    uint64_t budget = (b->batchLimit > b->pendingSubCycles) ? (b->batchLimit - b->pendingSubCycles) : 0ull;
    if (nextEventCycle != 0u)
    {
        const uint64_t toEvent = (nextEventCycle > m_eeCycle) ? (nextEventCycle - m_eeCycle) : 0ull;
        budget = std::min<uint64_t>(budget, toEvent);
    }
    if (m_sliceEndCycle > m_eeCycle)
    {
        budget = std::min<uint64_t>(budget, m_sliceEndCycle - m_eeCycle);
    }
    else
    {
        budget = 0ull;
    }
    if (b->forceNextFlush ||
        m_checkpointPending.load(std::memory_order_acquire) ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        budget = 0ull;
    }
    m_runtime.setEeFastBudget(static_cast<uint32_t>(std::min<uint64_t>(budget, 0x7FFFFFFFull)));
    return false;
}

void EeScheduler::accountCycles(uint32_t cycles) noexcept
{
    SchedulerBatchState *b = getSchedulerBatch(this);
    const uint64_t fastAccum = static_cast<uint64_t>(m_runtime.takeEeFastAccum());
    const uint64_t direct = fastAccum + static_cast<uint64_t>(cycles);
    const uint64_t elapsed = direct + b->pendingSubCycles;
    b->pendingSubCycles = 0u;
    b->forceNextFlush = false;
    if (elapsed == 0u)
    {
        return;
    }
    m_eeCycle += direct;
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    m_runtime.advanceIopEeCycles(elapsed);
    if (m_pendingEeTimerInterrupts != 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
        m_runtime.setEeFastPending(true);
    }
    const uint64_t nextTimer = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    b->batchLimit = std::min<uint64_t>(8192ull, std::max<uint64_t>(1ull, nextTimer));
}

void EeScheduler::pullFastCycles() noexcept
{
    const uint32_t fastAccum = m_runtime.takeEeFastAccum();
    if (fastAccum != 0u)
    {
        m_eeCycle += fastAccum;
        getSchedulerBatch(this)->pendingSubCycles += fastAccum;
    }
}

void EeScheduler::onTimerSync(bool forceNextOnly) noexcept
{
    if (forceNextOnly)
    {
        getSchedulerBatch(this)->forceNextFlush = true;
        m_runtime.clearEeFastBudget();
    }
    else
    {
        accountCycles(0u);
    }
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    publishSnapshot();
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    if (params.priority < 0 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;

    if (params.entry == 0x11A6E0u && isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS"))
    {
        std::cerr
            << "[dothack:topthread-create]"
            << " id=" << id
            << " entry=0x" << std::hex << params.entry << std::dec
            << " priority=" << params.priority
            << " stack=0x" << std::hex << params.stack
            << " stackSize=0x" << params.stackSize
            << std::dec
            << std::endl;
    }

    if (id == 29 && isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS"))
    {
        std::cerr
            << "[dothack:boot117-thread29]"
            << " stage=create"
            << " id=" << id
            << " entry=0x" << std::hex << params.entry
            << " stack=0x" << params.stack
            << " stackSize=0x" << params.stackSize
            << std::dec
            << " priority=" << params.priority
            << std::endl;
    }

    m_threads.emplace(id, std::move(thread));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    m_threads.erase(it);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    target->context = R5900Context{};
    target->context.pc = target->entry;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    SET_GPR_U32(&target->context, 28, target->gp != 0u ? target->gp : getRegU32(&caller, 28));
    const uint32_t stackTop = target->stack != 0u
                                  ? (target->stack + target->stackSize) & ~0xFu
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    SET_GPR_U32(&target->context, 31, 0u);
    if (target->entry == 0x11A6E0u && isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS"))
    {
        std::cerr
            << "[dothack:topthread-start]"
            << " id=" << target->id
            << " priority=" << target->currentPriority
            << " callerThread=" << m_currentThreadId
            << std::endl;
    }

    if (target->id == 29 && isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS"))
    {
        std::cerr
            << "[dothack:boot117-thread29]"
            << " stage=start"
            << " id=" << target->id
            << " entry=0x" << std::hex << target->entry
            << " arg=0x" << arg
            << std::dec
            << " priority=" << target->currentPriority
            << " callerThread=" << m_currentThreadId
            << std::endl;
    }

    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        m_threads.erase(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        if (m_insideInterrupt)
        {
            // Keep running the active interrupt handler to completion on this
            // thread's invocation stack; run() will transition the thread to
            // Suspended once its interrupt invocation pops.
            m_rescheduleRequested = true;
        }
        else
        {
            target->status = EeThreadStatus::Suspended;
            m_currentThreadId = 0;
            m_rescheduleRequested = true;
        }
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        setReturnS32(&self->activeContext(), KE_OK);
        return;
    }
    blockCurrent(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    const GuestThread *caller = interruptSafe ? nullptr : currentThread();
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, KE_OK, interruptSafe);
    }
    else if (!interruptSafe && caller != nullptr &&
             caller->currentPriority > target->currentPriority &&
             (target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
             target->wait.reason == EeWaitReason::VSync)
    {
        // On real PS2 hardware, sceGsSyncV() busy-waits at target priority so a
        // strictly lower-priority thread (e.g. a priority-127 idle thread calling
        // WakeupThread(mainThread)) cannot run and inflate target->wakeupCount.
        pullFastCycles();
        uint32_t advance = 4096u;
        if (!hasReadyAtOrAbovePriority(caller->currentPriority) && !m_rescheduleRequested &&
            !m_checkpointPending.load(std::memory_order_acquire) && m_pendingEeTimerInterrupts == 0u)
        {
            const uint64_t nextEvent = m_nextDeadlineCycle.load(std::memory_order_acquire);
            const uint64_t nextTimer = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
            if (nextEvent != 0u && m_eeCycle >= nextEvent)
            {
                m_checkpointPending.store(true, std::memory_order_release);
                m_runtime.setEeFastPending(true);
                advance = 1u;
            }
            else
            {
                uint64_t gap = (nextEvent > m_eeCycle) ? (nextEvent - m_eeCycle) : 0ull;
                if (nextTimer != std::numeric_limits<uint64_t>::max())
                    gap = (gap == 0ull || nextTimer < gap) ? nextTimer : gap;
                if (gap >= 4096ull)
                    advance = static_cast<uint32_t>(std::min<uint64_t>(gap, 131072ull));
                else if (gap > 0ull)
                    advance = static_cast<uint32_t>(gap);
                else if (nextTimer == 0ull)
                    advance = 1u;
            }
        }
        accountCycles(advance);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 1 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;

    if (target->id == kMainThreadId && priority == 1 && isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS"))
    {
        std::cerr
            << "[dothack:main-priority-change]"
            << " id=" << target->id
            << " old=" << oldPriority
            << " new=" << priority
            << " status=" << static_cast<int>(target->status)
            << std::endl;
    }

    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            for (int p = 0; p < target->currentPriority; ++p)
            {
                if (!m_readyQueues[p].empty())
                {
                    m_rescheduleRequested = true;
                    break;
                }
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    if (self && self->currentPriority == priority)
    {
        const bool verboseSched = isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");
        const uint64_t curVsync = m_vsyncTick.load(std::memory_order_relaxed);
        if (verboseSched && priority == 20 && curVsync >= 163u)
        {
            ++m_dothackRotateCycleCount;

            const bool dothackTraceThis =
                m_dothackRotateCycleCount <= 16u ||
                (m_dothackRotateCycleCount % 8192u) == 0u;

            if (dothackTraceThis)
            {
                const uint64_t dothackNextEvent =
                    m_nextDeadlineCycle.load(std::memory_order_acquire);

                const uint64_t dothackCyclesToNext =
                    dothackNextEvent > m_eeCycle
                        ? dothackNextEvent - m_eeCycle
                        : 0u;

                std::cerr
                    << "[dothack:rotate-cycle]"
                    << " n=" << m_dothackRotateCycleCount
                    << " tick=" << curVsync
                    << " thread=" << self->id
                    << " prio=" << self->currentPriority
                    << " eeCycle=" << m_eeCycle
                    << " nextEvent=" << dothackNextEvent
                    << " toNext=" << dothackCyclesToNext
                    << " sliceEnd=" << m_sliceEndCycle
                    << std::endl;
            }
        }

        if (interruptSafe || m_rescheduleRequested || hasReadyAtOrAbovePriority(priority))
        {
            enqueueReady(*self);
            m_currentThreadId = 0;
            m_rescheduleRequested = true;
        }
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        enqueueReady(*self, true);
        m_currentThreadId = 0;
    }
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    // Real retail PS2 EE kernel allows maxCount == 0 (used e.g. by .hack//INFECTION's
    // sound worker thread at 0x1098a0) and treats maxCount == 0 as unbounded.
    if (maxCount < 0 || initCount < 0 || (maxCount > 0 && initCount > maxCount))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->maxCount > 0 && object->count >= object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::EventFlag,
                             EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    pullFastCycles();
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  std::chrono::steady_clock::now() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
        m_runtime.clearEeFastBudget();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    m_checkpointPending.store(true, std::memory_order_release);
    m_runtime.setEeFastPending(true);
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    /*
     * Boot 160 diagnostic:
     *
     * Keep the existing safe 0x01FF8000-0x02000000 callback arena
     * intact, but use 0x2800-byte invocation stacks.
     *
     * Three slots require 0x7800 bytes, leaving 0x800 bytes of
     * separation above the game's observed main-stack boundary.
     */
    constexpr uint32_t kInvocationStackSize = 0x2800u;
    const uint32_t top =
        m_runtime.reserveAsyncCallbackStack(
            kInvocationStackSize,
            16u
        );

    if (top != 0u)
    {
        static const bool s_verboseInvNew = isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");
        if (s_verboseInvNew) std::cerr
            << "[dothack:boot160-invstack-new]"
            << " thread=" << owner->id
            << " depth=" << depth
            << " top=0x"
            << std::hex << top
            << " slotSize=0x" << kInvocationStackSize
            << std::dec
            << " cachedBefore=" << m_invocationStackTops.size()
            << " tick=" << m_vsyncTick
            << " eeCycle=" << m_eeCycle
            << std::endl;

        m_invocationStackTops.emplace(key, top);
        return top;
    }

    /*
     * Boot 72:
     *
     * The runtime's reserved callback-stack arena may be too small
     * to permanently cache one 0x4000-byte stack for every
     * (thread, invocation-depth) pair.
     *
     * If the arena is full, recycle a cached stack only when the
     * invocation that used that depth is no longer live.
     *
     * A stack cached for depth D is live iff that thread currently
     * has an invocation at index D:
     *
     *     invocations.size() > D
     *
     * Otherwise the physical stack storage is idle and can safely
     * be reassigned to the new key.
     */
    for (auto it = m_invocationStackTops.begin();
         it != m_invocationStackTops.end();
         ++it)
    {
        const uint64_t cachedKey = it->first;

        const int cachedThreadId =
            static_cast<int>(
                static_cast<uint32_t>(
                    cachedKey >> 32u
                )
            );

        const size_t cachedDepth =
            static_cast<size_t>(
                static_cast<uint32_t>(
                    cachedKey
                )
            );

        GuestThread *cachedOwner =
            thread(cachedThreadId);

        const bool cachedStackLive =
            cachedOwner != nullptr &&
            cachedOwner->invocations.size() > cachedDepth;

        if (cachedStackLive)
        {
            continue;
        }

        const uint32_t reusedTop = it->second;

        const size_t cachedOwnerDepth =
            cachedOwner != nullptr
                ? cachedOwner->invocations.size()
                : 0u;

        static const bool s_verboseInvReuse = isEnvFlagEnabled("DOTHACK_VERBOSE_LOGS");
        if (s_verboseInvReuse) std::cerr
            << "[dothack:invstack-reuse]"
            << " oldThread=" << cachedThreadId
            << " oldDepth=" << cachedDepth
            << " oldLiveDepth=" << cachedOwnerDepth
            << " newThread=" << owner->id
            << " newDepth=" << depth
            << " top=0x"
            << std::hex << reusedTop
            << std::dec
            << " tick=" << m_vsyncTick
            << " eeCycle=" << m_eeCycle
            << std::endl;

        m_invocationStackTops.erase(it);
        m_invocationStackTops.emplace(
            key,
            reusedTop
        );

        return reusedTop;
    }

    /*
     * All reserved callback-stack slots are genuinely live.
     * Preserve the existing failure rather than overlapping stacks.
     */
    std::cerr
        << "[dothack:invstack-reuse-fail]"
        << " thread=" << owner->id
        << " depth=" << depth
        << " cached=" << m_invocationStackTops.size()
        << " tick=" << m_vsyncTick
        << " eeCycle=" << m_eeCycle
        << std::endl;

    throw std::runtime_error(
        "EE invocation stack space exhausted"
    );
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    if (cause < 32u)
    {
        uint32_t &mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
        if (enabled)
        {
            mask |= 1u << cause;
        }
        else
        {
            mask &= ~(1u << cause);
        }
    }
    return KE_OK;
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    // Hardware interrupt status is latched independently of whether
    // software currently allows delivery of the corresponding handler.
    if (!dmac)
    {
        m_runtime.memory().raiseIntcStat(cause);
    }

    const uint32_t mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
    if (cause < 32u && (mask & (1u << cause)) == 0u)
    {
        return;
    }
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    return m_vsyncTick.load(std::memory_order_acquire);
}

uint64_t EeScheduler::vblankHz() const noexcept
{
    return m_vsyncHz;
}

std::chrono::nanoseconds EeScheduler::vblankPeriodNs() const noexcept
{
    const uint64_t baseNs = 1000000000ull / std::max<uint64_t>(1u, m_vsyncHz);
    const float mult = m_hostSpeedMultiplier.load(std::memory_order_acquire);
    return scaleHostDuration(std::chrono::nanoseconds(baseNs), mult);
}

std::chrono::steady_clock::time_point EeScheduler::vblankHostDeadlineForGridTick(uint64_t gridTick) const noexcept
{
    const uint64_t hz = std::max<uint64_t>(1u, m_vsyncHz);
    const float mult = m_hostSpeedMultiplier.load(std::memory_order_acquire);
    const double baseNs = (static_cast<double>(gridTick) * 1000000000.0) / static_cast<double>(hz);
    const int64_t scaledNs = (mult == 1.0f || !(mult > 0.0f))
                                 ? static_cast<int64_t>((gridTick * 1000000000ull) / hz)
                                 : static_cast<int64_t>(baseNs / static_cast<double>(mult));
    return m_vblankOrigin + std::chrono::nanoseconds(scaledNs > 0 ? scaledNs : 0);
}

bool EeScheduler::waitForVSyncAdvance(uint64_t lastSeenTick, std::chrono::milliseconds timeout)
{
    std::unique_lock lock(m_vsyncNotifyMutex);
    m_vsyncNotifyCv.wait_for(lock, timeout, [this, lastSeenTick]()
                             { return m_vsyncTick.load(std::memory_order_acquire) != lastSeenTick ||
                                      m_stopRequested.load(std::memory_order_acquire) ||
                                      m_exited.load(std::memory_order_acquire); });
    return m_vsyncTick.load(std::memory_order_acquire) != lastSeenTick;
}

bool EeScheduler::waitUntilPaced(std::unique_lock<std::mutex> &lock,
                                 std::chrono::steady_clock::time_point deadline)
{
    constexpr auto kSpinWindow = std::chrono::microseconds(2500);
    constexpr auto kCoarseMargin = std::chrono::microseconds(2000);
    constexpr auto kYieldThreshold = std::chrono::microseconds(250);

    auto shouldWakeEarly = [this]() noexcept -> bool
    {
        return !m_events.empty() ||
               m_externalEventPending.load(std::memory_order_acquire) ||
               m_safePointWakeRequested.load(std::memory_order_acquire) ||
               m_hostPaused.load(std::memory_order_acquire) ||
               m_vblankRebaseNeeded.load(std::memory_order_acquire) ||
               m_stopRequested.load(std::memory_order_acquire);
    };

    for (;;)
    {
        if (shouldWakeEarly())
        {
            return true;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
        {
            return false;
        }

        const auto remaining = deadline - now;
        if (remaining > kSpinWindow)
        {
            const auto coarseDeadline = deadline - kCoarseMargin;
            m_eventCv.wait_until(lock, coarseDeadline, shouldWakeEarly);
            if (shouldWakeEarly())
            {
                return true;
            }
            continue;
        }

        lock.unlock();
        for (;;)
        {
            if (m_externalEventPending.load(std::memory_order_acquire) ||
                m_safePointWakeRequested.load(std::memory_order_acquire) ||
                m_hostPaused.load(std::memory_order_acquire) ||
                m_vblankRebaseNeeded.load(std::memory_order_acquire) ||
                m_stopRequested.load(std::memory_order_acquire))
            {
                lock.lock();
                return true;
            }
            const auto spinNow = std::chrono::steady_clock::now();
            if (spinNow >= deadline)
            {
                lock.lock();
                return shouldWakeEarly();
            }
            if ((deadline - spinNow) > kYieldThreshold)
            {
                std::this_thread::yield();
            }
            else
            {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
                _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#else
                std::this_thread::yield();
#endif
            }
        }
    }
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion),
        {}});
}

[[noreturn]] void EeScheduler::waitVSyncAction(uint64_t afterTick, int fixedResult, EeCompletionAction action)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        {},
        action});
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot(true);
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion), {}};
    blockCurrent(std::move(wait));
}

[[noreturn]] void EeScheduler::waitExternalAction(EeWaitReason reason,
                                                  uint32_t type,
                                                  uint64_t token,
                                                  EeCompletionAction action)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, {}, action};
    blockCurrent(std::move(wait));
}

GuestThread *EeScheduler::thread(int id)
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    return thread(m_currentThreadId);
}

const GuestThread *EeScheduler::currentThread() const
{
    return thread(m_currentThreadId);
}

int EeScheduler::currentThreadId() const noexcept
{
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::publishSnapshot(bool force)
{
    if (!force &&
        m_snapshotSequence != 0u &&
        m_lastSnapshotVsync == m_vsyncTick &&
        m_running.load(std::memory_order_relaxed) &&
        !m_stopRequested.load(std::memory_order_relaxed))
    {
        return;
    }
    m_lastSnapshotVsync = m_vsyncTick;
    EeKernelSnapshot next{};
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle + m_runtime.peekEeFastAccum();
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        const R5900Context &context = item.activeContext();
        snapshot.pc = context.pc;
        snapshot.ra = getRegU32(&context, 31);
        snapshot.sp = getRegU32(&context, 29);
        snapshot.contextGp = getRegU32(&context, 28);
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        snapshot.invocationDepth = static_cast<uint32_t>(item.invocations.size());
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        m_snapshot = std::move(next);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
}

GuestThread *EeScheduler::selectReady()
{
    for (auto &queue : m_readyQueues)
    {
        if (queue.empty())
        {
            continue;
        }
        const int id = queue.front();
        queue.pop_front();
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    item.wait = {};
    item.resumeCompletion = {};
    item.resumeAction = {};
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    GuestThread *self = currentThread();
    assert(self != nullptr);
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot(wait.reason == EeWaitReason::VSync);
    throw EeDispatcherTransfer{};
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    auto completion = std::move(item.wait.completion);
    const EeCompletionAction action = item.wait.completionAction;
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    item.resumeAction = action;
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        m_checkpointPending.store(true, std::memory_order_release);
        m_runtime.setEeFastPending(true);
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    accountCycles(0u);
    processDueDeadlines();
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            dispatchIrq(false, 9u + timer);
        }
    }
    std::deque<EeEvent> pending;
    {
        std::lock_guard lock(m_eventMutex);
        pending.swap(m_events);
        m_externalEventPending.store(false, std::memory_order_release);
    }
    for (const EeEvent &event : pending)
    {
        processEvent(event);
    }

    {
        std::lock_guard lock(m_eventMutex);
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue ||
                                 m_hostPaused.load(std::memory_order_acquire) ||
                                 m_stopRequested.load(std::memory_order_acquire);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
        m_runtime.setEeFastPending(pendingWork);
    }
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    for (;;)
    {
        std::vector<ScheduledEvent> due;
        std::chrono::steady_clock::time_point pacingDeadline{};
        {
            std::unique_lock lock(m_eventMutex);
            const auto now = std::chrono::steady_clock::now();
            for (const ScheduledEvent &item : m_deadlines)
            {
                if (item.deadlineCycle <= m_eeCycle &&
                    (pacingDeadline == std::chrono::steady_clock::time_point{} ||
                     item.hostDeadline < pacingDeadline))
                {
                    pacingDeadline = item.hostDeadline;
                }
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }

            if (!m_turboMode && now < pacingDeadline)
            {
                if (waitUntilPaced(lock, pacingDeadline))
                {
                    updateNextDeadline();
                    return;
                }
            }

            const auto pacedNow = m_turboMode ? std::chrono::steady_clock::time_point{} : std::chrono::steady_clock::now();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow](const ScheduledEvent &item)
                                              { return item.deadlineCycle <= m_eeCycle &&
                                                       (m_turboMode || item.hostDeadline <= pacedNow); });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        for (ScheduledEvent &scheduled : due)
        {
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                const auto vblankNow = std::chrono::steady_clock::now();
                const float speedMult = m_hostSpeedMultiplier.load(std::memory_order_acquire);
                const auto vblankEndDeadline = scheduled.hostDeadline + scaleHostDuration(kVBlankDuration, speedMult);
                const uint64_t nextTick = m_vsyncTick.load(std::memory_order_relaxed) + 1u;
                scheduleEvent(scheduled.deadlineCycle + kVBlankDurationCycles,
                              (vblankNow < vblankEndDeadline) ? vblankEndDeadline : vblankNow,
                              EeEvent{EeEventType::VBlankEnd, 0, nextTick});

                std::chrono::steady_clock::time_point nextHostDeadline{};
                if (!m_turboMode && (m_vblankGridTick == 0u || vblankNow > scheduled.hostDeadline + vblankPeriodNs()))
                {
                    m_vblankOrigin = vblankNow;
                    m_vblankGridTick = 1u;
                    nextHostDeadline = vblankHostDeadlineForGridTick(m_vblankGridTick);
                }
                else
                {
                    ++m_vblankGridTick;
                    nextHostDeadline = vblankHostDeadlineForGridTick(m_vblankGridTick);
                }
                scheduleEvent(scheduled.deadlineCycle + m_vblankPeriodCycles,
                              nextHostDeadline,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
            }
            processEvent(scheduled.event);
        }
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
    {
        const uint64_t tick = m_vsyncTick.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        m_runtime.memory().gs().vsyncTick.store(tick, std::memory_order_release);
        if ((tick & 1u) != 0u)
        {
            m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
        }
        else
        {
            m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &tick, sizeof(tick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(tick);
        {
            std::lock_guard notifyLock(m_vsyncNotifyMutex);
        }
        m_vsyncNotifyCv.notify_all();
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(tick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            SET_GPR_U32(&invocation.context, 29, m_gsVSyncCallbackSp);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        dispatchIrq(false, 2u);
        break;
    }
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::VBlankEnd:
        dispatchIrq(false, 3u);
        break;
    case EeEventType::Dmac:
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

void EeScheduler::waitForEvent()
{
    std::unique_lock lock(m_eventMutex);
    auto hasWakeSignal = [this]() noexcept -> bool
    {
        return !m_events.empty() ||
               m_safePointWakeRequested.load(std::memory_order_acquire) ||
               m_hostPaused.load(std::memory_order_acquire) ||
               m_vblankRebaseNeeded.load(std::memory_order_acquire) ||
               m_stopRequested.load(std::memory_order_acquire);
    };
    if (hasWakeSignal())
    {
        return;
    }
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    if (m_deadlines.empty() && !hasTimerDeadline)
    {
        m_eventCv.wait(lock, hasWakeSignal);
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        if (m_turboMode)
        {
            const uint64_t timerDeadlineCycle = m_eeCycle + timerCycles;
            if (m_deadlines.empty() || timerDeadlineCycle < deadlineCycle)
            {
                deadlineCycle = timerDeadlineCycle;
            }
        }
        else
        {
            const float speedMult = m_hostSpeedMultiplier.load(std::memory_order_acquire);
            const auto timerHostDeadline =
                std::chrono::steady_clock::now() + scaleHostDuration(eeCyclesToHostDuration(timerCycles), speedMult);
            if (timerHostDeadline < hostDeadline)
            {
                deadlineCycle = m_eeCycle + timerCycles;
                hostDeadline = timerHostDeadline;
            }
        }
    }

    const bool signaled = m_turboMode
        ? hasWakeSignal()
        : waitUntilPaced(lock, hostDeadline);
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        m_checkpointPending.store(true, std::memory_order_release);
        m_runtime.setEeFastPending(true);
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
        m_runtime.clearEeFastBudget();
    }
    m_eventCv.notify_one();
}

void EeScheduler::updateNextDeadline()
{
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        return;
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    for (int p = 0; p <= last; ++p)
    {
        if (!m_readyQueues[static_cast<size_t>(p)].empty())
        {
            return true;
        }
    }
    return false;
}

void EeScheduler::renewTimeSlice()
{
    pullFastCycles();
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
    m_runtime.clearEeFastBudget();
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        m_runtime.m_cpuContext = main->context;
    }
}

void EeScheduler::publishDebugContext(const R5900Context &context)
{
    m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
    m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
    m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
    m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);
}

void EeScheduler::publishIdleDebugContext()
{
    // Temporary IRQ/RPC/alarm invocations deliberately return to PC=0. Once
    // the scheduler is idle, show a real EE thread context instead of leaving
    // the debugger pinned to that completed dispatcher frame.
    const GuestThread *selected = thread(kMainThreadId);
    if (!selected)
    {
        for (const auto &[id, candidate] : m_threads)
        {
            if (id > 0 && candidate.status != EeThreadStatus::Dormant)
            {
                selected = &candidate;
                break;
            }
        }
    }

    if (selected)
    {
        publishDebugContext(selected->activeContext());
    }
}

void EeScheduler::setSafePointCallback(SafePointCallback cb)
{
    std::lock_guard lock(m_safePointMutex);
    m_safePointCallback = std::move(cb);
}

void EeScheduler::requestSafePointWake()
{
    if (m_executorThread == std::this_thread::get_id())
    {
        m_safePointWakeRequested.store(true, std::memory_order_release);
        return;
    }
    {
        std::lock_guard lock(m_eventMutex);
        m_safePointWakeRequested.store(true, std::memory_order_release);
        m_externalEventPending.store(true, std::memory_order_release);
        m_checkpointPending.store(true, std::memory_order_release);
        m_runtime.setEeFastPending(true);
    }
    m_eventCv.notify_all();
}

void EeScheduler::setHostPaused(bool paused)
{
    {
        std::lock_guard lock(m_eventMutex);
        const bool prev = m_hostPaused.exchange(paused, std::memory_order_acq_rel);
        if (prev != paused)
        {
            if (paused)
            {
                m_externalEventPending.store(true, std::memory_order_release);
                m_checkpointPending.store(true, std::memory_order_release);
                m_runtime.setEeFastPending(true);
            }
            else
            {
                m_vblankRebaseNeeded.store(true, std::memory_order_release);
            }
        }
    }
    m_eventCv.notify_all();
}

bool EeScheduler::isHostPaused() const noexcept
{
    return m_hostPaused.load(std::memory_order_acquire);
}

void EeScheduler::setHostSpeedMultiplier(float mult)
{
    if (!(mult > 0.0f))
    {
        mult = 1.0f;
    }
    mult = std::clamp(mult, 0.25f, 16.0f);
    const float prev = m_hostSpeedMultiplier.exchange(mult, std::memory_order_acq_rel);
    if (prev != mult)
    {
        std::lock_guard lock(m_eventMutex);
        m_vblankRebaseNeeded.store(true, std::memory_order_release);
    }
    m_eventCv.notify_all();
}

float EeScheduler::hostSpeedMultiplier() const noexcept
{
    return m_hostSpeedMultiplier.load(std::memory_order_acquire);
}

void EeScheduler::rebaseVBlankOriginLocked() noexcept
{
    const auto now = std::chrono::steady_clock::now();
    const float speedMult = m_hostSpeedMultiplier.load(std::memory_order_acquire);
    m_vblankOrigin = now;
    m_vblankGridTick = 0u;
    for (ScheduledEvent &item : m_deadlines)
    {
        const uint64_t deltaCycles = (item.deadlineCycle > m_eeCycle) ? (item.deadlineCycle - m_eeCycle) : 0ull;
        item.hostDeadline = now + scaleHostDuration(eeCyclesToHostDuration(deltaCycles), speedMult);
    }
}

bool EeScheduler::canSaveStateSafely() const noexcept
{
    if (m_insideInterrupt)
        return false;
    if (!m_pendingInvocations.empty())
        return false;
    for (const auto &[id, t] : m_threads)
    {
        (void)id;
        if (!t.invocations.empty())
            return false;
        if (static_cast<bool>(t.wait.completion))
            return false;
        if (static_cast<bool>(t.resumeCompletion))
            return false;
    }
    return true;
}

void EeScheduler::saveState(std::vector<uint8_t> &out) const
{
    ps2_savestate::BinaryWriter w(out);

    constexpr uint32_t kVersion = 1u;
    w.writePod(kVersion);
    const uint32_t ctxSize = static_cast<uint32_t>(sizeof(R5900Context));
    w.writePod(ctxSize);

    // Ready queues
    for (const auto &q : m_readyQueues)
    {
        const uint32_t count = static_cast<uint32_t>(q.size());
        w.writePod(count);
        for (int tid : q)
            w.writePod(static_cast<int32_t>(tid));
    }

    auto writeAction = [&](const EeCompletionAction &a) {
        w.writePod(static_cast<uint8_t>(a.kind));
        w.writePod(a.arg0);
        w.writePod(a.arg1);
        w.writePod(a.arg2);
        w.writePod(a.arg3);
    };

    // Threads
    w.writePod(static_cast<uint32_t>(m_threads.size()));
    for (const auto &[keyId, t] : m_threads)
    {
        w.writePod(static_cast<int32_t>(keyId));
        w.writePod(static_cast<int32_t>(t.id));
        w.writeBytes(&t.context, sizeof(R5900Context));
        w.writePod(t.entry);
        w.writePod(t.stack);
        w.writePod(t.stackSize);
        w.writePod(t.gp);
        w.writePod(t.attr);
        w.writePod(t.option);
        w.writePod(t.arg);
        w.writePod(static_cast<int32_t>(t.initialPriority));
        w.writePod(static_cast<int32_t>(t.currentPriority));
        w.writePod(static_cast<uint8_t>(t.status));
        w.writePod(static_cast<int32_t>(t.suspendCount));
        w.writePod(t.wakeupCount);
        w.writeBool(t.ownsStack);
        w.writePod(t.tlsBase);

        w.writePod(static_cast<uint8_t>(t.wait.reason));
        const uint8_t payloadIdx = static_cast<uint8_t>(t.wait.payload.index());
        w.writePod(payloadIdx);
        switch (payloadIdx)
        {
        case 1:
        {
            const auto &p = std::get<EeSemaphoreWait>(t.wait.payload);
            w.writePod(static_cast<int32_t>(p.id));
            break;
        }
        case 2:
        {
            const auto &p = std::get<EeEventFlagWait>(t.wait.payload);
            w.writePod(static_cast<int32_t>(p.id));
            w.writePod(p.bits);
            w.writePod(p.mode);
            w.writePod(p.resultAddress);
            break;
        }
        case 3:
        {
            const auto &p = std::get<EeVSyncWait>(t.wait.payload);
            w.writePod(p.afterTick);
            w.writePod(static_cast<int32_t>(p.fixedResult));
            break;
        }
        case 4:
        {
            const auto &p = std::get<EeExternalWait>(t.wait.payload);
            w.writePod(p.type);
            w.writePod(p.token);
            break;
        }
        default:
            break;
        }
        writeAction(t.wait.completionAction);
        writeAction(t.resumeAction);
    }

    // Semaphores
    w.writePod(static_cast<uint32_t>(m_semaphores.size()));
    for (const auto &[keyId, s] : m_semaphores)
    {
        w.writePod(static_cast<int32_t>(keyId));
        w.writePod(static_cast<int32_t>(s.id));
        w.writePod(static_cast<int32_t>(s.count));
        w.writePod(static_cast<int32_t>(s.maxCount));
        w.writePod(static_cast<int32_t>(s.initCount));
        w.writePod(s.attr);
        w.writePod(s.option);
        w.writePod(static_cast<uint32_t>(s.waiters.size()));
        for (int wid : s.waiters)
            w.writePod(static_cast<int32_t>(wid));
    }

    // Event flags
    w.writePod(static_cast<uint32_t>(m_eventFlags.size()));
    for (const auto &[keyId, e] : m_eventFlags)
    {
        w.writePod(static_cast<int32_t>(keyId));
        w.writePod(static_cast<int32_t>(e.id));
        w.writePod(e.attr);
        w.writePod(e.option);
        w.writePod(e.initBits);
        w.writePod(e.bits);
        w.writePod(static_cast<uint32_t>(e.waiters.size()));
        for (int wid : e.waiters)
            w.writePod(static_cast<int32_t>(wid));
    }

    // Alarms
    w.writePod(static_cast<uint32_t>(m_alarms.size()));
    for (const auto &[keyId, a] : m_alarms)
    {
        w.writePod(static_cast<int32_t>(keyId));
        w.writePod(static_cast<int32_t>(a.id));
        w.writePod(a.ticks);
        w.writePod(a.handler);
        w.writePod(a.argument);
        w.writePod(a.gp);
        w.writePod(a.sp);
    }

    auto writeIrqMap = [&](const std::unordered_map<int, EeIrqHandler> &handlers) {
        w.writePod(static_cast<uint32_t>(handlers.size()));
        for (const auto &[keyId, h] : handlers)
        {
            w.writePod(static_cast<int32_t>(keyId));
            w.writePod(static_cast<int32_t>(h.id));
            w.writePod(h.cause);
            w.writePod(h.handler);
            w.writePod(h.argument);
            w.writePod(h.gp);
            w.writePod(h.sp);
            w.writeBool(h.enabled);
            w.writePod(static_cast<int32_t>(h.order));
        }
    };
    writeIrqMap(m_intcHandlers);
    writeIrqMap(m_dmacHandlers);

    w.writePod(static_cast<int32_t>(m_nextThreadId));
    w.writePod(static_cast<int32_t>(m_nextInvocationThreadId));
    w.writePod(static_cast<int32_t>(m_nextSemaphoreId));
    w.writePod(static_cast<int32_t>(m_nextEventFlagId));
    w.writePod(static_cast<int32_t>(m_nextAlarmId));
    w.writePod(static_cast<int32_t>(m_nextIntcHandlerId));
    w.writePod(static_cast<int32_t>(m_nextDmacHandlerId));
    w.writePod(static_cast<int32_t>(m_intcHeadOrder));
    w.writePod(static_cast<int32_t>(m_intcTailOrder));
    w.writePod(static_cast<int32_t>(m_dmacHeadOrder));
    w.writePod(static_cast<int32_t>(m_dmacTailOrder));
    w.writePod(m_enabledIntcMask);
    w.writePod(m_enabledDmacMask);
    w.writePod(static_cast<int32_t>(m_currentThreadId));
    w.writeBool(m_rescheduleRequested);
    w.writeBool(m_timeSliceExpired);
    w.writeBool(m_insideInterrupt);
    w.writePod(m_pendingEeTimerInterrupts);
    w.writePod(m_eeCycle);
    w.writePod(m_sliceEndCycle);
    w.writePod(m_eventSequence);
    w.writePod(m_invocationSequence);
    w.writePod(m_vsyncTick.load(std::memory_order_acquire));
    w.writePod(m_vsyncHz);
    w.writePod(m_vblankPeriodCycles);
    w.writePod(m_dothackRotateCycleCount);
    w.writePod(m_vsyncFlagAddress);
    w.writePod(m_vsyncTickAddress);
    w.writePod(m_gsVSyncCallback);
    w.writePod(m_gsVSyncCallbackGp);
    w.writePod(m_gsVSyncCallbackSp);

    w.writeMap(m_invocationStackTops, [&](const uint64_t &k, const uint32_t &v) {
        w.writePod(k);
        w.writePod(v);
    });

    // Cycle-relative deadlines and pending events ONLY (NEVER raw steady_clock timestamps!)
    std::lock_guard lock(m_eventMutex);
    w.writePod(static_cast<uint32_t>(m_deadlines.size()));
    for (const ScheduledEvent &se : m_deadlines)
    {
        w.writePod(se.deadlineCycle);
        w.writePod(static_cast<uint8_t>(se.event.type));
        w.writePod(se.event.id);
        w.writePod(se.event.value);
        w.writePod(se.sequence);
    }

    w.writePod(static_cast<uint32_t>(m_events.size()));
    for (const EeEvent &ev : m_events)
    {
        w.writePod(static_cast<uint8_t>(ev.type));
        w.writePod(ev.id);
        w.writePod(ev.value);
    }
}

bool EeScheduler::loadState(const uint8_t *data, size_t size, size_t &offset)
{
    ps2_savestate::BinaryReader r(data, size, offset);

    uint32_t version = 0u;
    uint32_t ctxSize = 0u;
    if (!r.readPod(version) || version != 1u ||
        !r.readPod(ctxSize) || ctxSize != static_cast<uint32_t>(sizeof(R5900Context)))
        return false;

    std::array<std::deque<int>, kPriorityCount> newReadyQueues{};
    for (auto &q : newReadyQueues)
    {
        uint32_t count = 0u;
        if (!r.readPod(count) || count > 4096u)
            return false;
        for (uint32_t i = 0u; i < count; ++i)
        {
            int32_t tid = 0;
            if (!r.readPod(tid))
                return false;
            q.push_back(static_cast<int>(tid));
        }
    }

    auto readAction = [&](EeCompletionAction &a) -> bool {
        uint8_t kind = 0u;
        if (!r.readPod(kind) || kind > static_cast<uint8_t>(EeCompletionActionKind::CdStReadContinue) ||
            !r.readPod(a.arg0) || !r.readPod(a.arg1) || !r.readPod(a.arg2) || !r.readPod(a.arg3))
            return false;
        a.kind = static_cast<EeCompletionActionKind>(kind);
        return true;
    };

    uint32_t threadCount = 0u;
    if (!r.readPod(threadCount) || threadCount > 4096u)
        return false;
    std::unordered_map<int, GuestThread> newThreads;
    newThreads.reserve(threadCount);
    for (uint32_t i = 0u; i < threadCount; ++i)
    {
        int32_t keyId = 0;
        int32_t tid = 0;
        int32_t initPrio = 0;
        int32_t curPrio = 0;
        uint8_t statusByte = 0u;
        int32_t suspendCount = 0;
        uint8_t waitReasonByte = 0u;
        uint8_t payloadIdx = 0u;

        GuestThread t{};
        if (!r.readPod(keyId) || !r.readPod(tid) ||
            !r.readBytes(&t.context, sizeof(R5900Context)) ||
            !r.readPod(t.entry) || !r.readPod(t.stack) || !r.readPod(t.stackSize) ||
            !r.readPod(t.gp) || !r.readPod(t.attr) || !r.readPod(t.option) || !r.readPod(t.arg) ||
            !r.readPod(initPrio) || !r.readPod(curPrio) ||
            !r.readPod(statusByte) || statusByte > static_cast<uint8_t>(EeThreadStatus::Dormant) ||
            !r.readPod(suspendCount) || !r.readPod(t.wakeupCount) ||
            !r.readBool(t.ownsStack) || !r.readPod(t.tlsBase) ||
            !r.readPod(waitReasonByte) || waitReasonByte > static_cast<uint8_t>(EeWaitReason::Mpeg) ||
            !r.readPod(payloadIdx) || payloadIdx > 4u)
            return false;

        if (initPrio < 0 || initPrio >= kPriorityCount || curPrio < 0 || curPrio >= kPriorityCount)
            return false;

        t.id = static_cast<int>(tid);
        t.initialPriority = static_cast<int>(initPrio);
        t.currentPriority = static_cast<int>(curPrio);
        t.status = static_cast<EeThreadStatus>(statusByte);
        t.suspendCount = static_cast<int>(suspendCount);
        t.wait.reason = static_cast<EeWaitReason>(waitReasonByte);

        switch (payloadIdx)
        {
        case 0:
            t.wait.payload = std::monostate{};
            break;
        case 1:
        {
            int32_t sid = 0;
            if (!r.readPod(sid))
                return false;
            t.wait.payload = EeSemaphoreWait{static_cast<int>(sid)};
            break;
        }
        case 2:
        {
            int32_t eid = 0;
            EeEventFlagWait w{};
            if (!r.readPod(eid) || !r.readPod(w.bits) || !r.readPod(w.mode) || !r.readPod(w.resultAddress))
                return false;
            w.id = static_cast<int>(eid);
            t.wait.payload = w;
            break;
        }
        case 3:
        {
            EeVSyncWait w{};
            int32_t fixedResult = -1;
            if (!r.readPod(w.afterTick) || !r.readPod(fixedResult))
                return false;
            w.fixedResult = static_cast<int>(fixedResult);
            t.wait.payload = w;
            break;
        }
        case 4:
        {
            EeExternalWait w{};
            if (!r.readPod(w.type) || !r.readPod(w.token))
                return false;
            t.wait.payload = w;
            break;
        }
        default:
            return false;
        }

        // Verify wait.reason matches variant alternative so std::get never throws.
        if ((t.wait.reason == EeWaitReason::Semaphore && !std::holds_alternative<EeSemaphoreWait>(t.wait.payload)) ||
            (t.wait.reason == EeWaitReason::EventFlag && !std::holds_alternative<EeEventFlagWait>(t.wait.payload)) ||
            (t.wait.reason == EeWaitReason::VSync && !std::holds_alternative<EeVSyncWait>(t.wait.payload)) ||
            ((t.wait.reason == EeWaitReason::External || t.wait.reason == EeWaitReason::Mpeg) &&
             !std::holds_alternative<EeExternalWait>(t.wait.payload)))
            return false;

        if (!readAction(t.wait.completionAction) || !readAction(t.resumeAction))
            return false;

        newThreads.emplace(static_cast<int>(keyId), std::move(t));
    }

    // Validate ready queue references against loaded threads.
    for (const auto &q : newReadyQueues)
    {
        for (int tid : q)
        {
            if (!newThreads.contains(tid))
                return false;
        }
    }

    uint32_t semaCount = 0u;
    if (!r.readPod(semaCount) || semaCount > 4096u)
        return false;
    std::unordered_map<int, EeSemaphore> newSemaphores;
    newSemaphores.reserve(semaCount);
    for (uint32_t i = 0u; i < semaCount; ++i)
    {
        int32_t keyId = 0, id = 0, cnt = 0, maxCnt = 0, initCnt = 0;
        uint32_t waiterCount = 0u;
        EeSemaphore s{};
        if (!r.readPod(keyId) || !r.readPod(id) || !r.readPod(cnt) || !r.readPod(maxCnt) ||
            !r.readPod(initCnt) || !r.readPod(s.attr) || !r.readPod(s.option) ||
            !r.readPod(waiterCount) || waiterCount > 4096u)
            return false;
        s.id = static_cast<int>(id);
        s.count = static_cast<int>(cnt);
        s.maxCount = static_cast<int>(maxCnt);
        s.initCount = static_cast<int>(initCnt);
        for (uint32_t wIdx = 0u; wIdx < waiterCount; ++wIdx)
        {
            int32_t wid = 0;
            if (!r.readPod(wid))
                return false;
            s.waiters.push_back(static_cast<int>(wid));
        }
        newSemaphores.emplace(static_cast<int>(keyId), std::move(s));
    }

    uint32_t evCount = 0u;
    if (!r.readPod(evCount) || evCount > 4096u)
        return false;
    std::unordered_map<int, EeEventFlag> newEventFlags;
    newEventFlags.reserve(evCount);
    for (uint32_t i = 0u; i < evCount; ++i)
    {
        int32_t keyId = 0, id = 0;
        uint32_t waiterCount = 0u;
        EeEventFlag e{};
        if (!r.readPod(keyId) || !r.readPod(id) || !r.readPod(e.attr) || !r.readPod(e.option) ||
            !r.readPod(e.initBits) || !r.readPod(e.bits) ||
            !r.readPod(waiterCount) || waiterCount > 4096u)
            return false;
        e.id = static_cast<int>(id);
        for (uint32_t wIdx = 0u; wIdx < waiterCount; ++wIdx)
        {
            int32_t wid = 0;
            if (!r.readPod(wid))
                return false;
            e.waiters.push_back(static_cast<int>(wid));
        }
        newEventFlags.emplace(static_cast<int>(keyId), std::move(e));
    }

    uint32_t alarmCount = 0u;
    if (!r.readPod(alarmCount) || alarmCount > 4096u)
        return false;
    std::unordered_map<int, EeAlarm> newAlarms;
    newAlarms.reserve(alarmCount);
    for (uint32_t i = 0u; i < alarmCount; ++i)
    {
        int32_t keyId = 0, id = 0;
        EeAlarm a{};
        if (!r.readPod(keyId) || !r.readPod(id) || !r.readPod(a.ticks) ||
            !r.readPod(a.handler) || !r.readPod(a.argument) || !r.readPod(a.gp) || !r.readPod(a.sp))
            return false;
        a.id = static_cast<int>(id);
        newAlarms.emplace(static_cast<int>(keyId), a);
    }

    auto readIrqMap = [&](std::unordered_map<int, EeIrqHandler> &outMap) -> bool {
        uint32_t count = 0u;
        if (!r.readPod(count) || count > 4096u)
            return false;
        outMap.reserve(count);
        for (uint32_t i = 0u; i < count; ++i)
        {
            int32_t keyId = 0, id = 0, order = 0;
            EeIrqHandler h{};
            if (!r.readPod(keyId) || !r.readPod(id) || !r.readPod(h.cause) ||
                !r.readPod(h.handler) || !r.readPod(h.argument) || !r.readPod(h.gp) ||
                !r.readPod(h.sp) || !r.readBool(h.enabled) || !r.readPod(order))
                return false;
            h.id = static_cast<int>(id);
            h.order = static_cast<int>(order);
            outMap.emplace(static_cast<int>(keyId), h);
        }
        return true;
    };
    std::unordered_map<int, EeIrqHandler> newIntcHandlers;
    std::unordered_map<int, EeIrqHandler> newDmacHandlers;
    if (!readIrqMap(newIntcHandlers) || !readIrqMap(newDmacHandlers))
        return false;

    int32_t nextThreadId = kFirstThreadId;
    int32_t nextInvocationThreadId = -1;
    int32_t nextSemaphoreId = 1;
    int32_t nextEventFlagId = 1;
    int32_t nextAlarmId = 1;
    int32_t nextIntcHandlerId = 1;
    int32_t nextDmacHandlerId = 1;
    int32_t intcHeadOrder = 0;
    int32_t intcTailOrder = 1000;
    int32_t dmacHeadOrder = 0;
    int32_t dmacTailOrder = 1000;
    uint32_t enabledIntcMask = 0xFFFFFFFFu;
    uint32_t enabledDmacMask = 0xFFFFFFFFu;
    int32_t currentThreadId = 0;
    bool rescheduleRequested = false;
    bool timeSliceExpired = false;
    bool insideInterrupt = false;
    uint32_t pendingEeTimerInterrupts = 0u;
    uint64_t eeCycle = 0u;
    uint64_t sliceEndCycle = kDefaultTimeSliceCycles;
    uint64_t eventSequence = 0u;
    uint64_t invocationSequence = 0u;
    uint64_t vsyncTick = 0u;
    uint64_t vsyncHz = 60u;
    uint64_t vblankPeriodCycles = (kEeClockHz + 30ull) / 60ull;
    uint64_t dothackRotateCycleCount = 0u;
    uint32_t vsyncFlagAddress = 0u;
    uint32_t vsyncTickAddress = 0u;
    uint32_t gsVSyncCallback = 0u;
    uint32_t gsVSyncCallbackGp = 0u;
    uint32_t gsVSyncCallbackSp = 0u;

    if (!r.readPod(nextThreadId) || !r.readPod(nextInvocationThreadId) ||
        !r.readPod(nextSemaphoreId) || !r.readPod(nextEventFlagId) ||
        !r.readPod(nextAlarmId) || !r.readPod(nextIntcHandlerId) ||
        !r.readPod(nextDmacHandlerId) || !r.readPod(intcHeadOrder) ||
        !r.readPod(intcTailOrder) || !r.readPod(dmacHeadOrder) ||
        !r.readPod(dmacTailOrder) || !r.readPod(enabledIntcMask) ||
        !r.readPod(enabledDmacMask) || !r.readPod(currentThreadId) ||
        !r.readBool(rescheduleRequested) || !r.readBool(timeSliceExpired) ||
        !r.readBool(insideInterrupt) || !r.readPod(pendingEeTimerInterrupts) ||
        !r.readPod(eeCycle) || !r.readPod(sliceEndCycle) ||
        !r.readPod(eventSequence) || !r.readPod(invocationSequence) ||
        !r.readPod(vsyncTick) || !r.readPod(vsyncHz) || !r.readPod(vblankPeriodCycles) ||
        !r.readPod(dothackRotateCycleCount) || !r.readPod(vsyncFlagAddress) ||
        !r.readPod(vsyncTickAddress) || !r.readPod(gsVSyncCallback) ||
        !r.readPod(gsVSyncCallbackGp) || !r.readPod(gsVSyncCallbackSp))
        return false;

    if (currentThreadId != 0 && !newThreads.contains(static_cast<int>(currentThreadId)))
        return false;
    if (vsyncHz == 0u || vsyncHz > 240u || vblankPeriodCycles < 1000u)
        return false;

    std::unordered_map<uint64_t, uint32_t> newInvocationStackTops;
    if (!r.readMap(newInvocationStackTops, [&](uint64_t &k, uint32_t &v) {
            return r.readPod(k) && r.readPod(v);
        }, 4096u))
        return false;

    uint32_t deadlineCount = 0u;
    if (!r.readPod(deadlineCount) || deadlineCount > 4096u)
        return false;
    std::vector<ScheduledEvent> newDeadlines;
    newDeadlines.reserve(deadlineCount);
    for (uint32_t i = 0u; i < deadlineCount; ++i)
    {
        ScheduledEvent se{};
        uint8_t evType = 0u;
        if (!r.readPod(se.deadlineCycle) ||
            !r.readPod(evType) || evType > static_cast<uint8_t>(EeEventType::Alarm) ||
            !r.readPod(se.event.id) || !r.readPod(se.event.value) ||
            !r.readPod(se.sequence))
            return false;
        se.event.type = static_cast<EeEventType>(evType);
        newDeadlines.push_back(se);
    }

    uint32_t eventCount = 0u;
    if (!r.readPod(eventCount) || eventCount > 4096u)
        return false;
    std::deque<EeEvent> newEvents;
    for (uint32_t i = 0u; i < eventCount; ++i)
    {
        EeEvent ev{};
        uint8_t evType = 0u;
        if (!r.readPod(evType) || evType > static_cast<uint8_t>(EeEventType::Alarm) ||
            !r.readPod(ev.id) || !r.readPod(ev.value))
            return false;
        ev.type = static_cast<EeEventType>(evType);
        newEvents.push_back(ev);
    }

    // All state validated; commit atomically!
    m_readyQueues = std::move(newReadyQueues);
    m_threads = std::move(newThreads);
    m_semaphores = std::move(newSemaphores);
    m_eventFlags = std::move(newEventFlags);
    m_alarms = std::move(newAlarms);
    m_intcHandlers = std::move(newIntcHandlers);
    m_dmacHandlers = std::move(newDmacHandlers);
    m_nextThreadId = static_cast<int>(nextThreadId);
    m_nextInvocationThreadId = static_cast<int>(nextInvocationThreadId);
    m_nextSemaphoreId = static_cast<int>(nextSemaphoreId);
    m_nextEventFlagId = static_cast<int>(nextEventFlagId);
    m_nextAlarmId = static_cast<int>(nextAlarmId);
    m_nextIntcHandlerId = static_cast<int>(nextIntcHandlerId);
    m_nextDmacHandlerId = static_cast<int>(nextDmacHandlerId);
    m_intcHeadOrder = static_cast<int>(intcHeadOrder);
    m_intcTailOrder = static_cast<int>(intcTailOrder);
    m_dmacHeadOrder = static_cast<int>(dmacHeadOrder);
    m_dmacTailOrder = static_cast<int>(dmacTailOrder);
    m_enabledIntcMask = enabledIntcMask;
    m_enabledDmacMask = enabledDmacMask;
    m_currentThreadId = static_cast<int>(currentThreadId);
    m_rescheduleRequested = rescheduleRequested;
    m_timeSliceExpired = timeSliceExpired;
    m_insideInterrupt = insideInterrupt;
    m_pendingEeTimerInterrupts = pendingEeTimerInterrupts;
    m_eeCycle = eeCycle;
    m_sliceEndCycle = sliceEndCycle;
    m_eventSequence = eventSequence;
    m_invocationSequence = invocationSequence;
    m_vsyncHz = vsyncHz;
    m_vblankPeriodCycles = vblankPeriodCycles;
    m_dothackRotateCycleCount = dothackRotateCycleCount;
    m_vsyncFlagAddress = vsyncFlagAddress;
    m_vsyncTickAddress = vsyncTickAddress;
    m_gsVSyncCallback = gsVSyncCallback;
    m_gsVSyncCallbackGp = gsVSyncCallbackGp;
    m_gsVSyncCallbackSp = gsVSyncCallbackSp;
    m_invocationStackTops = std::move(newInvocationStackTops);
    m_pendingInvocations.clear();

    // Sync VSync ticks and reset fast-cycle batching state!
    m_vsyncTick.store(vsyncTick, std::memory_order_release);
    m_runtime.memory().gs().vsyncTick.store(vsyncTick, std::memory_order_release);
    m_runtime.takeEeFastAccum();
    m_runtime.clearEeFastBudget();
    {
        SchedulerBatchState *b = getSchedulerBatch(this);
        b->pendingSubCycles = 0u;
        b->batchLimit = 8192u;
        b->forceNextFlush = false;
    }

    // Rebase host deadlines cleanly relative to now (zero catch-up burst!).
    {
        std::lock_guard lock(m_eventMutex);
        m_events = std::move(newEvents);
        m_deadlines = std::move(newDeadlines);
        m_vblankRebaseNeeded.store(false, std::memory_order_release);
        rebaseVBlankOriginLocked();
        updateNextDeadline();
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue || m_stopRequested.load(std::memory_order_acquire);
        m_externalEventPending.store(!m_events.empty(), std::memory_order_release);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
        m_runtime.setEeFastPending(pendingWork);
    }

    m_debugPublishCountdown = 0u;
    m_lastSnapshotVsync = ~0ull;
    copyMainContextToRuntime();
    publishSnapshot(true);

    {
        std::lock_guard notifyLock(m_vsyncNotifyMutex);
    }
    m_vsyncNotifyCv.notify_all();
    m_eventCv.notify_all();

    offset = r.offset();
    return true;
}
