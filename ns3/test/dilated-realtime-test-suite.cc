/*
 * Copyright (c) 2026 The cgroup-time-dilation authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "ns3/dilated-realtime-simulator-impl.h"
#include "ns3/dilation-progress.h"
#include "ns3/double.h"
#include "ns3/global-value.h"
#include "ns3/simulator.h"
#include "ns3/string.h"
#include "ns3/test.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <string>
#include <thread>

using namespace ns3;

namespace
{

using Clock = std::chrono::steady_clock;

double
SecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

/// A network that costs `cost` real seconds of CPU per simulated second.
void
BusyNetwork(double cost)
{
    const auto start = Clock::now();
    while (SecondsSince(start) < 0.01 * cost)
    {
    }
    Simulator::Schedule(MilliSeconds(10), &BusyNetwork, cost);
}

} // namespace

/// Common set-up: run `simS` simulated seconds at `factor` on a network that
/// costs `cost`, while another thread, standing in for a TapBridge reader, hands
/// over an event every 5 ms of real time.
class DilatedRunTestCase : public TestCase
{
  public:
    using TestCase::TestCase;

  protected:
    void RunNetwork(double simS, double factor, double cost, std::function<void()> meanwhile = {})
    {
        GlobalValue::Bind("SimulatorImplementationType",
                          StringValue("ns3::DilatedRealtimeSimulatorImpl"));
        Simulator::Destroy();
        m_sim = DilatedRealtimeSimulatorImpl::Peek();
        m_sim->SetDilationFactor(factor);
        if (cost > 0.0)
        {
            Simulator::Schedule(Seconds(0), &BusyNetwork, cost);
        }
        Simulator::Stop(Seconds(simS));

        std::atomic<bool> stop{false};
        std::thread host([&] {
            while (!stop)
            {
                Simulator::ScheduleWithContext(7, Seconds(0), [this] { m_delivered++; });
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        std::thread other(meanwhile ? meanwhile : [] {});

        const auto start = Clock::now();
        Simulator::Run();
        m_realS = SecondsSince(start);
        stop = true;
        host.join();
        other.join();
        m_reportedRealS = m_sim->GetRealElapsedS();
        m_retunes = m_sim->GetRetuneCount();
        m_ledger = m_sim->SnapshotLedger();
    }

    void DoTeardown() override
    {
        Simulator::Destroy();
        GlobalValue::Bind("SimulatorImplementationType", StringValue("ns3::DefaultSimulatorImpl"));
    }

    DilatedRealtimeSimulatorImpl* m_sim{nullptr};
    uint64_t m_delivered{0};
    double m_realS{0};
    double m_reportedRealS{0};
    uint32_t m_retunes{0};
    InjectionLedger m_ledger;
};

class PacingTestCase : public DilatedRunTestCase
{
  public:
    PacingTestCase()
        : DilatedRunTestCase("One simulated second lasts DilationFactor real seconds")
    {
    }

  private:
    void DoRun() override
    {
        RunNetwork(0.3, 3.0, 0.5);
        NS_TEST_EXPECT_MSG_EQ_TOL(m_realS, 0.9, 0.05, "0.3 s at factor 3");
        NS_TEST_EXPECT_MSG_EQ_TOL(m_reportedRealS, m_realS, 0.01, "reported real time");
    }
};

class InjectionTestCase : public DilatedRunTestCase
{
  public:
    InjectionTestCase()
        : DilatedRunTestCase("Host frames enter a slow simulation at its own current time")
    {
    }

  private:
    void DoRun() override
    {
        // Undilated, with every simulated second costing 3: frames land
        // further and further in the simulator's future and most of them are
        // stamped past the end. This is what ns3::RealtimeSimulatorImpl does.
        RunNetwork(0.3, 1.0, 3.0);
        NS_TEST_EXPECT_MSG_GT(m_ledger.skewMaxS, 0.3, "undilated skew");
        NS_TEST_EXPECT_MSG_LT(m_ledger.executed, m_ledger.injected / 2, "undilated frames lost");
        Simulator::Destroy();

        // Dilated by more than the cost: no skew, nothing lost.
        m_delivered = 0;
        RunNetwork(0.3, 4.0, 3.0);
        NS_TEST_EXPECT_MSG_LT(m_ledger.skewMaxS, 0.02, "dilated skew");
        NS_TEST_EXPECT_MSG_GT(m_ledger.injected, 100, "frames injected");
        NS_TEST_EXPECT_MSG_LT(m_ledger.pending, 5, "dilated frames lost");
        NS_TEST_EXPECT_MSG_EQ(m_ledger.executed, m_delivered, "ledger matches what ran");
        NS_TEST_EXPECT_MSG_EQ(m_ledger.byContext.at(7).injected, m_ledger.injected, "per node");
    }
};

class RetuneTestCase : public DilatedRunTestCase
{
  public:
    RetuneTestCase()
        : DilatedRunTestCase("Changing the factor while running changes only the rate")
    {
    }

  private:
    void DoRun() override
    {
        // 0.2 s at factor 2, then the remaining 0.1 s of simulated time at 5.
        RunNetwork(0.2, 2.0, 0.5, [this] {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            m_sim->RetuneDilationFactor(5.0);
        });
        NS_TEST_EXPECT_MSG_EQ(m_retunes, 1, "one change");
        NS_TEST_EXPECT_MSG_EQ_TOL(m_realS, 0.7, 0.05, "0.1 s at 2 plus 0.1 s at 5");
        NS_TEST_EXPECT_MSG_EQ_TOL(m_reportedRealS, m_realS, 0.02, "reported real time");
    }
};

class ProgressTestCase : public DilatedRunTestCase
{
  public:
    ProgressTestCase()
        : DilatedRunTestCase("Progress records are written and the control file is obeyed")
    {
    }

  private:
    void DoRun() override
    {
        const std::string progress = CreateTempDirFilename("progress.jsonl");
        const std::string control = CreateTempDirFilename("factor");
        std::ofstream(control) << "2.0\n";

        // The file asks for factor 2 after one real second at factor 1.
        RunNetwork(1.8, 1.0, 0.0, [&] {
            DilationProgress stream(progress, control);
            stream.Start();
            std::this_thread::sleep_for(std::chrono::milliseconds(2300));
        });
        NS_TEST_EXPECT_MSG_EQ_TOL(m_realS, 2.6, 0.1, "1 s at 1 plus 0.8 s at 2");

        std::ifstream in(progress);
        std::string first;
        std::string second;
        std::getline(in, first);
        std::getline(in, second);
        NS_TEST_EXPECT_MSG_NE(second.find("\"dilationFactor\": 2.0"), std::string::npos, second);
        NS_TEST_EXPECT_MSG_NE(second.find("\"retuneCount\": 1"), std::string::npos, second);
        NS_TEST_EXPECT_MSG_NE(second.find("\"pending\": 0"), std::string::npos, second);
        NS_TEST_EXPECT_MSG_NE(second.find("\"tRealS\": 2.0"), std::string::npos, second);
    }
};

class DilatedRealtimeTestSuite : public TestSuite
{
  public:
    DilatedRealtimeTestSuite()
        : TestSuite("dilated-realtime", Type::UNIT)
    {
        AddTestCase(new PacingTestCase, Duration::QUICK);
        AddTestCase(new InjectionTestCase, Duration::QUICK);
        AddTestCase(new RetuneTestCase, Duration::QUICK);
        AddTestCase(new ProgressTestCase, Duration::QUICK);
    }
};

static DilatedRealtimeTestSuite g_dilatedRealtimeTestSuite;
