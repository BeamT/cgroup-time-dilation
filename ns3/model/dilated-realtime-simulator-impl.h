/*
 * Copyright (c) 2008 University of Washington
 * Copyright (c) 2026 The cgroup-time-dilation authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

/*
 * A realtime ns-3 simulator whose "real time" runs `DilationFactor` times
 * slower than the host's wall clock, plus a ledger of every event injected into
 * it from another thread (every frame TapBridge or FdNetDevice reads from the
 * host).
 *
 * Derived from ns-3's own realtime-simulator-impl.{h,cc}: same event loop, same
 * locking discipline, same EventId/Scheduler semantics. Two things are
 * deliberately different.
 *
 * 1. The clock. RealtimeSimulatorImpl paces simulated time against the
 *    unmodified wall clock, which only works while ns-3 can simulate one second
 *    of network in less than one second of CPU. A congested Wi-Fi channel with
 *    a few dozen stations takes several. Here one simulated second is defined
 *    as DilationFactor real seconds, a target ns-3 can meet, and the containers
 *    attached to it are dilated by the same factor (kernel/time_dilation.c), so
 *    the whole system shares one virtual timebase.
 *
 * 2. The injection timestamp. When called from another thread,
 *    RealtimeSimulatorImpl::ScheduleWithContext() stamps the event with the
 *    elapsed host time, not the simulator's current time. If ns-3 lags real time
 *    by a factor L, a frame handed over at real second T is inserted at
 *    simulated second T, which the simulator only reaches at real second L*T:
 *      (a) the one-way latency from host to simulation is (L-1)*T. It grows
 *          without bound as the run proceeds, until no TCP handshake completes;
 *      (b) Simulator::Stop(Seconds(D)) stops at SIMULATED second D, so every
 *          frame sent after real second D is stamped past the end and silently
 *          discarded.
 *    Here such events are stamped with the dilated clock, clamped to never
 *    precede the current simulated time. With DilationFactor >= L the two
 *    coincide and both failures disappear.
 *
 * The ledger exists because TapBridge has no trace sources on this boundary, so
 * a run whose frames were all discarded looks like one whose channel dropped
 * them.
 */

#ifndef DILATED_REALTIME_SIMULATOR_IMPL_H
#define DILATED_REALTIME_SIMULATOR_IMPL_H

#include "ns3/event-impl.h"
#include "ns3/nstime.h"
#include "ns3/scheduler.h"
#include "ns3/simulator-impl.h"

#include <condition_variable>
#include <cstdint>
#include <list>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace ns3
{

/// Per-context (== per ns-3 node, since TapBridge::ReadCallback passes its
/// own m_nodeId as the context) tally of foreign-thread injections. Scoped
/// per node rather than globally because "which station's frames stopped
/// entering the simulation, and when" is a different question from "how
/// many frames entered overall", and only the former distinguishes a single
/// wedged container from a stall of all of them.
struct InjectionCounters
{
    uint64_t injected = 0;   ///< events accepted from a foreign thread
    uint64_t executed = 0;   ///< ... that the event loop actually ran
    uint64_t clamped = 0;    ///< ... whose dilated-now had fallen behind m_currentTs
    uint64_t skewSumTs = 0;  ///< sum of (assigned ts - m_currentTs) at insert
    uint64_t skewMaxTs = 0;  ///< worst single insert skew
    uint64_t queueDelaySumNs = 0; ///< sum of REAL ns spent waiting in the event queue
    uint64_t queueDelayMaxNs = 0;
    /// Simulated timestamp of the first/last injection accepted for this
    /// context -- bounds the window during which this node was actually
    /// talking, which is what makes "released too late to matter" visible.
    uint64_t firstTs = 0;
    uint64_t lastTs = 0;
};

/// Whole-run ledger snapshot, cheap to copy.
struct InjectionLedger
{
    uint64_t injected = 0;
    uint64_t executed = 0;
    uint64_t clamped = 0;
    /// injected - executed. Events stamped past the Simulator::Stop() time
    /// are dropped when Run() returns; this is where they show up.
    uint64_t pending = 0;
    /// Raw accumulators, in the units the hot path can update without any
    /// conversion; SnapshotLedger() derives the *S fields below from them.
    uint64_t skewSumTs = 0;
    uint64_t skewMaxTs = 0;
    uint64_t queueDelaySumNs = 0;
    uint64_t queueDelayMaxNs = 0;
    double skewMeanS = 0.0;
    double skewMaxS = 0.0;
    double queueDelayMeanS = 0.0;
    double queueDelayMaxS = 0.0;
    std::map<uint32_t, InjectionCounters> byContext;
};

class DilatedRealtimeSimulatorImpl : public SimulatorImpl
{
  public:
    static TypeId GetTypeId();

    DilatedRealtimeSimulatorImpl();
    ~DilatedRealtimeSimulatorImpl() override;

    void Destroy() override;
    bool IsFinished() const override;
    void Stop() override;
    EventId Stop(const Time& delay) override;
    EventId Schedule(const Time& delay, EventImpl* event) override;
    void ScheduleWithContext(uint32_t context, const Time& delay, EventImpl* event) override;
    EventId ScheduleNow(EventImpl* event) override;
    EventId ScheduleDestroy(EventImpl* event) override;
    void Remove(const EventId& id) override;
    void Cancel(const EventId& id) override;
    bool IsExpired(const EventId& id) const override;
    void Run() override;
    Time Now() const override;
    Time GetDelayLeft(const EventId& id) const override;
    Time GetMaximumSimulationTime() const override;
    void SetScheduler(ObjectFactory schedulerFactory) override;
    uint32_t GetSystemId() const override;
    uint32_t GetContext() const override;
    uint64_t GetEventCount() const override;

    /// The configured factor. 1.0 is plain realtime pacing, with the same
    /// injection timestamps ns3::RealtimeSimulatorImpl would assign.
    double GetDilationFactor() const;
    void SetDilationFactor(double factor);

    /// Changes the factor of an already-running simulator WITHOUT stepping
    /// its dilated clock: the real-time origin is rebased so the dilated
    /// "now" is identical either side of the change and only its slope
    /// moves. Callable from any thread, so a controller can raise dilation
    /// mid-run when the simulator turns out to need more than it started
    /// with.
    ///
    /// The attached containers must be re-tagged to the same factor around
    /// the same moment; the kernel module keeps their clocks continuous too.
    void RetuneDilationFactor(double factor);

    /// How many times RetuneDilationFactor() actually changed the factor,
    /// so that results can say a run was under-dilated before its last change.
    uint32_t GetRetuneCount() const;

    /// Simulated seconds elapsed since Run() started.
    double GetSimElapsedS() const;
    /// UNDILATED host seconds elapsed since Run() started. The ratio of
    /// this to GetSimElapsedS() is ns-3's true cost per simulated second --
    /// the number DilationFactor has to be >= for the pacing target to be
    /// meetable at all, and the number that tells you a chosen factor was
    /// too small instead of leaving you to infer it from a failed run.
    double GetRealElapsedS() const;

    InjectionLedger SnapshotLedger() const;

    /// Resolves the running Simulator's implementation to this class, or
    /// nullptr when some other implementation is installed.
    static DilatedRealtimeSimulatorImpl* Peek();

  private:
    /// Wraps a foreign-thread event so its execution (and the REAL time it
    /// spent queued) is observable. Costs one small allocation per frame.
    class InjectedEvent : public EventImpl
    {
      public:
        InjectedEvent(DilatedRealtimeSimulatorImpl* owner,
                      EventImpl* inner,
                      uint32_t context,
                      uint64_t insertRealNs);
        ~InjectedEvent() override;

      protected:
        void Notify() override;

      private:
        DilatedRealtimeSimulatorImpl* m_owner;
        EventImpl* m_inner;
        uint32_t m_context;
        uint64_t m_insertRealNs;
    };

    void DoDispose() override;
    void ProcessOneEvent();
    uint64_t NextTs() const;

    /// Host CLOCK_MONOTONIC nanoseconds. Deliberately monotonic, not
    /// CLOCK_REALTIME: ns-3's own WallClockSynchronizer uses
    /// std::chrono::system_clock (CLOCK_REALTIME) and would step if NTP
    /// stepped the box mid-run.
    static uint64_t HostNowNs();
    /// Dilated elapsed time since Run() started, in Time timesteps.
    uint64_t VirtualNowTs() const;
    /// Blocks up to `realNs` host nanoseconds, returning false if a
    /// Signal() from a foreign thread cut the wait short (meaning the event
    /// queue changed and the caller must re-evaluate what is next).
    bool WaitRealNs(uint64_t realNs);
    void Signal();

    void NoteInjectionExecuted(uint32_t context, uint64_t insertRealNs);

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_signalled = false;

    Ptr<Scheduler> m_events;
    std::list<EventId> m_destroyEvents;
    uint32_t m_uid;
    uint32_t m_currentUid;
    uint64_t m_currentTs;
    uint32_t m_currentContext;
    int m_unscheduledEvents;
    uint64_t m_eventCount;
    bool m_stop;
    bool m_running;
    std::thread::id m_mainThreadId;

    double m_dilationFactor;
    uint64_t m_startRealNs;  ///< when Run() started
    uint64_t m_originRealNs; ///< where dilated time is counted from; moved by a retune
    uint64_t m_endRealNs;
    uint32_t m_retuneCount;

    mutable std::mutex m_ledgerMutex;
    InjectionLedger m_ledger;
};

} // namespace ns3

#endif // DILATED_REALTIME_SIMULATOR_IMPL_H
