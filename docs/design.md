# How it works

## Why slow the programs down

ns-3 can exchange packets with real programs through tap devices, paced against
the wall clock. That works while a simulated second costs less than a real one.
Beyond that point the programs and the network disagree about what a second is,
and the disagreement grows for as long as the run lasts.

Time dilation removes the disagreement by defining one simulated second as
`factor` real seconds, for the simulator and the programs alike. If the factor is
at least what a simulated second costs, the simulator always has enough time.

## The kernel module

A tagged cgroup's clock is a line through one point: it read `virt_start` when the
real clock read `real_start`, and it advances at `1/factor`. The module applies
that line in two directions.

**Reading a clock** converts real to virtual. Waiting converts virtual to real:
a duration is multiplied by the factor, and a deadline, which the program computed
from its own slowed-down clock, goes through the inverse of the line.

Both have to happen together. A loop that computes a deadline from its clock and
then waits for it diverges if only one side is dilated.

### Reading the clock cheaply

Programs read the clock through the vDSO, code that the kernel maps into every
process and that runs without entering the kernel. No hook in the kernel sees
those reads.

The straightforward answer is to take the vDSO away, so that every read becomes a
system call that can be hooked. The module does that as a fallback, but it is
expensive. In the project this came from, an embedded firmware simulator that
reads the clock about 258,000 times a second went from 0.001 to 1.24 CPU cores and
could no longer keep its own schedule.

The better answer uses time namespaces. A process in its own time namespace gets a
private copy of the page the vDSO reads. The kernel normally fills it with
offsets, which can shift a clock but not change its rate. The module fills it with
a complete clock instead, a copy of the system's with the multiplier divided by
the factor. The vDSO's ordinary fast path then computes dilated time by itself,
at its ordinary speed.

A worker rewrites the page every 100 ms so that it follows the kernel's own clock
corrections. The page is written under the vDSO's sequence protocol, and the
timestamp counter is read only after readers have been locked out, because a
reader that used the old rate a moment later would otherwise be ahead of the new
line.

### Waiting

| Waits | Hooked at |
|---|---|
| `nanosleep`, `clock_nanosleep`, `sleep` | `hrtimer_nanosleep()` |
| Condition variables, semaphores, mutexes with a timeout | `futex_setup_timer()` |
| `poll`, `ppoll`, `select`, `pselect`, `epoll_wait`, `epoll_pwait` | the system calls |
| `SO_RCVTIMEO`, `SO_SNDTIMEO` | `setsockopt()`, after the socket has stored the value |

The first two are hooked below the system call for a reason. At the system call,
the timeout is a structure in the program's memory. Converting it there changes
the program's own variable, and a program that reuses it, like any loop around
`pthread_cond_timedwait()`, has it converted again on every pass and waits ever
longer.

### Changing the factor

A new factor means a new line that has to meet the old one, or the clock steps.
The meeting point is chosen a millisecond ahead. Until then the old and the new
entry describe the same line, so it doesn't matter which of them a concurrent
reader finds. A vDSO page that ran on at the old rate for a moment is never set
back: it continues from what it last said.

## The simulator

`DilatedRealtimeSimulatorImpl` differs from ns-3's `RealtimeSimulatorImpl` in two
ways.

It paces simulated time against real time divided by the factor.

It also stamps packets from the host with that same dilated time. The stock
simulator uses elapsed real time. If a simulated second costs `L` real ones, a
packet sent at real second `T` is scheduled for simulated second `T`, which the
simulation reaches at real second `L*T`. The delay grows for as long as the run
lasts, and packets sent after the simulation's end time has passed on the real
clock are dropped without a trace.

Because ns-3's TapBridge reports nothing about this boundary, the simulator keeps
a ledger: how many packets were handed over and how many reached the network, how
far in the future they were stamped, and how long they waited.

## The controller

What a simulated second costs is only known once traffic flows, so the simulator
measures it. It writes one record per second with the median cost over the last 15.
A median, because one frozen second on the host would otherwise look like an
enormous cost.

`DilationController` compares that with the current factor and raises it after
three bad records in a row, to 1.25 times the measured cost but at most double. It
changes the containers first and the simulator last. In between, the programs have
a little more patience than they need, rather than less.

It also watches how many packets are waiting in the simulation. A backlog from a
burst leaves the 15-second median long before it has drained.
