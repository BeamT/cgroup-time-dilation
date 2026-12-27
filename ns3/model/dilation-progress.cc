/*
 * Copyright (c) 2026 The cgroup-time-dilation authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "dilation-progress.h"

#include "dilated-realtime-simulator-impl.h"

#include "ns3/abort.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <deque>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>

namespace ns3
{

namespace
{

double
ProcessCpuSeconds()
{
    timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
    {
        return 0.0;
    }
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

std::string
LedgerJson(const InjectionLedger& led)
{
    std::ostringstream j;
    j << std::fixed << std::setprecision(6);
    // injected - executed is the number of frames that were accepted from the
    // host and never reached the simulated network.
    j << "{\"injected\": " << led.injected << ", \"executed\": " << led.executed
      << ", \"pending\": " << led.pending
      // Frames placed at "now" because the dilated clock was behind the
      // simulator. A run with enough dilation clamps most frames.
      << ", \"clampedToNow\": "
      << led.clamped
      // Simulated seconds between a frame's timestamp and the simulator's
      // time when it was stamped. Large means too little dilation.
      << ", \"skewMeanS\": " << led.skewMeanS << ", \"skewMaxS\": "
      << led.skewMaxS
      // Real seconds a frame waited before the simulated network touched it.
      << ", \"queueDelayMeanS\": " << led.queueDelayMeanS
      << ", \"queueDelayMaxS\": " << led.queueDelayMaxS;
    // Per ns-3 node: tells one stuck container from a stall of all of them.
    j << ", \"byNode\": {";
    const char* separator = "";
    for (const auto& [node, c] : led.byContext)
    {
        j << separator << "\"" << node << "\": {\"injected\": " << c.injected
          << ", \"executed\": " << c.executed << ", \"clampedToNow\": " << c.clamped
          << ", \"skewMaxS\": " << TimeStep(static_cast<int64_t>(c.skewMaxTs)).GetSeconds()
          << ", \"queueDelayMaxS\": " << static_cast<double>(c.queueDelayMaxNs) / 1e9
          << ", \"firstInjectionSimS\": "
          << TimeStep(static_cast<int64_t>(c.firstTs)).GetSeconds()
          << ", \"lastInjectionSimS\": " << TimeStep(static_cast<int64_t>(c.lastTs)).GetSeconds()
          << "}";
        separator = ", ";
    }
    j << "}}";
    return j.str();
}

} // namespace

DilationProgress::DilationProgress(const std::string& progressFile, const std::string& controlFile)
    : m_progressFile(progressFile),
      m_controlFile(controlFile)
{
}

DilationProgress::~DilationProgress()
{
    Stop();
}

void
DilationProgress::Start()
{
    NS_ABORT_MSG_UNLESS(DilatedRealtimeSimulatorImpl::Peek(),
                        "DilationProgress needs SimulatorImplementationType set to "
                        "ns3::DilatedRealtimeSimulatorImpl");
    m_stop = false;
    m_thread = std::thread(&DilationProgress::Loop, this);
}

void
DilationProgress::Stop()
{
    m_stop = true;
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

void
DilationProgress::Loop()
{
    DilatedRealtimeSimulatorImpl* sim = DilatedRealtimeSimulatorImpl::Peek();
    std::ofstream out;
    if (!m_progressFile.empty())
    {
        out.open(m_progressFile, std::ios::trunc);
        NS_ABORT_MSG_UNLESS(out, "cannot write " << m_progressFile);
    }

    // What a simulated second costs right now: the MEDIAN over the last 15
    // records of (real seconds passed / simulated seconds passed).
    //   * The cumulative ratio carries the start-up phase forever, when little
    //     traffic flows, and converges far too slowly to control anything.
    //   * A ratio over the whole window is not robust: when the host freezes
    //     for minutes, everything on it stops equally and no change of factor
    //     is called for, yet that one record dominates the ratio.
    std::deque<double> costs;
    constexpr std::size_t window = 15;
    double lastSimS = 0.0;
    double lastRealS = 0.0;
    double lastCpuS = 0.0;
    auto next = std::chrono::steady_clock::now();

    while (!m_stop)
    {
        next += std::chrono::seconds(1);
        while (!m_stop && std::chrono::steady_clock::now() < next)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        if (!m_controlFile.empty())
        {
            std::ifstream control(m_controlFile);
            double requested = 0.0;
            if (control >> requested && requested >= 1.0)
            {
                sim->RetuneDilationFactor(requested);
            }
        }

        const double factor = sim->GetDilationFactor();
        const double simS = sim->GetSimElapsedS();
        const double realS = sim->GetRealElapsedS();
        const double cpuS = ProcessCpuSeconds();
        const double dSim = simS - lastSimS;
        if (dSim > 0.0)
        {
            costs.push_back((realS - lastRealS) / dSim);
            if (costs.size() > window)
            {
                costs.pop_front();
            }
        }

        const double lagRatio = simS > 0.0 ? realS / simS : 0.0;
        double windowLagRatio = lagRatio;
        if (costs.size() >= 3)
        {
            std::vector<double> sorted(costs.begin(), costs.end());
            std::sort(sorted.begin(), sorted.end());
            windowLagRatio = sorted[sorted.size() / 2];
        }

        out << std::fixed << std::setprecision(6) << "{\"tRealS\": " << realS
            << ", \"tSimS\": " << simS << ", \"simStalled\": " << (dSim > 0.0 ? "false" : "true")
            << ", \"lagRatio\": " << lagRatio << ", \"windowLagRatio\": "
            << windowLagRatio
            // Near windowLagRatio: the simulation is compute-bound and needs
            // more dilation. Much smaller: it is starved by other load on
            // the host.
            << ", \"cpuCostPerSimS\": " << (dSim > 0.0 ? (cpuS - lastCpuS) / dSim : 0.0)
            << ", \"dilationFactor\": " << factor << ", \"retuneCount\": " << sim->GetRetuneCount()
            << ", \"eventCount\": " << sim->GetEventCount()
            << ", \"injection\": " << LedgerJson(sim->SnapshotLedger()) << "}" << std::endl;

        lastSimS = simS;
        lastRealS = realS;
        lastCpuS = cpuS;
    }
}

} // namespace ns3
