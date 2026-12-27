/*
 * Copyright (c) 2026 The cgroup-time-dilation authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef DILATION_PROGRESS_H
#define DILATION_PROGRESS_H

#include <atomic>
#include <string>
#include <thread>

namespace ns3
{

/**
 * Connects a running DilatedRealtimeSimulatorImpl to whatever controls the
 * dilation factor, through two files.
 *
 * Once per real second it appends one JSON record to the progress file: how far
 * the simulation got, what a simulated second currently costs in real seconds,
 * and the injection ledger. It also reads a factor from the control file and
 * applies it if it changed. The Python DilationController is the other end.
 *
 * This runs on its own thread, deliberately not as a simulator event: a sampler
 * scheduled in simulated time goes silent exactly when the simulator stops
 * advancing, which is the state that most needs reporting.
 */
class DilationProgress
{
  public:
    /**
     * @param progressFile JSON lines are written here; empty disables it
     * @param controlFile the factor is read from here; empty disables it
     */
    DilationProgress(const std::string& progressFile, const std::string& controlFile);
    ~DilationProgress();

    DilationProgress(const DilationProgress&) = delete;
    DilationProgress& operator=(const DilationProgress&) = delete;

    /// Call before Simulator::Run().
    void Start();
    /// Call after Simulator::Run() returns and before Simulator::Destroy().
    void Stop();

  private:
    void Loop();

    std::string m_progressFile;
    std::string m_controlFile;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

} // namespace ns3

#endif // DILATION_PROGRESS_H
