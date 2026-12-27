/*
 * Copyright (c) 2008 University of Washington
 * Copyright (c) 2026 The cgroup-time-dilation authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "dilated-realtime-simulator-impl.h"

#include "ns3/assert.h"
#include "ns3/double.h"
#include "ns3/log.h"
#include "ns3/pointer.h"
#include "ns3/simulator.h"
#include "ns3/string.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("DilatedRealtimeSimulatorImpl");

namespace
{
// Below this much remaining real time we busy-poll instead of arming a
// condvar wait: the same tradeoff ns-3's WallClockSynchronizer makes with
// its jiffy/SpinWait split, for the same reason -- a timed wait cannot
// resolve finer than the OS timer slack, and 802.11 event spacing is
// routinely microseconds. Only ever reached when the simulator is running
// AHEAD of its pacing target.
constexpr uint64_t kSpinThresholdNs = 200000; // 200 us
} // namespace

// ---------------------------------------------------------------- InjectedEvent

DilatedRealtimeSimulatorImpl::InjectedEvent::InjectedEvent(DilatedRealtimeSimulatorImpl* owner,
                                                           EventImpl* inner,
                                                           uint32_t context,
                                                           uint64_t insertRealNs)
    : m_owner(owner),
      m_inner(inner),
      m_context(context),
      m_insertRealNs(insertRealNs)
{
}

DilatedRealtimeSimulatorImpl::InjectedEvent::~InjectedEvent()
{
    // We took over the single reference the caller (ns3::Simulator's
    // ScheduleWithContext path, which hands off a freshly-MakeEvent'd impl
    // with a refcount of one) held on the wrapped event.
    m_inner->Unref();
}

void
DilatedRealtimeSimulatorImpl::InjectedEvent::Notify()
{
    m_owner->NoteInjectionExecuted(m_context, m_insertRealNs);
    m_inner->Invoke();
}

// ---------------------------------------------------------------- construction

TypeId
DilatedRealtimeSimulatorImpl::GetTypeId()
{
    // Registered under an "ns3::" name so it can be named directly in the
    // SimulatorImplementationType global, which resolves through
    // TypeId::LookupByName() -- the prefix is a naming convention there,
    // not a namespace requirement.
    static TypeId tid =
        TypeId("ns3::DilatedRealtimeSimulatorImpl")
            .SetParent<SimulatorImpl>()
            .SetGroupName("Core")
            .AddConstructor<DilatedRealtimeSimulatorImpl>()
            .AddAttribute("DilationFactor",
                          "Host seconds per simulated second. 1.0 paces against unmodified "
                          "wall-clock time; values above 1.0 slow the simulator's notion of "
                          "real time so a host that cannot simulate the network in real time "
                          "still has a pacing target it can meet.",
                          DoubleValue(1.0),
                          MakeDoubleAccessor(&DilatedRealtimeSimulatorImpl::SetDilationFactor,
                                             &DilatedRealtimeSimulatorImpl::GetDilationFactor),
                          MakeDoubleChecker<double>(1.0));
    return tid;
}

NS_OBJECT_ENSURE_REGISTERED(DilatedRealtimeSimulatorImpl);

DilatedRealtimeSimulatorImpl::DilatedRealtimeSimulatorImpl()
    : m_uid(EventId::UID::VALID),
      m_currentUid(EventId::UID::INVALID),
      m_currentTs(0),
      m_currentContext(Simulator::NO_CONTEXT),
      m_unscheduledEvents(0),
      m_eventCount(0),
      m_stop(false),
      m_running(false),
      m_mainThreadId(std::this_thread::get_id()),
      m_dilationFactor(1.0),
      m_startRealNs(0),
      m_originRealNs(0),
      m_endRealNs(0),
      m_retuneCount(0)
{
    NS_LOG_FUNCTION(this);
}

DilatedRealtimeSimulatorImpl::~DilatedRealtimeSimulatorImpl()
{
    NS_LOG_FUNCTION(this);
}

void
DilatedRealtimeSimulatorImpl::DoDispose()
{
    NS_LOG_FUNCTION(this);
    while (m_events && !m_events->IsEmpty())
    {
        Scheduler::Event next = m_events->RemoveNext();
        next.impl->Unref();
    }
    m_events = nullptr;
    SimulatorImpl::DoDispose();
}

void
DilatedRealtimeSimulatorImpl::SetDilationFactor(double factor)
{
    NS_ASSERT_MSG(factor >= 1.0, "DilationFactor below 1.0 would require ns-3 to outrun real time");
    m_dilationFactor = factor;
}

double
DilatedRealtimeSimulatorImpl::GetDilationFactor() const
{
    return m_dilationFactor;
}

void
DilatedRealtimeSimulatorImpl::RetuneDilationFactor(double factor)
{
    NS_ASSERT_MSG(factor >= 1.0, "RetuneDilationFactor(): factor below 1.0");
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_running)
    {
        m_dilationFactor = factor;
        return;
    }
    if (factor == m_dilationFactor)
    {
        return;
    }
    // Rebase so VirtualNowTs() is unchanged across the switch. Without
    // this, raising the factor would shove the dilated clock backwards by
    // the whole dilation accumulated so far -- and the scheduler's
    // monotonicity assertion in ScheduleWithContext()/ProcessOneEvent()
    // would fire almost immediately.
    const uint64_t nowReal = HostNowNs();
    const uint64_t virtualNs =
        static_cast<uint64_t>(static_cast<double>(nowReal - m_originRealNs) / m_dilationFactor);
    m_dilationFactor = factor;
    m_originRealNs = nowReal - static_cast<uint64_t>(static_cast<double>(virtualNs) * factor);
    m_retuneCount++;
    // Wake the pacing loop: its current wait was armed against the old,
    // shorter real-time target and would otherwise overshoot by the
    // difference.
    m_signalled = true;
    m_cv.notify_one();
}

uint32_t
DilatedRealtimeSimulatorImpl::GetRetuneCount() const
{
    return m_retuneCount;
}

// ---------------------------------------------------------------- clock

uint64_t
DilatedRealtimeSimulatorImpl::HostNowNs()
{
    // steady_clock, not system_clock: ns-3's own WallClockSynchronizer reads
    // CLOCK_REALTIME, which an NTP step mid-run would move underneath the
    // pacing loop. Nothing here needs a wall date, only elapsed time.
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint64_t
DilatedRealtimeSimulatorImpl::VirtualNowTs() const
{
    const uint64_t elapsedRealNs = HostNowNs() - m_originRealNs;
    const auto virtualNs = static_cast<uint64_t>(static_cast<double>(elapsedRealNs) / m_dilationFactor);
    return static_cast<uint64_t>(NanoSeconds(virtualNs).GetTimeStep());
}

double
DilatedRealtimeSimulatorImpl::GetSimElapsedS() const
{
    return TimeStep(m_currentTs).GetSeconds();
}

double
DilatedRealtimeSimulatorImpl::GetRealElapsedS() const
{
    const uint64_t end = m_running ? HostNowNs() : (m_endRealNs ? m_endRealNs : HostNowNs());
    return static_cast<double>(end - m_startRealNs) / 1e9;
}

DilatedRealtimeSimulatorImpl*
DilatedRealtimeSimulatorImpl::Peek()
{
    return dynamic_cast<DilatedRealtimeSimulatorImpl*>(PeekPointer(Simulator::GetImplementation()));
}

bool
DilatedRealtimeSimulatorImpl::WaitRealNs(uint64_t realNs)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const bool signalled =
        m_cv.wait_for(lock, std::chrono::nanoseconds(realNs), [this]() { return m_signalled || m_stop; });
    m_signalled = false;
    return !signalled;
}

void
DilatedRealtimeSimulatorImpl::Signal()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_signalled = true;
    }
    m_cv.notify_one();
}

// ---------------------------------------------------------------- ledger

void
DilatedRealtimeSimulatorImpl::NoteInjectionExecuted(uint32_t context, uint64_t insertRealNs)
{
    const uint64_t queueDelayNs = HostNowNs() - insertRealNs;
    std::lock_guard<std::mutex> lock(m_ledgerMutex);
    m_ledger.executed++;
    m_ledger.queueDelaySumNs += queueDelayNs;
    m_ledger.queueDelayMaxNs = std::max(m_ledger.queueDelayMaxNs, queueDelayNs);
    InjectionCounters& c = m_ledger.byContext[context];
    c.executed++;
    c.queueDelaySumNs += queueDelayNs;
    c.queueDelayMaxNs = std::max(c.queueDelayMaxNs, queueDelayNs);
}

InjectionLedger
DilatedRealtimeSimulatorImpl::SnapshotLedger() const
{
    std::lock_guard<std::mutex> lock(m_ledgerMutex);
    InjectionLedger out = m_ledger;
    out.pending = out.injected - out.executed;
    out.skewMeanS =
        out.injected ? TimeStep(static_cast<int64_t>(out.skewSumTs / out.injected)).GetSeconds() : 0.0;
    out.skewMaxS = TimeStep(static_cast<int64_t>(out.skewMaxTs)).GetSeconds();
    out.queueDelayMeanS = out.executed ? static_cast<double>(out.queueDelaySumNs) / out.executed / 1e9 : 0.0;
    out.queueDelayMaxS = static_cast<double>(out.queueDelayMaxNs) / 1e9;
    return out;
}

// ---------------------------------------------------------------- scheduling

void
DilatedRealtimeSimulatorImpl::SetScheduler(ObjectFactory schedulerFactory)
{
    NS_LOG_FUNCTION(this << schedulerFactory);
    Ptr<Scheduler> scheduler = schedulerFactory.Create<Scheduler>();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_events)
        {
            while (!m_events->IsEmpty())
            {
                scheduler->Insert(m_events->RemoveNext());
            }
        }
        m_events = scheduler;
    }
}

uint64_t
DilatedRealtimeSimulatorImpl::NextTs() const
{
    NS_ASSERT_MSG(!m_events->IsEmpty(), "NextTs(): event queue is empty");
    return m_events->PeekNext().key.m_ts;
}

EventId
DilatedRealtimeSimulatorImpl::Schedule(const Time& delay, EventImpl* impl)
{
    NS_ASSERT_MSG(delay.IsPositive(), "Schedule(): negative delay");
    Scheduler::Event ev;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ev.impl = impl;
        ev.key.m_ts = m_currentTs + static_cast<uint64_t>(delay.GetTimeStep());
        ev.key.m_context = GetContext();
        ev.key.m_uid = m_uid;
        m_uid++;
        m_unscheduledEvents++;
        m_events->Insert(ev);
        m_signalled = true;
    }
    m_cv.notify_one();
    return EventId(impl, ev.key.m_ts, ev.key.m_context, ev.key.m_uid);
}

EventId
DilatedRealtimeSimulatorImpl::ScheduleNow(EventImpl* impl)
{
    return Schedule(TimeStep(0), impl);
}

void
DilatedRealtimeSimulatorImpl::ScheduleWithContext(uint32_t context, const Time& delay, EventImpl* impl)
{
    if (m_mainThreadId == std::this_thread::get_id())
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        Scheduler::Event ev;
        ev.impl = impl;
        ev.key.m_ts = m_currentTs + static_cast<uint64_t>(delay.GetTimeStep());
        ev.key.m_context = context;
        ev.key.m_uid = m_uid;
        m_uid++;
        m_unscheduledEvents++;
        m_events->Insert(ev);
        return;
    }

    // Another thread: typically a TapBridge reader that just got a frame from
    // a host tap. This is the path whose timestamp choice is described at the
    // top of the header.
    const uint64_t insertRealNs = HostNowNs();
    auto* wrapped = new InjectedEvent(this, impl, context, insertRealNs);

    uint64_t assignedTs;
    uint64_t skewTs;
    bool clamped;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // The dilated clock, NOT the host clock (which is what
        // ns3::RealtimeSimulatorImpl uses here). With DilationFactor >= the
        // simulator's true cost per simulated second, this tracks
        // m_currentTs closely, so a frame enters the radio at the
        // simulator's own "now" instead of at a point in its future that
        // recedes as the run proceeds.
        const uint64_t virtualNow = m_running ? VirtualNowTs() : m_currentTs;
        // Clamp: the scheduler requires monotonically non-decreasing
        // timestamps, and the dilated clock legitimately falls behind
        // m_currentTs whenever the chosen factor is larger than the
        // simulator actually needed (it then runs ahead of pacing). Landing
        // the frame at m_currentTs in that case is exactly right -- "now".
        clamped = virtualNow < m_currentTs;
        const uint64_t base = clamped ? m_currentTs : virtualNow;
        skewTs = base - m_currentTs;
        assignedTs = base + static_cast<uint64_t>(delay.GetTimeStep());

        Scheduler::Event ev;
        ev.impl = wrapped;
        ev.key.m_ts = assignedTs;
        ev.key.m_context = context;
        ev.key.m_uid = m_uid;
        m_uid++;
        m_unscheduledEvents++;
        m_events->Insert(ev);
        m_signalled = true;
    }
    m_cv.notify_one();

    {
        std::lock_guard<std::mutex> lock(m_ledgerMutex);
        m_ledger.injected++;
        m_ledger.clamped += clamped ? 1 : 0;
        m_ledger.skewSumTs += skewTs;
        m_ledger.skewMaxTs = std::max(m_ledger.skewMaxTs, skewTs);
        InjectionCounters& c = m_ledger.byContext[context];
        c.injected++;
        c.clamped += clamped ? 1 : 0;
        c.skewSumTs += skewTs;
        c.skewMaxTs = std::max(c.skewMaxTs, skewTs);
        if (c.firstTs == 0)
        {
            c.firstTs = assignedTs;
        }
        c.lastTs = assignedTs;
    }
}

EventId
DilatedRealtimeSimulatorImpl::ScheduleDestroy(EventImpl* impl)
{
    EventId id;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        id = EventId(Ptr<EventImpl>(impl, false), m_currentTs, 0xffffffff, EventId::UID::DESTROY);
        m_destroyEvents.push_back(id);
        m_uid++;
    }
    return id;
}

void
DilatedRealtimeSimulatorImpl::Remove(const EventId& id)
{
    if (id.GetUid() == EventId::UID::DESTROY)
    {
        for (auto i = m_destroyEvents.begin(); i != m_destroyEvents.end(); i++)
        {
            if (*i == id)
            {
                m_destroyEvents.erase(i);
                break;
            }
        }
        return;
    }
    if (IsExpired(id))
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    Scheduler::Event event;
    event.impl = id.PeekEventImpl();
    event.key.m_ts = id.GetTs();
    event.key.m_context = id.GetContext();
    event.key.m_uid = id.GetUid();
    m_events->Remove(event);
    m_unscheduledEvents--;
    event.impl->Cancel();
    event.impl->Unref();
}

void
DilatedRealtimeSimulatorImpl::Cancel(const EventId& id)
{
    if (!IsExpired(id))
    {
        id.PeekEventImpl()->Cancel();
    }
}

bool
DilatedRealtimeSimulatorImpl::IsExpired(const EventId& id) const
{
    if (id.GetUid() == EventId::UID::DESTROY)
    {
        if (id.PeekEventImpl() == nullptr || id.PeekEventImpl()->IsCancelled())
        {
            return true;
        }
        for (auto i = m_destroyEvents.begin(); i != m_destroyEvents.end(); i++)
        {
            if (*i == id)
            {
                return false;
            }
        }
        return true;
    }
    return id.PeekEventImpl() == nullptr || id.GetTs() < m_currentTs ||
           (id.GetTs() == m_currentTs && id.GetUid() <= m_currentUid) ||
           id.PeekEventImpl()->IsCancelled();
}

// ---------------------------------------------------------------- run loop

void
DilatedRealtimeSimulatorImpl::ProcessOneEvent()
{
    Scheduler::Event next;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        NS_ASSERT_MSG(!m_events->IsEmpty(), "ProcessOneEvent(): event queue is empty");
        next = m_events->RemoveNext();
        PreEventHook(EventId(next.impl, next.key.m_ts, next.key.m_context, next.key.m_uid));
        m_unscheduledEvents--;
        m_eventCount++;
        NS_ASSERT_MSG(next.key.m_ts >= m_currentTs, "ProcessOneEvent(): time moved backward");
        m_currentTs = next.key.m_ts;
        m_currentContext = next.key.m_context;
        m_currentUid = next.key.m_uid;
    }
    next.impl->Invoke();
    next.impl->Unref();
}

void
DilatedRealtimeSimulatorImpl::Run()
{
    NS_ASSERT_MSG(!m_running, "Run(): simulator already running");
    m_mainThreadId = std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = false;
        m_running = true;
        m_signalled = false;
        m_startRealNs = HostNowNs();
        m_originRealNs = m_startRealNs;
        m_endRealNs = 0;
    }

    for (;;)
    {
        bool haveEvent;
        uint64_t nextTs = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stop)
            {
                break;
            }
            haveEvent = !m_events->IsEmpty();
            if (haveEvent)
            {
                nextTs = NextTs();
            }
        }

        if (!haveEvent)
        {
            // Nothing scheduled: the only thing that can make progress now
            // is a foreign-thread injection, so block until one signals (or
            // one second elapses, matching upstream's re-check cadence).
            WaitRealNs(1000000000ULL);
            continue;
        }

        const uint64_t virtualNow = VirtualNowTs();
        if (nextTs > virtualNow)
        {
            const auto aheadNs =
                static_cast<uint64_t>(TimeStep(static_cast<int64_t>(nextTs - virtualNow)).GetNanoSeconds());
            const auto realAheadNs = static_cast<uint64_t>(static_cast<double>(aheadNs) * m_dilationFactor);
            if (realAheadNs > kSpinThresholdNs)
            {
                WaitRealNs(realAheadNs - kSpinThresholdNs);
            }
            else
            {
                // Spins on time alone, deliberately not on m_signalled: an
                // injection arriving mid-spin is picked up by the next loop
                // iteration at most kSpinThresholdNs later, and consulting
                // the flag here would turn every main-thread Schedule()
                // (which also sets it) into an immediate break and spin
                // again -- a hot loop with no wait at all.
                while (VirtualNowTs() < nextTs)
                {
                }
            }
            continue;
        }

        ProcessOneEvent();
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_running = false;
        m_endRealNs = HostNowNs();
    }
}

void
DilatedRealtimeSimulatorImpl::Stop()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        m_signalled = true;
    }
    m_cv.notify_one();
}

EventId
DilatedRealtimeSimulatorImpl::Stop(const Time& delay)
{
    return Simulator::Schedule(delay, &Simulator::Stop);
}

void
DilatedRealtimeSimulatorImpl::Destroy()
{
    while (!m_destroyEvents.empty())
    {
        Ptr<EventImpl> ev = m_destroyEvents.front().PeekEventImpl();
        m_destroyEvents.pop_front();
        if (!ev->IsCancelled())
        {
            ev->Invoke();
        }
    }
}

bool
DilatedRealtimeSimulatorImpl::IsFinished() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_events->IsEmpty() || m_stop;
}

Time
DilatedRealtimeSimulatorImpl::Now() const
{
    return TimeStep(m_currentTs);
}

Time
DilatedRealtimeSimulatorImpl::GetDelayLeft(const EventId& id) const
{
    if (IsExpired(id))
    {
        return TimeStep(0);
    }
    return TimeStep(id.GetTs() - m_currentTs);
}

Time
DilatedRealtimeSimulatorImpl::GetMaximumSimulationTime() const
{
    return TimeStep(0x7fffffffffffffffLL);
}

uint32_t
DilatedRealtimeSimulatorImpl::GetSystemId() const
{
    return 0;
}

uint32_t
DilatedRealtimeSimulatorImpl::GetContext() const
{
    return m_currentContext;
}

uint64_t
DilatedRealtimeSimulatorImpl::GetEventCount() const
{
    return m_eventCount;
}

} // namespace ns3
